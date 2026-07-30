# contained

A Linux container runtime built from scratch in one C file, to understand
what a "container" actually *is* at the syscall level instead of treating
Docker as a black box. It implements the same primitives Docker/runc/LXC
are built on — namespace isolation, Linux capabilities, seccomp-BPF syscall
filtering, cgroup v2 resource limits — plus a working bridge/veth/NAT
networking stack wired all the way through to outbound internet access.

## Why I built this

I'd used containers for years without being able to answer "but what
actually stops the contained process from just... not being contained?"
in any more depth than "namespaces, I think?" So I picked a well-known
literate-programming reference — Lizzie Dixon's ["Linux containers in 500
lines of code"](https://blog.lizzie.io/linux-containers-in-500-loc.html)
— as a starting skeleton and rebuilt it into something that actually runs
on a current machine: the original targets a specific 2016-era kernel
(4.7/4.8) and cgroup v1, both of which are gone from any Linux you'd
install today. From there I extended it with the one major piece the
original explicitly leaves as an exercise: real container networking,
end to end — a host bridge, veth pairs, moving one end into the
container's own network namespace, and NAT'd outbound internet access.

This is not a Docker replacement. There's no image format, no layered
filesystem, no daemon, no orchestration, and networking is one static
IP per container rather than a managed address pool. The goal was depth
on the isolation primitives, not breadth of features.

## Architecture at a glance

```
contained -m <rootfs> -u <uid> -c <command>
  │
  ├─ parent (stays in the host's namespaces the whole time)
  │    ├─ resources()          cgroup v2 limits, created before clone()
  │    ├─ clone(CLONE_NEW*)    spawns the child into fresh namespaces
  │    ├─ handle_child_network()  moves veth-cont into the child's netns
  │    └─ handle_child_uid_map()  writes uid_map/gid_map for the child
  │
  └─ child (runs inside the new namespaces)
       ├─ sethostname()        UTS namespace takes effect
       ├─ network()            waits for veth-cont, renames it eth0,
       │                       assigns 10.200.1.2/24 + default route
       ├─ mounts()              pivot_root into <rootfs>, mount /proc
       ├─ userns()              maps to uid 0 inside a new user namespace
       ├─ capabilities()         drops a fixed capability list
       ├─ syscalls()             loads a seccomp-BPF syscall blacklist
       └─ execve(<command>)      the untrusted payload starts here
```

Everything above `execve()` is trusted code I wrote; everything at and
after it is the actual "contained" program, running with whatever's left
once every layer above has done its work.

## The isolation layers

### 1. Namespaces — what the container can't even see

`clone()` is called once, with `CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWUTS
| CLONE_NEWIPC | CLONE_NEWNET | CLONE_NEWCGROUP`. Each flag hides a
different kind of kernel object from the new process's view entirely —
not "denies access to," but "there is nothing there to access":

- **`CLONE_NEWPID`** — the container gets its own process-ID space. Its
  first process becomes PID 1 there; it cannot see, signal, or `ps` any
  host process, because as far as its own kernel-side process table is
  concerned, they don't exist.
- **`CLONE_NEWNS`** — its own mount table, which is what makes
  `pivot_root` (below) possible: mounting/unmounting inside the container
  never touches the host's view of the filesystem.
- **`CLONE_NEWUTS`** — its own hostname/domainname.
- **`CLONE_NEWIPC`** — its own System V IPC and POSIX message queue
  namespace, so it can't interact with host processes via shared memory
  segments or semaphores.
