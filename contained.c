/* contained.c - a minimal Linux container runtime.
 *
 * Adapted from "Linux containers in 500 lines of code" for modern
 * kernels (cgroup v2 unified hierarchy, no kernel-version pin).
 *
 * Build: make
 * Run:   sudo ./contained -m <rootfs-dir> -u <uid> -c <cmd> [args...]
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <sched.h>
#include <seccomp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/capability.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <linux/capability.h>
#include <linux/limits.h>

struct child_config {
	int argc;
	uid_t uid;
	int fd;
	char *hostname;
	char **argv;
	char *mount_dir;
};

int choose_hostname(char *buff, size_t len)
{
	static const char *suits[] = { "swords", "wands", "pentacles", "cups" };
	static const char *minor[] = {
		"ace", "two", "three", "four", "five", "six", "seven", "eight",
		"nine", "ten", "page", "knight", "queen", "king"
	};
	static const char *major[] = {
		"fool", "magician", "high-priestess", "empress", "emperor",
		"hierophant", "lovers", "chariot", "strength", "hermit",
		"wheel", "justice", "hanged-man", "death", "temperance",
		"devil", "tower", "star", "moon", "sun", "judgment", "world"
	};
	struct timespec now = {0};
	clock_gettime(CLOCK_MONOTONIC, &now);
	size_t ix = now.tv_nsec % 78;
	if (ix < sizeof(major) / sizeof(*major)) {
		snprintf(buff, len, "%05lx-%s", now.tv_sec, major[ix]);
	} else {
		ix -= sizeof(major) / sizeof(*major);
		snprintf(buff, len,
			 "%05lxc-%s-of-%s",
			 now.tv_sec,
			 minor[ix % (sizeof(minor) / sizeof(*minor))],
			 suits[ix / (sizeof(minor) / sizeof(*minor))]);
	}
	return 0;
}

/* glibc has no pivot_root() wrapper. */
int pivot_root(const char *new_root, const char *put_old)
{
	return syscall(SYS_pivot_root, new_root, put_old);
}

int mounts(struct child_config *config)
{
	fprintf(stderr, "=> remounting everything with MS_PRIVATE...");
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) {
		fprintf(stderr, "failed! %m\n");
		return -1;
	}
	fprintf(stderr, "remounted.\n");

	fprintf(stderr, "=> making a temp directory and a bind mount there...");
	char mount_dir[] = "/tmp/tmp.XXXXXX";
	if (!mkdtemp(mount_dir)) {
		fprintf(stderr, "failed making a directory!\n");
		return -1;
	}

	if (mount(config->mount_dir, mount_dir, NULL, MS_BIND | MS_PRIVATE, NULL)) {
		fprintf(stderr, "bind mount failed!\n");
		return -1;
	}

	char inner_mount_dir[] = "/tmp/tmp.XXXXXX/oldroot.XXXXXX";
	memcpy(inner_mount_dir, mount_dir, sizeof(mount_dir) - 1);
	if (!mkdtemp(inner_mount_dir)) {
		fprintf(stderr, "failed making the inner directory!\n");
		return -1;
	}
	fprintf(stderr, "done.\n");

	fprintf(stderr, "=> pivoting root...");
	if (pivot_root(mount_dir, inner_mount_dir)) {
		fprintf(stderr, "failed! %m\n");
		return -1;
	}
	fprintf(stderr, "done.\n");

	char *old_root_dir = basename(inner_mount_dir);
	char old_root[sizeof(inner_mount_dir) + 1] = { "/" };
	strcpy(&old_root[1], old_root_dir);

	fprintf(stderr, "=> unmounting %s...", old_root);
	if (chdir("/")) {
		fprintf(stderr, "chdir failed! %m\n");
		return -1;
	}
	if (umount2(old_root, MNT_DETACH)) {
		fprintf(stderr, "umount failed! %m\n");
		return -1;
	}
	if (rmdir(old_root)) {
		fprintf(stderr, "rmdir failed! %m\n");
		return -1;
	}
	fprintf(stderr, "done.\n");

	/* Mount our own /proc now, while CAP_SYS_ADMIN is still held: once
	   capabilities() drops it, the contained process can never mount
	   anything itself. Since this runs after clone()'s CLONE_NEWPID
	   took effect, this /proc reflects the container's own pid
	   namespace (pid 1 == the contained process). */
	fprintf(stderr, "=> mounting /proc...");
	if (mount("proc", "/proc", "proc", MS_NOEXEC | MS_NOSUID | MS_NODEV, NULL)) {
		fprintf(stderr, "failed! %m\n");
		return -1;
	}
	fprintf(stderr, "done.\n");
	return 0;
}

