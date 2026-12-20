/* SPDX-License-Identifier: GPL-2.0 */
/*
 * scx_fcp focus build: behavioral frame-root admission and bounded
 * critical-path token propagation for heterogeneous Android SoCs.
 *
 * The zero-hint build admits roots only from observed wakeup behavior. The
 * named build may additionally use the explicit PID map and the legacy comm
 * allowlist. In both builds the root unit is the task (TID), not the TGID.
 */
#include <scx/common.bpf.h>
#include "intf.h"

char _license[] SEC("license") = "GPL";

const volatile u32 nr_cpu_ids = 4;
const volatile u64 frame_budget_ns = 16666667ULL;      /* 60Hz = 16.67ms (8.33ms for 120Hz) */
const volatile u64 slice_crit_ns = 2000000ULL;         /* 2ms fast slice for critical path */
const volatile u64 slice_intr_ns = 3000000ULL;         /* 3ms slice for interactive tasks */
const volatile u64 slice_bg_ns = 500000ULL;            /* 500us slice for background tasks */
const volatile u32 starvation_period = 128;            /* Rescue 1 bg task per N dispatches */
const volatile bool preempt_on_crit_wakeup = true;

/* LTPO bounds for the adaptive frame budget derived from period_ewma_ns. */
#define FCP_FRAME_BUDGET_MIN_NS	5555555ULL	/* 180 Hz (supports 90/120/144/165 Hz) */
#define FCP_FRAME_BUDGET_MAX_NS	16666667ULL	/* 60 Hz */

const volatile u64 cpu_capacity[MAX_CPUS];
const volatile u8 is_big_core[MAX_CPUS];
const volatile u8 big_cpu_ring[MAX_CPUS];
const volatile u8 little_cpu_ring[MAX_CPUS];
const volatile u8 has_little_cores = 1;
const volatile u64 max_cpu_cap = FCP_CAP_SCALE;
const volatile u32 nr_big_cpus = 4;
const volatile u8 big_cpu_ids[MAX_CPUS];

volatile u64 vtime_now;

/* Global statistics counters. The performance build is counters only. */
volatile u64 stat_crit_enqueues;
volatile u64 stat_intr_enqueues;
volatile u64 stat_bg_enqueues;
volatile u64 stat_fcp_tokens_issued;
volatile u64 stat_fcp_tokens_inherited;
volatile u64 stat_preempt_kicks;
volatile u64 stat_preempt_kick_capped;
volatile u64 stat_big_core_selections;
volatile u64 stat_little_core_selections;
volatile u64 stat_starvation_rescues;

volatile u64 stat_root_src_behavior;
volatile u64 stat_root_src_comm;
volatile u64 stat_root_src_pid;
volatile u64 stat_root_promotions;
volatile u64 stat_root_demotions;
volatile u64 stat_root_downstream_suppressed;

volatile u64 stat_token_select_calls;
volatile u64 stat_edges_eligible;
volatile u64 stat_edges_sync_flag;
volatile u64 stat_edges_same_tgid;
volatile u64 stat_edges_async_rejected;
volatile u64 stat_depth_regress_blocked;
volatile u64 stat_token_revocations;
volatile u64 stat_token_expiry;
volatile u64 stat_first_big_hits;
volatile u64 stat_first_big_misses;
volatile u64 stat_depth_hist[MAX_FCP_DEPTH];

/* Tuning counters. They are zero when the corresponding policy is inactive. */
volatile u64 stat_root_cooldown_blocks;
volatile u64 stat_edges_budget_rejected;
volatile u64 stat_edges_tgid_window_rejected;
volatile u64 stat_enq_pick_calls;
volatile u64 stat_enq_idle_kicks;
volatile u64 stat_enq_preempt_kicks;
volatile u64 stat_enq_no_target;
volatile u64 stat_root_budget_sum_ns;

/*
 * Statistics are global .bss counters shared by every CPU. A plain ++ or +=
 * loses updates under concurrency; use the atomic builtin so the cumulative
 * telemetry remains exact. The returned old value is intentionally ignored.
 *
 * The update lives in one non-inlined helper on purpose: every call site
 * costs a couple of instructions instead of a duplicated locked-RMW
 * sequence. With inline atomics the verifier re-expands the sequence at all
 * ~40 sites inside fcp_select_cpu's core-CPU loops; on asymmetric topologies
 * (big/little rodata does not prune those loops) the program blows past the
 * 1M instruction verifier limit and fails to load with -E2BIG. A BPF-to-BPF
 * call is verified once as a subprogram with generic arguments, so call
 * sites no longer multiply verifier state.
 */
static __attribute__((noinline)) long fcp_stat_add(volatile u64 *p, u64 v)
{
	return (long)__sync_fetch_and_add(p, v);
}
#define STAT_INC(name)		(void)fcp_stat_add(&(name), 1)
#define STAT_ADD(name, value)	(void)fcp_stat_add(&(name), (value))

#define FCP_ROOT_SLEEP_GATE_NS		(1200ULL * NSEC_PER_USEC)
#define FCP_ROOT_PERIOD_MIN_NS		(3500ULL * NSEC_PER_USEC)
#define FCP_ROOT_PERIOD_MAX_NS		(85000ULL * NSEC_PER_USEC)
#define FCP_ROOT_MIN_RUNTIME_NS		(80ULL * NSEC_PER_USEC)
#define FCP_ROOT_PROMOTE_SCORE		2
#define FCP_ROOT_MAX_SCORE		10
#define FCP_ROOT_COOLDOWN_NS		(50ULL * NSEC_PER_MSEC)
#define FCP_INHERIT_MAX_DEPTH		MAX_FCP_DEPTH
#define FCP_SAME_TGID_WINDOW_NS		(3500ULL * NSEC_PER_USEC)
#define FCP_REVOKE_SERVICE_NS		(4000ULL * NSEC_PER_USEC)
#define FCP_SHORT_YIELD_NS		(50ULL * NSEC_PER_USEC)
#define FCP_RUNTIME_CAP_NS		(6000ULL * NSEC_PER_USEC)

enum fcp_root_source {
	FCP_ROOT_SRC_NONE	= 0,
	FCP_ROOT_SRC_BEHAVIOR	= 1,
	FCP_ROOT_SRC_COMM	= 2,
	FCP_ROOT_SRC_PID	= 3,
};

struct fcp_task_ctx {
	u64 last_run_at_ns;
	u64 last_sleep_at_ns;
	u64 last_woke_at_ns;
	u64 avg_runtime_ns;
	u64 period_ewma_ns;
	u64 last_period_wake_ns;
	u64 frame_start_ns;
	u64 token_expire_ns;
	u64 fcp_deadline_ns;
	u64 demote_cooldown_ns;
	u64 dsq_vtime;
	u64 token_service_ns;
	u32 fcp_depth;
	u32 tid;
	u32 token_epoch;
	u8 is_frame_root;
	u8 inherited_token;
	u8 last_stop_was_block;
	u8 woke_peer;
	u8 woke_same_tgid;
	u8 periodicity_score;
	u8 first_big_checked;
	u8 root_source;
	u8 consec_short_yields;
};

struct {
	__uint(type, BPF_MAP_TYPE_TASK_STORAGE);
	__uint(map_flags, BPF_F_NO_PREALLOC);
	__type(key, int);
	__type(value, struct fcp_task_ctx);
} task_ctx_stor SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(max_entries, 1);
	__type(key, u32);
	__type(value, struct fcp_cpu_ctx);
} cpu_ctx_stor SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, 1024);
	__type(key, u32);
	__type(value, u8);
} frame_root_pids SEC(".maps");

UEI_DEFINE(uei);

static __always_inline bool cpu_is_big(s32 cpu)
{
	const volatile u8 *p;

	if (cpu < 0 || cpu >= MAX_CPUS)
		return true;
	p = MEMBER_VPTR(is_big_core, [cpu]);
	return p ? (*p != 0) : true;
}

