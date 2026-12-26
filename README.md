# scx_fcp

## Overview

`scx_fcp` is a frame critical-path `sched_ext` scheduler designed for Android
mobile devices (heterogeneous `big.LITTLE` and tri-cluster SoCs). It targets
VSYNC-driven display pipelines
(`Input -> UIThread -> RenderThread -> surfaceflinger -> hwcomposer`), where
misplacing a short-running dependency onto an energy-efficient LITTLE core
stalls the entire end-to-end frame.

In its default configuration, `scx_fcp` admits frame roots solely from
observed VSYNC-like wakeup periodicity. Admitted roots mint a bounded
critical-path token that propagates across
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

The default build (`scx_fcp`, ops `fcp`) enables behavioral VSYNC admission
only. `SCX_FCP_BUILD=zero-hint` is retained as a deprecated alias of `default`.
Experimental and ablation build profiles used in reproduction campaigns are
documented in [`artifact/BUILD.md`](artifact/BUILD.md).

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
  (supported only in the `named` build documented in
  [`artifact/BUILD.md`](artifact/BUILD.md)). The default build rejects it.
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

`scx_fcp` prints a one-time attach summary followed by eight cumulative counter
lines every stats interval (`2 s` by default). Output goes to `stderr` via
`simplelog`, prefixed with a timestamp and `[INFO]`.

```bash
# Default: print counters every 2 s to stderr
sudo ./scx_fcp -s 2

# Sample every 1 s and save stderr while viewing it
sudo ./scx_fcp -s 1 --log-level info 2>&1 | tee scx_fcp.log

# Disable periodic counter output
sudo ./scx_fcp -s 0
```

Periodic output requires `--log-level info` (default) or higher. Setting
`warn`, `error`, or `off` suppresses it.

Example output (shown without the `simplelog` prefix):

```text
scx_fcp 1.1.4 attached: profile=default nr_cpus=8 frame_budget=16667us big_cores=[0, 0, 0, 0, 1, 1, 1, 1] capacities=[446, 446, 446, 446, 1024, 1024, 1024, 1024]
[scx_fcp] tiers: critical=4183 interactive=100706 background=1593
[scx_fcp] placement: select_big=7107 select_little=4967 preempt_kicks=932 kicks_capped=0 starvation_rescues=89
[scx_fcp] roots: behavior=30 comm=0 pid=0 promotions=30 demotions=0 suppressed=1546 token_steps=12072
[scx_fcp] tokens: issued=1765 inherited=1068 eligible=1268 sync=1667 same_tgid=7890 async_rejected=1785 depth_blocked=188 revoked=93 expired=1218
[scx_fcp] first_big: hits=2833 misses=0 depth_counts=[1:768 2:207 3:55 4:24 5:14]
[scx_fcp] tuning: cooldown_blocks=0 fanout_rejected=3484 tgid_window_rejected=1087
[scx_fcp] enqueue: target_picks=13 idle_kicks=1 preempt_kicks=2 no_target=10
[scx_fcp] ltpo: root_budget_uses=1765 avg_budget_ms=15.247
```

Reading the counters (cumulative since attach across all CPUs, formatted in
[`src/main.rs`](src/main.rs)):

- **`tiers`**: Queue insertions across the critical, interactive, and
  background tiers.
- **`placement` and `enqueue`**: Target cluster selections (`select_big` vs.
  `select_little`), critical-wakeup preemption kicks, fallback target picks,
  and background starvation rescues.
- **`roots`**: Behavioral root promotions, demotions, and downstream
  admissions suppressed while holding an inherited token (`comm=0 pid=0` in the
  default build).
- **`tokens`, `first_big`, and `tuning`**: Root token epochs issued, causal
  inheritances across hops 1 to 5, first-placement big-core hits versus misses,
  and wakeups filtered by async, fan-out, or window gates.
- **`ltpo`**: Mean adaptive frame budget in milliseconds (`0.000` before any
  root token is issued).

What to expect:

- **Idle system**: `roots: behavior=0`, `tokens: issued=0`, and
  `ltpo: avg_budget_ms=0.000`, while `interactive` and `background` increment
  slowly.
- **Active VSYNC workload**: `roots: behavior`, `tokens: issued`, and
  `tokens: inherited` climb steadily, `first_big: hits` dominates `misses`
  (ideally `misses=0`), and `ltpo: avg_budget_ms` converges toward the active
  refresh period (~16.67 ms at 60 Hz, ~11.11 ms at 90 Hz, ~8.33 ms at 120 Hz).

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
  SCHEDULER_LABEL=scx_fcp tests/synthetic/run_fcp_frame_bench.sh

# 3. Run the 8-benchmark AOSP JankBench suite (10 iterations per benchmark)
BIN_DIR=$PWD/build/bin SERIAL=127.0.0.1:6520 \
  tests/jankbench/run_jankbench.sh -p scx_fcp -n 1

# 4. Run the AOSP UiBenchJankTests suite (10 iterations per test)
BIN_DIR=$PWD/build/bin SERIAL=127.0.0.1:6520 \
  tests/uibench/run_uibench.sh -p scx_fcp -n 1 -r 10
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

Use `--frame-pids TID` with the `named` build (see
[`artifact/BUILD.md`](artifact/BUILD.md)). The default build accepts behavioral
admission only.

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
