# scx_fcp

## Overview

`scx_fcp` is a frame critical-path `sched_ext` scheduler for heterogeneous
`big.LITTLE` and tri-cluster Android SoCs. It targets VSYNC-driven display
pipelines such as `Input -> UIThread -> RenderThread -> surfaceflinger ->
hwcomposer`, where a slow dependency on a LITTLE core stalls the whole frame.

Frame roots are admitted from observed VSYNC-like wakeup periodicity in the
default zero-hint build (with an optional explicit AOSP display-service / PID
hint set in the `named` / `oracle` profiles). Admitted roots mint a bounded
critical-path token, and synchronous (`SCX_WAKE_SYNC`) or tight same-process
handoffs propagate that token to their wakees.

All scheduling decisions run in BPF (`src/bpf/main.bpf.c`). The userspace
loader (`src/main.rs`) discovers CPU capacity topology across all possible
CPUs, writes BPF `.rodata`, optionally registers frame-root PIDs, attaches the
scheduler through `bpf_struct_ops`, and reports runtime counters.

## How it works

Tasks are classified into three tiers:

- Tier 0 `FCP_TIER_CRITICAL` holds active token holders on the frame critical
  path.
- Tier 1 `FCP_TIER_INTERACTIVE` holds short high-weight tasks and recently
  woken short-running tasks (per-CPU kthreads go directly to the local DSQ).
- Tier 2 `FCP_TIER_BACKGROUND` holds everything else.

Each tier has a dedicated DSQ (`FCP_DSQ_CRITICAL`, `FCP_DSQ_INTERACTIVE`,
`FCP_DSQ_BACKGROUND`). Critical tasks also use direct local dispatch
(`SCX_DSQ_LOCAL`) and wakeup preemption when a big/Prime CPU is available.

```mermaid
flowchart TD
    Wakeup["Wakeup / select_cpu"] --> Token["Frame root admission<br/>and token inheritance"]
    Token --> Tier0[("FCP_DSQ_CRITICAL")]
    Token --> Tier1[("FCP_DSQ_INTERACTIVE")]
    Token --> Tier2[("FCP_DSQ_BACKGROUND")]
    Tier0 --> Big["big / Prime CPU"]
    Tier1 --> Big
    Tier1 --> Little["LITTLE CPU"]
    Tier2 --> Little
```

### Behavioral frame-root admission

A task can be promoted to a behavioral frame root after a real sleep block
(never after preemption) when it satisfies all of the following invariants in
`fcp_root_admit_behavior()`:

- **Inter-frame sleep gate**: blocked for at least `1200 us`
  (`FCP_ROOT_SLEEP_GATE_NS`).
- **Sub-frame filter & VSYNC period window**: inter-wake period between
  `3500 us` (`FCP_ROOT_PERIOD_MIN_NS`) and `85000 us`
  (`FCP_ROOT_PERIOD_MAX_NS`); sub-frame wakeups (`< 3.5 ms`) are treated as
  intra-frame blocks rather than new frame epochs, and pauses `> 85 ms`
  preserve root status across idle intervals between user gestures.
- **Bounded frame service**: EWMA runtime of at least `80 us`
  (`FCP_ROOT_MIN_RUNTIME_NS`) and at most `75%` of the period
  (`(period_ns * 3) >> 2`).
- **Causal peer handoff & DAG source invariant**: woke at least one peer thread
  in the preceding burst (`woke_peer > 0`), and was not woken by a non-leader
  peer thread in the same process (`internal_peer_wake`).

Each qualifying wake increments `periodicity_score` by `2` (capped at `10`,
`FCP_ROOT_MAX_SCORE`), and a non-qualifying wake decrements it by `1`. Reaching
a score of `2` (`FCP_ROOT_PROMOTE_SCORE`) promotes the thread to a behavioral
root. Continuous CPU-bound execution without waking (`> 100 ms`) demotes a
behavioral root with a `50 ms` cooldown (`FCP_ROOT_COOLDOWN_NS`). Downstream
tasks holding an inherited token are suppressed from self-promoting in the same
epoch.

### Bounded token inheritance

A wake edge in `fcp_token_try_inherit()` is eligible when the waker holds an
unexpired token (`token_expire_ns > now`) and either:

- the wakeup carries `SCX_WAKE_SYNC`, or
- the waker and wakee share the same TGID (`waker->tgid == p->tgid`), the
  waker ran within the stage window (`<= 3.5 ms`, `FCP_SAME_TGID_WINDOW_NS`),
  woke from a real block within the last `15 ms`, and has not yet exhausted its
  per-burst fan-out cap (`woke_peer <= 1`, preventing fan-out storms to worker
  pools).