static __always_inline u64 get_cpu_capacity(s32 cpu)
{
	const volatile u64 *p;

	if (cpu < 0 || cpu >= MAX_CPUS)
		return FCP_CAP_SCALE;
	p = MEMBER_VPTR(cpu_capacity, [cpu]);
	return (p && *p > 0) ? *p : FCP_CAP_SCALE;
}

static __attribute__((noinline)) bool task_allows_any_big_cpu(const struct task_struct *p)
{
	s32 tcpu;

	if (!has_little_cores)
		return true;
	tcpu = scx_bpf_task_cpu(p);
	if (tcpu >= 0 && tcpu < MAX_CPUS && cpu_is_big(tcpu) &&
	    bpf_cpumask_test_cpu(tcpu, p->cpus_ptr))
		return true;
	for (u32 i = 0; i < MAX_CPUS; i++) {
		if (i >= nr_big_cpus)
			break;
		s32 bcpu = (s32)big_cpu_ids[i];
		if (bcpu >= 0 && bcpu < MAX_CPUS &&
		    bpf_cpumask_test_cpu(bcpu, p->cpus_ptr))
			return true;
	}
	return false;
}

static __always_inline struct fcp_cpu_ctx *lookup_cpu_ctx(s32 cpu)
{
	u32 zero = 0;

	if (cpu < 0)
		return bpf_map_lookup_elem(&cpu_ctx_stor, &zero);
	return bpf_map_lookup_percpu_elem(&cpu_ctx_stor, &zero, cpu);
}

static __always_inline struct fcp_task_ctx *lookup_task_ctx(struct task_struct *p)
{
	return bpf_task_storage_get(&task_ctx_stor, p, 0, 0);
}

static __always_inline struct fcp_task_ctx *create_task_ctx(struct task_struct *p)
{
	return bpf_task_storage_get(&task_ctx_stor, p, 0,
				    BPF_LOCAL_STORAGE_GET_F_CREATE);
}

#ifndef SCX_FCP_ZERO_HINT
/*
 * Optional OS display-service hints (--os-hints / named profile only).
 * Compiled out in default scx_fcp (Ours) and zero-hint builds.
 * Contains only AOSP system display daemon/thread names, never benchmark/app names.
 */
static __always_inline bool match_frame_comm(const char *c)
{
	/* "RenderThread" or "RenderEngine" */
	if (c[0] == 'R' && c[1] == 'e' && c[2] == 'n' && c[3] == 'd' &&
	    c[4] == 'e' && c[5] == 'r' && (c[6] == 'T' || c[6] == 'E'))
		return true;
	/* "RE Completion" */
	if (c[0] == 'R' && c[1] == 'E' && c[2] == ' ' && c[3] == 'C')
		return true;
	/* "surfaceflinger" */
	if (c[0] == 's' && c[1] == 'u' && c[2] == 'r' && c[3] == 'f' &&
	    c[4] == 'a' && c[5] == 'c' && c[6] == 'e')
		return true;
	/* SurfaceFlinger VSYNC threads: "TimerDispatch", "app", "appSf", "sf" */
	if (c[0] == 'T' && c[1] == 'i' && c[2] == 'm' && c[3] == 'e' &&
	    c[4] == 'r' && c[5] == 'D')
		return true;
	if (c[0] == 'a' && c[1] == 'p' && c[2] == 'p' && c[3] == '\0')
		return true;
	if (c[0] == 'a' && c[1] == 'p' && c[2] == 'p' && c[3] == 'S' &&
	    c[4] == 'f' && c[5] == '\0')
		return true;
	if (c[0] == 's' && c[1] == 'f' && c[2] == '\0')
		return true;
	/* "SurfaceSyncGrou" */
	if (c[0] == 'S' && c[1] == 'u' && c[2] == 'r' && c[3] == 'f' &&
	    c[4] == 'a' && c[5] == 'c' && c[6] == 'e' && c[7] == 'S')
		return true;
	/* "HwcAsyncWorker" */
	if (c[0] == 'H' && c[1] == 'w' && c[2] == 'c')
		return true;
	/* "hwuiTask*" */
	if (c[0] == 'h' && c[1] == 'w' && c[2] == 'u' && c[3] == 'i')
		return true;
	/* "composer*" */
	if (c[0] == 'c' && c[1] == 'o' && c[2] == 'm' && c[3] == 'p' &&
	    c[4] == 'o' && c[5] == 's')
		return true;

	return false;
}
#endif

static __always_inline bool fcp_root_read(const struct fcp_task_ctx *tctx)
{
	return tctx->is_frame_root != 0;
}

static __always_inline bool fcp_token_active(const struct fcp_task_ctx *tctx,
					     u64 now)
{
	return tctx->token_expire_ns > now;
}

static __always_inline void fcp_depth_hist_inc(u32 depth)
{
	/* Record successful inheritances at depths 1..MAX_FCP_DEPTH. */
	switch (depth) {
	case 1:
		STAT_INC(stat_depth_hist[0]);
		break;
	case 2:
		STAT_INC(stat_depth_hist[1]);
		break;
	case 3:
		STAT_INC(stat_depth_hist[2]);
		break;
	case 4:
		STAT_INC(stat_depth_hist[3]);
		break;
	case MAX_FCP_DEPTH:
		STAT_INC(stat_depth_hist[MAX_FCP_DEPTH - 1]);
		break;
	default:
		break;
	}
}

/*
 * Clear active token state. Keep token_epoch so revocation or expiry does
 * not let a frame root start a new epoch on the next wake. A new epoch
 * requires a real inter-frame block and the sleep gate in
 * fcp_token_root_step(). Only a task that has never minted an epoch starts
 * with token_epoch == 0.
 */
static __always_inline void fcp_token_clear(struct fcp_task_ctx *tctx)
{
	tctx->token_expire_ns = 0;
	tctx->fcp_depth = 0;
	tctx->token_service_ns = 0;
	tctx->inherited_token = 0;
	tctx->first_big_checked = 0;
}

static __always_inline void fcp_token_revoke(struct fcp_task_ctx *tctx)
{
	if (tctx->token_expire_ns) {
		fcp_token_clear(tctx);
		STAT_INC(stat_token_revocations);
	}
}

static __always_inline void fcp_token_expire(struct fcp_task_ctx *tctx, u64 now)
{
	if (tctx->token_expire_ns && tctx->token_expire_ns <= now) {
		fcp_token_clear(tctx);
		STAT_INC(stat_token_expiry);
	}
}

static __always_inline void fcp_root_promote(struct fcp_task_ctx *tctx,
					     u8 source)
{
	if (tctx->is_frame_root && tctx->root_source == source)
		return;

	tctx->is_frame_root = 1;
	tctx->root_source = source;
	tctx->inherited_token = 0;
	tctx->first_big_checked = 0;
	STAT_INC(stat_root_promotions);

	if (source == FCP_ROOT_SRC_BEHAVIOR)
		STAT_INC(stat_root_src_behavior);
	else if (source == FCP_ROOT_SRC_COMM)
		STAT_INC(stat_root_src_comm);
	else if (source == FCP_ROOT_SRC_PID)
		STAT_INC(stat_root_src_pid);
}

static __always_inline void fcp_root_demote(struct fcp_task_ctx *tctx, u64 now)
{
	if (!tctx->is_frame_root)
		return;
	/* Named roots are explicit policy and are not behaviorally demoted. */
	if (tctx->root_source != FCP_ROOT_SRC_BEHAVIOR)
		return;

	tctx->is_frame_root = 0;
	tctx->root_source = FCP_ROOT_SRC_NONE;
	tctx->periodicity_score = 0;
	tctx->inherited_token = 0;
	tctx->demote_cooldown_ns = now + FCP_ROOT_COOLDOWN_NS;
	fcp_token_revoke(tctx);
	STAT_INC(stat_root_demotions);
}