- **`CLONE_NEWNET`** — its own network stack: interfaces, routing table,
  iptables rules, the works. Fresh namespace starts with nothing but
  loopback; see the [networking](#networking-bridge-veth-and-nat) section
  for how it gets `eth0`.
- **`CLONE_NEWCGROUP`** — the cgroup created for it becomes cgroup `/` as
  far as the container can tell, so it can't see or escape its own
  resource-limit hierarchy.

**`CLONE_NEWUSER` is deliberately not in that list.** It's created
separately, later, via `unshare()` inside the child (see `userns()`
below) — a choice that matters enough to have its own bug story, in
["Bugs I hit"](#bugs-i-hit-and-why-the-fixes-were-correct) below.

### 2. The mount jail — `pivot_root`, not `chroot`

`mounts()` does four things: remounts `/` as `MS_PRIVATE` (so nothing
that happens next leaks back to the host, since we're not actually in a
separate mount namespace's *parent* view — this just stops mount/unmount
propagation), bind-mounts the target rootfs onto a temp directory,
`pivot_root`s into it, then unmounts and removes the old root entirely.

The reason it's `pivot_root` and not the more familiar `chroot`:
`chroot` only changes what path `/` *resolves to* for that process — the
old root is still mounted and, with the right combination of an open fd
to it, a crafted `mkdir`, and a second `chroot`, is a well-documented
escape route. `pivot_root` actually swaps which mount is the root mount
at the kernel level and lets the old one be unmounted and discarded, so
there's no old root left to escape back into.

Right after `pivot_root`, `mounts()` also mounts a fresh `/proc` — this
has to happen here, before `capabilities()` drops `CAP_SYS_ADMIN`,
because mounting anything requires it, and it's the last chance to do so.
Because `CLONE_NEWPID` already took effect, this `/proc` reflects the
container's own process table, not the host's — which is what makes
`ps` inside the container show only its own processes.

### 3. Capabilities — narrowing what "root" means

Even with real (or mapped) `uid 0`, Linux subdivides what "being root"
lets you do into ~40 discrete capabilities. `capabilities()` drops:

`CAP_AUDIT_CONTROL/READ/WRITE`, `CAP_BLOCK_SUSPEND`,
`CAP_DAC_READ_SEARCH`, `CAP_FSETID`, `CAP_IPC_LOCK`, `CAP_MAC_ADMIN`,
`CAP_MAC_OVERRIDE`, `CAP_MKNOD`, `CAP_SETFCAP`, `CAP_SYSLOG`,
`CAP_SYS_ADMIN`, `CAP_SYS_BOOT`, `CAP_SYS_MODULE`, `CAP_SYS_NICE`,
`CAP_SYS_RAWIO`, `CAP_SYS_RESOURCE`, `CAP_SYS_TIME`, `CAP_WAKE_ALARM`.

A few worth calling out specifically: `CAP_SYS_ADMIN` is the broadest
one — mounting filesystems, among many other things — and dropping it is
exactly why the `/proc` mount above has to happen before this point.
`CAP_DAC_READ_SEARCH` blocks `open_by_handle_at`, a real 2014 Docker
container-breakout technique for reading arbitrary host files by
brute-forcing inode handles. `CAP_SYS_MODULE`/`CAP_SYS_BOOT` block
loading kernel modules or rebooting the host. `CAP_MKNOD` blocks creating
device nodes that could be used to directly access host block devices.

What's deliberately **kept**: `CAP_NET_ADMIN`/`CAP_NET_RAW` (the
container can freely reconfigure its *own* network namespace — see
below), `CAP_SETUID`/`CAP_SETGID` (needed by `userns()` itself to switch
to the mapped uid), and `CAP_SYS_CHROOT`/`CAP_SYS_PTRACE`/`CAP_KILL`
(all namespace-scoped enough — `ptrace` and `kill` don't cross PID
namespaces — that they're not useful for escaping).

The mechanism itself is worth being precise about, because it's easy to
get backwards: `capabilities()` never touches this *running* process's
own effective/permitted capability sets — only the bounding set
(`PR_CAPBSET_DROP`, permanent, can't be regained) and the inheritable set
(cleared via libcap). That's sufficient because what actually matters is
the capability state of the program `execve()` is about to become, and
the kernel computes that fresh at `execve()` time from a formula
(`man 7 capabilities`) that intersects the *file's* capabilities with our
already-shrunk bounding set — it doesn't matter what this soon-to-be-
replaced process image currently holds.

### 4. seccomp — a syscall blacklist, not an allowlist

`syscalls()` loads a seccomp-BPF filter defaulting to `SCMP_ACT_ALLOW`
(deny-list, not allow-list — simpler to reason about for a project like
this, at the cost of not catching syscalls nobody's thought of yet) and
blocks:

- **`chmod`/`fchmod`/`fchmodat` with the setuid/setgid bits masked in**
  — blocks *re-adding* those bits to an existing file. This pairs with
  dropping `CAP_FSETID` above, which independently makes the kernel
  strip those bits when a file is first *created* — the two mechanisms
  cover creation and modification respectively, so there's no gap
  between them.
- **`unshare`/`clone` with `CLONE_NEWUSER` masked in** — blocks the
  contained process from creating a *further nested* user namespace,
  closing off a real, repeated source of privilege-escalation CVEs.
- **`ioctl` with `TIOCSTI` masked in** — blocks pushing characters into
  a controlling terminal's input buffer, a documented sandbox-escape
  technique (this exact one broke SELinux's sandbox in 2016,
  CVE-2016-7545).
- **`keyctl`/`add_key`/`request_key`** — the kernel keyring isn't
  namespaced.
- **`ptrace`** — on kernels before 4.8, a traced process's syscalls
  aren't re-checked by seccomp after the tracer intercepts them, which
  is a full filter bypass.
- **`mbind`/`migrate_pages`/`move_pages`/`set_mempolicy`** — NUMA
  controls that could be used to degrade performance for other
  processes on the host.
- **`userfaultfd`** — lets userspace handle its own page faults, which
  several real kernel exploits use to win races by pausing execution
  mid-syscall at a chosen instant.
- **`perf_event_open`** — can leak kernel addresses, weakening ASLR.

One detail worth explaining rather than glossing over:
`seccomp_attr_set(ctx, SCMP_FLTATR_CTL_NNP, 0)` tells libseccomp *not*
to automatically set `no_new_privs`, which normally guards
`SECCOMP_SET_MODE_FILTER` against unprivileged processes hijacking a
later setuid `execve()`. This is safe here specifically because of the
capability-set nuance above: at the point `syscalls()` runs, this
process still holds `CAP_SYS_ADMIN` in its own effective set (only the
bounding set was touched), which independently satisfies the kernel's
requirement for loading a seccomp filter without `no_new_privs` — the
same reasoning the original tutorial documents. Leaving `no_new_privs`
unset is also *why* `ping`'s setuid-equivalent (file capabilities, in
practice) still works for whoever ends up running inside the container.

### 5. cgroup v2 — resource limits

`resources()` runs in the **parent**, before `clone()`, against the
unified (`cgroup2`) hierarchy: it delegates the `memory`, `pids`, `cpu`,
and `io` controllers via `cgroup.subtree_control`, creates
`/sys/fs/cgroup/<container-hostname>/`, and writes:

- `memory.max = 1073741824` (1GB)
- `pids.max = 64`
- `cpu.max = 25000 100000` (a hard cap at 25% of one CPU, not just a
  proportional share — deliberately a ceiling, not a "gets more if the
  system's idle" weight, matching the containment goal)
- `io.weight = 50` (best-effort only; not all backing filesystems
  support I/O control, so this one's allowed to fail without aborting)

The parent joins that cgroup itself (writing its own pid to
`cgroup.procs`) *before* `clone()` runs, so that `CLONE_NEWCGROUP` makes
it the child's own cgroup root. One thing worth being precise about
rather than glossing over: because the parent joins first, `pids.max=64`
counts the parent process and its short-lived `ip` helper forks too, not
just the containerized workload — harmless given the generous headroom,
but the limit isn't scoped as narrowly as "the container's own process
tree" alone.

## Networking: bridge, veth, and NAT

This is the part the original tutorial explicitly leaves unimplemented
("The canonical way to do this from C is the rtnetlink interface; it
would probably be easier to use `ip link ...`" — which is exactly what
this does).

**Host side (`setup-net.sh`, idempotent, run before every container
launch):**
1. Creates `br0`, a Linux bridge (virtual switch), and gives it
   `10.200.1.1/24` — this becomes every container's gateway.
2. Creates a veth pair — `veth-host`/`veth-cont`, a virtual ethernet
   cable with a plug at each end — and attaches `veth-host` to the
   bridge, the same way you'd plug a cable into a physical switch port.
3. Enables `net.ipv4.ip_forward=1` and adds an `iptables -t nat`
   `MASQUERADE` rule for `10.200.1.0/24`, auto-detecting the host's real
   uplink interface from `ip route show default` rather than hardcoding
   one, so outbound container traffic gets NAT'd through whatever
   interface the host actually uses to reach the internet.

**Container side (`network()` in `contained.c`, before `execve()`):** the
child signals readiness over a socketpair; the parent — still in the
host's network namespace, since it never namespaces itself — moves
`veth-cont` into the child's netns by PID (`ip link set veth-cont netns
<pid>`), the one step that has to happen from the host side, because a
namespace can't reach out and claim a device it can't see. The child
then renames it to `eth0`, brings it up, assigns `10.200.1.2/24`, and
adds a default route via the bridge.

**How this fits the security model:** the container's entire network
access is mediated by exactly one link (the veth pair) into exactly one
switch (`br0`) that only the host controls. It cannot see, and has no
route to, any other interface on the host. Outbound connections get
translated through NAT; nothing NATs or forwards *inbound* connections
to the container (no port-forwarding/DNAT was implemented), so it's
reachable from the bridge subnet only, not from the host's real network.
Retaining `CAP_NET_ADMIN`/`CAP_NET_RAW` (see above) is safe under this
model precisely because "administer the network" is scoped to a
namespace containing exactly one interface the container already owns.

## The two rootfs options, and why both exist

| | `rootfs/` | `rootfs-full/` |
|---|---|---|
| Built from | a single `busybox-static` binary + symlinks | `debootstrap --variant=minbase` |
| Built by | manual one-off commands (below) | `sudo ./build-rootfs-full.sh` |
| Used for | fast, manual, interactive smoke-testing of the isolation primitives | the automated test suite, and anything needing real coreutils/`bash`/`iproute2`/`ping` |
| Why | doesn't need a full userland to prove `hostname`/`ps`/`ls /`/`id`/`mount` behave correctly | needs real binaries with real ELF interpreters and file capabilities — busybox's `ip`/`ping` applets can't stand in for testing the networking layer, which depends on `iproute2`'s actual behavior and `ping`'s actual `cap_net_raw` file capability |

Build the busybox one once:
```
mkdir -p rootfs/bin rootfs/proc rootfs/dev rootfs/tmp rootfs/etc
cp /usr/bin/busybox rootfs/bin/busybox
cd rootfs/bin && for applet in $(./busybox --list); do ln -sf busybox "$applet"; done
```

Both are gitignored — they're disposable, regenerated on demand, and
`rootfs-full/` in particular is a few thousand real Ubuntu package files
that have no business in version control.

## Build, run, test — end to end

```
# 1. build the runtime
make

# 2. build both rootfs options (once)
mkdir -p rootfs/bin rootfs/proc rootfs/dev rootfs/tmp rootfs/etc
cp /usr/bin/busybox rootfs/bin/busybox
(cd rootfs/bin && for applet in $(./busybox --list); do ln -sf busybox "$applet"; done)
sudo ./build-rootfs-full.sh
sudo chroot ./rootfs-full apt-get update
sudo chroot ./rootfs-full apt-get install -y iproute2 iputils-ping   # needed for networking checks

# 3. set up host networking - MUST be run again before every container
#    launch that needs a network (see "bugs I hit" #2 for why)
sudo ./setup-net.sh

# 4. run a container
sudo ./contained -m ./rootfs-full -u 0 -c /bin/bash

# 5. run the automated test suite
./test.sh
```

`test.sh` drives everything non-interactively (no manually-typed shell
commands) and checks, from the host side, with clear PASS/FAIL output:
PID namespace isolation (process count inside the container), UTS/
hostname isolation, mount isolation (host-only filesystem markers absent
from the container's `/`), capability dropping (`mount` inside the
container fails with the kernel's own `EPERM`), and cgroup limits read
directly from `/sys/fs/cgroup/<hostname>/` while a container is briefly
kept alive to make that possible — the container itself can't see its
own cgroup, so this has to happen from the host.

**The one thing that trips people up:** `setup-net.sh` has to run again
before *every single* container launch that needs a network, not just
once. See below for why.

## Bugs I hit (and why the fixes were correct)

### 1. Denying `setgroups` broke the uid/gid-mapping handshake

Writing to a new user namespace's `gid_map` requires first writing
`deny` to `/proc/<pid>/setgroups` — but only when the *writer* is
unprivileged in the mapping's target user namespace. I added that deny
step defensively, following the generic advice, without checking whether
it actually applied here. It didn't: `contained` is invoked via `sudo`,
so the process writing the map already has `CAP_SETGID` in the initial
namespace — the precondition the deny-step exists to satisfy was already
met. Worse, denying `setgroups` is permanent for that process, and the
child's *own* later call — `setgroups(1, &(gid_t){0})`, used to drop its
inherited supplementary groups down to just its mapped uid — started
failing with `EPERM` unconditionally, because I'd disabled the exact
syscall it needed. The fix was to remove the deny step entirely. It was
correct because the condition it exists to satisfy — an unprivileged
writer — was never true for this codebase's invocation model in the
first place; the "textbook" defensive code was solving a problem that
didn't apply, and creating a real one that did.

### 2. A veth pair is one kernel object, not two — so it's gone after every container run

I assumed `veth-host` (which never moves anywhere) would survive across
container runs, so `setup-net.sh` only checked it before deciding
whether to recreate the pair. It doesn't survive: a veth pair is a
single kernel object with two ends, and destroying *either* end destroys
the whole thing — including the end that was never explicitly touched.
Since `veth-cont` lives inside the container's network namespace, and
that namespace (and everything only reachable from it) is torn down the
instant the container's last process exits, `veth-cont` disappears on
every container exit — and takes `veth-host` down with it. The fix
checks *both* ends' existence, and if either is missing, clears away
whatever's left of the other before recreating the full pair (`ip link
add ... peer name ...` fails with "File exists" otherwise). It's correct
because it matches the kernel's actual teardown semantics instead of the
intuitive-but-wrong assumption that the host-side, never-directly-
touched end would be unaffected — which is also why `setup-net.sh` has
to run before every launch, not just once.

### 3. `ping` needing a capability it could never actually get — fixed by not needing it

`ping` uses a raw ICMP socket, gated on `CAP_NET_RAW`, and that
capability is never in this project's dropped list — so on paper it
should have worked. It didn't, and the reason is a genuinely subtle
piece of namespace semantics: the container's network namespace is
created (via the initial `clone()`) *before* its user namespace exists
(created later, via a separate `unshare()` inside `userns()` — see the
namespaces section above for why that ordering is deliberate). That
means the network namespace is *owned*, in the kernel's bookkeeping, by
the host's original user namespace — an ancestor of the new one the
container is mapped into. The kernel's capability check for raw sockets
requires the caller's *current* user namespace to be the netns's owner,
or an ancestor of it; a namespace can never gain privilege over a
resource owned by its own *parent*, only by itself or its descendants.
So "having `CAP_NET_RAW`" was never actually the blocker — the ownership
relationship was.

The tempting fix — bundle `CLONE_NEWUSER` into the same initial `clone()`
call so the netns becomes a *child* of the new user namespace instead —
would have worked, but at a real cost: right now, if a kernel or config
doesn't support unprivileged user namespaces, `userns()` just logs
"unsupported? continuing" and falls back to real root gracefully.
Folding `CLONE_NEWUSER` into the atomic initial `clone()` call means that
fallback disappears — the *entire* `clone()` fails outright instead, all
namespaces included, with no graceful path back. I didn't want to trade
that resilience away to fix `ping`.

The actual fix works *with* the ownership model instead of against it:
`net.ipv4.ping_group_range` is a per-netns sysctl, disabled by default in
a fresh namespace, that lets `ping` use an unprivileged `SOCK_DGRAM`
ICMP socket instead of a raw one — sidestepping the `CAP_NET_RAW` check
entirely rather than trying to satisfy it. Writing it needs
`CAP_NET_ADMIN` checked the identical way `CAP_NET_RAW` was, so it has
to happen at the same specific moment: inside `network()`, before
`userns()` runs, while the process's current user namespace still
legitimately *is* the netns's owner. It's correct, and not just a
workaround, because the resulting privilege is genuinely narrow: any
process inside this one already-isolated network namespace can send
ICMP echo requests — which is a no-op from a security standpoint, since
that process could already originate arbitrary TCP/UDP traffic on the
same segment regardless.

## Known limitations / what I'd harden next

Being upfront about what a closer review turned up, rather than only
listing what works:

- **`resources()`'s cgroup directory creation doesn't tolerate a stale
  leftover.** If a previous run crashed before cleanup (no signal
  handler runs `free_resources()` on `SIGINT`/`SIGTERM` today) and later
  picks the same hostname again, `mkdir` fails with `EEXIST` and aborts
  the whole launch with a confusing error instead of just reusing or
  clearing the old directory.
- **`run_ip()`'s failure messages only print the second argument**
  (`argv[1]`, e.g. `"link"`), which is shared by several distinct
  operations (rename, bring-up, netns move) — good enough to notice
  something failed, not precise enough to tell which command did
  without re-reading the source.
- **cgroup limits are counted at the process-tree level, not just the
  container's.** Because the parent joins the cgroup before `clone()`,
  `pids.max=64` also counts the parent and its `ip` helper forks — never
  close to the limit in practice, but worth stating precisely rather
  than implying the ceiling applies only to the containerized workload.
- **No inbound port-forwarding.** The NAT is outbound-only by design (see
  the networking section), which is a real capability gap if this were
  ever meant to run something like a web server reachable from outside.
