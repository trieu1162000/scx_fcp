#!/usr/bin/env bash
# Load smoke test: attach the default scx_fcp build and verify a clean unload.
#
# Requirements: root, sched_ext enabled, kernel BTF, and a built binary at
# build/scx_fcp.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$ROOT/build/scx_fcp"

if [[ "$(id -u)" -ne 0 ]]; then
	echo "run as root" >&2
	exit 1
fi
if [[ ! -e /sys/kernel/sched_ext/state ]]; then
	echo "sched_ext is not available on this kernel" >&2
	exit 1
fi
if [[ "$(cat /sys/kernel/sched_ext/state)" != "disabled" ]]; then
	echo "another sched_ext policy is active: $(cat /sys/kernel/sched_ext/state)" >&2
	exit 1
fi
if [[ ! -x "$BIN" ]]; then
	echo "missing $BIN; run make build first" >&2
	exit 1
fi

tmp=$(mktemp)
trap 'rm -f "$tmp"' EXIT

set +e
timeout -s INT 3 "$BIN" -s 0 >"$tmp" 2>&1
rc=$?
set -e
cat "$tmp"
if ! grep -q "scx_fcp .* attached" "$tmp"; then
	echo "scheduler did not reach the attached state" >&2
	exit 1
fi
if [[ "$(cat /sys/kernel/sched_ext/state)" != "disabled" ]]; then
	echo "scheduler did not unload cleanly: $(cat /sys/kernel/sched_ext/state)" >&2
	exit 1
fi
if [[ "$rc" -ne 0 && "$rc" -ne 124 && "$rc" -ne 130 ]]; then
	echo "unexpected loader exit code: $rc" >&2
	exit "$rc"
fi
echo "smoke: ok"