/*
 * Behavioral admission. This function reads only task-local history. It is
 * called from the single wake step after inheritance is attempted, so a task
 * that just inherited a token cannot also promote in the same epoch.
 */
static __always_inline void fcp_root_admit_behavior(struct fcp_task_ctx *tctx,
						    u64 now)
{
	u64 since_sleep, period_ns, old_ewma;
	bool qualify = false;

	if (!tctx->last_stop_was_block)
		return;

	since_sleep = (tctx->last_sleep_at_ns > 0 && now > tctx->last_sleep_at_ns) ?
		      now - tctx->last_sleep_at_ns : 0;
	if (since_sleep < FCP_ROOT_SLEEP_GATE_NS)
		return;

	if (!tctx->last_period_wake_ns) {
		tctx->last_period_wake_ns = now;
		tctx->woke_peer = 0;
		return;
	}

	period_ns = now - tctx->last_period_wake_ns;
	/* Sub-frame wakeups (< 3.5ms) are intra-frame blocks, not new frame epochs. */
	if (period_ns < FCP_ROOT_PERIOD_MIN_NS)
		return;

	tctx->last_period_wake_ns = now;
	old_ewma = tctx->period_ewma_ns;

	if (period_ns > FCP_ROOT_PERIOD_MAX_NS) {
		/* Idle pause between user gestures: keep root status without cooldown. */
		tctx->woke_peer = 0;
		return;
	}
	if (period_ns >= FCP_ROOT_PERIOD_MIN_NS &&
	    period_ns <= FCP_ROOT_PERIOD_MAX_NS) {
		qualify = tctx->avg_runtime_ns >= FCP_ROOT_MIN_RUNTIME_NS &&
			  tctx->avg_runtime_ns <= ((period_ns * 3) >> 2) &&
			  tctx->woke_peer;
		tctx->period_ewma_ns = old_ewma ?
			(((old_ewma * 3) + period_ns) >> 2) : period_ns;
	}

	if (qualify) {
		if (now < tctx->demote_cooldown_ns) {
			/*
			 * A demoted task must not rebuild its score during the
			 * cooldown, otherwise it re-promotes on the first wake
			 * after the timer expires.
			 */
			STAT_INC(stat_root_cooldown_blocks);
		} else if (tctx->periodicity_score <= FCP_ROOT_MAX_SCORE - 2) {
			tctx->periodicity_score += 2;
		} else {
			tctx->periodicity_score = FCP_ROOT_MAX_SCORE;
		}
	} else if (tctx->periodicity_score > 0) {
		tctx->periodicity_score--;
	}

	if (!tctx->is_frame_root && now >= tctx->demote_cooldown_ns &&
	    tctx->periodicity_score >= FCP_ROOT_PROMOTE_SCORE)
		fcp_root_promote(tctx, FCP_ROOT_SRC_BEHAVIOR);

	tctx->woke_peer = 0;
}

static __attribute__((noinline)) void fcp_root_admit(struct task_struct *p,
					   struct fcp_task_ctx *tctx,
					   u64 now)
{
	struct task_struct *waker;
	bool internal_peer_wake;

	/* Downstream suppression applies to every build and every source. */
	if (tctx->inherited_token && fcp_token_active(tctx, now)) {
		STAT_INC(stat_root_downstream_suppressed);
		tctx->woke_peer = 0;
		return;
	}

#ifndef SCX_FCP_ZERO_HINT
	u32 pid = p->pid;

	if (tctx->is_frame_root &&
	    tctx->root_source != FCP_ROOT_SRC_BEHAVIOR)
		return;

	if (bpf_map_lookup_elem(&frame_root_pids, &pid)) {
		fcp_root_promote(tctx, FCP_ROOT_SRC_PID);
		return;
	}

	if (match_frame_comm(p->comm)) {
		u32 tgid = p->tgid;
		u8 val = FCP_ROOT_KEY_COMM;

		fcp_root_promote(tctx, FCP_ROOT_SRC_COMM);
		bpf_map_update_elem(&frame_root_pids, &tgid, &val, BPF_NOEXIST);
		return;
	}
#endif

	/*
	 * DAG source invariant: a thread woken by a non-leader peer in the
	 * same process (e.g. RenderThread waking parallel render pool workers)
	 * is an internal node (d >= 1), not a root (d = 0).
	 */
	waker = (struct task_struct *)bpf_get_current_task_btf();
	internal_peer_wake = waker && waker->pid != p->pid &&
			     waker->tgid == p->tgid &&
			     waker->pid != waker->tgid &&
			     p->pid != p->tgid;
	if (internal_peer_wake) {
		tctx->woke_peer = 0;
		return;
	}

	fcp_root_admit_behavior(tctx, now);
}

/*
 * Effective frame budget for this task. The root's measured wake period
 * tracks the display refresh rate (LTPO 60-180 Hz). Clamp it to the
 * supported range so a missed frame or an idle pause cannot stretch the
 * token lifetime indefinitely. Fall back to the CLI budget before the first
 * measured period.
 */
static __always_inline u64 fcp_effective_frame_budget_ns(
		const struct fcp_task_ctx *tctx)
{
	u64 period = tctx->period_ewma_ns;
	u64 max_ns = frame_budget_ns > FCP_FRAME_BUDGET_MAX_NS ?
		     frame_budget_ns : FCP_FRAME_BUDGET_MAX_NS;

	if (!period)
		return frame_budget_ns;
	if (period < FCP_FRAME_BUDGET_MIN_NS)
		return FCP_FRAME_BUDGET_MIN_NS;
	if (period > max_ns)
		return max_ns;
	return period;
}

/*
 * Compute the token deadline from the absolute frame start carried across
 * inheritance. It never extends token expiry.
 */
static __always_inline u64 compute_fcp_deadline(struct fcp_task_ctx *tctx,
						u64 now)
{
	u64 elapsed = now > tctx->frame_start_ns ? now - tctx->frame_start_ns : 0;
	u64 budget = tctx->token_expire_ns > tctx->frame_start_ns ?
		     tctx->token_expire_ns - tctx->frame_start_ns :
		     fcp_effective_frame_budget_ns(tctx);
	u64 rem = budget > elapsed ? budget - elapsed : 250000ULL;
	u32 depth = tctx->fcp_depth <= MAX_FCP_DEPTH ? tctx->fcp_depth : MAX_FCP_DEPTH;
	u64 stage_slack = rem / (1 + depth);

	if (rem < (budget * 2) / 5)
		stage_slack >>= 2;
	else if (rem < (budget * 3) / 5)
		stage_slack >>= 1;

	return now + stage_slack;
}

/*
 * Inheritance. The gate accepts a kernel synchronous wakeup or an intra
 * process handoff. The waker must still hold an unexpired token. The child
 * inherits the absolute expiry and never lowers its existing depth.
 */