int capabilities()
{
	fprintf(stderr, "=> dropping capabilities...");
	int drop_caps[] = {
		CAP_AUDIT_CONTROL,
		CAP_AUDIT_READ,
		CAP_AUDIT_WRITE,
		CAP_BLOCK_SUSPEND,
		CAP_DAC_READ_SEARCH,
		CAP_FSETID,
		CAP_IPC_LOCK,
		CAP_MAC_ADMIN,
		CAP_MAC_OVERRIDE,
		CAP_MKNOD,
		CAP_SETFCAP,
		CAP_SYSLOG,
		CAP_SYS_ADMIN,
		CAP_SYS_BOOT,
		CAP_SYS_MODULE,
		CAP_SYS_NICE,
		CAP_SYS_RAWIO,
		CAP_SYS_RESOURCE,
		CAP_SYS_TIME,
		CAP_WAKE_ALARM
	};
	size_t num_caps = sizeof(drop_caps) / sizeof(*drop_caps);
	fprintf(stderr, "bounding...");
	for (size_t i = 0; i < num_caps; i++) {
		if (prctl(PR_CAPBSET_DROP, drop_caps[i], 0, 0, 0)) {
			fprintf(stderr, "prctl failed: %m\n");
			return 1;
		}
	}
	fprintf(stderr, "inheritable...");
	cap_t caps = NULL;
	if (!(caps = cap_get_proc())
	    || cap_set_flag(caps, CAP_INHERITABLE, num_caps, drop_caps, CAP_CLEAR)
	    || cap_set_proc(caps)) {
		fprintf(stderr, "failed: %m\n");
		if (caps) cap_free(caps);
		return 1;
	}
	cap_free(caps);
	fprintf(stderr, "done.\n");
	return 0;
}

#define SCMP_FAIL SCMP_ACT_ERRNO(EPERM)

int syscalls()
{
	scmp_filter_ctx ctx = NULL;
	fprintf(stderr, "=> filtering syscalls...");
	if (!(ctx = seccomp_init(SCMP_ACT_ALLOW))
	    || seccomp_rule_add(ctx, SCMP_FAIL, SCMP_SYS(chmod), 1,
				SCMP_A1(SCMP_CMP_MASKED_EQ, S_ISUID, S_ISUID))
	    || seccomp_rule_add(ctx, SCMP_FAIL, SCMP_SYS(chmod), 1,
				SCMP_A1(SCMP_CMP_MASKED_EQ, S_ISGID, S_ISGID))
	    || seccomp_rule_add(ctx, SCMP_FAIL, SCMP_SYS(fchmod), 1,
				SCMP_A1(SCMP_CMP_MASKED_EQ, S_ISUID, S_ISUID))
	    || seccomp_rule_add(ctx, SCMP_FAIL, SCMP_SYS(fchmod), 1,
				SCMP_A1(SCMP_CMP_MASKED_EQ, S_ISGID, S_ISGID))
	    || seccomp_rule_add(ctx, SCMP_FAIL, SCMP_SYS(fchmodat), 1,
				SCMP_A2(SCMP_CMP_MASKED_EQ, S_ISUID, S_ISUID))
	    || seccomp_rule_add(ctx, SCMP_FAIL, SCMP_SYS(fchmodat), 1,
				SCMP_A2(SCMP_CMP_MASKED_EQ, S_ISGID, S_ISGID))
	    || seccomp_rule_add(ctx, SCMP_FAIL, SCMP_SYS(unshare), 1,
				SCMP_A0(SCMP_CMP_MASKED_EQ, CLONE_NEWUSER, CLONE_NEWUSER))
	    || seccomp_rule_add(ctx, SCMP_FAIL, SCMP_SYS(clone), 1,
				SCMP_A0(SCMP_CMP_MASKED_EQ, CLONE_NEWUSER, CLONE_NEWUSER))
	    || seccomp_rule_add(ctx, SCMP_FAIL, SCMP_SYS(ioctl), 1,
				SCMP_A1(SCMP_CMP_MASKED_EQ, TIOCSTI, TIOCSTI))
	    || seccomp_rule_add(ctx, SCMP_FAIL, SCMP_SYS(keyctl), 0)
	    || seccomp_rule_add(ctx, SCMP_FAIL, SCMP_SYS(add_key), 0)
	    || seccomp_rule_add(ctx, SCMP_FAIL, SCMP_SYS(request_key), 0)
	    || seccomp_rule_add(ctx, SCMP_FAIL, SCMP_SYS(ptrace), 0)
	    || seccomp_rule_add(ctx, SCMP_FAIL, SCMP_SYS(mbind), 0)
	    || seccomp_rule_add(ctx, SCMP_FAIL, SCMP_SYS(migrate_pages), 0)
	    || seccomp_rule_add(ctx, SCMP_FAIL, SCMP_SYS(move_pages), 0)
	    || seccomp_rule_add(ctx, SCMP_FAIL, SCMP_SYS(set_mempolicy), 0)
	    || seccomp_rule_add(ctx, SCMP_FAIL, SCMP_SYS(userfaultfd), 0)
	    || seccomp_rule_add(ctx, SCMP_FAIL, SCMP_SYS(perf_event_open), 0)
	    || seccomp_attr_set(ctx, SCMP_FLTATR_CTL_NNP, 0)
	    || seccomp_load(ctx)) {
		if (ctx) seccomp_release(ctx);
		fprintf(stderr, "failed: %m\n");
		return 1;
	}
	seccomp_release(ctx);
	fprintf(stderr, "done.\n");
	return 0;
}

