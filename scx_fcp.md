# scx_fcp: Architecture and Runtime Specification

This document describes the kernel design, non-UI workload behavior, platform
requirements, telemetry semantics, and scope of `scx_fcp`. For the concise
overview, command-line options, and quick start, see [`README.md`](README.md).

## 1. Frame pipeline visibility gap

Rendering a display frame on Android traverses a cross-process
producer-consumer chain (`UIThread -> RenderThread -> Binder -> surfaceflinger
-> hwcomposer`). Each stage synchronizes across ownerless user-space futexes
and Binder waitqueues while sleeping between VSYNC intervals. General-purpose
OS schedulers evaluate each wakeup in isolation, producing three structural
failure modes on heterogeneous SoCs (`big.LITTLE` and tri-cluster topologies):

- Per-task duty-cycle tracking (PELT) misclassifies short, bursty frame stages
  onto `LITTLE` cores because inter-VSYNC sleep dilutes tracked load.
- Uncapped wakeup boosting allows parallel worker pools to flood high-capacity
  queues ahead of `surfaceflinger` and `hwcomposer`.
- Inserting lower-tier tasks into `SCX_DSQ_LOCAL` induces FIFO priority
  inversion relative to global policy dispatch queues.

<p align="center">
  <img src="assets/scx_fcp_frame_chain.svg"
       alt="Frame pipeline and heterogeneous cluster timeline"
       width="100%">
</p>

_Android display pipeline and cluster timeline under background contention.
Without token propagation, low duty-cycle placement on `LITTLE` and runqueue
stalls push `surfaceflinger` and `hwcomposer` past the 16.67 ms VSYNC deadline.
With bounded token inheritance, critical stages run consecutively on big/Prime
cores while background spinners remain isolated on `LITTLE`._

`scx_fcp` recovers end-to-end frame criticality inside the kernel without
modifying Android userspace, patching the in-tree scheduler, or relying on
thread-name allowlists. It combines three coupled mechanisms: DAG-source
behavioral frame-root admission, bounded causal token inheritance, and
inversion-free slack-ordered cluster dispatch.

## 2. System architecture

<p align="center">
  <img src="assets/scx_fcp_dataflow.svg"
       alt="System architecture of scx_fcp across user and kernel space"
       width="100%">
</p>

_System architecture of `scx_fcp`: (1) behavioral DAG-source root admission,
(2) bounded causal token inheritance with fan-out and service revocation, and
(3) stratified global dispatch onto asymmetric cores. Non-token tasks enter
`FCP_DSQ_BACKGROUND` directly through `classify_task_tier()`._

### 2.1 DAG-source behavioral frame-root admission

At task wakeup after a voluntary block of at least `1.2 ms`, `scx_fcp` tests a
DAG-source invariant using kernel PID/TGID relationships: if a non-leader
thread wakes a non-leader peer in the same thread group, the wakee has positive
intra-process in-degree and is excluded from becoming a frame root (`d=0`).
This structurally filters parallel worker pools while keeping main UI threads
and cross-process display servers eligible.

For candidates passing the filter without an active inherited token, the
scheduler scores inter-wakeup intervals across three regimes: a sub-frame
synchronization filter below `3.5 ms` preserves VSYNC phase lock across
intra-frame fence waits, an inter-gesture pause window above `85 ms` retains
established UI roots across idle reading pauses, and intervals in
`[3.5, 85] ms` increment a bounded periodicity score when the task's EWMA
burst runtime falls within `[80 us, 0.75 * period]` and it woke a downstream
peer. Active behavioral roots demote only after more than `100 ms` of
uninterrupted execution without blocking, entering a `50 ms` cooldown.

### 2.2 Bounded causal token inheritance

When an admitted root wakes from an inter-frame block, it advances its epoch
and mints an ephemeral token `(epoch, budget, depth=0)` in
`BPF_MAP_TYPE_TASK_STORAGE`. The token lifetime adapts online to the root's
wakeup-period EWMA, clamped to `5.56–16.67 ms` (`60–180 Hz`).