static __always_inline void fcp_token_try_inherit(struct task_struct *p,
						  struct fcp_task_ctx *tctx,
						  u64 wake_flags, u64 now,
						  bool allow_inherit)
{
	struct task_struct *waker = (struct task_struct *)bpf_get_current_task_btf();
	struct fcp_task_ctx *wctx;
	bool sync_wake, same_tgid;
	u32 new_depth;
	u64 expiry;

	if (!waker || waker->pid == p->pid || (waker->flags & PF_KTHREAD))
		return;

	sync_wake = (wake_flags & SCX_WAKE_SYNC) != 0;
	same_tgid = (waker->tgid == p->tgid);

	if (!sync_wake && !same_tgid) {
		STAT_INC(stat_edges_async_rejected);
		return;
	}

	if (sync_wake)
		STAT_INC(stat_edges_sync_flag);
	else
		STAT_INC(stat_edges_same_tgid);

	wctx = lookup_task_ctx(waker);
	if (!wctx)
		return;

	/*
	 * Same-TGID edges are trusted when the waker ran within the stage
	 * window (<= 3.5ms) and woke from a real block within the last 10ms
	 * (excluding continuous CPU-bound spinners).
	 */
	/*
	 * Non-sync same-TGID fan-out is bounded per burst, including a burst
	 * that follows a long sleep. Sync same-TGID handoffs do not consume
	 * the non-sync fan-out budget.
	 *
	 * The peer-wake signal is gated by how long the waker has been running
	 * since its last wake, not by when it started sleeping: a root that
	 * slept 60 ms and wakes a stage immediately is still causal, while a
	 * task that has been running for more than 50 ms is treated as a
	 * spinner.
	 */
	if (wctx->last_sleep_at_ns > 0 &&
	    wctx->last_woke_at_ns > 0 &&
	    now >= wctx->last_woke_at_ns &&
	    now - wctx->last_woke_at_ns <= 50ULL * NSEC_PER_MSEC) {
		if (wctx->woke_peer < 255)
			wctx->woke_peer++;
	}
	if (!sync_wake && same_tgid && wctx->woke_same_tgid < 255)
		wctx->woke_same_tgid++;

	if (!sync_wake &&
	    (!wctx->last_run_at_ns || now < wctx->last_run_at_ns ||
	     now - wctx->last_run_at_ns > FCP_SAME_TGID_WINDOW_NS ||
	     !wctx->last_woke_at_ns || now < wctx->last_woke_at_ns ||
	     now - wctx->last_woke_at_ns > 15ULL * NSEC_PER_MSEC)) {
		STAT_INC(stat_edges_tgid_window_rejected);
		return;
	}

#ifdef SCX_FCP_NO_TOKEN
	(void)allow_inherit;
	return;
#else
	if (!allow_inherit)
		return;

#ifndef SCX_FCP_NO_FANOUT_CAP
	/* Cap non-sync same-TGID fan-out per burst to 1 sequential handoff. */
	if (!sync_wake && wctx->woke_same_tgid > 1) {
		STAT_INC(stat_edges_budget_rejected);
		return;
	}
#endif
#endif
	/*
	 * The waker's absolute expiry already carries its frame budget, static or
	 * adaptive. Do not clamp it with frame_budget_ns here: that would truncate
	 * an adaptive 60 Hz token when the CLI was tuned for 90/120 Hz.
	 */
	expiry = wctx->token_expire_ns;
	if (expiry <= now)
		return;

	STAT_INC(stat_edges_eligible);

	if (wctx->fcp_depth >= FCP_INHERIT_MAX_DEPTH)
		return;

	new_depth = wctx->fcp_depth + 1;

	if (fcp_token_active(tctx, now) &&
	    tctx->token_epoch == wctx->token_epoch) {
		if (new_depth <= tctx->fcp_depth) {
			STAT_INC(stat_depth_regress_blocked);
			return;
		}
		if (expiry < tctx->token_expire_ns)
			tctx->token_expire_ns = expiry;
		tctx->fcp_depth = new_depth;
	} else {
		tctx->frame_start_ns = wctx->frame_start_ns;
		tctx->token_expire_ns = expiry;
		tctx->fcp_depth = new_depth;
		tctx->token_service_ns = 0;
		tctx->token_epoch = wctx->token_epoch;
	}

	tctx->inherited_token = 1;
	tctx->first_big_checked = 0;
	tctx->fcp_deadline_ns = compute_fcp_deadline(tctx, now);
	STAT_INC(stat_fcp_tokens_inherited);
	fcp_depth_hist_inc(new_depth);
}

/*
 * Root token issue. A new epoch starts after a real inter-frame block, never
 * after a preemption. A task with no prior epoch (token_epoch == 0) starts its
 * first token immediately. Within an ongoing frame, only the deadline is
 * refreshed.
 */
static __always_inline void fcp_token_root_step(struct fcp_task_ctx *tctx,
						u64 now)
{
	bool new_frame_sleep = (tctx->token_epoch == 0) ||
			       (tctx->last_stop_was_block &&
				tctx->last_sleep_at_ns > 0 &&
				now > tctx->last_sleep_at_ns &&
				now - tctx->last_sleep_at_ns >= FCP_ROOT_SLEEP_GATE_NS);

	if (!new_frame_sleep) {
		if (fcp_token_active(tctx, now))
			tctx->fcp_deadline_ns = compute_fcp_deadline(tctx, now);
		return;
	}

	u64 budget = fcp_effective_frame_budget_ns(tctx);

	tctx->frame_start_ns = now;
	tctx->token_expire_ns = now + budget;
	STAT_ADD(stat_root_budget_sum_ns, budget);
	tctx->fcp_depth = 0;
	tctx->token_service_ns = 0;
	tctx->token_epoch++;
	tctx->inherited_token = 0;
	tctx->first_big_checked = 0;
	tctx->fcp_deadline_ns = compute_fcp_deadline(tctx, now);
	STAT_INC(stat_fcp_tokens_issued);
}

/*
 * Single token step. It is called exactly once, from select_cpu, with the real
 * wake flags. enqueue no longer calls it and no longer fabricates
 * SCX_WAKE_SYNC.
 */
static __attribute__((noinline)) void fcp_token_step(struct task_struct *p,
					   struct fcp_task_ctx *tctx,
					   u64 wake_flags, u64 now)
{
	bool was_root;

	STAT_INC(stat_token_select_calls);

	fcp_token_expire(tctx, now);
	was_root = fcp_root_read(tctx);

	fcp_token_try_inherit(p, tctx, wake_flags, now, !was_root);
	fcp_root_admit(p, tctx, now);
	tctx->woke_same_tgid = 0;
	tctx->consec_short_yields = 0;

	if (fcp_root_read(tctx))
		fcp_token_root_step(tctx, now);

	tctx->last_woke_at_ns = now;
}

static __always_inline u32 fcp_task_weight(const struct task_struct *p)
{
	if (bpf_core_field_exists(p->scx.weight))
		return p->scx.weight;
	return p->prio < 120 ? 200 : 100;
}

static __always_inline u64 fcp_get_dsq_vtime(const struct task_struct *p,
					     const struct fcp_task_ctx *tctx)
{
	if (tctx)
		return tctx->dsq_vtime;
	if (bpf_core_field_exists(p->scx.dsq_vtime))
		return p->scx.dsq_vtime;
	return vtime_now;
}

static __always_inline void fcp_set_dsq_vtime(struct task_struct *p,
					      struct fcp_task_ctx *tctx,
					      u64 vtime)
{
	if (tctx)
		tctx->dsq_vtime = vtime;
	if (bpf_ksym_exists(scx_bpf_task_set_dsq_vtime___new))
		scx_bpf_task_set_dsq_vtime___new(p, vtime);
	else if (bpf_core_field_exists(p->scx.dsq_vtime))
		p->scx.dsq_vtime = vtime;
}

static __always_inline void fcp_set_task_slice(struct task_struct *p, u64 slice)
{
#ifdef SCX_FCP_ANDROID_61
	if (bpf_ksym_exists(scx_bpf_task_set_slice___new))
		scx_bpf_task_set_slice___new(p, slice);
	else if (bpf_core_field_exists(p->scx.slice))
		p->scx.slice = slice;
#else
	scx_bpf_task_set_slice(p, slice);
#endif
}

/*
 * Stratified tiers are unchanged. Thermal debt, DT-BWU and capacity probing
 * are not consulted on the focus decision path.
 */
