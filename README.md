# scx_fcp

This is a user-defined BPF scheduler for
[`sched_ext`](https://github.com/sched-ext/scx/tree/main), the Linux kernel
framework for dynamically loading CPU schedulers implemented in BPF.

## Overview

`scx_fcp` is a frame critical-path scheduler for heterogeneous Android SoCs
(`big.LITTLE` and tri-cluster topologies). Rendering a display frame crosses
multiple processes (`UIThread -> RenderThread -> Binder -> surfaceflinger ->
hwcomposer`) over ownerless user-space futexes and waitqueues. `scx_fcp`
recovers that critical path inside the kernel without modifying Android
userspace, patching the in-tree scheduler, or relying on thread-name
allowlists.

It combines three mechanisms in the BPF fast path (`src/bpf/main.bpf.c`):
DAG-source behavioral frame-root admission, bounded causal token inheritance,
and inversion-free slack-ordered dispatch across asymmetric clusters. A small
Rust loader (`src/main.rs`) discovers CPU capacity topology from sysfs, loads
the BPF program, and prints cumulative runtime counters. See
[`scx_fcp.md`](scx_fcp.md) for the full design and runtime specification.

<p align="center">
  <img src="assets/scx_fcp_dataflow.svg"
       alt="System architecture of scx_fcp across user and kernel space"
       width="100%">
</p>

_System architecture of `scx_fcp`: (1) behavioral DAG-source root admission,
(2) bounded causal token inheritance with fan-out and service revocation, and
(3) stratified global dispatch onto asymmetric cores. Non-token tasks enter
`FCP_DSQ_BACKGROUND` directly through `classify_task_tier()`._

## Typical use case

`scx_fcp` targets interactive Android UI and display pipelines (`60–180 Hz`)
running alongside background contention on heterogeneous mobile and automotive
SoCs.

Outside the foreground UI pipeline, `SCHED_FIFO`, `SCHED_RR`, and
`SCHED_DEADLINE` threads stay above `sched_ext` and remain unaffected. Short
high-priority kthreads and interactive Binder/system services stay responsive
in `FCP_DSQ_CRITICAL` or `FCP_DSQ_INTERACTIVE` (`3.0 ms` slice), while
long-running batch jobs and spin-yield loops enter `FCP_DSQ_BACKGROUND`
(`0.5 ms` slice, isolated on `LITTLE` under UI load and work-conserving onto
idle big/Prime cores otherwise). See
[`scx_fcp.md#3-behavior-on-non-ui-apps-and-system-services`](scx_fcp.md#3-behavior-on-non-ui-apps-and-system-services)
for the complete per-class breakdown and trade-offs.

## Production ready?

`scx_fcp` is an experimental research scheduler. It automatically builds
big/Prime and `LITTLE` placement rings from sysfs CPU capacity and has been
evaluated on Android Cuttlefish (`4/8/16/32` vCPU, GKI `6.12.74` and mainline
`7.2.0-rc9`, `x86_64`) and Qualcomm SA8155P (`4+3+1` Kryo 485, Android 14 GKI
`6.1.145` backport, `aarch64`).

It is not intended for homogeneous server batch or HPC workloads, deployments
requiring hard `cpu.max` cgroup bandwidth enforcement, or power-constrained
targets that depend on kernel Energy Model (EAS) consolidation.

## Command line options

```text
scx_fcp: Behavioral frame-root and critical-path token sched_ext scheduler for Android big.LITTLE SoCs

Usage: scx_fcp [OPTIONS]

Options:
  -f, --frame-budget-us <FRAME_BUDGET_US>
          Frame budget in microseconds (default 16667us = 60Hz, use 8333us for 120Hz).
          Adaptive LTPO clamping spans 5555..16667us (60-180Hz)

          [default: 16667]

  -c, --slice-crit-us <SLICE_CRIT_US>
          Critical-path task time slice in microseconds

          [default: 2000]

  -i, --slice-intr-us <SLICE_INTR_US>
          Interactive task time slice in microseconds

          [default: 3000]

  -b, --slice-bg-us <SLICE_BG_US>
          Background task time slice in microseconds

          [default: 500]

      --big-cpus <BIG_CPUS>
          Comma-separated list of big/Prime CPU IDs (explicit IDs only, no range expansion).
          Overrides sysfs capacity auto-detection when specified

          [default: ]

      --force-split
          Force 50/50 LITTLE/big split even when sysfs capacity is uniform (synthetic VM stress mode)

      --frame-pids <FRAME_PIDS>
          Comma-separated list of thread IDs to register as explicit frame roots (named build only)

          [default: ]

  -s, --stats-interval-s <STATS_INTERVAL_S>
          Stats logging interval in seconds (0 = quiet)

          [default: 2]

      --log-level <LOG_LEVEL>
          Set logging verbosity (off, error, warn, info, debug, trace)

          [env: SCX_FCP_LOG_LEVEL=]
          [default: info]

  -V, --version
          Print scheduler version and exit

  -h, --help
          Print help
```

Standard `scx_utils` libbpf flags (`--relaxed-maps`, `--pin-root-path`,
`--kconfig`, `--btf-custom-path`, and `--bpf-token-path`) are also accepted.
Run `scx_fcp --help` to view their full descriptions.

## Quick start

Mount this repository at `$SCX_ROOT/scheds/rust/scx_fcp` inside an `scx`
workspace. The default build (`scx_fcp`, ops `fcp`) enables behavioral VSYNC
admission only, and `SCX_FCP_BUILD=zero-hint` is retained as a deprecated alias
of `default`. Experimental and ablation profiles are documented in
[`artifact/BUILD.md`](artifact/BUILD.md).

```bash
# 1. Build static scheduler profiles and fcp_frame_bench
SCX_ROOT=$HOME/workspace/scx scripts/build_static.sh

# 2. Attach directly with periodic telemetry every 2 s (stderr)
sudo ./scx_fcp -s 2

# 3. Run the synthetic 4-stage VSYNC pipeline benchmark on an Android device
TARGET=device SERIAL=127.0.0.1:6520 BIN_DIR=$PWD/build/bin \
  SCHEDULER_LABEL=scx_fcp tests/synthetic/run_fcp_frame_bench.sh

# 4. Run AOSP JankBench and UiBenchJankTests
BIN_DIR=$PWD/build/bin SERIAL=127.0.0.1:6520 \
  tests/jankbench/run_jankbench.sh -p scx_fcp -n 1
BIN_DIR=$PWD/build/bin SERIAL=127.0.0.1:6520 \
  tests/uibench/run_uibench.sh -p scx_fcp -n 1 -r 10
```

See [`scx_fcp.md#4-requirements-and-evaluated-platforms`](scx_fcp.md#4-requirements-and-evaluated-platforms)
for required kernel `CONFIG_*` flags and
[`scx_fcp.md#5-telemetry-and-counter-semantics`](scx_fcp.md#5-telemetry-and-counter-semantics)
for sample output and counter definitions.

## Documentation

- [`scx_fcp.md`](scx_fcp.md) — detailed architecture, diagrams, non-UI
  workload behavior, telemetry semantics, and limitations.
- [`artifact/README.md`](artifact/README.md) — end-to-end campaign pipeline
  and reproduction guide.
- [`artifact/BUILD.md`](artifact/BUILD.md) — build profiles, ablations, and
  APK build instructions.
- [`artifact/SETUP.md`](artifact/SETUP.md) — kernel image preparation and
  Cuttlefish boot overrides.
- [`artifact/RUN.md`](artifact/RUN.md) — running benchmarks on Cuttlefish and
  SA8155P.
- [`tools/scx_fcp_bench/README.md`](tools/scx_fcp_bench/README.md) — synthetic
  benchmark details.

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