/* cgroup v2 unified hierarchy. */
#define CGROUP_ROOT "/sys/fs/cgroup"
#define MEMORY_MAX "1073741824"	/* 1GB */
#define PIDS_MAX "64"
#define CPU_MAX "25000 100000"		/* hard cap: 25% of one CPU */
#define IO_WEIGHT "50"			/* below the default of 100 */
#define FD_COUNT 64

struct cgrp_setting {
	const char *name;
	const char *value;
	int required;
};

static struct cgrp_setting cgrp_settings[] = {
	{ "memory.max", MEMORY_MAX, 1 },
	{ "pids.max", PIDS_MAX, 1 },
	{ "cpu.max", CPU_MAX, 1 },
	{ "io.weight", IO_WEIGHT, 0 },
};

static int cgroup_write(const char *path, const char *value)
{
	int fd = open(path, O_WRONLY);
	if (fd == -1) return -1;
	ssize_t len = strlen(value);
	int ret = write(fd, value, len) == len ? 0 : -1;
	close(fd);
	return ret;
}

/* Delegate a controller from the root cgroup so our child cgroup can use it.
   Controllers not supported by the backing storage (e.g. io on some virtual
   filesystems) are allowed to fail; they're marked non-required below. */
static void cgroup_enable_controller(const char *name)
{
	char value[32] = {0};
	snprintf(value, sizeof(value), "+%s", name);
	cgroup_write(CGROUP_ROOT "/cgroup.subtree_control", value);
}

int resources(struct child_config *config)
{
	fprintf(stderr, "=> setting cgroups...");

	cgroup_enable_controller("memory");
	cgroup_enable_controller("pids");
	cgroup_enable_controller("cpu");
	cgroup_enable_controller("io");

	char dir[PATH_MAX] = {0};
	if (snprintf(dir, sizeof(dir), "%s/%s", CGROUP_ROOT, config->hostname) < 0) {
		return -1;
	}
	if (mkdir(dir, S_IRUSR | S_IWUSR | S_IXUSR)) {
		fprintf(stderr, "mkdir %s failed: %m\n", dir);
		return -1;
	}

	for (size_t i = 0; i < sizeof(cgrp_settings) / sizeof(*cgrp_settings); i++) {
		struct cgrp_setting *setting = &cgrp_settings[i];
		char path[PATH_MAX] = {0};
		if (snprintf(path, sizeof(path), "%s/%s", dir, setting->name) < 0) {
			return -1;
		}
		fprintf(stderr, "%s...", setting->name);
		if (cgroup_write(path, setting->value) && setting->required) {
			fprintf(stderr, "writing to %s failed: %m\n", path);
			return -1;
		}
	}

	char procs_path[PATH_MAX] = {0};
	if (snprintf(procs_path, sizeof(procs_path), "%s/cgroup.procs", dir) < 0
	    || cgroup_write(procs_path, "0")) {
		fprintf(stderr, "joining cgroup failed: %m\n");
		return -1;
	}
	fprintf(stderr, "done.\n");

	fprintf(stderr, "=> setting rlimit...");
	if (setrlimit(RLIMIT_NOFILE,
		      & (struct rlimit) {
			.rlim_max = FD_COUNT,
			.rlim_cur = FD_COUNT,
		})) {
		fprintf(stderr, "failed: %m\n");
		return 1;
	}
	fprintf(stderr, "done.\n");
	return 0;
}