static __always_inline u32 classify_task_tier(struct task_struct *p,
					      struct fcp_task_ctx *tctx,
					      u64 now)
{
	if (fcp_token_active(tctx, now))
		return FCP_TIER_CRITICAL;
	if ((p->flags & PF_KTHREAD) && p->prio < 110 &&
	    tctx->avg_runtime_ns < 4000ULL * NSEC_PER_USEC)
		return FCP_TIER_CRITICAL;
	if (tctx->consec_short_yields >= 8)
		return FCP_TIER_BACKGROUND;

	if (fcp_task_weight(p) > 100 &&
	    tctx->avg_runtime_ns < 2500ULL * NSEC_PER_USEC)
		return FCP_TIER_INTERACTIVE;

	if (tctx->last_woke_at_ns > 0 && now >= tctx->last_woke_at_ns &&
	    (now - tctx->last_woke_at_ns) <= 10ULL * NSEC_PER_MSEC &&
	    tctx->avg_runtime_ns < 3000ULL * NSEC_PER_USEC)
		return FCP_TIER_INTERACTIVE;
	return FCP_TIER_BACKGROUND;
}

/*
 * The userspace loader builds both rings from the actual capacity map, so the
 * home CPU follows the real topology instead of assuming that LITTLE cores are
 * the first half of the CPU numbering.
 */
static __always_inline s32 get_cluster_home_cpu(struct task_struct *p,
						bool want_big)
{
	u32 idx = (u32)p->pid & (MAX_CPUS - 1);
	s32 cpu = want_big ? (s32)big_cpu_ring[idx]
			   : (s32)little_cpu_ring[idx];

	if (cpu >= 0 && (u32)cpu < nr_cpu_ids && cpu < MAX_CPUS &&
	    bpf_cpumask_test_cpu(cpu, p->cpus_ptr))
		return cpu;
	return scx_bpf_task_cpu(p);
}

static __always_inline s32 pick_target_cpu(struct task_struct *p,
					   struct fcp_task_ctx *tctx,
					   s32 prev_cpu, u32 tier,
					   u64 now,
					   bool claim_idle,
					   bool *direct_idle,
					   s32 *preempt_cpu)
{
	const struct cpumask *idle_cpumask;
	s32 cpu, best_big_idle_cpu = -1, best_little_idle_cpu = -1;
	s32 best_preempt_cpu = -1;
	u64 best_big_idle_score = 0, best_little_idle_score = 0;
	bool want_big = (tier == FCP_TIER_CRITICAL);
	s32 home_cpu;

	barrier_var(want_big);
	home_cpu = get_cluster_home_cpu(p, want_big || tier == FCP_TIER_INTERACTIVE);
	barrier_var(home_cpu);

	*direct_idle = false;
	*preempt_cpu = -1;
	idle_cpumask = scx_bpf_get_idle_cpumask();

	/* 1. Previous CPU fast path, but critical tasks always prefer big. */
	if (prev_cpu >= 0 && prev_cpu < MAX_CPUS &&
	    bpf_cpumask_test_cpu(prev_cpu, p->cpus_ptr) &&
	    bpf_cpumask_test_cpu(prev_cpu, idle_cpumask)) {
		bool prev_is_big = cpu_is_big(prev_cpu);

		if ((want_big && prev_is_big &&
		     get_cpu_capacity(prev_cpu) >= max_cpu_cap) ||
		    (tier == FCP_TIER_INTERACTIVE && (prev_is_big || !has_little_cores)) ||
		    (tier == FCP_TIER_BACKGROUND && (!prev_is_big || !has_little_cores))) {
			if (!claim_idle) {
				scx_bpf_put_cpumask(idle_cpumask);
				*direct_idle = true;
				return prev_cpu;
			}
			if (scx_bpf_test_and_clear_cpu_idle(prev_cpu)) {
				scx_bpf_put_cpumask(idle_cpumask);
				*direct_idle = true;
				return prev_cpu;
			}
		}
	}

	/* 2. Capacity-steered home CPU in the desired cluster. */
	if (home_cpu >= 0 && home_cpu < MAX_CPUS &&
	    bpf_cpumask_test_cpu(home_cpu, p->cpus_ptr) &&
	    bpf_cpumask_test_cpu(home_cpu, idle_cpumask) &&
	    (!want_big ||
	     (cpu_is_big(home_cpu) &&
	      get_cpu_capacity(home_cpu) >= max_cpu_cap))) {
		if (!claim_idle) {
			scx_bpf_put_cpumask(idle_cpumask);
			*direct_idle = true;
			return home_cpu;
		}
		if (scx_bpf_test_and_clear_cpu_idle(home_cpu)) {
			scx_bpf_put_cpumask(idle_cpumask);
			*direct_idle = true;
			return home_cpu;
		}
	}

	/*
	 * 3. Bounded scan. Crucial path tasks take a big idle core first, then
	 * a big preemption target. No thermal or utilization term is used.
	 */
	u32 start = (u32)p->pid + (u32)(now >> 12);

	#pragma unroll
	for (s32 i = 0; i < 32; i++) {
		if (nr_cpu_ids <= 32 && (u32)i >= nr_cpu_ids)
			break;
		if (nr_cpu_ids > 0 && nr_cpu_ids <= 32) {
			cpu = (s32)((start + (u32)i) % nr_cpu_ids);
		} else {
			u32 idx = (start + (u32)i) & (MAX_CPUS - 1);

			if (want_big || tier == FCP_TIER_INTERACTIVE)
				cpu = (s32)big_cpu_ring[idx];
			else
				cpu = (i < 16) ? (s32)little_cpu_ring[idx]
					       : (s32)big_cpu_ring[idx];
		}
		if (cpu < 0 || cpu >= MAX_CPUS || (u32)cpu >= nr_cpu_ids)
			continue;
		if (!bpf_cpumask_test_cpu(cpu, p->cpus_ptr))
			continue;

		bool big = cpu_is_big(cpu);
		u64 cap = get_cpu_capacity(cpu);
		u64 spread = (u64)(((u32)p->pid + (u32)cpu) & 15) * 8;

		if (bpf_cpumask_test_cpu(cpu, idle_cpumask)) {
			u64 score = 1024 + cap + spread;

			if (cpu == prev_cpu)
				score += 150;
			if (big) {
				if (want_big)
					score += 200 + cap;
				if (score > best_big_idle_score) {
					best_big_idle_score = score;
					best_big_idle_cpu = cpu;
				}
			} else if (score > best_little_idle_score) {
				best_little_idle_score = score;
				best_little_idle_cpu = cpu;
			}
		} else if (big && tier != FCP_TIER_BACKGROUND) {
			struct fcp_cpu_ctx *cctx = lookup_cpu_ctx(cpu);

			if (!cctx || cctx->curr_tier == FCP_TIER_NONE)
				continue;
			if (want_big) {
				if (cctx->curr_tier != FCP_TIER_CRITICAL) {
					if (best_preempt_cpu < 0 ||
					    (cctx->curr_tier == FCP_TIER_BACKGROUND &&
					     now >= cctx->last_kick_ns + 250000ULL))
						best_preempt_cpu = cpu;
				}
			} else if (cctx->curr_tier == FCP_TIER_BACKGROUND &&
				   now >= cctx->last_kick_ns + 500000ULL) {
				if (best_preempt_cpu < 0)
					best_preempt_cpu = cpu;
			}
		}
	}

	scx_bpf_put_cpumask(idle_cpumask);

	if (want_big) {
		if (best_big_idle_cpu >= 0) {
			if (!claim_idle) {
				*direct_idle = true;
				return best_big_idle_cpu;
			}
			if (scx_bpf_test_and_clear_cpu_idle(best_big_idle_cpu)) {
				*direct_idle = true;
				return best_big_idle_cpu;
			}
		}
		if (want_big && best_preempt_cpu >= 0) {
			*preempt_cpu = best_preempt_cpu;
			return best_preempt_cpu;
		}
		if (home_cpu >= 0 && cpu_is_big(home_cpu))
			return home_cpu;
		if (best_little_idle_cpu >= 0) {
			if (!claim_idle) {
				*direct_idle = true;
				return best_little_idle_cpu;
			}
			if (scx_bpf_test_and_clear_cpu_idle(best_little_idle_cpu)) {
				*direct_idle = true;
				return best_little_idle_cpu;
			}
		}
		return scx_bpf_task_cpu(p);
	}

	if (tier == FCP_TIER_INTERACTIVE && best_big_idle_cpu >= 0) {
		if (!claim_idle) {
			*direct_idle = true;
			return best_big_idle_cpu;
		}
		if (scx_bpf_test_and_clear_cpu_idle(best_big_idle_cpu)) {
			*direct_idle = true;
			return best_big_idle_cpu;
		}
	}
	if (tier == FCP_TIER_INTERACTIVE && best_preempt_cpu >= 0) {
		*preempt_cpu = best_preempt_cpu;
		return best_preempt_cpu;
	}
	if (best_little_idle_cpu >= 0) {
		if (!claim_idle) {
			*direct_idle = true;
			return best_little_idle_cpu;
		}
		if (scx_bpf_test_and_clear_cpu_idle(best_little_idle_cpu)) {
			*direct_idle = true;
			return best_little_idle_cpu;
		}
	}
	if (best_big_idle_cpu >= 0) {
		if (!claim_idle) {
			*direct_idle = true;
			return best_big_idle_cpu;
		}
		if (scx_bpf_test_and_clear_cpu_idle(best_big_idle_cpu)) {
			*direct_idle = true;
			return best_big_idle_cpu;
		}
	}
	return home_cpu >= 0 ? home_cpu : scx_bpf_task_cpu(p);
}
/* Zero-hint uses the same cluster placement after behavioral tier classification. */

