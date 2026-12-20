// SPDX-License-Identifier: GPL-2.0
//
// scx_fcp: behavioral frame-root and critical-path token scheduler
// Userspace loader, big.LITTLE topology configurator, and counters loop.

mod bpf_skel;
pub use bpf_skel::*;
pub mod bpf_intf;
pub use bpf_intf::*;

use std::fs;
use std::mem::MaybeUninit;
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::Duration;

use anyhow::{Context, Result, anyhow, bail};
use clap::Parser;
use libbpf_rs::{MapCore, MapFlags, OpenObject};
use log::info;
use scx_utils::build_id;
use scx_utils::libbpf_clap_opts::LibbpfOpts;
use scx_utils::scx_ops_attach;
use scx_utils::scx_ops_load;
use scx_utils::scx_ops_open;
use scx_utils::try_set_rlimit_infinity;
use scx_utils::uei_exited;
use scx_utils::uei_report;

fn parse_log_level(value: &str) -> std::result::Result<simplelog::LevelFilter, String> {
    match value.trim().to_ascii_lowercase().as_str() {
        "off" => Ok(simplelog::LevelFilter::Off),
        "error" => Ok(simplelog::LevelFilter::Error),
        "warn" => Ok(simplelog::LevelFilter::Warn),
        "info" => Ok(simplelog::LevelFilter::Info),
        "debug" => Ok(simplelog::LevelFilter::Debug),
        "trace" => Ok(simplelog::LevelFilter::Trace),
        other => Err(format!(
            "invalid log level {other:?}; expected off, error, warn, info, debug, or trace"
        )),
    }
}

#[derive(Debug, Parser)]
#[command(
    name = "scx_fcp",
    about = "Behavioral frame-root and critical-path token sched_ext scheduler for Android big.LITTLE SoCs"
)]
struct Opts {
    /// Frame budget in microseconds (default 16667us = 60Hz, use 8333us for 120Hz).
    #[clap(short = 'f', long, default_value = "16667")]
    frame_budget_us: u64,

    /// Critical-path task time slice in microseconds.
    #[clap(short = 'c', long, default_value = "2000")]
    slice_crit_us: u64,

    /// Interactive task time slice in microseconds.
    #[clap(short = 'i', long, default_value = "3000")]
    slice_intr_us: u64,

    /// Background task time slice in microseconds.
    #[clap(short = 'b', long, default_value = "500")]
    slice_bg_us: u64,

    /// Comma-separated list of big/Prime CPU IDs (if omitted, auto-detects sysfs capacity topology).
    #[clap(long, default_value = "")]
    big_cpus: String,

    /// Force 50/50 LITTLE/big split even when sysfs capacity is uniform (synthetic VM stress mode).
    #[clap(long, default_value_t = false)]
    force_split: bool,

    /// Comma-separated list of thread IDs to register as explicit frame roots (named/oracle builds only).
    #[clap(long, default_value = "")]
    frame_pids: String,

    /// Stats logging interval in seconds (0 = quiet).
    #[clap(short = 's', long, default_value = "2")]
    stats_interval_s: u64,

    /// Set logging verbosity (off, error, warn, info, debug, trace).
    #[clap(
        long,
        env = "SCX_FCP_LOG_LEVEL",
        default_value = "info",
        value_parser = parse_log_level
    )]
    log_level: simplelog::LevelFilter,

    /// Print scheduler version and exit.
    #[clap(short = 'V', long, action = clap::ArgAction::SetTrue)]
    version: bool,

    #[clap(flatten, next_help_heading = "Libbpf Options")]
    pub libbpf: LibbpfOpts,
}

fn read_sysfs_u64(path: &str) -> Option<u64> {
    fs::read_to_string(path)
        .ok()?
        .trim()
        .parse::<u64>()
        .ok()
        .filter(|&v| v > 0)
}

fn duration_ns(flag: &str, us: u64) -> Result<u64> {
    if us == 0 {
        bail!("{flag} must be greater than 0");
    }
    us.checked_mul(1000)
        .ok_or_else(|| anyhow!("{flag} is too large: {us} us"))
}

