#!/usr/bin/env bash
# Automated smoke tests for contained.c, run against ./rootfs-full.
#
# Each check drives a fresh, disposable container non-interactively (via
# `-c /bin/bash -c "<command>"`, never a manually-typed shell prompt) and
# inspects its behavior from the host side. Prints PASS/FAIL per check and
# exits non-zero if anything failed.

set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CONTAINED="$SCRIPT_DIR/contained"
ROOTFS="$SCRIPT_DIR/rootfs-full"

PASS_COUNT=0
FAIL_COUNT=0

pass() { echo "PASS: $1"; PASS_COUNT=$((PASS_COUNT + 1)); }
fail() { echo "FAIL: $1"; FAIL_COUNT=$((FAIL_COUNT + 1)); }

# --- prerequisites -------------------------------------------------------

if [[ ! -x "$CONTAINED" ]]; then
	echo "error: $CONTAINED not found or not executable. Run 'make' first." >&2
	exit 1
fi
if [[ ! -d "$ROOTFS" ]] || [[ -z "$(ls -A "$ROOTFS" 2>/dev/null)" ]]; then
	echo "error: $ROOTFS missing or empty. Run 'sudo ./build-rootfs-full.sh' first." >&2
	exit 1
fi

echo "=> caching sudo credentials (every check below needs root)..."
if ! sudo -v; then
	echo "error: sudo authentication failed." >&2
	exit 1
fi

# Runs a command inside a fresh, disposable container and prints only the
# command's own stdout. contained's own setup/teardown log lines go to its
# stderr, which we discard here so each check only sees the real output.
run_in_container() {
	sudo "$CONTAINED" -m "$ROOTFS" -u 0 -c /bin/bash -c "$1" 2>/dev/null
}

# ==========================================================================
# 1) PID namespace isolation
#
# contained.c clone()s the container's init process with CLONE_NEWPID, so
# it gets its own PID namespace and can't see any host (or sibling
# container) processes. We run a bare `ps aux` (nothing piped after it
# *inside* the container, so ps doesn't have to share the process table
# with a tail/wc pipeline of its own) and count lines on the host side
# instead. With nothing else running, that should be 1 (bash exec-replaces
# itself with the lone command) or 2 (bash forked ps as a child) -
# anything higher would mean host processes are leaking through.
# ==========================================================================
check_pid_namespace() {
	local raw count
	raw=$(run_in_container 'ps aux')
	count=$(echo "$raw" | tail -n +2 | grep -c .)
	if [[ "$count" =~ ^[0-9]+$ ]] && (( count >= 1 && count <= 2 )); then
		pass "PID namespace isolation ($count process(es) visible inside container)"
	else
		fail "PID namespace isolation (expected 1-2 processes, got '$count'): $(echo "$raw" | tr '\n' '|')"
	fi
}

# ==========================================================================
# 2) UTS/hostname isolation
#
# clone() also passes CLONE_NEWUTS, and the child calls sethostname() to a
# randomly generated name before exec'ing the container's command. If UTS
# isolation weren't actually in effect, `hostname` inside the container
# would print the real host's hostname instead.
# ==========================================================================
check_hostname_isolation() {
	local host_hostname container_hostname
	host_hostname=$(hostname)
	container_hostname=$(run_in_container 'hostname' | tr -d '[:space:]')
	if [[ -n "$container_hostname" && "$container_hostname" != "$host_hostname" ]]; then
		pass "UTS/hostname isolation (host='$host_hostname', container='$container_hostname')"
	else
		fail "UTS/hostname isolation (host='$host_hostname', container='$container_hostname')"
	fi
}

# ==========================================================================
# 3) Mount isolation
#
# contained.c bind-mounts the rootfs dir, pivot_roots into it, and unmounts
# the old root entirely, so the container should have no way to see the
# real host filesystem. We look for filesystem entries that exist only on
# this host's real root ("init", WSL2's init stub, and
# "bin.usr-is-merged", an Ubuntu/WSL usr-merge artifact — both absent from
# a plain debootstrap tree) and confirm neither leaks into the container's
# `ls /`.
# ==========================================================================
check_mount_isolation() {
	local container_root leaked=""
	container_root=$(run_in_container 'ls /')
	for marker in init bin.usr-is-merged; do
		if echo "$container_root" | grep -qx "$marker"; then
			leaked="$leaked $marker"
		fi
	done
	if [[ -z "$leaked" ]]; then
		pass "mount isolation (host-only entries not visible in container's /: init, bin.usr-is-merged)"
	else
		fail "mount isolation (host filesystem leaked into container:$leaked)"
	fi
}

