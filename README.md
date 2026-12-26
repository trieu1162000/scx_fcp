# scx_fcp

## Overview

`scx_fcp` is a frame critical-path `sched_ext` scheduler for heterogeneous
Android SoCs (`big.LITTLE` and tri-cluster topologies). Display frames traverse
a synchronous pipeline
(`Input -> UIThread -> RenderThread -> surfaceflinger -> hwcomposer`). In
isolation, each stage can look short and light. When a general-purpose
scheduler delays one dependency or places it on an energy-efficient LITTLE
core, the stall propagates to the end of the chain and misses the VSYNC budget.

<p align="center">
  <img src="assets/scx_fcp_frame_chain.svg"
       alt="Delaying or placing one frame stage on a LITTLE core misses the VSYNC budget"
       width="100%">
</p>

_One frame through `UIThread -> RenderThread -> SF -> HWC`. Keeping every
dependent stage on big/Prime cores finishes inside the VSYNC budget, whereas
stalling a single stage on a LITTLE core pushes scanout past the deadline._

The design follows one idea and three consequences without modifying Android
userspace or framework code:

- **Which thread starts a frame?** Behavioral admission identifies frame-entry
  threads solely from VSYNC-like wakeup periodicity and causal fan-out
  structure.
- **Who depends on it?** A bounded critical-path token hops forward across
  synchronous IPC (`SCX_WAKE_SYNC`) and at most one sequential same-TGID
  handoff per burst.
- **When and where does it run?** Active tokens map to proportional-slack
  deadlines inside a dedicated critical dispatch queue drained first by
  big/Prime cores, while LITTLE cores isolate background execution.

## Design

### 1. Frame-root admission and bounded token inheritance

In its default build, `scx_fcp` requires no application annotations, framework
hooks, or thread-name allowlists. A thread is promoted to a frame root (`d=0`)
when its wakeups exhibit VSYNC-like periodicity and it behaves as a DAG source
(threads woken by a non-leader peer inside the same process are suppressed from
becoming roots).