int free_resources(struct child_config *config)
{
	fprintf(stderr, "=> cleaning cgroups...");
	char dir[PATH_MAX] = {0};
	if (snprintf(dir, sizeof(dir), "%s/%s", CGROUP_ROOT, config->hostname) < 0) {
		return -1;
	}
	if (cgroup_write(CGROUP_ROOT "/cgroup.procs", "0")) {
		fprintf(stderr, "leaving cgroup failed: %m\n");
		return -1;
	}
	if (rmdir(dir)) {
		fprintf(stderr, "rmdir %s failed: %m\n", dir);
		return -1;
	}
	fprintf(stderr, "done.\n");
	return 0;
}

/* --- networking: move veth-cont into our netns and configure eth0 --- */

#define VETH_CONT "veth-cont"
#define CONTAINER_ETH "eth0"
#define CONTAINER_IP "10.200.1.2/24"
#define BRIDGE_IP "10.200.1.1"

static int run_ip(char *const argv[])
{
	pid_t pid = fork();
	if (pid == -1) {
		fprintf(stderr, "fork failed: %m\n");
		return -1;
	}
	if (pid == 0) {
		execvp("ip", argv);
		fprintf(stderr, "execvp ip failed: %m\n");
		_exit(127);
	}
	int status = 0;
	if (waitpid(pid, &status, 0) == -1) {
		fprintf(stderr, "waitpid failed: %m\n");
		return -1;
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		fprintf(stderr, "ip %s failed\n", argv[1] ? argv[1] : "?");
		return -1;
	}
	return 0;
}

/* Runs in the child. clone()'s CLONE_NEWNET already gave us our own,
   empty network namespace the moment it returned - but veth-cont still
   lives in the host's namespace, only setup-net.sh's bridge setup put it
   there. We can't pull it in ourselves (a namespace can't reach out and
   claim a device it can't see), so we signal readiness and wait for the
   parent - still in the host's netns - to move it in for us. This must
   run before mounts() pivots the filesystem away from the host, since it
   execs the *host's* /sbin/ip; it deliberately runs before capabilities()
   and syscalls() too, though neither would actually block it (see the
   comment on handle_child_network() below). */
int network(struct child_config *config)
{
	fprintf(stderr, "=> waiting for veth-cont to be moved into our netns...");
	int ready = 1;
	if (write(config->fd, &ready, sizeof(ready)) != sizeof(ready)) {
		fprintf(stderr, "couldn't write: %m\n");
		return -1;
	}
	int result = -1;
	if (read(config->fd, &result, sizeof(result)) != sizeof(result)) {
		fprintf(stderr, "couldn't read: %m\n");
		return -1;
	}
	if (result) {
		fprintf(stderr, "parent failed to move it in.\n");
		return -1;
	}
	fprintf(stderr, "done.\n");

	fprintf(stderr, "=> configuring %s (%s via %s)...", CONTAINER_ETH, CONTAINER_IP, BRIDGE_IP);
	if (run_ip((char *[]){ "ip", "link", "set", VETH_CONT, "name", CONTAINER_ETH, NULL })
	    || run_ip((char *[]){ "ip", "link", "set", CONTAINER_ETH, "up", NULL })
	    || run_ip((char *[]){ "ip", "addr", "add", CONTAINER_IP, "dev", CONTAINER_ETH, NULL })
	    || run_ip((char *[]){ "ip", "route", "add", "default", "via", BRIDGE_IP, NULL })) {
		fprintf(stderr, "failed.\n");
		return -1;
	}
	fprintf(stderr, "done.\n");

	/* net.ipv4.ping_group_range is per-netns and starts disabled, so it
	   has to be set from inside this netns - and it has to happen here,
	   before userns() remaps us into a nested user namespace. Writing it
	   needs CAP_NET_ADMIN checked against this netns's owning user
	   namespace, which is still true of our current (real, unmapped)
	   credentials right now; after userns() we're in a *child* user
	   namespace, which can never gain privilege over a namespace owned by
	   its own parent (the same reason raw ICMP sockets need CAP_NET_RAW
	   checked the same way). Setting this lets ping use an unprivileged
	   SOCK_DGRAM ICMP socket instead of SOCK_RAW, sidestepping that
	   entirely for every GID. */
	fprintf(stderr, "=> allowing unprivileged ping (net.ipv4.ping_group_range)...");
	int ping_range_fd = open("/proc/sys/net/ipv4/ping_group_range", O_WRONLY);
	if (ping_range_fd == -1) {
		fprintf(stderr, "failed: %m\n");
		return -1;
	}
	if (dprintf(ping_range_fd, "0 2147483647") == -1) {
		fprintf(stderr, "failed: %m\n");
		close(ping_range_fd);
		return -1;
	}
	close(ping_range_fd);
	fprintf(stderr, "done.\n");
	return 0;
}