# ==========================================================================
# 4) Capability dropping (CAP_SYS_ADMIN)
#
# contained.c drops CAP_SYS_ADMIN from both the bounding and inheritable
# capability sets before exec'ing the container's command. mount(2)
# requires CAP_SYS_ADMIN, so even uid 0 inside the container should be
# refused by the kernel. We check the mount command's exit status rather
# than matching specific wording, since that's stable across mount(8)
# implementations/locales (unlike the printed error message).
# ==========================================================================
check_capability_drop() {
	local output exit_code
	output=$(run_in_container 'mount -t tmpfs tmpfs /tmp; echo "EXIT:$?"')
	exit_code=$(echo "$output" | grep -o 'EXIT:[0-9]*' | cut -d: -f2)
	if [[ -n "$exit_code" && "$exit_code" != "0" ]]; then
		pass "capability dropping (mount inside container failed as expected, exit $exit_code)"
	else
		fail "capability dropping (mount inside container unexpectedly succeeded: '$output')"
	fi
}

# ==========================================================================
# 5) cgroup resource limits
#
# resources() in contained.c creates /sys/fs/cgroup/<hostname>/ and writes
# memory.max, pids.max, and cpu.max *before* clone() ever runs, and only
# removes that cgroup after the container's process has fully exited. The
# container itself has no visibility into its own cgroup directory (that's
# what CLONE_NEWCGROUP is for), so we have to read those files from the
# host side while the container is still alive. We launch a container that
# prints its own randomly-chosen hostname and then sleeps, giving us a
# window to look up its cgroup by that hostname and read the limit files
# directly before it exits and free_resources() tears the cgroup down.
# ==========================================================================
check_cgroup_limits() {
	local tmp_out bg_pid attempts=0
	tmp_out=$(mktemp)
	sudo "$CONTAINED" -m "$ROOTFS" -u 0 -c /bin/bash -c 'hostname; sleep 5' >"$tmp_out" 2>/dev/null &
	bg_pid=$!

	until [[ -s "$tmp_out" ]] || (( attempts >= 50 )); do
		sleep 0.1
		attempts=$((attempts + 1))
	done

	local container_hostname
	container_hostname=$(head -n1 "$tmp_out" | tr -d '[:space:]')

	if [[ -z "$container_hostname" ]]; then
		fail "cgroup resource limits (container never reported its hostname; couldn't locate its cgroup)"
		wait "$bg_pid" 2>/dev/null
		rm -f "$tmp_out"
		return
	fi

	local cgdir="/sys/fs/cgroup/$container_hostname"
	local mem pids cpu
	mem=$(sudo cat "$cgdir/memory.max" 2>/dev/null)
	pids=$(sudo cat "$cgdir/pids.max" 2>/dev/null)
	cpu=$(sudo cat "$cgdir/cpu.max" 2>/dev/null)

	wait "$bg_pid" 2>/dev/null
	rm -f "$tmp_out"

	local detail="memory.max='$mem' pids.max='$pids' cpu.max='$cpu'"
	if [[ "$mem" == "1073741824" && "$pids" == "64" && "$cpu" == "25000 100000" ]]; then
		pass "cgroup resource limits ($detail)"
	else
		fail "cgroup resource limits, expected memory.max=1073741824 pids.max=64 cpu.max='25000 100000' ($detail)"
	fi
}

# --- run all checks -------------------------------------------------------

echo "=== contained.c automated test suite (rootfs: $ROOTFS) ==="
echo

check_pid_namespace
check_hostname_isolation
check_mount_isolation
check_capability_drop
check_cgroup_limits

echo
echo "=== $PASS_COUNT passed, $FAIL_COUNT failed ==="

if (( FAIL_COUNT > 0 )); then
	exit 1
fi
exit 0