fn parse_frame_pids(arg: &str) -> Result<Vec<u32>> {
    let mut pids = Vec::new();
    let arg = arg.trim();
    if arg.is_empty() {
        return Ok(pids);
    }
    for token in arg.split(',') {
        let token = token.trim();
        if token.is_empty() {
            bail!("--frame-pids contains an empty PID token");
        }
        let pid: i32 = token
            .parse()
            .map_err(|_| anyhow!("invalid PID in --frame-pids: {token:?}"))?;
        if pid <= 0 {
            bail!("--frame-pids PID must be positive: {token:?}");
        }
        pids.push(pid as u32);
    }
    Ok(pids)
}

fn parse_cpu_mask_max_id(text: &str) -> Option<usize> {
    let text = text.trim();
    if text.is_empty() {
        return None;
    }
    let mut max_id: Option<usize> = None;
    for part in text.split(',') {
        let part = part.trim();
        if part.is_empty() {
            return None;
        }
        let (start_text, end_text) = match part.split_once('-') {
            Some((start, end)) => (start, end),
            None => (part, part),
        };
        let start: usize = start_text.trim().parse().ok()?;
        let end: usize = end_text.trim().parse().ok()?;
        if start > end {
            return None;
        }
        max_id = Some(max_id.map_or(end, |current| current.max(end)));
    }
    max_id.and_then(|id| id.checked_add(1))
}

fn detect_cpu_bound_from(root: &std::path::Path) -> Result<usize> {
    let max_cpus = fcp_consts_MAX_CPUS as usize;
    let bound = ["present", "possible"]
        .iter()
        .find_map(|name| {
            fs::read_to_string(root.join(name))
                .ok()
                .and_then(|text| parse_cpu_mask_max_id(&text))
        })
        .unwrap_or_else(|| libbpf_rs::num_possible_cpus().unwrap_or(8));

    if bound == 0 {
        bail!("no possible CPUs found in sysfs or libbpf");
    }
    if bound > max_cpus {
        bail!(
            "CPU ID bound {bound} exceeds MAX_CPUS ({max_cpus}); \
             cannot populate BPF topology arrays"
        );
    }
    Ok(bound)
}

fn parse_cpu_list(text: &str, nr_cpus: usize) -> Option<Vec<bool>> {
    let text = text.trim();
    if text.is_empty() {
        return None;
    }
    let mut online = vec![false; nr_cpus];
    let mut any = false;
    for part in text.split(',') {
        let part = part.trim();
        if part.is_empty() {
            return None;
        }
        let (start_text, end_text) = match part.split_once('-') {
            Some((start, end)) => (start, end),
            None => (part, part),
        };
        let start: usize = start_text.trim().parse().ok()?;
        let end: usize = end_text.trim().parse().ok()?;
        if start > end {
            return None;
        }
        if start >= nr_cpus {
            continue;
        }
        let end = end.min(nr_cpus - 1);
        for cpu in start..=end {
            online[cpu] = true;
            any = true;
        }
    }
    if any { Some(online) } else { None }
}

fn read_capacity_source<F>(nr_cpus: usize, online: &[bool], path: F) -> Option<Vec<u64>>
where
    F: Fn(usize) -> String,
{
    let mut caps = vec![0u64; nr_cpus];
    let mut any = false;
    for cpu in 0..nr_cpus {
        if !online[cpu] {
            continue;
        }
        let value = read_sysfs_u64(&path(cpu))?;
        caps[cpu] = value;
        any = true;
    }
    if any { Some(caps) } else { None }
}