On subsequent wakeups, the token propagates forward along two edge classes:
synchronous cross-process IPC (`SCX_WAKE_SYNC`, covering Binder handoffs into
`surfaceflinger` and `hwcomposer`) and at most one sequential same-TGID handoff
per wakeup burst (covering `UIThread -> RenderThread` while excluding parallel
worker pools). Inheritance stops at depth `5`, requires strictly increasing
depth within the same epoch to avoid loops, revokes inherited tokens after
`4.0 ms` of cumulative service, and revokes any active token on a runnable stop
shorter than `50 us`.

<p align="center">
  <img src="assets/scx_fcp_token_lifecycle.svg"
       alt="Bounded causal token lifecycle and fan-out containment"
       width="100%">
</p>

_Token lifecycle and fan-out containment. An admitted root (`UI`, `d=0`) mints
an adaptive-budget token (`5.56–16.67 ms`). Only its first same-TGID peer
(`Render`, `d=1`) and synchronous IPC targets (`surfaceflinger`/`hwcomposer`,
`d≤5`) inherit, while extra parallel workers route to `FCP_DSQ_INTERACTIVE`._

### 2.3 Inversion-free slack-ordered dispatch and cluster steering

Tasks enter one of three global dispatch queues (`DSQs`):

| DSQ | Membership | Ordering | Slice | Eligible clusters |
| --- | --- | --- | --- | --- |
| `FCP_DSQ_CRITICAL` | Active token holders and short-burst high-priority display workqueue threads | Depth-scaled slack deadline (`1 / (1 + depth)` with urgency gain) | `2.0 ms` | big/Prime |
| `FCP_DSQ_INTERACTIVE` | Short, high-weight tasks, recently woken short-running threads, and fan-out-capped worker pools | Fair `vtime` | `3.0 ms` | big/Prime |
| `FCP_DSQ_BACKGROUND` | Remaining compute-bound work and sustained sub-`50 us` spin-yield loops | Fair `vtime` | `0.5 ms` | `LITTLE`, big/Prime (rescue/idle) |

Lower-tier tasks are never placed into `SCX_DSQ_LOCAL` on high-capacity cores,
avoiding FIFO priority inversion against policy DSQs. Critical wakeups prefer
an idle big/Prime core directly or trigger a preempt kick rate-limited by a
`250 us` cooldown. During `fcp_dispatch()`, big/Prime cores drain `Critical`,
then `Interactive`, then `Background` (rescuing one background task every `128`
dispatches), while `LITTLE` cores drain `Background` only. Tasks restricted
from big cores route straight to `FCP_DSQ_BACKGROUND`.

At attach time, the loader reads per-CPU capacity from sysfs (`cpu_capacity`,
CPPC `highest_perf`, or `cpuinfo_max_freq`) to build big/Prime and `LITTLE`
rings without a hardcoded core map. On uniform-capacity hosts it treats all
online CPUs as full capacity unless `--big-cpus` or `--force-split` is passed.

<p align="center">
  <img src="assets/scx_fcp_dsq_layout.svg"
       alt="Depth-scaled slack ordering and stratified cluster dispatch"
       width="100%">
</p>

_Depth-scaled slack ordering in `FCP_DSQ_CRITICAL` and stratified cluster drain
in `fcp_dispatch()`. Deeper stages (`SF`, `d=2`) carry smaller remaining slack
and dispatch onto big/Prime ahead of earlier stages (`Render`, `d=1` and `UI`,
`d=0`), followed by `FCP_DSQ_INTERACTIVE`, while `LITTLE` drains
`FCP_DSQ_BACKGROUND` only._

### 2.4 Kernel and userspace split

All fast-path decisions execute inside [`src/bpf/main.bpf.c`](src/bpf/main.bpf.c)
without per-task PELT models: `fcp_select_cpu()` runs the single per-wakeup
token step and bounded cluster scan, `fcp_enqueue()` assigns DSQ tiers and
issues wakeup kicks, and `fcp_dispatch()` drains DSQs by cluster capacity. The
Rust control plane ([`src/main.rs`](src/main.rs)) queries sysfs topology,
populates read-only `.rodata` arrays, attaches via `bpf_struct_ops`, and emits
cumulative runtime counters.

