# Validation and analysis

## 1. Run validation

`artifact/scripts/harness.py` validates each run before it is accepted. Failed
attempts are kept under `_invalid/`.

The validator checks:

- the host vCPU policy before and after Cuttlefish runs (`dl` and `sym`).
- `/sys/kernel/sched_ext/state` and `/sys/kernel/sched_ext/root/ops` against
  the selected policy.
- `/sys/kernel/sched_proxy_exec/enable` (`0` for non-proxy policies, `1` for
  `eevdf_proxy_exec`).
- `kernel.bpf_stats_enabled=0` for timing campaigns and `1` for the isolated
  `overhead` campaign.
- JankBench test coverage, frame floors, and percentile ordering in
  `BenchmarkResults.db`.
- UiBench completion, failures, frame floors, and percentile ordering.

## 2. Campaign aggregation

```bash
./artifact/pipeline.sh analyze artifact/results/cf_micro_10x \
  artifact/results/cf32_macro_dl artifact/results/cf32_macro_sym \
  artifact/results/cf32_ablation_dl \
  artifact/results/cf32_overhead_dl artifact/results/cf32_overhead_sym
```

The analyzer writes `campaign_summary.json` in each campaign directory. The
summary contains aggregate mean, standard deviation, percentiles, jank rates,
`FrameMetrics` stage `p95`, `schbench` wakeup `p99`, and the raw run series.

Campaign output is generated locally under `artifact/results/`. See
[`results/README.md`](results/README.md) for the directory layout.
