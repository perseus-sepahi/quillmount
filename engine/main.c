/*
 * quillmount - read/write NTFS for macOS without a kernel extension.
 *
 * Copyright (c) 2026 Perseus Sepahi
 * Licensed under the GNU GPL v2 or later (links against libntfs-3g).
 *
 * `quillmount mount` opens an NTFS volume with libntfs-3g, serves it over NFSv3
 * on a private Unix domain socket and asks the macOS NFS client to mount it.
 * Root is only needed to open a physical disk; it is given up before any
 * on-disk structure is parsed.
 */
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <libgen.h>
#include <pwd.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "nfs3.h"
#include "qvol.h"
#include "quillmount.h"

extern char **environ;

static volatile sig_atomic_t g_signal;

static void on_signal(int sig)
{
	g_signal = sig;
}

void q_log(const char *fmt, ...)
{
	va_list ap;
	char ts[32];
	time_t now = time(NULL);
	struct tm tm;

	localtime_r(&now, &tm);
	strftime(ts, sizeof(ts), "%H:%M:%S", &tm);
	fprintf(stderr, "quillmount[%d] %s ", (int)getpid(), ts);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

int q_run(char *const argv[], int quiet, int timeout_s)
{
	pid_t pid;
	int status, waited_ms = 0;
	posix_spawn_file_actions_t fa;

	posix_spawn_file_actions_init(&fa);
	if (quiet) {
		posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
		posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
	}
	if (posix_spawn(&pid, argv[0], &fa, NULL, argv, environ)) {
		posix_spawn_file_actions_destroy(&fa);
		return -1;
	}
	posix_spawn_file_actions_destroy(&fa);
	/* Never wait forever on a helper: a stuck child must not wedge a volume. */
	for (;;) {
		pid_t r = waitpid(pid, &status, WNOHANG);

		if (r == pid)
			return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
		if (r < 0 && errno != EINTR)
			return -1;
		if (g_signal || waited_ms >= timeout_s * 1000) {
			kill(pid, SIGKILL);
			waitpid(pid, &status, 0);
			return -1;
		}
		usleep(20 * 1000);
		waited_ms += 20;
	}
}

/* "/dev/disk4s1" or "/dev/rdisk4s1" or "disk4s1" -> "disk4s1"; NULL for a plain file. */
static const char *bsd_name(const char *device, char *buf, size_t len)
{
	const char *p = device;

	if (!strncmp(p, "/dev/", 5))
		p += 5;
	else if (strchr(p, '/'))
		return NULL;
	if (*p == 'r')
		p++;
	if (strncmp(p, "disk", 4))
		return NULL;
	snprintf(buf, len, "%s", p);
	return buf;
}

/* Is something mounted from this device node? Copies the mount point if so. */
static int mounted_from(const char *devnode, char *where, size_t len)
{
	struct statfs *mnt;
	int i, n = getmntinfo(&mnt, MNT_NOWAIT);

	for (i = 0; i < n; i++)
		if (!strcmp(mnt[i].f_mntfromname, devnode)) {
			snprintf(where, len, "%s", mnt[i].f_mntonname);
			return 1;
		}
	return 0;
}

/*
 * Is our NFS mount still there? It is recognised by its source string, which
 * embeds the unique socket path, and never by comparing mount point paths:
 * the kernel reports those canonicalised (/private/var/..., no "//").
 */
static int mount_present(const char *from, char *where, size_t len)
{
	struct statfs *mnt;
	int i, n = getmntinfo(&mnt, MNT_NOWAIT);

	for (i = 0; i < n; i++)
		if (!strcmp(mnt[i].f_fstypename, "nfs") && !strcmp(mnt[i].f_mntfromname, from)) {
			if (where)
				snprintf(where, len, "%s", mnt[i].f_mntonname);
			return 1;
		}
	return n <= 0; /* cannot tell: assume it is still mounted */
}

static void sanitize_label(const char *label, char *out, size_t len)
{
	size_t i = 0;

	for (; *label && i + 1 < len; label++)
		out[i++] = (*label == '/' || *label == ':' || (unsigned char)*label < 0x20) ? '_' : *label;
	out[i] = 0;
	if (!i || !strcmp(out, ".") || !strcmp(out, ".."))
		snprintf(out, len, "Untitled");
}

/* Pick and create the mount point. Returns 0 on success. */
static int make_mountpoint(const char *wanted, const char *label, uid_t uid, gid_t gid,
		char *out, size_t len, int *created)
{
	char name[256];
	struct stat st;
	int n;

	*created = 0;
	if (wanted) {
		snprintf(out, len, "%s", wanted);
		if (stat(out, &st)) {
			if (mkdir(out, 0755))
				return -1;
			*created = 1;
		}
	} else {
		sanitize_label(label, name, sizeof(name));
		for (n = 0; n < 100; n++) {
			if (n)
				snprintf(out, len, "/Volumes/%s %d", name, n);
			else
				snprintf(out, len, "/Volumes/%s", name);
			if (!mkdir(out, 0755)) {
				*created = 1;
				break;
			}
			if (errno != EEXIST)
				return -1;
			/* A stale empty directory left by a crash can be reused. */
			if (!stat(out, &st) && S_ISDIR(st.st_mode) && !rmdir(out) && !mkdir(out, 0755)) {
				*created = 1;
				break;
			}
		}
		if (!*created) {
			errno = EEXIST;
			return -1;
		}
	}
	if (*created && geteuid() == 0 && chown(out, uid, gid))
		return -1;
	return 0;
}

static int drop_privileges(uid_t uid, gid_t gid)
{
	struct passwd *pw;

	if (geteuid() != 0 || uid == 0)
		return 0;
	pw = getpwuid(uid);
	if (pw && initgroups(pw->pw_name, gid))
		return -1;
	if (setgid(gid) || setuid(uid))
		return -1;
	/* Must be irreversible. */
	if (setuid(0) == 0)
		return -1;
	if (pw && pw->pw_dir)
		setenv("HOME", pw->pw_dir, 1);
	return 0;
}

struct mount_args {
	const char *device, *mountpoint;
	int foreground, readonly, verbose, use_tcp, fd, status_fd;
	uid_t uid;
	gid_t gid;
};

static void report(int fd, const char *fmt, ...)
{
	va_list ap;
	char buf[1024];

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (fd >= 0) {
		(void)!write(fd, buf, strlen(buf));
		(void)!write(fd, "\n", 1);
	}
}

/* The body of a mount: returns the process exit code. */
static int do_mount(struct mount_args *a)
{
	char bsd[64], devnode[80], rawnode[80], where[MAXPATHLEN], mnt[MAXPATHLEN];
	char err[256], sockdir[MAXPATHLEN], sockpath[MAXPATHLEN], from[300], opts[600];
	char label[256];
	const char *open_path = a->device;
	qvol_opts vo = { .fd = a->fd, .readonly = a->readonly };
	nfs_config cfg;
	nfs_server *srv;
	qvol *vol;
	int created = 0, port = 0, rc, fd = a->fd, idle = 0, have_mnt = 0, gone = 0;
	int is_disk = bsd_name(a->device, bsd, sizeof(bsd)) != NULL;

	if (is_disk) {
		snprintf(devnode, sizeof(devnode), "/dev/%s", bsd);
		snprintf(rawnode, sizeof(rawnode), "/dev/r%s", bsd);
		open_path = rawnode;
		/*
		 * Prove that the device can be opened before touching anybody
		 * else's mount of it: never unmount what we cannot serve.
		 */
		rc = open(rawnode, O_RDONLY | O_CLOEXEC);
		if (rc < 0) {
			report(a->status_fd, "ERR cannot open %s: %s%s", rawnode, strerror(errno),
				errno == EACCES ? " (administrator rights are needed for physical disks)" : "");
			return 4;
		}
		close(rc);
		if (mounted_from(devnode, where, sizeof(where))) {
			/* Mounted read-only by macOS (or by another driver): take over. */
			q_log("unmounting the existing mount at %s", where);
			rc = q_da_unmount(bsd, 30);
			if (rc) {
				report(a->status_fd, rc == -2 ? "ERR timed out unmounting %s"
					: "ERR cannot unmount %s: files on it are in use", where);
				return 3;
			}
		}
	}
	/*
	 * Open the device while still privileged, then drop to the user before
	 * a single byte of the volume is interpreted.
	 */
	if (fd < 0 && is_disk) {
		fd = open(open_path, a->readonly ? O_RDONLY : O_RDWR);
		if (fd < 0 && !a->readonly && (errno == EROFS || errno == EACCES || errno == EPERM))
			fd = open(open_path, O_RDONLY);
		if (fd < 0) {
			report(a->status_fd, "ERR cannot open %s: %s%s", open_path, strerror(errno),
				errno == EACCES ? " (administrator rights are needed for physical disks)" : "");
			return 4;
		}
		vo.fd = fd;
	}

	/*
	 * Creating a directory in /Volumes needs root, and its name needs the
	 * volume label, so a privileged run peeks at the label read-only first.
	 */
	if (a->mountpoint) {
		if (make_mountpoint(a->mountpoint, NULL, a->uid, a->gid, mnt, sizeof(mnt), &created)) {
			report(a->status_fd, "ERR cannot use mount point %s: %s", a->mountpoint, strerror(errno));
			return 6;
		}
		have_mnt = 1;
	} else if (geteuid() == 0) {
		qvol_opts peek = vo;

		peek.readonly = 1;
		vol = qvol_open(open_path, &peek, err, sizeof(err));
		if (!vol) {
			report(a->status_fd, "ERR %s", err);
			return 5;
		}
		snprintf(label, sizeof(label), "%s", qvol_label(vol));
		qvol_close(vol);
		if (make_mountpoint(NULL, label, a->uid, a->gid, mnt, sizeof(mnt), &created)) {
			report(a->status_fd, "ERR cannot create a mount point: %s", strerror(errno));
			return 6;
		}
		have_mnt = 1;
	}
	if (drop_privileges(a->uid, a->gid)) {
		report(a->status_fd, "ERR cannot drop privileges: %s", strerror(errno));
		if (created)
			rmdir(mnt);
		return 7;
	}

	vo.mountpoint = have_mnt ? mnt : NULL;
	vol = qvol_open(open_path, &vo, err, sizeof(err));
	if (!vol) {
		report(a->status_fd, "ERR %s", err);
		if (created)
			rmdir(mnt);
		return 5;
	}
	if (!have_mnt) {
		if (make_mountpoint(NULL, qvol_label(vol), a->uid, a->gid, mnt, sizeof(mnt), &created)) {
			report(a->status_fd, "ERR cannot create /Volumes/%s (%s); pass a mount point "
				"or run with sudo", qvol_label(vol), strerror(errno));
			qvol_close(vol);
			return 6;
		}
		qvol_set_mountpoint(vol, mnt);
	}
	if (qvol_ro_reason(vol))
		q_log("mounting read-only: %s", qvol_ro_reason(vol));

	memset(&cfg, 0, sizeof(cfg));
	cfg.vol = vol;
	cfg.uid = geteuid() ? geteuid() : a->uid;
	cfg.gid = geteuid() ? getegid() : a->gid;
	cfg.verbose = a->verbose;

	sanitize_label(qvol_label(vol), label, sizeof(label));
	if (a->use_tcp) {
		srv = nfs_server_start(&cfg, NULL, &port);
		snprintf(from, sizeof(from), "localhost:/%s", label);
		snprintf(opts, sizeof(opts), "port=%d,mountport=%d,tcp", port, port);
	} else {
		/* A 0700 directory in the per-user temp area keeps other users away. */
		size_t n = confstr(_CS_DARWIN_USER_TEMP_DIR, sockdir, sizeof(sockdir));

		if (!n || n > sizeof(sockdir) || strlen(sockdir) > 70)
			snprintf(sockdir, sizeof(sockdir), "/tmp/");
		if (is_disk)
			snprintf(sockpath, sizeof(sockpath), "%s" QUILLMOUNT_SOCK_PREFIX "%s.sock", sockdir, bsd);
		else
			snprintf(sockpath, sizeof(sockpath), "%s" QUILLMOUNT_SOCK_PREFIX "img%d.sock", sockdir, (int)getpid());
		srv = nfs_server_start(&cfg, sockpath, NULL);
		/* mount_nfs takes "<socket path>" as the host name of an AF_LOCAL server. */
		snprintf(from, sizeof(from), "<%s>:/%s", sockpath, label);
		snprintf(opts, sizeof(opts), "proto=ticotsord,port=%s,mountport=%s", sockpath, sockpath);
	}
	if (!srv) {
		report(a->status_fd, "ERR cannot start the NFS endpoint: %s", strerror(errno));
		qvol_close(vol);
		if (created)
			rmdir(mnt);
		return 8;
	}
	{
		size_t l = strlen(opts);
		char *argv[] = { "/sbin/mount_nfs", "-o", opts, from, mnt, NULL };

		snprintf(opts + l, sizeof(opts) - l,
			",vers=3,noresvport,locallocks,nfc,nosuid,nodev,noatime,"
			"soft,intr,timeo=600,retrans=4,deadtimeout=120,"
			"rsize=1048576,wsize=1048576,dsize=65536,readahead=16%s",
			qvol_readonly(vol) ? ",ro" : "");
		rc = q_run(argv, 0, 90);
	}
	if (rc) {
		report(a->status_fd, "ERR mount_nfs failed with status %d", rc);
		nfs_server_stop(srv);
		qvol_close(vol);
		if (created)
			rmdir(mnt);
		return 9;
	}
	/* From here on use the kernel's spelling of the mount point. */
	mount_present(from, mnt, sizeof(mnt));
	q_log("%s mounted on %s (%s)", a->device, mnt, qvol_readonly(vol) ? "read-only" : "read-write");
	report(a->status_fd, "OK %s\t%s\t%s", mnt, qvol_readonly(vol) ? "ro" : "rw",
		qvol_ro_reason(vol) ? qvol_ro_reason(vol) : "");
	if (a->status_fd >= 0) {
		close(a->status_fd);
		a->status_fd = -1;
	}

	/* Serve until the volume is unmounted or we are told to stop. */
	for (;;) {
		usleep(250 * 1000);
		if (g_signal) {
			q_log("signal %d: unmounting %s", (int)g_signal, mnt);
			if (unmount(mnt, 0) && errno != EINVAL && errno != ENOENT) {
				q_log("volume busy, forcing the unmount");
				unmount(mnt, MNT_FORCE);
			}
			break;
		}
		if (nfs_server_was_unmounted(srv))
			break;
		/* A forced unmount sends no UMNT, so the mount table is polled as well. */
		if (++idle % 4 == 0 && !mount_present(from, NULL, 0)) {
			if (++gone >= 2)
				break;
		} else if (idle % 4 == 0) {
			gone = 0;
		}
	}
	nfs_server_stop(srv);
	rc = qvol_close(vol);
	if (rc)
		q_log("warning: closing the volume reported: %s", strerror(rc));
	if (created)
		rmdir(mnt);
	q_log("%s released cleanly", a->device);
	return rc ? 10 : 0;
}

/*
 * Opens the background log in /tmp, which anyone can write to. This runs as
 * root, so it must not follow a symlink planted at that path, must not adopt
 * a file someone else made (or a hard link to one), and only hands ownership
 * to the user for a file it has just created itself. Returns -1 when no safe
 * log is available.
 */
static int open_log(const char *path, uid_t uid, gid_t gid)
{
	const int base = O_WRONLY | O_APPEND | O_NOFOLLOW | O_CLOEXEC;
	struct stat st;
	int fd = open(path, base | O_CREAT | O_EXCL, 0600);

	if (fd >= 0) {
		if (geteuid() == 0 && fchown(fd, uid, gid)) {
			close(fd);
			unlink(path);
			return -1;
		}
		return fd;
	}
	if (errno != EEXIST)
		return -1;
	fd = open(path, base);
	if (fd < 0)
		return -1;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_uid != uid) {
		close(fd);
		return -1;
	}
	return fd;
}