static __always_inline void fcp_note_first_big(struct fcp_task_ctx *tctx,
					       u32 tier, s32 cpu)
{
	if (tier != FCP_TIER_CRITICAL || tctx->first_big_checked)
		return;

	tctx->first_big_checked = 1;
	if (cpu >= 0 && cpu < MAX_CPUS && cpu_is_big(cpu))
		STAT_INC(stat_first_big_hits);
	else
		STAT_INC(stat_first_big_misses);
}

s32 BPF_STRUCT_OPS(fcp_select_cpu, struct task_struct *p, s32 prev_cpu,
		   u64 wake_flags)
{
	u64 now = bpf_ktime_get_ns();
	struct fcp_task_ctx *tctx;
	bool direct_idle = false;
	s32 preempt_cpu = -1;
	s32 target_cpu;
	u32 tier;

	tctx = lookup_task_ctx(p);
	if (!tctx)
		return prev_cpu;

	/* The one and only token step, with the real wake flags. */
	fcp_token_step(p, tctx, wake_flags, now);
	tier = classify_task_tier(p, tctx, now);
	barrier_var(tier);

	bool allow_local = has_little_cores && (tier == FCP_TIER_CRITICAL);

	target_cpu = pick_target_cpu(p, tctx, prev_cpu, tier, now, allow_local,
				     &direct_idle, &preempt_cpu);
	fcp_note_first_big(tctx, tier, target_cpu);

	if (target_cpu >= 0 && target_cpu < MAX_CPUS) {
		if (cpu_is_big(target_cpu))
			STAT_INC(stat_big_core_selections);
		else
			STAT_INC(stat_little_core_selections);
	}

	if (allow_local && direct_idle) {
		scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, slice_crit_ns, 0);
		STAT_INC(stat_crit_enqueues);
		return target_cpu;
	}

	return target_cpu >= 0 ? target_cpu : prev_cpu;
}

void BPF_STRUCT_OPS(fcp_enqueue, struct task_struct *p, u64 enq_flags)
{
	u64 now = bpf_ktime_get_ns();
	struct fcp_task_ctx *tctx;
	u32 tier;

	tctx = lookup_task_ctx(p);
	if (!tctx) {
		scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, slice_intr_ns, enq_flags);
		return;
	}

	/* Per-CPU kthreads go directly to the local DSQ. */
	if ((p->flags & PF_KTHREAD) && p->nr_cpus_allowed == 1) {
		scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, slice_crit_ns, enq_flags);
		return;
	}

	/*
	 * Token propagation is intentionally absent here. The old call used a
	 * fabricated SCX_WAKE_SYNC flag and ran the token step twice.
	 */

	tier = classify_task_tier(p, tctx, now);

	if (tier != FCP_TIER_BACKGROUND && !task_allows_any_big_cpu(p)) {
		u64 slice = (tier == FCP_TIER_CRITICAL) ?
			    slice_crit_ns : slice_intr_ns;
		u64 vtime = fcp_get_dsq_vtime(p, tctx);

		if (time_before(vtime, vtime_now))
			vtime = vtime_now;
		fcp_set_dsq_vtime(p, tctx, vtime);
		scx_bpf_dsq_insert_vtime(p, FCP_DSQ_BACKGROUND, slice,
					 vtime, enq_flags);
		STAT_INC(stat_bg_enqueues);
		if (enq_flags & SCX_ENQ_WAKEUP) {
			s32 tcpu = scx_bpf_task_cpu(p);

			if (tcpu >= 0 && tcpu < MAX_CPUS) {
				const struct cpumask *idle_cpumask = scx_bpf_get_idle_cpumask();
				bool is_idle = bpf_cpumask_test_cpu(tcpu, idle_cpumask);

				scx_bpf_put_cpumask(idle_cpumask);
				if (is_idle)
					scx_bpf_kick_cpu(tcpu, SCX_KICK_IDLE);
			}
		}
		return;
	}

	if (tier == FCP_TIER_CRITICAL) {
		u64 dl = fcp_token_active(tctx, now) ? compute_fcp_deadline(tctx, now) : now;
		s32 target_cpu = scx_bpf_task_cpu(p);

		if (!(enq_flags & SCX_ENQ_WAKEUP))
			dl += slice_crit_ns;
		scx_bpf_dsq_insert_vtime(p, FCP_DSQ_CRITICAL, slice_crit_ns,
					 dl, enq_flags);
		STAT_INC(stat_crit_enqueues);

		if (preempt_on_crit_wakeup && (enq_flags & SCX_ENQ_WAKEUP)) {
			if (target_cpu >= 0 && target_cpu < MAX_CPUS &&
			    cpu_is_big(target_cpu)) {
				const struct cpumask *idle_cpumask = scx_bpf_get_idle_cpumask();
				bool is_idle = bpf_cpumask_test_cpu(target_cpu, idle_cpumask);

				scx_bpf_put_cpumask(idle_cpumask);
				if (is_idle) {
					scx_bpf_kick_cpu(target_cpu, SCX_KICK_IDLE);
					return;
				}
				struct fcp_cpu_ctx *cctx = lookup_cpu_ctx(target_cpu);

				if (cctx && cctx->curr_tier != FCP_TIER_CRITICAL) {
					if (now >= cctx->last_kick_ns + 250000ULL) {
						cctx->last_kick_ns = now;
						scx_bpf_kick_cpu(target_cpu,
								 SCX_KICK_PREEMPT);
						STAT_INC(stat_preempt_kicks);
						return;
					}
					STAT_INC(stat_preempt_kick_capped);
				}
			}

			bool direct_idle = false;
			s32 preempt_cpu = -1;
			STAT_INC(stat_enq_pick_calls);
			s32 cand = pick_target_cpu(p, tctx, target_cpu,
						   FCP_TIER_CRITICAL, now, false,
						   &direct_idle, &preempt_cpu);

			if (direct_idle && cand >= 0) {
				/* Read-only idle lookup: kick, do not claim the bit. */
				scx_bpf_kick_cpu(cand, SCX_KICK_IDLE);
				STAT_INC(stat_enq_idle_kicks);
			} else if (preempt_cpu >= 0) {
				struct fcp_cpu_ctx *pcctx = lookup_cpu_ctx(preempt_cpu);
				if (pcctx)
					pcctx->last_kick_ns = now;
				scx_bpf_kick_cpu(preempt_cpu, SCX_KICK_PREEMPT);
				STAT_INC(stat_preempt_kicks);
				STAT_INC(stat_enq_preempt_kicks);
			} else {
				STAT_INC(stat_enq_no_target);
			}
		}
		return;
	}

	if (tier == FCP_TIER_INTERACTIVE) {
		u64 vtime = fcp_get_dsq_vtime(p, tctx);

		if (time_before(vtime, vtime_now))
			vtime = vtime_now;
		fcp_set_dsq_vtime(p, tctx, vtime);
		scx_bpf_dsq_insert_vtime(p, FCP_DSQ_INTERACTIVE,
					 slice_intr_ns, vtime,
					 enq_flags);
		STAT_INC(stat_intr_enqueues);
		if (enq_flags & SCX_ENQ_WAKEUP) {
			s32 tcpu = scx_bpf_task_cpu(p);

			if (tcpu >= 0 && tcpu < MAX_CPUS) {
				const struct cpumask *idle_cpumask = scx_bpf_get_idle_cpumask();
				bool is_idle = bpf_cpumask_test_cpu(tcpu, idle_cpumask);

				scx_bpf_put_cpumask(idle_cpumask);
				if (is_idle) {
					scx_bpf_kick_cpu(tcpu, SCX_KICK_IDLE);
				} else if (cpu_is_big(tcpu)) {
					struct fcp_cpu_ctx *cctx = lookup_cpu_ctx(tcpu);

					if (cctx && cctx->curr_tier == FCP_TIER_BACKGROUND) {
						cctx->last_kick_ns = now;
						scx_bpf_kick_cpu(tcpu, SCX_KICK_PREEMPT);
						STAT_INC(stat_preempt_kicks);
					}
				}
			}
		}
		return;
	}

	/*
	 * Tier 2: background tasks stay on FCP_DSQ_BACKGROUND. Do not insert
	 * them into a LITTLE CPU's local DSQ: the local DSQ is FIFO and drains
	 * ahead of fcp_dispatch(), so a burst of background slices would block
	 * per-CPU kthreads and higher-tier work on that CPU.
	 */
	u64 vtime = fcp_get_dsq_vtime(p, tctx);

	if (time_before(vtime, vtime_now))
		vtime = vtime_now;
	fcp_set_dsq_vtime(p, tctx, vtime);
	u64 bg_slice = slice_bg_ns;
	u64 bg_vtime = (tctx->consec_short_yields >= 8) ? vtime : (vtime + bg_slice);
	scx_bpf_dsq_insert_vtime(p, FCP_DSQ_BACKGROUND, bg_slice,
				 bg_vtime, enq_flags);
	STAT_INC(stat_bg_enqueues);
	if (enq_flags & SCX_ENQ_WAKEUP) {
		s32 tcpu = scx_bpf_task_cpu(p);

		if (tcpu >= 0 && tcpu < MAX_CPUS) {
			const struct cpumask *idle_cpumask = scx_bpf_get_idle_cpumask();
			bool is_idle = bpf_cpumask_test_cpu(tcpu, idle_cpumask);

			scx_bpf_put_cpumask(idle_cpumask);
			if (is_idle)
				scx_bpf_kick_cpu(tcpu, SCX_KICK_IDLE);
		}
	}
}

