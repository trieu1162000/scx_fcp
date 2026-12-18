/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __FCP_INTF_H
#define __FCP_INTF_H

#ifndef __VMLINUX_H__
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long u64;

typedef signed char s8;
typedef signed short s16;
typedef signed int s32;
typedef signed long s64;
#endif /* __VMLINUX_H__ */

enum fcp_consts {
	MAX_CPUS		= 128,
	NSEC_PER_USEC		= 1000ULL,
	NSEC_PER_MSEC		= 1000000ULL,
	NSEC_PER_SEC		= 1000000000ULL,

	/* Stratified Dispatch Queue IDs */
	FCP_DSQ_CRITICAL	= 0x1000ULL,
	FCP_DSQ_INTERACTIVE	= 0x1001ULL,
	FCP_DSQ_BACKGROUND	= 0x1002ULL,

	/* Maximum transitive critical-path hop depth (UI -> Render -> Binder -> Worker) */
	MAX_FCP_DEPTH		= 5,

	/* Fixed-point capacity and utilization scale [0 .. 1024] */
	FCP_CAP_SCALE		= 1024ULL,

	/* Task classification tiers. NONE is a CPU-state sentinel, not a tier. */
	FCP_TIER_CRITICAL	= 0,
	FCP_TIER_INTERACTIVE	= 1,
	FCP_TIER_BACKGROUND	= 2,
	FCP_TIER_NONE		= 3,
};

enum fcp_root_key {
	FCP_ROOT_KEY_PID	= 1,
	FCP_ROOT_KEY_COMM	= 2,
};

struct fcp_cpu_ctx {
	u64 tot_runtime_ns;
	u64 last_run_at_ns;
	u32 curr_tier;
	u32 curr_is_fcp;
	u32 last_perf_level;
	u64 curr_deadline_ns;
	u32 consec_crit_dispatches;
	u32 pad;
	u64 last_kick_ns;
};

#endif /* __FCP_INTF_H */
