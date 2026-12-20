# scx_fcp

## Overview

`scx_fcp` is a frame critical-path `sched_ext` scheduler designed for Android
mobile devices (heterogeneous `big.LITTLE` and tri-cluster SoCs). It targets
VSYNC-driven display pipelines
(`Input -> UIThread -> RenderThread -> surfaceflinger -> hwcomposer`), where
misplacing a short-running dependency onto an energy-efficient LITTLE core
stalls the entire end-to-end frame.

In its default zero-hint configuration, `scx_fcp` admits frame roots purely from
observed VSYNC-like wakeup periodicity (while optionally supporting explicit
AOSP display-service and PID hints in the `named` and `oracle` profiles).
Admitted roots mint a bounded critical-path token that propagates across
synchronous IPC (`SCX_WAKE_SYNC`) and tight same-process (`TGID`) handoffs. All
fast-path scheduling decisions execute in BPF (`src/bpf/main.bpf.c`). The
userspace loader (`src/main.rs`) discovers online CPU capacity topology,
populates BPF `.rodata`, optionally registers explicit frame-root PIDs, attaches
the scheduler via `bpf_struct_ops`, and reports runtime counters.

## How it works

`scx_fcp` coordinates three coupled mechanisms to protect the frame critical
path without modifying Android userspace or framework code:

1. **DAG-source behavioral frame-root admission**: Identifies frame-entry
   threads from their VSYNC-like wakeup periodicity and causal fan-out
   structure.
2. **Bounded causal token inheritance**: Propagates a single frame-context token
   across synchronous IPC edges and at most one sequential same-TGID handoff per
   burst.
3. **Slack-ordered dispatch and cluster steering**: Converts the active token
   into a proportional-slack deadline and steers critical stages onto
   high-capacity cores.

Tasks are partitioned into three queues by execution tier:

- **Critical**: Active token holders on the frame critical path.
- **Interactive**: Short, high-weight tasks and recently woken short-running
  work.
- **Background**: All remaining compute-bound or background work.

High-capacity (big/Prime) cores drain critical, then interactive, then
background work, whereas LITTLE cores isolate background execution.

<p align="center">
  <img src="assets/scx_fcp_dataflow.svg"
       alt="Animated scx_fcp dataflow: one frame through the VSYNC budget"
       width="100%">
</p>

_Animated dataflow: one frame through root admission, bounded token inheritance,
and slack-ordered dispatch. The red boundary marks the VSYNC budget._

The mechanisms are lightweight. Admission uses only wakeup behavior and causal
structure. The token is bounded in time and depth. Dispatch uses remaining
frame slack and CPU capacity. No app instrumentation, framework hook,
or per-task PELT model is required.

## Build variants

`build.rs` selects a BPF compile-time profile through `SCX_FCP_BUILD`:

- **`default` / unset** → `scx_fcp` (`fcp`): behavioral VSYNC only.
- **`zero-hint`** → `scx_fcp_behavioral` (`fcp_zh`): behavioral VSYNC only.
- **`named`** → `scx_fcp_named` (`fcp_nh`): AOSP comm allowlist, `--frame-pids`,
  and behavioral fallback.
- **`oracle`** → `scx_fcp_oracle` (`fcp_or`): evaluation oracle.

Additional compile-time ablation flags (both retain `SCX_FCP_ZERO_HINT` so
ablations are un-confounded by comm/PID hints): `SCX_FCP_NO_TOKEN=1`
(`scx_fcp_notoken`, ops `fcp_nt`, disables token propagation) and
`SCX_FCP_NO_FANOUT_CAP=1` (`scx_fcp_nofanout`, ops `fcp_nf`, disables the
per-burst same-TGID fan-out cap).

## Platform