void BPF_STRUCT_OPS(fcp_dispatch, s32 cpu, struct task_struct *prev)
{
	struct fcp_cpu_ctx *cctx = lookup_cpu_ctx(cpu);
	bool big = cpu_is_big(cpu);

	/* Bounded starvation guard, tier order unchanged. */
	if (cctx && cctx->consec_crit_dispatches >= starvation_period) {
		cctx->consec_crit_dispatches = 0;
		if (scx_bpf_dsq_move_to_local(FCP_DSQ_BACKGROUND, 0)) {
			STAT_INC(stat_starvation_rescues);
			return;
		}
	}
	if (big) {
		if (scx_bpf_dsq_move_to_local(FCP_DSQ_CRITICAL, 0)) {
			if (cctx)
				cctx->consec_crit_dispatches++;
			return;
		}
		if (scx_bpf_dsq_move_to_local(FCP_DSQ_INTERACTIVE, 0)) {
			if (cctx)
				cctx->consec_crit_dispatches++;
			return;
		}
		if (scx_bpf_dsq_move_to_local(FCP_DSQ_BACKGROUND, 0)) {
			if (cctx)
				cctx->consec_crit_dispatches = 0;
			return;
		}
	} else {
		if (scx_bpf_dsq_move_to_local(FCP_DSQ_BACKGROUND, 0)) {
			if (cctx)
				cctx->consec_crit_dispatches = 0;
			return;
		}
	}
	if (prev && (prev->scx.flags & SCX_TASK_QUEUED)) {
		u64 refill = slice_bg_ns;

		if (cctx) {
			if (cctx->curr_tier == FCP_TIER_CRITICAL)
				refill = slice_crit_ns;
			else if (cctx->curr_tier == FCP_TIER_INTERACTIVE)
				refill = slice_intr_ns;
		}
		fcp_set_task_slice(prev, refill);
		return;
	}
	if (cctx)
		cctx->curr_tier = FCP_TIER_NONE;
}

void BPF_STRUCT_OPS(fcp_running, struct task_struct *p)
{
	u64 now = bpf_ktime_get_ns();
	s32 cpu = scx_bpf_task_cpu(p);
	struct fcp_task_ctx *tctx = lookup_task_ctx(p);
	struct fcp_cpu_ctx *cctx = lookup_cpu_ctx(cpu);

	if (tctx) {
		u32 tier = classify_task_tier(p, tctx, now);

		tctx->last_run_at_ns = now;
		if (tier != FCP_TIER_CRITICAL &&
		    time_before(vtime_now, tctx->dsq_vtime))
			vtime_now = tctx->dsq_vtime;
		if (cctx) {
			cctx->last_run_at_ns = now;
			cctx->curr_tier = tier;
			cctx->curr_is_fcp = (tier == FCP_TIER_CRITICAL) ? 1 : 0;
			cctx->curr_deadline_ns = tctx->fcp_deadline_ns;
		}
	}
}

void BPF_STRUCT_OPS(fcp_stopping, struct task_struct *p, bool runnable)
{
	u64 now = bpf_ktime_get_ns();
	s32 cpu = scx_bpf_task_cpu(p);
	struct fcp_task_ctx *tctx = lookup_task_ctx(p);
	struct fcp_cpu_ctx *cctx = lookup_cpu_ctx(cpu);
	u64 runtime_ns;

	if (!tctx)
		return;

	runtime_ns = (tctx->last_run_at_ns > 0 && now > tctx->last_run_at_ns) ?
		     (now - tctx->last_run_at_ns) : 1000;
	if (runtime_ns > FCP_RUNTIME_CAP_NS)
		runtime_ns = FCP_RUNTIME_CAP_NS;

	fcp_token_expire(tctx, now);
	if (fcp_token_active(tctx, now))
		tctx->token_service_ns += runtime_ns;

	if (!runnable) {
		tctx->last_sleep_at_ns = now;
		tctx->last_stop_was_block = 1;
		tctx->consec_short_yields = 0;
		tctx->avg_runtime_ns = ((tctx->avg_runtime_ns * 3) + runtime_ns) >> 2;

		/*
		 * On a real block, revoke an inherited token after 4.0ms of
		 * cumulative service. A frame root keeps its token across a
		 * block. A short runnable stop (< 50us) revokes any active
		 * token in the runnable branch below.
		 */
		if (!fcp_root_read(tctx) && fcp_token_active(tctx, now) &&
		    tctx->token_service_ns >= FCP_REVOKE_SERVICE_NS)
			fcp_token_revoke(tctx);
	} else {
		tctx->last_stop_was_block = 0;
		if (runtime_ns < FCP_SHORT_YIELD_NS) {
			if (tctx->consec_short_yields < 255)
				tctx->consec_short_yields++;
		} else {
			tctx->consec_short_yields = 0;
		}
		if (tctx->consec_short_yields < 2)
			tctx->avg_runtime_ns = ((tctx->avg_runtime_ns * 3) + runtime_ns) >> 2;
		if (tctx->is_frame_root &&
		    tctx->root_source == FCP_ROOT_SRC_BEHAVIOR &&
		    tctx->last_woke_at_ns > 0 && now > tctx->last_woke_at_ns &&
		    now - tctx->last_woke_at_ns > 100ULL * NSEC_PER_MSEC)
			fcp_root_demote(tctx, now);
		if (fcp_token_active(tctx, now) &&
		    ((!fcp_root_read(tctx) &&
		      tctx->token_service_ns >= FCP_REVOKE_SERVICE_NS) ||
		     runtime_ns < FCP_SHORT_YIELD_NS))
			fcp_token_revoke(tctx);
	}

	/* Charge weighted virtual runtime; spin-yielders forfeit a slice. */
	u64 weight = fcp_task_weight(p);
	if (weight == 0)
		weight = 100;
	u64 charge_ns = (tctx->consec_short_yields >= 2) ? 200000ULL : runtime_ns;
	u64 delta_vtime = (charge_ns * 100) / weight;
	fcp_set_dsq_vtime(p, tctx, tctx->dsq_vtime + delta_vtime);

	if (cctx) {
		cctx->tot_runtime_ns += runtime_ns;
		cctx->curr_is_fcp = 0;
		cctx->curr_tier = FCP_TIER_NONE;
	}
}