static int cmd_mount(int argc, char **argv)
{
	struct mount_args a = { .fd = -1, .status_fd = -1, .uid = getuid(), .gid = getgid() };
	int i, pipefd[2];
	pid_t pid;
	const char *sudo_uid = getenv("SUDO_UID"), *sudo_gid = getenv("SUDO_GID");

	if (getuid() == 0 && sudo_uid) {
		a.uid = (uid_t)atoi(sudo_uid);
		a.gid = sudo_gid ? (gid_t)atoi(sudo_gid) : 20;
	}
	for (i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "-f"))
			a.foreground = 1;
		else if (!strcmp(argv[i], "-r"))
			a.readonly = 1;
		else if (!strcmp(argv[i], "-v"))
			a.verbose++;
		else if (!strcmp(argv[i], "--tcp"))
			a.use_tcp = 1;
		else if (!strcmp(argv[i], "--uid") && i + 1 < argc)
			a.uid = (uid_t)atoi(argv[++i]);
		else if (!strcmp(argv[i], "--gid") && i + 1 < argc)
			a.gid = (gid_t)atoi(argv[++i]);
		else if (!strcmp(argv[i], "--fd") && i + 1 < argc)
			a.fd = atoi(argv[++i]);
		else if (argv[i][0] == '-')
			return q_usage();
		else if (!a.device)
			a.device = argv[i];
		else if (!a.mountpoint)
			a.mountpoint = argv[i];
		else
			return q_usage();
	}
	if (!a.device)
		return q_usage();

	signal(SIGPIPE, SIG_IGN);
	if (a.foreground) {
		struct sigaction sa = { .sa_handler = on_signal };

		sigaction(SIGTERM, &sa, NULL);
		sigaction(SIGINT, &sa, NULL);
		sigaction(SIGHUP, &sa, NULL);
		a.status_fd = dup(1);
		return do_mount(&a);
	}
	/* Background: the parent waits for the verdict, the child keeps serving. */
	if (pipe(pipefd))
		return 1;
	pid = fork();
	if (pid < 0)
		return 1;
	if (pid == 0) {
		struct sigaction sa = { .sa_handler = on_signal };
		int logfd, have_log;
		char logpath[MAXPATHLEN];

		close(pipefd[0]);
		setsid();
		sigaction(SIGTERM, &sa, NULL);
		sigaction(SIGINT, &sa, NULL);
		sigaction(SIGHUP, &sa, NULL);
		snprintf(logpath, sizeof(logpath), "/tmp/quillmount-%d.log", (int)a.uid);
		logfd = open_log(logpath, a.uid, a.gid);
		have_log = logfd >= 0;
		if (have_log) {
			dup2(logfd, 2);
			close(logfd);
		}
		logfd = open("/dev/null", O_RDWR);
		if (logfd >= 0) {
			dup2(logfd, 0);
			dup2(logfd, 1);
			/*
			 * No usable log: do not keep the caller's stderr either, or a
			 * caller reading it to EOF (osascript) would wait for us forever.
			 */
			if (!have_log)
				dup2(logfd, 2);
			close(logfd);
		}
		a.status_fd = pipefd[1];
		fcntl(a.status_fd, F_SETFD, FD_CLOEXEC);
		_exit(do_mount(&a));
	}
	close(pipefd[1]);
	{
		char buf[1200];
		ssize_t n, total = 0;

		while ((n = read(pipefd[0], buf + total, sizeof(buf) - 1 - total)) > 0)
			total += n;
		buf[total] = 0;
		if (!strncmp(buf, "OK ", 3)) {
			fputs(buf, stdout);
			return 0;
		}
		fputs(total ? buf : "ERR the mount helper exited unexpectedly\n", stderr);
		return 2;
	}
}