/* Runs in the parent, which never left the host's network namespace -
   clone()'s CLONE_NEWNET only put the *child* into a new one. Moving a
   link into another netns (RTM_NEWLINK with IFLA_NET_NS_PID) requires
   CAP_NET_ADMIN in the namespace that currently holds the device, i.e.
   the host's, which the parent still fully has since it never calls
   capabilities() or syscalls() at all - those only ever run inside the
   child. */
int handle_child_network(pid_t child_pid, int fd)
{
	int ready = -1;
	if (read(fd, &ready, sizeof(ready)) != sizeof(ready)) {
		fprintf(stderr, "couldn't read from child!\n");
		return -1;
	}

	char pid_str[32] = {0};
	snprintf(pid_str, sizeof(pid_str), "%d", child_pid);

	fprintf(stderr, "=> moving %s into the container's network namespace...", VETH_CONT);
	int result = run_ip((char *[]){ "ip", "link", "set", VETH_CONT, "netns", pid_str, NULL });
	fprintf(stderr, result ? "failed.\n" : "done.\n");

	if (write(fd, &result, sizeof(result)) != sizeof(result)) {
		fprintf(stderr, "couldn't write: %m\n");
		return -1;
	}
	return result;
}

int userns(struct child_config *config)
{
	fprintf(stderr, "=> trying a user namespace...");
	int has_userns = !unshare(CLONE_NEWUSER);
	if (write(config->fd, &has_userns, sizeof(has_userns)) != sizeof(has_userns)) {
		fprintf(stderr, "couldn't write: %m\n");
		return -1;
	}
	int result = 0;
	if (read(config->fd, &result, sizeof(result)) != sizeof(result)) {
		fprintf(stderr, "couldn't read: %m\n");
		return -1;
	}
	if (result) return -1;
	if (has_userns) {
		fprintf(stderr, "done.\n");
	} else {
		fprintf(stderr, "unsupported? continuing.\n");
	}
	fprintf(stderr, "=> switching to uid %d / gid %d...", config->uid, config->uid);
	if (setgroups(1, & (gid_t) { config->uid }) ||
	    setresgid(config->uid, config->uid, config->uid) ||
	    setresuid(config->uid, config->uid, config->uid)) {
		fprintf(stderr, "%m\n");
		return -1;
	}
	fprintf(stderr, "done.\n");
	return 0;
}

#define USERNS_OFFSET 10000
#define USERNS_COUNT 2000