Once admitted, the root mints a bounded frame-context token whose lifetime
tracks the active display refresh period (`5.56–16.67 ms` across `60–180 Hz`,
adapted online from the root's wakeup-period EWMA). The token propagates
forward along `SCX_WAKE_SYNC` IPC edges and at most one sequential same-TGID
handoff per burst. Propagation stops at depth `5`, an inherited token is
revoked after `4.0 ms` of cumulative service, and any active token is revoked
on a runnable stop shorter than `50 us`. Parallel pool workers and uncorrelated
asynchronous wakeups stay outside the critical tier.

<p align="center">
  <img src="assets/scx_fcp_dataflow.svg"
       alt="Behavioral root admission and bounded causal token propagation"
       width="100%">
</p>

_Token propagation across one frame. Each stage flashes as the token arrives
within depth 5 and the adaptive VSYNC budget. Fan-out beyond one same-TGID
handoff or service beyond 4.0 ms drops the worker to the interactive tier._

### 2. Slack-ordered dispatch and cluster steering

`scx_fcp` separates *when* a task runs from *where* it runs. Every task is
classified into one of three global dispatch queues (`DSQs`):

- **`FCP_DSQ_CRITICAL`**: Active token holders, ordered by remaining
  proportional-slack deadline (`2.0 ms` default slice).
- **`FCP_DSQ_INTERACTIVE`**: Short, high-weight tasks and recently woken
  short-running work, ordered by fair `vtime` (`3.0 ms` default slice).
- **`FCP_DSQ_BACKGROUND`**: Remaining compute-bound or bulk work, ordered by
  fair `vtime` (`0.5 ms` default slice).

When selecting a CPU, critical tasks prefer an idle big/Prime core and bypass
global DSQs directly into that core's local DSQ, or request a preempt kick
(rate-limited by a `250 us` cooldown) against lower-tier work. During
`fcp_dispatch()`, big/Prime cores drain `Critical`, then `Interactive`, then
`Background` (rescuing one background task every `128` dispatches to bound
starvation), whereas LITTLE cores drain `Background` only.

At attach time, the loader reads per-CPU capacity from sysfs (`cpu_capacity`,
CPPC `highest_perf`, or `cpuinfo_max_freq`) to group big/Prime and LITTLE
clusters without a hardcoded core map. On uniform-capacity hosts it treats all
online CPUs as full capacity unless `--big-cpus` or `--force-split` is passed.

<p align="center">
  <img src="assets/scx_fcp_dsq_layout.svg"
       alt="Three-tier DSQ layout and heterogeneous cluster dispatch"
       width="100%">
</p>

_Three global DSQs and cluster drain policy. Big/Prime cores drain Critical,
Interactive, and Background in strict tier order, while LITTLE cores isolate
Background execution._

### 3. BPF fast path and userspace loader

All scheduling decisions execute inside the BPF program
([`src/bpf/main.bpf.c`](src/bpf/main.bpf.c)), without per-task PELT models.
`fcp_select_cpu()` performs the single per-wakeup token step and cluster target
selection. `fcp_enqueue()` classifies tasks into the three global DSQs and
issues wakeup kicks. `fcp_dispatch()` drains DSQs by cluster capacity.

The Rust loader ([`src/main.rs`](src/main.rs)) discovers CPU capacity topology,
configures and attaches the scheduler, and prints periodic cumulative counters.

## Requirements and evaluated platforms

Kernel configuration:

- `CONFIG_SCHED_CLASS_EXT=y`
- `CONFIG_DEBUG_INFO_BTF=y`
- `CONFIG_BPF=y`, `CONFIG_BPF_SYSCALL=y`, `CONFIG_BPF_JIT=y`
- `CONFIG_SCHED_PROXY_EXEC=n` on Android GKI kernels, or boot with
  `sched_proxy_exec=0` when the image exposes the override

See [`artifact/SETUP.md`](artifact/SETUP.md) for image preparation and the
Cuttlefish boot override.

Evaluated platforms:

- **Android Cuttlefish** (4/8/16/32 vCPU): Android 17 userspace with Android 16
  GKI `6.12.74` ([prebuilt `boot.img`](https://source.android.com/docs/core/architecture/kernel/gki-android16-6_12-release-builds))
  and mainline `7.2.0-rc9`, `x86_64`.
- **Qualcomm SA8155P** (4+3+1 Kryo 485): Android 14 GKI `6.1.145` with the
  `sched_ext` backport, `aarch64`, using
  [`scx-6.1`](https://github.com/trieu1162000/scx-6.1).

## Building and running

This repository is mounted at `$SCX_ROOT/scheds/rust/scx_fcp` inside an `scx`
workspace. The default build (`scx_fcp`, ops `fcp`) enables behavioral VSYNC
admission only. `SCX_FCP_BUILD=zero-hint` is retained as a deprecated alias of
`default`. Experimental and ablation profiles used in reproduction campaigns
are documented in [`artifact/BUILD.md`](artifact/BUILD.md).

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
[`artifact/README.md`](artifact/README.md).

## Options

| Option | Default | Description |
| --- | --- | --- |
| `-f`, `--frame-budget-us` | `16667` | Fallback and ceiling frame budget in microseconds. Adaptive LTPO clamping spans `5555..16667 us` (`60–180 Hz`). Values above `16667` raise the upper bound for slower displays. |
| `-c`, `--slice-crit-us` | `2000` | Critical-tier time slice in microseconds. |
| `-i`, `--slice-intr-us` | `3000` | Interactive-tier time slice in microseconds. |
| `-b`, `--slice-bg-us` | `500` | Background-tier time slice in microseconds. |
| `--big-cpus` | auto | Comma-separated big or Prime CPU IDs (explicit IDs only, no range expansion). Overrides sysfs capacity detection. |
| `--force-split` | off | Force a 50/50 LITTLE/big split across online CPUs on uniform-capacity hosts. |
| `--frame-pids` | empty | Comma-separated thread IDs registered as explicit frame roots. Supported only in the `named` build documented in [`artifact/BUILD.md`](artifact/BUILD.md). |
| `-s`, `--stats-interval-s` | `2` | Telemetry print interval in seconds (`0` disables periodic output). |
| `--log-level` | `info` | Logging verbosity (`off`, `error`, `warn`, `info`, `debug`, `trace`). Also read from `SCX_FCP_LOG_LEVEL`. |
| `-V`, `--version` | — | Print the scheduler build version and exit. |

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

## Scope and limitations

**Target workloads.** `scx_fcp` targets latency-sensitive interactive and
display pipelines on heterogeneous Android SoCs. It is not intended for
throughput-oriented batch or HPC workloads on homogeneous servers, nor for
deployments requiring hard cgroup bandwidth enforcement via `cpu.max`.

**Dynamic refresh rates and decoupled queues.** Adaptive frame budgets cover
`60–180 Hz` from each root's wakeup-period EWMA. Ultra-low LTPO idle refresh
rates (`1–24 Hz`) remain future work. Token propagation tracks synchronous
wakeups (`SCX_WAKE_SYNC`) and one sequential same-TGID handoff per burst, so
decoupled asynchronous rings and GPU-bound backpressure can still miss frame
budgets.

**Service caps and slice trade-offs.** The `4.0 ms` inherited service lease and
single-handoff same-TGID fan-out cap demote heavy CPU texture uploads and
parallel decode pools to the interactive tier to protect `surfaceflinger`.
Sub-millisecond background slices (`0.5 ms`) trade multi-core batch throughput
for UI preemption latency, and behavioral admission requires two consecutive
periodic frames before promoting a new root.

**Measurement envelope.** Multi-minute rail-level battery power and smartphone
DynamIQ SoC evaluation remain future work. Hardware guardrails cover 45 s
contended runs on Qualcomm SA8155P.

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

## Issues

Use the GitHub issue tracker for reproducible bugs and feature requests. A
useful report includes the kernel release, platform or vCPU count, scheduler
profile, exact command line, expected and actual behavior, and relevant
scheduler or benchmark logs.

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