The wakee inherits the frame's absolute expiration timestamp, increments
`fcp_depth` (`<= MAX_FCP_DEPTH`, `5`), and receives a depth-aware deadline
`now + slice_crit_ns + fcp_depth * 250 us`. Non-root tokens are revoked after
`4.0 ms` of cumulative service (`FCP_REVOKE_SERVICE_NS`) or on a short yield
below `50 us` (`FCP_SHORT_YIELD_NS` when preempted), whereas frame roots retain
their token across preemption within the active frame epoch.

### Placement and dispatch

- **Critical (`FCP_TIER_CRITICAL`)**: prefers an idle Prime/big CPU (taking an
  idle max-capacity core first, or scanning all online big cores for the
  highest-capacity idle candidate). If no big core is idle, preempts a big CPU
  running a lower tier via `SCX_KICK_PREEMPT`.
- **Interactive (`FCP_TIER_INTERACTIVE`)**: prefers its previous CPU or an idle
  big/LITTLE CPU, falling back to vtime order in `FCP_DSQ_INTERACTIVE`.
- **Background (`FCP_TIER_BACKGROUND`)**: steered to LITTLE cores and
  `FCP_DSQ_BACKGROUND`. Tasks restricted by cpuset/affinity to LITTLE cores are
  also routed through `FCP_DSQ_BACKGROUND` (without the background vtime offset
  when classified critical/interactive) so restricted Android cpusets never
  starve.
- **Starvation guard**: after `starvation_period` (`128` by default)
  consecutive critical/interactive dispatches on a CPU, `fcp_dispatch` rescues
  one task from `FCP_DSQ_BACKGROUND`.

## Build variants

`build.rs` selects a BPF compile-time profile through `SCX_FCP_BUILD`:

| `SCX_FCP_BUILD` | Binary produced by `build_static.sh` | `sched_ext` ops name | Root admission sources |
| :--- | :--- | :---: | :--- |
| *(unset)* / `default` | `scx_fcp` | `fcp` | Pure behavioral VSYNC detector only (`SCX_FCP_ZERO_HINT`) |
| `zero-hint` | `scx_fcp_behavioral` | `fcp_zh` | Pure behavioral VSYNC detector only (`SCX_FCP_ZERO_HINT`, `fcp_zh` ops) |
| `named` | `scx_fcp_named` | `fcp_nh` | AOSP display-service comm allowlist + `--frame-pids` + behavioral fallback (`SCX_FCP_NAMED`) |
| `oracle` | `scx_fcp_oracle` | `fcp_or` | Evaluation oracle build (`SCX_FCP_ORACLE`) |

Additional compile-time ablation flags (both retain `SCX_FCP_ZERO_HINT` so
ablations are un-confounded by comm/PID hints): `SCX_FCP_NO_TOKEN=1`
(`scx_fcp_notoken`, ops `fcp_nt`, disables token propagation) and
`SCX_FCP_NO_FANOUT_CAP=1` (`scx_fcp_nofanout`, ops `fcp_nf`, disables the
per-burst same-TGID fan-out cap).

## Platform scope