int handle_child_uid_map(pid_t child_pid, int fd)
{
	int has_userns = -1;
	if (read(fd, &has_userns, sizeof(has_userns)) != sizeof(has_userns)) {
		fprintf(stderr, "couldn't read from child!\n");
		return -1;
	}
	if (has_userns) {
		char path[PATH_MAX] = {0};

		for (char **file = (char *[]) { "uid_map", "gid_map", 0 }; *file; file++) {
			if (snprintf(path, sizeof(path), "/proc/%d/%s", child_pid, *file)
			    >= (int) sizeof(path)) {
				fprintf(stderr, "snprintf too big? %m\n");
				return -1;
			}
			fprintf(stderr, "writing %s...", path);
			int uid_map = open(path, O_WRONLY);
			if (uid_map == -1) {
				fprintf(stderr, "open failed: %m\n");
				return -1;
			}
			if (dprintf(uid_map, "0 %d %d\n", USERNS_OFFSET, USERNS_COUNT) == -1) {
				fprintf(stderr, "dprintf failed: %m\n");
				close(uid_map);
				return -1;
			}
			close(uid_map);
		}
	}
	if (write(fd, & (int) { 0 }, sizeof(int)) != sizeof(int)) {
		fprintf(stderr, "couldn't write: %m\n");
		return -1;
	}
	return 0;
}

int child(void *arg)
{
	struct child_config *config = arg;
	if (sethostname(config->hostname, strlen(config->hostname))
	    || network(config)
	    || mounts(config)
	    || userns(config)
	    || capabilities()
	    || syscalls()) {
		close(config->fd);
		return -1;
	}
	if (close(config->fd)) {
		fprintf(stderr, "close failed: %m\n");
		return -1;
	}
	if (execve(config->argv[0], config->argv, NULL)) {
		fprintf(stderr, "execve failed! %m.\n");
		return -1;
	}
	return 0;
}

int main (int argc, char **argv)
{
	struct child_config config = {0};
	int err = 0;
	int option = 0;
	int sockets[2] = {0};
	pid_t child_pid = 0;
	int last_optind = 0;
	while ((option = getopt(argc, argv, "c:m:u:"))) {
		switch (option) {
		case 'c':
			config.argc = argc - last_optind - 1;
			config.argv = &argv[argc - config.argc];
			goto finish_options;
		case 'm':
			config.mount_dir = optarg;
			break;
		case 'u':
			if (sscanf(optarg, "%d", &config.uid) != 1) {
				fprintf(stderr, "badly-formatted uid: %s\n", optarg);
				goto usage;
			}
			break;
		default:
			goto usage;
		}
		last_optind = optind;
	}
finish_options:
	if (!config.argc) goto usage;
	if (!config.mount_dir) goto usage;

	char hostname[256] = {0};
	if (choose_hostname(hostname, sizeof(hostname)))
		goto error;
	config.hostname = hostname;

	if (socketpair(AF_LOCAL, SOCK_SEQPACKET, 0, sockets)) {
		fprintf(stderr, "socketpair failed: %m\n");
		goto error;
	}
	if (fcntl(sockets[0], F_SETFD, FD_CLOEXEC)) {
		fprintf(stderr, "fcntl failed: %m\n");
		goto error;
	}
	config.fd = sockets[1];

	#define STACK_SIZE (1024 * 1024)

	char *stack = 0;
	if (!(stack = malloc(STACK_SIZE))) {
		fprintf(stderr, "=> malloc failed, out of memory?\n");
		goto error;
	}

	if (resources(&config)) {
		err = 1;
		goto clear_resources;
	}

	int flags = CLONE_NEWNS
		| CLONE_NEWCGROUP
		| CLONE_NEWPID
		| CLONE_NEWIPC
		| CLONE_NEWNET
		| CLONE_NEWUTS;

	if ((child_pid = clone(child, stack + STACK_SIZE, flags | SIGCHLD, &config)) == -1) {
		fprintf(stderr, "=> clone failed! %m\n");
		err = 1;
		goto clear_resources;
	}

	close(sockets[1]);
	sockets[1] = 0;
	if (handle_child_network(child_pid, sockets[0])) {
		err = 1;
		goto kill_and_finish_child;
	}
	if (handle_child_uid_map(child_pid, sockets[0])) {
		err = 1;
		goto kill_and_finish_child;
	}

	goto finish_child;
kill_and_finish_child:
	if (child_pid) kill(child_pid, SIGKILL);
finish_child:;
	int child_status = 0;
	waitpid(child_pid, &child_status, 0);
	err |= WEXITSTATUS(child_status);
clear_resources:
	free_resources(&config);
	free(stack);

	goto cleanup;
usage:
	fprintf(stderr, "Usage: %s -u -1 -m . -c /bin/sh ~\n", argv[0]);
error:
	err = 1;
cleanup:
	if (sockets[0]) close(sockets[0]);
	if (sockets[1]) close(sockets[1]);
	return err;
}