static int cmd_probe(int argc, char **argv)
{
	char err[256];
	qvol_opts vo = { .fd = -1, .readonly = 1 };
	qstatfs sf;
	qvol *vol;

	if (argc != 1)
		return q_usage();
	vol = qvol_open(argv[0], &vo, err, sizeof(err));
	if (!vol) {
		fprintf(stderr, "ERR %s\n", err);
		return 2;
	}
	qv_statfs(vol, &sf);
	printf("label\t%s\nserial\t%016llx\ntotal\t%llu\nfree\t%llu\ncluster\t%u\n", qvol_label(vol),
		(unsigned long long)qvol_serial(vol), (unsigned long long)sf.total_bytes,
		(unsigned long long)sf.free_bytes, sf.cluster_size);
	qvol_close(vol);
	return 0;
}

int q_usage(void)
{
	fprintf(stderr,
		"quillmount %s - read/write NTFS for macOS, no kernel extension\n\n"
		"usage:\n"
		"  quillmount mount [-f] [-r] [-v] [--uid N --gid N] <device|image> [mountpoint]\n"
		"      -f  stay in the foreground      -r  mount read-only      -v  verbose\n"
		"  quillmount probe <device|image>        show label and sizes\n"
		"  quillmount daemon [-v]                 auto-mount NTFS volumes as they appear (root)\n"
		"  quillmount list                        list NTFS volumes and their state\n"
		"  quillmount version\n\n"
		"Physical disks need root to open; the driver drops to your user right after.\n"
		"  sudo quillmount mount /dev/disk4s1\n", QUILLMOUNT_VERSION);
	return 64;
}

int main(int argc, char **argv)
{
	if (argc < 2)
		return q_usage();
	if (!strcmp(argv[1], "mount"))
		return cmd_mount(argc - 2, argv + 2);
	if (!strcmp(argv[1], "probe"))
		return cmd_probe(argc - 2, argv + 2);
	if (!strcmp(argv[1], "daemon"))
		return q_daemon(argc - 2, argv + 2, argv[0]);
	if (!strcmp(argv[1], "list"))
		return q_list();
	if (!strcmp(argv[1], "version")) {
		printf("%s\n", QUILLMOUNT_VERSION);
		return 0;
	}
	return q_usage();
}