fn detect_cpu_capacities(
    nr_cpus: usize,
    big_cpus_arg: &str,
    force_split: bool,
) -> Result<(Vec<u64>, Vec<u8>, Vec<bool>, u64)> {
    let online = fs::read_to_string("/sys/devices/system/cpu/online")
        .ok()
        .and_then(|text| parse_cpu_list(&text, nr_cpus))
        .or_else(|| {
            let mut detected = vec![false; nr_cpus];
            let mut any = false;
            for cpu in 0..nr_cpus {
                let cpu_dir = format!("/sys/devices/system/cpu/cpu{}", cpu);
                if !std::path::Path::new(&cpu_dir).exists() {
                    continue;
                }
                let online_path = format!("{}/online", cpu_dir);
                let is_online = match fs::read_to_string(&online_path) {
                    Ok(content) => content.trim() != "0",
                    Err(_) => true,
                };
                detected[cpu] = is_online;
                any |= is_online;
            }
            if any { Some(detected) } else { None }
        })
        .unwrap_or_else(|| vec![true; nr_cpus]);

    let raw_caps = read_capacity_source(nr_cpus, &online, |cpu| {
        format!("/sys/devices/system/cpu/cpu{}/cpu_capacity", cpu)
    })
    .or_else(|| {
        read_capacity_source(nr_cpus, &online, |cpu| {
            format!("/sys/devices/system/cpu/cpu{}/acpi_cppc/highest_perf", cpu)
        })
    })
    .or_else(|| {
        read_capacity_source(nr_cpus, &online, |cpu| {
            format!(
                "/sys/devices/system/cpu/cpu{}/cpufreq/cpuinfo_max_freq",
                cpu
            )
        })
    })
    .unwrap_or_else(|| vec![1024u64; nr_cpus]);

    let mut raw_max = 0u64;
    for cpu in 0..nr_cpus {
        if online[cpu] {
            raw_max = raw_max.max(raw_caps[cpu]);
        }
    }

    let mut caps = vec![0u64; nr_cpus];
    let mut is_big = vec![0u8; nr_cpus];
    let mut min_cap = u64::MAX;
    let mut max_cap = 0u64;
    for cpu in 0..nr_cpus {
        if !online[cpu] {
            continue;
        }
        let val = if raw_max > 0 {
            (((raw_caps[cpu] as u128 * 1024) / raw_max as u128) as u64).max(1)
        } else {
            1024
        };
        caps[cpu] = val;
        min_cap = min_cap.min(val);
        max_cap = max_cap.max(val);
    }

    let has_asymmetric_sysfs = max_cap > min_cap && min_cap < u64::MAX;

    if !big_cpus_arg.trim().is_empty() {
        let mut selected = vec![false; nr_cpus];
        for tok in big_cpus_arg.split(',') {
            let tok = tok.trim();
            let cpu: usize = tok
                .parse()
                .map_err(|_| anyhow!("invalid CPU ID in --big-cpus: {tok:?}"))?;
            if cpu >= nr_cpus {
                bail!("--big-cpus CPU {cpu} is out of range 0..{nr_cpus}");
            }
            if !online[cpu] {
                bail!("--big-cpus CPU {cpu} is offline");
            }
            selected[cpu] = true;
        }
        for cpu in 0..nr_cpus {
            if !online[cpu] {
                caps[cpu] = 0;
                is_big[cpu] = 0;
            } else if selected[cpu] {
                caps[cpu] = 1024;
                is_big[cpu] = 1;
            } else {
                caps[cpu] = 446;
                is_big[cpu] = 0;
            }
        }
        max_cap = 1024;
    } else if has_asymmetric_sysfs {
        let threshold = min_cap + ((max_cap - min_cap) / 4).max(1);
        for cpu in 0..nr_cpus {
            is_big[cpu] = if online[cpu] && caps[cpu] >= threshold {
                1
            } else {
                0
            };
        }
    } else if force_split {
        let online_ids: Vec<usize> = (0..nr_cpus).filter(|&c| online[c]).collect();
        let split = (online_ids.len() / 2).max(1);
        for (idx, &cpu) in online_ids.iter().enumerate() {
            if idx >= split || online_ids.len() == 1 {
                caps[cpu] = 1024;
                is_big[cpu] = 1;
            } else {
                caps[cpu] = 446;
                is_big[cpu] = 0;
            }
        }
        max_cap = 1024;
    } else {
        // Uniform sysfs capacity (e.g. symmetric SMP/VM): treat all online CPUs as full capacity.
        for cpu in 0..nr_cpus {
            if online[cpu] {
                caps[cpu] = 1024;
                is_big[cpu] = 1;
            }
        }
        max_cap = 1024;
    }

    Ok((caps, is_big, online, max_cap))
}