void BPF_STRUCT_OPS(fcp_enable, struct task_struct *p)
{
	struct fcp_task_ctx *tctx = lookup_task_ctx(p);

	fcp_set_dsq_vtime(p, tctx, vtime_now);
}

s32 BPF_STRUCT_OPS(fcp_init_task, struct task_struct *p,
		   struct scx_init_task_args *args)
{
	struct fcp_task_ctx *tctx;

	tctx = create_task_ctx(p);
	if (!tctx)
		return -ENOMEM;

	/* Reset root and token state across exec. */
	if (args && !args->fork) {
#ifndef SCX_FCP_ZERO_HINT
		/*
		 * Attach also calls init_task with fork=false on a fresh zeroed
		 * context. Only clean up an existing context (tid != 0), and
		 * only delete comm-derived TGID keys. Explicit PID keys use
		 * FCP_ROOT_KEY_PID and are retained across exec.
		 */
		if (tctx->tid != 0) {
			u32 key = (tctx->root_source == FCP_ROOT_SRC_COMM ||
				   p->pid == p->tgid) ? p->tgid : p->pid;
			u8 *val = bpf_map_lookup_elem(&frame_root_pids, &key);

			if (val && *val == FCP_ROOT_KEY_COMM)
				bpf_map_delete_elem(&frame_root_pids, &key);
		}
#endif
		__builtin_memset(tctx, 0, sizeof(*tctx));
	}

	tctx->tid = p->pid;

#ifndef SCX_FCP_ZERO_HINT
	u32 pid = p->pid;

	if (bpf_map_lookup_elem(&frame_root_pids, &pid))
		fcp_root_promote(tctx, FCP_ROOT_SRC_PID);
	else if (match_frame_comm(p->comm))
		fcp_root_promote(tctx, FCP_ROOT_SRC_COMM);
#endif

	return 0;
}

void BPF_STRUCT_OPS(fcp_exit_task, struct task_struct *p,
		    struct scx_exit_task_args *args)
{
#ifndef SCX_FCP_ZERO_HINT
	struct fcp_task_ctx *tctx = lookup_task_ctx(p);
	u32 pid = p->pid;

	/*
	 * Drop an explicit PID root key, and drop the process TGID key when
	 * the main thread exits. Non-main comm roots share the TGID key, which
	 * stays until the process leader exits.
	 */
	if ((tctx && tctx->root_source == FCP_ROOT_SRC_PID) ||
	    p->pid == p->tgid)
		bpf_map_delete_elem(&frame_root_pids, &pid);
#endif
	(void)args;
	bpf_task_storage_delete(&task_ctx_stor, p);
}

s32 BPF_STRUCT_OPS_SLEEPABLE(fcp_init)
{
	u32 zero = 0;
	u32 has_big = 0;
	s32 err;

	if (nr_cpu_ids == 0 || nr_cpu_ids > MAX_CPUS ||
	    nr_big_cpus == 0 || nr_big_cpus > MAX_CPUS)
		return -EINVAL;

	for (s32 cpu = 0; cpu < MAX_CPUS; cpu++) {
		if ((u32)cpu >= nr_cpu_ids)
			break;
		if (cpu_is_big(cpu))
			has_big = 1;
	}
	if (!has_big)
		return -EINVAL;

	for (s32 i = 0; i < MAX_CPUS; i++) {
		u32 cpu;

		if ((u32)i >= nr_big_cpus)
			break;
		cpu = big_cpu_ids[i];
		if (cpu >= MAX_CPUS || cpu >= nr_cpu_ids ||
		    !cpu_is_big((s32)cpu))
			return -EINVAL;
	}

	err = scx_bpf_create_dsq(FCP_DSQ_CRITICAL, -1);
	if (err)
		return err;

	err = scx_bpf_create_dsq(FCP_DSQ_INTERACTIVE, -1);
	if (err)
		return err;

	err = scx_bpf_create_dsq(FCP_DSQ_BACKGROUND, -1);
	if (err)
		return err;

	#pragma unroll
	for (s32 cpu = 0; cpu < MAX_CPUS; cpu++) {
		struct fcp_cpu_ctx *cctx;

		if ((u32)cpu >= nr_cpu_ids)
			break;
		cctx = bpf_map_lookup_percpu_elem(&cpu_ctx_stor, &zero, cpu);
		if (cctx)
			cctx->curr_tier = FCP_TIER_NONE;
	}

	return 0;
}

void BPF_STRUCT_OPS(fcp_exit, struct scx_exit_info *ei)
{
	UEI_RECORD(uei, ei);
}

#ifdef SCX_FCP_NO_TOKEN
#define FCP_OPS_NAME "fcp_nt"
#elif defined(SCX_FCP_NO_FANOUT_CAP)
#define FCP_OPS_NAME "fcp_nf"
#elif defined(SCX_FCP_ZH_OPS)
#define FCP_OPS_NAME "fcp_zh"
#elif defined(SCX_FCP_NAMED)
#define FCP_OPS_NAME "fcp_nh"
#elif defined(SCX_FCP_ORACLE)
#define FCP_OPS_NAME "fcp_or"
#else
#define FCP_OPS_NAME "fcp"
#endif

/*
 * The placement paths in fcp_select_cpu(), fcp_enqueue(), and
 * pick_target_cpu() rely on the built-in idle cpumask through
 * scx_bpf_get_idle_cpumask() and scx_bpf_test_and_clear_cpu_idle().
 * Request SCX_OPS_KEEP_BUILTIN_IDLE when the build headers expose it so
 * the kernel keeps maintaining that mask. Header trees without it omit
 * the flag and still build and load on kernels that dropped it.
 */
#ifdef HAVE_SCX_OPS_KEEP_BUILTIN_IDLE
#define FCP_OPS_FLAGS		.flags = SCX_OPS_KEEP_BUILTIN_IDLE,
#else
#define FCP_OPS_FLAGS
#endif

SCX_OPS_DEFINE(fcp_ops,
	       FCP_OPS_FLAGS
	       .select_cpu		= (void *)fcp_select_cpu,
	       .enqueue			= (void *)fcp_enqueue,
	       .dispatch		= (void *)fcp_dispatch,
	       .running			= (void *)fcp_running,
	       .stopping		= (void *)fcp_stopping,
	       .enable			= (void *)fcp_enable,
	       .init_task		= (void *)fcp_init_task,
	       .exit_task		= (void *)fcp_exit_task,
	       .init			= (void *)fcp_init,
	       .exit			= (void *)fcp_exit,
	       .name			= FCP_OPS_NAME);