- **Android Cuttlefish** (4/8/16/32 vCPU): Android 17 userspace with Android 16
  GKI `6.12.74` ([prebuilt `boot.img`](https://source.android.com/docs/core/architecture/kernel/gki-android16-6_12-release-builds))
  and mainline `7.2.0-rc9`, `x86_64`.
- **Qualcomm SA8155P** (4+3+1 Kryo 485): Android 14 GKI `6.1.145` with the
  `sched_ext` backport, `aarch64`, using
  [`scx-6.1`](https://github.com/trieu1162000/scx-6.1).

## Use cases

`scx_fcp` is designed for latency-sensitive interactive and display workloads on
heterogeneous Android systems, where UI, rendering, SurfaceFlinger, and display
handoffs form a synchronous per-frame critical path.

Conversely, it is not intended for throughput-oriented batch or HPC workloads on
homogeneous servers, nor for deployments requiring hard cgroup bandwidth
enforcement via `cpu.max`.

## Options

- `-f`, `--frame-budget-us`: fallback/ceiling frame budget in microseconds
  (default `16667` for 60 Hz). Adaptive LTPO clamping covers `5555..16667 us`
  for `60–180 Hz` panels. An explicit `-f > 16667` raises the upper bound for
  slower automotive and embedded displays.
- `-c`, `--slice-crit-us`: critical slice in microseconds (default `2000`).
- `-i`, `--slice-intr-us`: interactive slice in microseconds (default `3000`).
- `-b`, `--slice-bg-us`: background slice in microseconds (default `500`).
- `--big-cpus`: comma-separated big or Prime CPU IDs, for example
  `--big-cpus 16,17,...,31`. Pass the actual IDs. The option does not expand
  ranges. If omitted, the loader auto-detects online capacity topology from
  sysfs.
- `--force-split`: force a 50/50 LITTLE/big split across online CPUs when sysfs
  capacity is uniform (synthetic VM stress mode).
- `--frame-pids`: comma-separated thread IDs added to `frame_root_pids`
  (supported only in `named` and `oracle` builds). The `default`, `zero-hint`,
  `no-token`, and `no-fanout` builds reject it.
- `-s`, `--stats-interval-s`: telemetry print interval in seconds (default `2`,
  `0` disables periodic printing).
- `--log-level`: logging verbosity (`off`, `error`, `warn`, `info`, `debug`,
  `trace`; default `info`, also read from `SCX_FCP_LOG_LEVEL`).
- `-V`, `--version`: print the scheduler build version and exit.

## Topology discovery

The loader sizes its CPU arrays from the highest CPU ID in
`/sys/devices/system/cpu/present` (falling back to `possible`, then
`libbpf_rs::num_possible_cpus()`), and exits with an explicit `MAX_CPUS` error
when that bound exceeds `MAX_CPUS` (128) instead of truncating the array. It
filters to online CPUs (`/sys/devices/system/cpu/cpuN` exists and `online` is
not `"0"`), reads per-CPU raw capacity from `cpu_capacity` (ARM64 / RISC-V DT),
`acpi_cppc/highest_perf` (x86_64 hybrid CPPC), or
`cpufreq/cpuinfo_max_freq` (DVFS max kHz, falling back to `1024`), normalizes
the maximum online capacity to `1024`, and selects big/Prime CPUs in order:

1. If `--big-cpus` is set, listed online CPUs get capacity `1024` (`is_big = 1`)
   and remaining online CPUs get `446` (`is_big = 0`).
2. Otherwise, if online capacities are asymmetric (`max_cap > min_cap`), online
   CPUs with `cap >= min_cap + max((max_cap - min_cap) / 4, 1)` are marked big
   (grouping Gold + Prime above Silver on 2-cluster and 3-cluster SoCs) and
   sorted descending by capacity so Prime cores precede Gold cores.
3. Otherwise, if `--force-split` is set on a uniform-capacity system, the upper
   half of online CPUs is marked big (`1024`) and the lower half LITTLE (`446`).
4. Otherwise (uniform capacity without `--force-split`), all online CPUs run at
   full capacity (`1024`, `is_big = 1`, `has_little_cores = 0`).

Offline/non-present CPUs are marked `capacity = 0`, `is_big = 0`, and excluded
from the big/LITTLE rings. The resulting arrays and `max_cpu_cap` /
`big_cpu_ids` are written to BPF `.rodata`.

## Telemetry

The default build prints eight cumulative counter lines every stats interval
(`2 s` by default). Example from one run:

```text
[scx_fcp] tiers: critical=4183 interactive=100706 background=1593
[scx_fcp] placement: select_big=7107 select_little=4967 preempt_kicks=932 kicks_capped=0 starvation_rescues=89
[scx_fcp] roots: behavior=30 comm=0 pid=0 promotions=30 demotions=0 suppressed=1546 token_steps=12072
[scx_fcp] tokens: issued=1765 inherited=1068 eligible=1268 sync=1667 same_tgid=7890 async_rejected=1785 depth_blocked=188 revoked=93 expired=1218
[scx_fcp] first_big: hits=2833 misses=0 depth_counts=[1:768 2:207 3:55 4:24 5:14]
[scx_fcp] tuning: cooldown_blocks=0 fanout_rejected=3484 tgid_window_rejected=1087
[scx_fcp] enqueue: target_picks=13 idle_kicks=1 preempt_kicks=2 no_target=10
[scx_fcp] ltpo: root_budget_uses=1765 avg_budget_ms=15.247
```

Field notes:

- `tiers`: queue insertion events by tier. `background` also counts
  critical/interactive tasks rerouted because no big CPU is allowed.
- `placement`: `select_big` and `select_little` are `select_cpu` target
  classes, not final placement. `preempt_kicks` counts `SCX_KICK_PREEMPT`
  requests. `kicks_capped` counts home-path preempt kicks suppressed by the
  250 us cooldown. `starvation_rescues` counts background rescues.
- `roots`: root promotions by source (`behavior`, `comm`, `pid`), total
  promotions and demotions, root admission suppressed by an active inherited
  token, and `token_steps` calls in `select_cpu`.
- `tokens`: `issued` counts root epochs, `inherited` counts successful
  inheritances, and `eligible` counts edges that passed the wakeup gates.
  `sync` and `same_tgid` classify edges, `async_rejected` counts cross-process
  non-sync wakes, `depth_blocked` counts depth regressions, and `revoked` and
  `expired` count token lifetime ends.
- `first_big`: first critical `select_cpu` target class after promotion,
  inheritance, or root-token issue. `depth_counts` counts successful
  inheritances by depth 1 to 5.
- `tuning`: behavioral promotions blocked by cooldown, fan-out cap rejections,
  and same-TGID window rejections.
- `enqueue`: critical-wakeup fallback target picks, idle kicks, preempt kicks,
  and calls with no target. Its `preempt_kicks` is a subset of the `placement`
  preempt count.
- `ltpo`: root budget samples and their mean effective budget in milliseconds.
  The mean is zero when no root budget has been recorded.

All counters are cumulative since attach and global across CPUs. They count
scheduler events, not application frames. The sources are in
[`src/main.rs`](src/main.rs); `-s 0` disables periodic printing.

## Kernel requirements

- `CONFIG_SCHED_CLASS_EXT=y`
- `CONFIG_DEBUG_INFO_BTF=y`
- `CONFIG_BPF=y`, `CONFIG_BPF_SYSCALL=y`, `CONFIG_BPF_JIT=y`
- `CONFIG_SCHED_PROXY_EXEC=n` on Android GKI kernels, or boot with
  `sched_proxy_exec=0` when the image exposes the override

See [`artifact/SETUP.md`](artifact/SETUP.md) for the full image and kernel
setup, including the Cuttlefish boot override.

## Repository layout

```text
src/bpf/       BPF scheduler: root admission, token propagation, placement
src/main.rs    userspace loader, topology discovery, counters
build.rs       build profile selection and BPF skeleton generation
scripts/       static build helpers and CI build
tools/         fcp_frame_bench and schbench sources
tests/         JankBench, UiBench, synthetic, link, and smoke tests
artifact/      end-to-end campaign pipeline and reproduction guide
.github/       CI workflow
```

## Quick build and test

This repository is mounted at `$SCX_ROOT/scheds/rust/scx_fcp` inside an `scx`
workspace.

```bash
# 1. Build static scheduler profiles and fcp_frame_bench
SCX_ROOT=$HOME/workspace/scx scripts/build_static.sh

# 2. Run the synthetic 4-stage VSYNC pipeline benchmark on an Android device
TARGET=device SERIAL=127.0.0.1:6520 BIN_DIR=$PWD/build/bin \
  SCHEDULER_LABEL=scx_fcp_behavioral tests/synthetic/run_fcp_frame_bench.sh

# 3. Run the 8-benchmark AOSP JankBench suite (10 iterations per benchmark)
BIN_DIR=$PWD/build/bin SERIAL=127.0.0.1:6520 \
  tests/jankbench/run_jankbench.sh -p scx_fcp_behavioral -n 1

# 4. Run the AOSP UiBenchJankTests suite (10 iterations per test)
BIN_DIR=$PWD/build/bin SERIAL=127.0.0.1:6520 \
  tests/uibench/run_uibench.sh -p scx_fcp_behavioral -n 1 -r 10
```

For environment setup, Cuttlefish `4/8/16/32`-vCPU launch, APK build
instructions, validation rules, and campaign reproduction, start at
**[`artifact/README.md`](artifact/README.md)**.

## FAQ

**Why does a brief helper thread need a token?**

A helper that wakes only once per frame can look light in isolation. If the UI
thread blocks on that helper, the frame waits for wherever the helper runs.
Token inheritance keeps the helper in the critical tier for the rest of the
frame.

**Does a token live forever?**

No. It expires at the frame budget, and inheritance stops at depth 5. An
inherited token is revoked after 4.0 ms of cumulative service. Any active
token, including a frame root's, is revoked on a runnable stop shorter than
50 us. A frame root keeps its token across preemption only when the preempted
run lasted at least 50 us.

**Does the scheduler use thermal debt or burst utilization?**

No. The decision path uses root and token state, runtime history, CPU capacity
class, and idle state.

**How do I mark a custom benchmark thread as a root?**

Use `--frame-pids TID` with the `named` (or `oracle`) build. The `default` and
`zero-hint` builds accept behavioral admission only.

## Scope and limitations

**Dynamic refresh rates and decoupled queues.** `scx_fcp` adapts
`B_frame` online across 60–180 Hz from each root's period EWMA. Ultra-low
LTPO idle refresh rates (1–24 Hz) remain future work. The policy tracks
synchronous wakeups (`SCX_WAKE_SYNC`) and one sequential same-TGID handoff
per burst, so decoupled asynchronous rings and GPU-bound backpressure (such as
SA8155P `Overdraw`) can still miss frame budgets.

**Service caps and slice trade-offs.** The `B_srv = 4.0 ms` service lease and
`N_fanout = 1` fan-out cap demote heavy CPU texture uploads (`Bitmap Upload`)
and parallel decode pools to Tier 1 to protect `SurfaceFlinger`, which raises
weighted `UiBench` `p99` on 32-vCPU Asymmetric Cuttlefish relative to
`scx_lavd` (15.16 vs. 10.83 ms). Sub-millisecond background slices
(`0.5 ms`) trade 4.2–8.7% multi-core batch throughput (SHA-256) for UI
preemption latency, and behavioral admission requires a two-frame promotion
lock (`S_prom = 2`) before minting tokens on new threads.

**Measurement envelope.** Multi-minute rail-level battery power and smartphone
DynamIQ SoC evaluation remain future work. Hardware guardrails cover 45 s
contended runs on Qualcomm SA8155P. `cpu_capacity` discovery at attach time
requires no hardcoded core map.

## Issues

Use the GitHub issue tracker for reproducible bugs and feature requests. A
useful report includes the kernel release, platform or vCPU count, scheduler
profile, exact command line, expected and actual behavior, and relevant
scheduler or benchmark logs. Remove tokens, private paths, and device serials
before posting.

## Contributing

Pull requests and discussions are welcome. Follow the existing code style,
run `make check`, and include descriptive commit messages. Bug reports and
proposals can be submitted in the GitHub issue tracker.

## Citation

If you use this scheduler or evaluation harness, cite [`CITATION.cff`](CITATION.cff)
or use:

```bibtex
@software{scx_fcp2026,
  title  = {scx\_fcp: Bounded Frame-Context Token Propagation for Heterogeneous Android UI Pipelines in sched\_ext},
  author = {{scx\_fcp contributors}},
  year   = {2026},
  url    = {https://github.com/trieu1162000/scx_fcp}
}
```