fn main() -> Result<()> {
    let opts = Opts::parse();

    if opts.version {
        println!(
            "scx_fcp {}",
            build_id::full_version(env!("CARGO_PKG_VERSION"))
        );
        return Ok(());
    }

    let build_profile = option_env!("SCX_FCP_BUILD_PROFILE");
    if !matches!(build_profile, Some("named") | Some("oracle"))
        && !opts.frame_pids.trim().is_empty()
    {
        bail!(
            "--frame-pids is only supported in the named/oracle build profiles (current: {})",
            build_profile.unwrap_or("default")
        );
    }

    simplelog::TermLogger::init(
        opts.log_level,
        simplelog::Config::default(),
        simplelog::TerminalMode::Stderr,
        simplelog::ColorChoice::Auto,
    )?;

    try_set_rlimit_infinity();

    let sysfs_cpu_root = std::path::Path::new("/sys/devices/system/cpu");
    let nr_cpus = detect_cpu_bound_from(sysfs_cpu_root)?;

    let (caps, is_big, online, max_cap) =
        detect_cpu_capacities(nr_cpus, &opts.big_cpus, opts.force_split)?;

    let frame_budget_ns = duration_ns("--frame-budget-us", opts.frame_budget_us)?;
    let slice_crit_ns = duration_ns("--slice-crit-us", opts.slice_crit_us)?;
    let slice_intr_ns = duration_ns("--slice-intr-us", opts.slice_intr_us)?;
    let slice_bg_ns = duration_ns("--slice-bg-us", opts.slice_bg_us)?;
    let frame_pids = parse_frame_pids(&opts.frame_pids)?;

    let mut open_object = MaybeUninit::<OpenObject>::uninit();
    let skel_builder = BpfSkelBuilder::default();
    let open_opts = opts.libbpf.clone().into_bpf_open_opts();
    let mut open_skel = scx_ops_open!(skel_builder, &mut open_object, fcp_ops, open_opts)?;

    if let Some(rodata) = open_skel.maps.rodata_data.as_mut() {
        rodata.nr_cpu_ids = nr_cpus as u32;
        rodata.frame_budget_ns = frame_budget_ns;
        rodata.slice_crit_ns = slice_crit_ns;
        rodata.slice_intr_ns = slice_intr_ns;
        rodata.slice_bg_ns = slice_bg_ns;

        let mut big_list: Vec<u8> = Vec::new();
        let mut little_list: Vec<u8> = Vec::new();
        for cpu in 0..nr_cpus {
            rodata.cpu_capacity[cpu] = caps[cpu];
            rodata.is_big_core[cpu] = is_big[cpu];
            if !online[cpu] {
                continue;
            }
            if is_big[cpu] != 0 {
                big_list.push(cpu as u8);
            } else {
                little_list.push(cpu as u8);
            }
        }
        big_list.sort_by(|&a, &b| caps[b as usize].cmp(&caps[a as usize]).then(a.cmp(&b)));

        let max_cpus = fcp_consts_MAX_CPUS as usize;
        if big_list.len() > max_cpus {
            bail!("big-CPU count exceeds MAX_CPUS ({max_cpus})");
        }
        rodata.max_cpu_cap = max_cap;
        rodata.nr_big_cpus = big_list.len() as u32;
        for (i, &cpu) in big_list.iter().enumerate() {
            rodata.big_cpu_ids[i] = cpu;
        }

        let online_list: Vec<u8> = (0..nr_cpus)
            .filter(|&c| online[c])
            .map(|c| c as u8)
            .collect();
        for k in 0..max_cpus {
            rodata.big_cpu_ring[k] = if !big_list.is_empty() {
                big_list[k % big_list.len()]
            } else if !online_list.is_empty() {
                online_list[k % online_list.len()]
            } else {
                (k % nr_cpus.max(1)) as u8
            };
            rodata.little_cpu_ring[k] = if !little_list.is_empty() {
                little_list[k % little_list.len()]
            } else if !big_list.is_empty() {
                big_list[k % big_list.len()]
            } else {
                (k % nr_cpus.max(1)) as u8
            };
        }
        rodata.has_little_cores = if !little_list.is_empty() { 1 } else { 0 };
    }

    /*
     * fcp_ops currently sets only SCX_OPS_KEEP_BUILTIN_IDLE. Apply the value
     * advertised by the running kernel BTF so header/kernel mismatches neither
     * pass an unsupported flag nor drop a supported one.
     */
    {
        let ops = open_skel.struct_ops.fcp_ops_mut();
        let keep_builtin_idle = *scx_utils::compat::SCX_OPS_KEEP_BUILTIN_IDLE;

        if keep_builtin_idle != 0 {
            ops.flags |= keep_builtin_idle;
        } else {
            ops.flags = 0;
        }
    }

    let mut skel = scx_ops_load!(open_skel, fcp_ops, uei)?;

    for pid in frame_pids {
        let val: u8 = bpf_intf::fcp_root_key_FCP_ROOT_KEY_PID as u8;
        skel.maps
            .frame_root_pids
            .update(&pid.to_ne_bytes(), &val.to_ne_bytes(), MapFlags::ANY)
            .with_context(|| format!("failed to register frame PID {pid}"))?;
    }

    let struct_ops = scx_ops_attach!(skel, fcp_ops)?;
    let profile_name = build_profile.unwrap_or("default");
    info!(
        "scx_fcp {} attached: profile={} nr_cpus={} frame_budget={}us big_cores={:?} capacities={:?}",
        build_id::full_version(env!("CARGO_PKG_VERSION")),
        profile_name,
        nr_cpus,
        opts.frame_budget_us,
        is_big,
        caps
    );

    let running = Arc::new(AtomicBool::new(true));
    let r = running.clone();
    ctrlc::set_handler(move || {
        r.store(false, Ordering::SeqCst);
    })
    .context("Error setting Ctrl-C handler")?;

    let mut ticks = 0u64;
    while running.load(Ordering::SeqCst) && !uei_exited!(&skel, uei) {
        std::thread::sleep(Duration::from_millis(100));
        ticks += 1;

        if let Some(bss) = skel.maps.bss_data.as_mut() {
            if opts.stats_interval_s > 0 && (ticks % (opts.stats_interval_s * 10) == 0) {
                /* Cumulative since attach; see README "Telemetry" for field semantics. */
                info!(
                    "[scx_fcp] tiers: critical={} interactive={} background={}",
                    bss.stat_crit_enqueues, bss.stat_intr_enqueues, bss.stat_bg_enqueues,
                );
                info!(
                    "[scx_fcp] placement: select_big={} select_little={} preempt_kicks={} kicks_capped={} starvation_rescues={}",
                    bss.stat_big_core_selections,
                    bss.stat_little_core_selections,
                    bss.stat_preempt_kicks,
                    bss.stat_preempt_kick_capped,
                    bss.stat_starvation_rescues,
                );
                info!(
                    "[scx_fcp] roots: behavior={} comm={} pid={} promotions={} demotions={} suppressed={} token_steps={}",
                    bss.stat_root_src_behavior,
                    bss.stat_root_src_comm,
                    bss.stat_root_src_pid,
                    bss.stat_root_promotions,
                    bss.stat_root_demotions,
                    bss.stat_root_downstream_suppressed,
                    bss.stat_token_select_calls,
                );
                info!(
                    "[scx_fcp] tokens: issued={} inherited={} eligible={} sync={} same_tgid={} async_rejected={} depth_blocked={} revoked={} expired={}",
                    bss.stat_fcp_tokens_issued,
                    bss.stat_fcp_tokens_inherited,
                    bss.stat_edges_eligible,
                    bss.stat_edges_sync_flag,
                    bss.stat_edges_same_tgid,
                    bss.stat_edges_async_rejected,
                    bss.stat_depth_regress_blocked,
                    bss.stat_token_revocations,
                    bss.stat_token_expiry,
                );
                info!(
                    "[scx_fcp] first_big: hits={} misses={} depth_counts=[1:{} 2:{} 3:{} 4:{} 5:{}]",
                    bss.stat_first_big_hits,
                    bss.stat_first_big_misses,
                    bss.stat_depth_hist[0],
                    bss.stat_depth_hist[1],
                    bss.stat_depth_hist[2],
                    bss.stat_depth_hist[3],
                    bss.stat_depth_hist[4],
                );
                info!(
                    "[scx_fcp] tuning: cooldown_blocks={} fanout_rejected={} tgid_window_rejected={}",
                    bss.stat_root_cooldown_blocks,
                    bss.stat_edges_budget_rejected,
                    bss.stat_edges_tgid_window_rejected,
                );
                info!(
                    "[scx_fcp] enqueue: target_picks={} idle_kicks={} preempt_kicks={} no_target={}",
                    bss.stat_enq_pick_calls,
                    bss.stat_enq_idle_kicks,
                    bss.stat_enq_preempt_kicks,
                    bss.stat_enq_no_target,
                );
                let avg_budget_ms = if bss.stat_fcp_tokens_issued > 0 {
                    (bss.stat_root_budget_sum_ns / bss.stat_fcp_tokens_issued) as f64 / 1_000_000.0
                } else {
                    0.0
                };
                info!(
                    "[scx_fcp] ltpo: root_budget_uses={} avg_budget_ms={:.3}",
                    bss.stat_fcp_tokens_issued, avg_budget_ms,
                );
            }
        }
    }

    drop(struct_ops);
    let ei = uei_report!(&mut skel, uei)?;
    info!("scx_fcp exited: {:?}", ei);
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parse_log_level_accepts_case_and_whitespace() {
        assert_eq!(parse_log_level("INFO"), Ok(simplelog::LevelFilter::Info));
        assert_eq!(
            parse_log_level(" debug "),
            Ok(simplelog::LevelFilter::Debug)
        );
    }

    #[test]
    fn parse_log_level_rejects_unknown_and_empty_values() {
        assert!(parse_log_level("verbose").is_err());
        assert!(parse_log_level("").is_err());
    }

    fn mock_cpu_dir(label: &str) -> std::path::PathBuf {
        let dir = std::env::temp_dir().join(format!(
            "scx_fcp_cpu_bound_{}_{}",
            std::process::id(),
            label
        ));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).expect("create mock sysfs directory");
        dir
    }

    #[test]
    fn parses_sparse_cpu_mask_bound() {
        assert_eq!(parse_cpu_mask_max_id("0-3,8-11\n"), Some(12));
        assert_eq!(parse_cpu_mask_max_id("0"), Some(1));
        assert_eq!(parse_cpu_mask_max_id("0-3,,8"), None);
        assert_eq!(parse_cpu_mask_max_id(""), None);
    }

    #[test]
    fn sparse_online_mask_keeps_high_cpu_ids() {
        let online = parse_cpu_list("0-3,8-11", 12).expect("parse sparse online mask");
        assert!(online[0]);
        assert!(online[3]);
        assert!(!online[4]);
        assert!(online[8]);
        assert!(online[11]);
    }

    #[test]
    fn sysfs_bound_uses_highest_cpu_id() {
        let dir = mock_cpu_dir("present");
        fs::write(dir.join("present"), "0-3,8-11\n").expect("write present mask");
        assert_eq!(
            detect_cpu_bound_from(&dir).expect("detect sparse bound"),
            12
        );
        let _ = fs::remove_dir_all(&dir);

        let dir = mock_cpu_dir("possible");
        fs::write(dir.join("possible"), "0-3,64-69\n").expect("write possible mask");
        assert_eq!(
            detect_cpu_bound_from(&dir).expect("detect fallback bound"),
            70
        );
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn sysfs_bound_over_max_cpus_names_limit() {
        let dir = mock_cpu_dir("too_many");
        fs::write(dir.join("present"), "0-128\n").expect("write oversized mask");
        let err = detect_cpu_bound_from(&dir).expect_err("oversized bound must fail");
        assert!(err.to_string().contains("MAX_CPUS"));
        let _ = fs::remove_dir_all(&dir);
    }
}