## 3. Behavior on non-UI apps and system services

For tasks outside the foreground UI pipeline, scheduling behavior follows
`classify_task_tier()`, `fcp_enqueue()`, and `fcp_dispatch()` in
[`src/bpf/main.bpf.c`](src/bpf/main.bpf.c):

| Workload class | Classification | Observed behavior |
| --- | --- | --- |
| `SCHED_FIFO`, `SCHED_RR`, and `SCHED_DEADLINE` threads | Outside `sched_ext` | Scheduled directly by higher kernel classes without passing through `scx_fcp`. |
| Per-CPU pinned kthreads and high-priority short kthreads (`prio < 110`, `avg_runtime < 4.0 ms`) | `SCX_DSQ_LOCAL` or `FCP_DSQ_CRITICAL` | Per-CPU kthreads enter `SCX_DSQ_LOCAL` (`2.0 ms`). Short high-priority kthreads enter `Critical` so I/O, timer, and display workqueues remain responsive. |
| Interactive non-UI apps and Binder/system services (`weight > 100` with `avg_runtime < 2.5 ms`, or woken within `10 ms` with `avg_runtime < 3.0 ms`) | `FCP_DSQ_INTERACTIVE` | Scheduled with a `3.0 ms` slice and fair `vtime`. Prefers idle big/Prime cores and can preempt background tasks on big cores (`500 us` cooldown), draining strictly after `Critical`. |
| Periodic non-UI pipelines (audio, camera, or game loops with `3.5–85 ms` period, `>= 1.2 ms` block, and downstream wakeups) | Candidate for `FCP_DSQ_CRITICAL` | Behavioral admission evaluates wakeup patterns rather than process names, so other periodic producer-consumer loops can qualify. They remain bounded by the `4.0 ms` inherited lease, `n_same <= 1`, and demotion after `> 100 ms` of uninterrupted execution. |
| Parallel worker pools (decode, asset loading, thread pools) | `FCP_DSQ_INTERACTIVE` or `FCP_DSQ_BACKGROUND` | Only the first sequential same-TGID peer (`n_same = 1`) inherits a frame token. Additional peers are capped out of `FCP_DSQ_CRITICAL`. |
| Tasks restricted to `LITTLE` by cpuset (`!task_allows_any_big_cpu`) | `FCP_DSQ_BACKGROUND` | Routed straight to `FCP_DSQ_BACKGROUND` (preserving their original slice) because `LITTLE` cores drain only the background queue. |
| Compute-bound batch jobs and spin-yield loops (`avg_runtime >= 3.0 ms` or `>= 8` consecutive sub-`50 us` yields) | `FCP_DSQ_BACKGROUND` | Assigned a `0.5 ms` slice with fair `vtime`. Isolated on `LITTLE` while UI work occupies big/Prime (with a `1/128` starvation rescue), and still pulled onto idle big/Prime cores when uncongested (work-conserving). |

Three practical trade-offs follow from this design:

- **Batch throughput and context-switch overhead.** The `0.5 ms` background
  slice reduces preemption delay for UI wakeups, at the cost of more frequent
  context switches and lower cache locality for sustained multi-core batch jobs
  such as `dex2oat`, compression, or compilation.
- **No cgroup bandwidth hierarchy.** Within `FCP_DSQ_INTERACTIVE` and
  `FCP_DSQ_BACKGROUND`, tasks share CPU time via flat per-task `vtime` and
  weight without enforcing `cpu.max` cgroup quotas.
- **No energy-model core packing.** `pick_target_cpu()` selects cores using
  tier, capacity class, and idle state without consulting a kernel Energy Model
  (EAS). Interactive tasks may use an idle big/Prime core to cut wakeup latency
  rather than consolidating on `LITTLE` for power savings.

## 4. Requirements and evaluated platforms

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

## 5. Telemetry and counter semantics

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

## 6. Repository layout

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

## 7. Scope and limitations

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