| Target | Kernel / ABI | Architecture | Repository |
| :--- | :--- | :---: | :--- |
| **Android Cuttlefish** (`4/8/16/32` vCPUs) | Android 16 GKI `6.12.74` (prebuilt `boot.img`) & mainline `7.2.0-rc9` | `x86_64` | This repository (`scx_fcp` + `scx`) |
| **Qualcomm SA8155P** (`4+3+1` Kryo 485) | Android 14 GKI `6.1.145` + `sched_ext` backport | `aarch64` | [`trieu1162000/scx-6.1`](https://github.com/trieu1162000/scx-6.1) |

## Use cases

`scx_fcp` targets latency-sensitive interactive and display workloads on
heterogeneous Android systems, where UI, render, SurfaceFlinger, and display
handoffs form a synchronous per-frame critical path.

It is not intended for throughput-oriented batch or HPC workloads on
homogeneous servers, or for deployments that require hard cgroup bandwidth
control through `cpu.max`.

## Options

- `-f`, `--frame-budget-us`: fallback/ceiling frame budget in microseconds
  (default `16667` for 60 Hz; adaptive LTPO clamping covers `5555..16667 us`
  for `60–180 Hz` panels, while explicit `-f > 16667` raises the upper bound for
  slower automotive/embedded displays).
- `-c`, `--slice-crit-us`: critical slice in microseconds (default `2000`).
- `-i`, `--slice-intr-us`: interactive slice in microseconds (default `3000`).
- `-b`, `--slice-bg-us`: background slice in microseconds (default `500`).
- `--big-cpus`: comma-separated big or Prime CPU IDs (e.g.
  `--big-cpus 16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31`). If omitted,
  auto-detects online CPU capacity topology from sysfs.
- `--force-split`: force a 50/50 LITTLE/big split across online CPUs when sysfs
  capacity is uniform (synthetic VM stress mode).
- `--frame-pids`: comma-separated thread IDs added to `frame_root_pids`
  (supported only in `named` and `oracle` builds; rejected in `default`,
  `zero-hint`, `no-token`, and `no-fanout` builds).
- `-s`, `--stats-interval-s`: telemetry print interval in seconds (default `2`,
  `0` disables periodic printing).

## Topology discovery

The loader sizes its CPU arrays with `libbpf_rs::num_possible_cpus()` (capped at
`MAX_CPUS`), filters to online CPUs (`/sys/devices/system/cpu/cpuN` exists and
`online` is not `"0"`), reads per-CPU raw capacity from `cpu_capacity` (ARM64 /
RISC-V DT), `acpi_cppc/highest_perf` (x86_64 hybrid CPPC), or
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

The default build prints four counter lines every stats interval (`2 s` by
default):

```text
[scx_fcp] crit=... intr=... bg=... big=... little=... preempt_kicks=... rescues=...
[scx_fcp] roots beh=... comm=... pid=... prom=... demote=... suppressed=... token_sel=... token_enq=...
[scx_fcp] token issued=... inherited=... edges elig=... inh=... sync=... tgid=... async_rej=... depth_block=... revoke=... expire=... first_big=.../... depth_hist=...
[scx_fcp] tune cooldown_blocks=... edge_budget_rej=... tgid_window_rej=... kick_capped=...
```

The counter sources are in [`src/main.rs`](src/main.rs); `-s 0` disables
periodic printing.

## Kernel requirements

- `CONFIG_SCHED_CLASS_EXT=y`
- `CONFIG_DEBUG_INFO_BTF=y`
- `CONFIG_BPF=y`, `CONFIG_BPF_SYSCALL=y`, `CONFIG_BPF_JIT=y`
- `CONFIG_SCHED_PROXY_EXEC=n` on Android GKI kernels, or boot with
  `sched_proxy_exec=0` when the image exposes the override

See [`artifact/SETUP.md`](artifact/SETUP.md) for the full image and kernel
setup, including the Cuttlefish boot override.

## Repository layout

| Path | Description |
| :--- | :--- |
| `src/bpf/main.bpf.c`, `src/bpf/intf.h` | BPF `sched_ext` implementation (root admission, token propagation, tier placement) |
| `src/main.rs`, `build.rs` | Userspace loader, topology discovery (`libbpf_rs::num_possible_cpus()`), profile builder |
| `scripts/build_static.sh` | Builds static scheduler binaries (`scx_fcp`, `scx_fcp_named`, `scx_fcp_behavioral`), baselines, and `fcp_frame_bench` |
| `tools/scx_fcp_bench/` | Synthetic 4-stage VSYNC display pipeline & background contention benchmark (`fcp_frame_bench`) |
| `tests/jankbench/` | Standalone AOSP `JankBench` (`BM_ID=0..7`, `RUN_COUNT=10`) runner and SQLite analyzer |
| `tests/uibench/` | Standalone AOSP `UiBenchJankTests` runner, `GfxMonitor`/`PROFILEDATA` extractor, and aggregator |
| `tests/synthetic/` | Standalone `fcp_frame_bench` runner for host and Android targets |
| [`artifact/`](artifact/README.md) | End-to-end Artifact Evaluation (AE) reproduction guide and orchestration pipeline (`artifact/pipeline.sh`) |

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

For complete environment setup, Cuttlefish `4/8/16/32`-vCPU launch, APK build
instructions, validation rules, and full paper table reproduction, start at
**[`artifact/README.md`](artifact/README.md)**.

## FAQ

**Why does a brief helper thread need a token?**

A helper that wakes only once per frame can look light in isolation. If the UI
thread blocks on that helper, the frame waits for wherever the helper runs.
Token inheritance keeps the helper in the critical tier for the rest of the
frame.

**Does a token live forever?**

No. It expires at the frame budget, and inheritance stops at depth 5. Non-root
tokens are revoked after 4.0 ms of cumulative service or after a short
preempted yield below 50 us; frame roots retain their token across preemption
within the active frame epoch.

**Does the scheduler use thermal debt or burst utilization?**

No. The decision path uses root and token state, runtime history, CPU capacity
class, and idle state.

**How do I mark a custom benchmark thread as a root?**

Use `--frame-pids TID` with the `named` (or `oracle`) build. The `default` and
`zero-hint` builds accept behavioral admission only.
