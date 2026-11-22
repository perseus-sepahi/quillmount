/*
 * da - DiskArbitration integration: `quillmount daemon` and `quillmount list`.
 *
 * Copyright (c) 2026 Perseus Sepahi
 * Licensed under the GNU GPL v2 or later (links against libntfs-3g).
 *
 * The daemon runs as root from launchd. For every NTFS volume that appears it
 * vetoes the system's read-only mount and starts one `quillmount mount` worker,
 * which opens the device and immediately drops to the console user. Workers
 * are separate processes so that a fault while parsing one damaged volume
 * cannot take down the daemon or another volume.
 */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <CoreFoundation/CoreFoundation.h>
#include <DiskArbitration/DiskArbitration.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/storage/IOMedia.h>

#include "quillmount.h"

extern char **environ;

#define CONTROL_SOCKET "/var/run/quillmount.sock"
#define MAX_VOLS 64

struct vol_entry {
	char bsd[32];
	pid_t pid;        /* running worker, or 0 */
	int released;     /* the user unmounted it: leave it alone until it reappears */
	int failed;       /* our mount failed: let the system mount it instead */
	int readonly;
};

static struct vol_entry g_vols[MAX_VOLS];
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static DASessionRef g_session;
static const char *g_self;
static int g_verbose;

/* ---------------------------------------------------------------- helpers */

static int valid_bsd(const char *s)
{
	size_t n = strlen(s);

	if (n < 5 || n > 24 || strncmp(s, "disk", 4) || !isdigit((unsigned char)s[4]))
		return 0;
	for (s += 4; *s; s++)
		if (!isdigit((unsigned char)*s) && *s != 's')
			return 0;
	return 1;
}

/* 1 = NTFS boot sector, 0 = something else, -1 = cannot read the device. */
static int boot_sector_is_ntfs(const char *bsd)
{
	char path[64];
	unsigned char *buf = NULL;
	int fd, res = -1;

	snprintf(path, sizeof(path), "/dev/r%s", bsd);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	if (!posix_memalign((void **)&buf, 4096, 4096)) {
		if (pread(fd, buf, 4096, 0) >= 512)
			res = !memcmp(buf + 3, "NTFS    ", 8) && buf[510] == 0x55 && buf[511] == 0xAA;
		free(buf);
	}
	close(fd);
	return res;
}

static int cf_to_cstr(CFTypeRef v, char *out, size_t len)
{
	out[0] = 0;
	if (!v)
		return 0;
	if (CFGetTypeID(v) == CFStringGetTypeID())
		return CFStringGetCString(v, out, (CFIndex)len, kCFStringEncodingUTF8);
	if (CFGetTypeID(v) == CFURLGetTypeID())
		return CFURLGetFileSystemRepresentation(v, true, (UInt8 *)out, (CFIndex)len);
	return 0;
}

/*
 * For listing only. An unprivileged process never opens device nodes here:
 * it could not read physical disks anyway, and the attempt makes macOS show
 * a blocking "access removable volumes" privacy prompt for a GUI app.
 */
static int disk_is_ntfs(DADiskRef disk, const char *bsd)
{
	int r = geteuid() == 0 ? boot_sector_is_ntfs(bsd) : -1;
	char kind[64];
	CFDictionaryRef desc;
	size_t i;

	if (r >= 0)
		return r;
	/* Trust what the system's probe said ("ntfs", "ufsd_NTFS", ...). */
	desc = DADiskCopyDescription(disk);
	if (!desc)
		return 0;
	cf_to_cstr(CFDictionaryGetValue(desc, kDADiskDescriptionVolumeKindKey), kind, sizeof(kind));
	CFRelease(desc);
	for (i = 0; kind[i]; i++)
		kind[i] = (char)tolower((unsigned char)kind[i]);
	return strstr(kind, "ntfs") != NULL;
}

/* Finds our NFS mount for a device by the socket name in its source string. */
static int our_mount_for(const char *bsd, char *where, size_t len, int *readonly)
{
	struct statfs *mnt;
	char needle[64];
	int i, n = getmntinfo(&mnt, MNT_NOWAIT);

	snprintf(needle, sizeof(needle), "/" QUILLMOUNT_SOCK_PREFIX "%s.sock>", bsd);
	for (i = 0; i < n; i++)
		if (!strcmp(mnt[i].f_fstypename, "nfs") && strstr(mnt[i].f_mntfromname, needle)) {
			if (where)
				snprintf(where, len, "%s", mnt[i].f_mntonname);
			if (readonly)
				*readonly = (mnt[i].f_flags & MNT_RDONLY) != 0;
			return 1;
		}
	return 0;
}

static uid_t console_user(gid_t *gid)
{
	struct stat st;

	if (stat("/dev/console", &st))
		return 0;
	*gid = 20; /* staff */
	return st.st_uid;
}

/* ---------------------------------------------------------------- unmount */

struct unmount_ctx {
	int done, status;
};

static void unmount_done(DADiskRef disk, DADissenterRef dissenter, void *context)
{
	struct unmount_ctx *u = context;

	(void)disk;
	u->status = dissenter ? (int)DADissenterGetStatus(dissenter) : 0;
	u->done = 1;
	CFRunLoopStop(CFRunLoopGetCurrent());
}

/* Cleanly unmount whatever the system mounted from this device. 0 on success. */
int q_da_unmount(const char *bsd, double timeout)
{
	DASessionRef session = DASessionCreate(kCFAllocatorDefault);
	struct unmount_ctx u = { 0, -1 };
	char dev[64];
	DADiskRef disk;
	CFAbsoluteTime deadline = CFAbsoluteTimeGetCurrent() + timeout;

	if (!session)
		return -1;
	snprintf(dev, sizeof(dev), "/dev/%s", bsd);
	disk = DADiskCreateFromBSDName(kCFAllocatorDefault, session, dev);
	if (!disk) {
		CFRelease(session);
		return -1;
	}
	DASessionScheduleWithRunLoop(session, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
	DADiskUnmount(disk, kDADiskUnmountOptionDefault, unmount_done, &u);
	while (!u.done && CFAbsoluteTimeGetCurrent() < deadline)
		CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.25, true);
	DASessionUnscheduleFromRunLoop(session, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
	CFRelease(disk);
	CFRelease(session);
	return u.done ? u.status : -2;
}

/* ------------------------------------------------------------------- list */

int q_list(void)
{
	DASessionRef session = DASessionCreate(kCFAllocatorDefault);
	io_iterator_t it;
	io_object_t media;
	int found = 0;

	if (!session || IOServiceGetMatchingServices(kIOMainPortDefault,
			IOServiceMatching(kIOMediaClass), &it) != KERN_SUCCESS)
		return 1;
	while ((media = IOIteratorNext(it))) {
		DADiskRef disk = DADiskCreateFromIOMedia(kCFAllocatorDefault, session, media);
		CFDictionaryRef desc = disk ? DADiskCopyDescription(disk) : NULL;
		const char *bsd = disk ? DADiskGetBSDName(disk) : NULL;

		if (desc && bsd && disk_is_ntfs(disk, bsd)) {
			char label[256], path[1024], where[1024];
			long long size = 0;
			int ro = 0;
			CFNumberRef num = CFDictionaryGetValue(desc, kDADiskDescriptionMediaSizeKey);

			if (num)
				CFNumberGetValue(num, kCFNumberLongLongType, &size);
			cf_to_cstr(CFDictionaryGetValue(desc, kDADiskDescriptionVolumeNameKey), label, sizeof(label));
			cf_to_cstr(CFDictionaryGetValue(desc, kDADiskDescriptionVolumePathKey), path, sizeof(path));
			/* device, label, bytes, state, mount point */
			if (our_mount_for(bsd, where, sizeof(where), &ro))
				printf("%s\t%s\t%lld\t%s\t%s\n", bsd, label, size, ro ? "mounted-ro" : "mounted-rw", where);
			else if (path[0])
				printf("%s\t%s\t%lld\tsystem\t%s\n", bsd, label, size, path);
			else
				printf("%s\t%s\t%lld\tunmounted\t\n", bsd, label, size);
			found++;
		}
		if (desc)
			CFRelease(desc);
		if (disk)
			CFRelease(disk);
		IOObjectRelease(media);
	}
	IOObjectRelease(it);
	CFRelease(session);
	if (!found)
		fprintf(stderr, "no NTFS volumes found\n");
	return 0;
}

/* ----------------------------------------------------------------- daemon */

static struct vol_entry *entry_for(const char *bsd, int create)
{
	int i, free_slot = -1;

	for (i = 0; i < MAX_VOLS; i++) {
		if (!strcmp(g_vols[i].bsd, bsd))
			return &g_vols[i];
		if (!g_vols[i].bsd[0] && free_slot < 0)
			free_slot = i;
	}
	if (!create || free_slot < 0)
		return NULL;
	memset(&g_vols[free_slot], 0, sizeof(g_vols[free_slot]));
	snprintf(g_vols[free_slot].bsd, sizeof(g_vols[free_slot].bsd), "%s", bsd);
	return &g_vols[free_slot];
}

/*
 * The daemon only ever touches a volume whose boot sector it has read itself
 * and found to be NTFS. What the system's probe says is not enough: a daemon
 * without the rights to open a device must not veto or unmount it either.
 * QUILLMOUNT_ONLY (comma separated BSD names) narrows this further, for tests.
 */
static int claimable(const char *bsd)
{
	const char *only = getenv("QUILLMOUNT_ONLY");

	if (!valid_bsd(bsd))
		return 0;
	if (only) {
		size_t n = strlen(bsd);
		const char *p = only;
		int hit = 0;

		while (p && *p) {
			if (!strncmp(p, bsd, n) && (p[n] == ',' || !p[n]))
				hit = 1;
			p = strchr(p, ',');
			if (p)
				p++;
		}
		if (!hit)
			return 0;
	}
	return boot_sector_is_ntfs(bsd) == 1;
}

/* Caller holds g_lock. */
static int start_worker(struct vol_entry *e)
{
	char dev[64], uid_s[16], gid_s[16];
	gid_t gid = 20;
	uid_t uid = console_user(&gid);
	char *argv[12];
	int n = 0;
	posix_spawn_file_actions_t fa;
	pid_t pid;

	if (e->pid)
		return 0;
	if (!uid && geteuid() == 0)
		return -1; /* nobody is logged in yet; the timer retries */
	if (geteuid() != 0) {
		uid = geteuid();
		gid = getegid();
	}
	snprintf(dev, sizeof(dev), "/dev/%s", e->bsd);
	snprintf(uid_s, sizeof(uid_s), "%u", (unsigned)uid);
	snprintf(gid_s, sizeof(gid_s), "%u", (unsigned)gid);
	argv[n++] = (char *)g_self;
	argv[n++] = "mount";
	argv[n++] = "-f";
	if (g_verbose)
		argv[n++] = "-v";
	if (e->readonly)
		argv[n++] = "-r";
	argv[n++] = "--uid";
	argv[n++] = uid_s;
	argv[n++] = "--gid";
	argv[n++] = gid_s;
	argv[n++] = dev;
	if (getenv("QUILLMOUNT_MOUNT_ROOT")) {
		/* Test hook: mount under a private directory instead of /Volumes. */
		static char mp[1024];

		snprintf(mp, sizeof(mp), "%s/%s", getenv("QUILLMOUNT_MOUNT_ROOT"), e->bsd);
		argv[n++] = mp;
	}
	argv[n] = NULL;

	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
	if (posix_spawn(&pid, g_self, &fa, NULL, argv, environ)) {
		posix_spawn_file_actions_destroy(&fa);
		q_log("cannot start a worker for %s: %s", e->bsd, strerror(errno));
		return -1;
	}
	posix_spawn_file_actions_destroy(&fa);
	e->pid = pid;
	q_log("%s: worker %d started for uid %u", e->bsd, (int)pid, (unsigned)uid);
	return 0;
}

static void on_appeared(DADiskRef disk, void *ctx)
{
	const char *bsd = DADiskGetBSDName(disk);
	struct vol_entry *e;

	(void)ctx;
	(void)disk;
	if (!bsd || !claimable(bsd))
		return;
	pthread_mutex_lock(&g_lock);
	e = entry_for(bsd, 1);
	if (e && !e->pid && !e->released && !e->failed && !our_mount_for(bsd, NULL, 0, NULL))
		start_worker(e);
	pthread_mutex_unlock(&g_lock);
}

static void on_disappeared(DADiskRef disk, void *ctx)
{
	const char *bsd = DADiskGetBSDName(disk);
	struct vol_entry *e;

	(void)ctx;
	if (!bsd)
		return;
	pthread_mutex_lock(&g_lock);
	e = entry_for(bsd, 0);
	if (e) {
		if (e->pid) {
			q_log("%s: device went away, stopping worker %d", bsd, (int)e->pid);
			kill(e->pid, SIGTERM);
		} else {
			e->bsd[0] = 0;
		}
		e->released = e->failed = 0;
	}
	pthread_mutex_unlock(&g_lock);
}

static DADissenterRef on_mount_approval(DADiskRef disk, void *ctx)
{
	const char *bsd = DADiskGetBSDName(disk);
	struct vol_entry *e;
	int veto = 0;

	(void)ctx;
	(void)disk;
	if (!bsd || !claimable(bsd))
		return NULL;
	pthread_mutex_lock(&g_lock);
	e = entry_for(bsd, 1);
	veto = e && !e->released && !e->failed;
	pthread_mutex_unlock(&g_lock);
	if (!veto)
		return NULL;
	if (g_verbose)
		q_log("%s: vetoing the system mount", bsd);
	return DADissenterCreate(kCFAllocatorDefault, kDAReturnExclusiveAccess,
			CFSTR("Quillmount mounts this NTFS volume read-write"));
}

/* Is anything else from the same physical disk still mounted? */
static int siblings_mounted(const char *whole)
{
	struct statfs *mnt;
	char a[48], b[64];
	int i, n = getmntinfo(&mnt, MNT_NOWAIT);

	snprintf(a, sizeof(a), "/dev/%ss", whole);
	snprintf(b, sizeof(b), "/" QUILLMOUNT_SOCK_PREFIX "%ss", whole);
	for (i = 0; i < n; i++)
		if (!strncmp(mnt[i].f_mntfromname, a, strlen(a)) || strstr(mnt[i].f_mntfromname, b))
			return 1;
	return 0;
}

static void after_worker_exit(struct vol_entry *e, int status)
{
	char dev[64];
	DADiskRef disk, whole;
	int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;

	snprintf(dev, sizeof(dev), "/dev/%s", e->bsd);
	e->pid = 0;
	if (access(dev, F_OK)) { /* unplugged */
		e->bsd[0] = 0;
		return;
	}
	disk = DADiskCreateFromBSDName(kCFAllocatorDefault, g_session, dev);
	if (code == 0) {
		/* Ejected by the user: behave like Finder and power the drive down. */
		e->released = 1;
		q_log("%s: released by the user", e->bsd);
		whole = disk ? DADiskCopyWholeDisk(disk) : NULL;
		if (whole) {
			const char *wb = DADiskGetBSDName(whole);

			if (wb && !siblings_mounted(wb) && !getenv("QUILLMOUNT_NO_EJECT"))
				DADiskEject(whole, kDADiskEjectOptionDefault, NULL, NULL);
			CFRelease(whole);
		}
	} else {
		/* Could not serve it: step aside so macOS mounts it read-only. */
		e->failed = 1;
		q_log("%s: worker failed (status %d), handing the volume to the system", e->bsd, code);
		if (disk)
			DADiskMount(disk, NULL, kDADiskMountOptionDefault, NULL, NULL);
	}
	if (disk)
		CFRelease(disk);
}

static void on_timer(CFRunLoopTimerRef timer, void *info)
{
	int status, i;
	pid_t pid;

	(void)timer;
	(void)info;
	pthread_mutex_lock(&g_lock);
	while ((pid = waitpid(-1, &status, WNOHANG)) > 0)
		for (i = 0; i < MAX_VOLS; i++)
			if (g_vols[i].bsd[0] && g_vols[i].pid == pid)
				after_worker_exit(&g_vols[i], status);
	/* Volumes that were plugged in before anybody logged in. */
	for (i = 0; i < MAX_VOLS; i++)
		if (g_vols[i].bsd[0] && !g_vols[i].pid && !g_vols[i].released && !g_vols[i].failed
		    && !our_mount_for(g_vols[i].bsd, NULL, 0, NULL))
			start_worker(&g_vols[i]);
	pthread_mutex_unlock(&g_lock);
}

/*
 * Control socket, used by the app: one line in, one line out.
 *   mount <bsd> [ro]    (re)mount a volume, optionally read-only
 *   ping
 * Only root and the console user are listened to.
 */
static void *control_main(void *arg)
{
	int lfd = (int)(intptr_t)arg;

	for (;;) {
		char line[128], bsd[32], mode[8];
		uid_t uid;
		gid_t gid, cgid;
		ssize_t n;
		int fd = accept(lfd, NULL, NULL), fields;
		const char *reply = "ERR bad request\n";

		if (fd < 0) {
			if (errno == EINTR)
				continue;
			return NULL;
		}
		if (getpeereid(fd, &uid, &gid) || (uid != 0 && uid != console_user(&cgid))) {
			close(fd);
			continue;
		}
		n = read(fd, line, sizeof(line) - 1);
		line[n > 0 ? n : 0] = 0;
		mode[0] = 0;
		fields = sscanf(line, "mount %31s %7s", bsd, mode);
		if (!strncmp(line, "ping", 4)) {
			reply = "OK " QUILLMOUNT_VERSION "\n";
		} else if (fields >= 1 && valid_bsd(bsd)) {
			if (!claimable(bsd)) {
				reply = "ERR not an NTFS volume\n";
			} else {
				struct vol_entry *e;

				pthread_mutex_lock(&g_lock);
				e = entry_for(bsd, 1);
				if (!e) {
					reply = "ERR too many volumes\n";
				} else if (e->pid || our_mount_for(bsd, NULL, 0, NULL)) {
					reply = "ERR already mounted\n";
				} else {
					e->released = e->failed = 0;
					e->readonly = !strcmp(mode, "ro");
					reply = start_worker(e) ? "ERR cannot start the worker\n" : "OK started\n";
				}
				pthread_mutex_unlock(&g_lock);
			}
		}
		(void)!write(fd, reply, strlen(reply));
		close(fd);
	}
}

static void start_control_socket(void)
{
	struct sockaddr_un sun;
	pthread_t t;
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);

	if (fd < 0)
		return;
	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	strcpy(sun.sun_path, CONTROL_SOCKET);
	unlink(CONTROL_SOCKET);
	if (bind(fd, (struct sockaddr *)&sun, sizeof(sun)) || listen(fd, 8)) {
		q_log("control socket unavailable: %s", strerror(errno));
		close(fd);
		return;
	}
	/* Connecting is open to everyone; the peer's uid is checked per request. */
	chmod(CONTROL_SOCKET, 0666);
	fcntl(fd, F_SETFD, FD_CLOEXEC);
	if (pthread_create(&t, NULL, control_main, (void *)(intptr_t)fd))
		close(fd);
	else
		pthread_detach(t);
}

static void on_term(int sig)
{
	(void)sig;
	CFRunLoopStop(CFRunLoopGetMain());
}

int q_daemon(int argc, char **argv, const char *self)
{
	static char self_path[1024];
	CFRunLoopTimerRef timer;
	int i;

	for (i = 0; i < argc; i++)
		if (!strcmp(argv[i], "-v"))
			g_verbose = 1;
	if (!realpath(self, self_path))
		snprintf(self_path, sizeof(self_path), "%s", self);
	g_self = self_path;
	if (geteuid() != 0)
		q_log("warning: not running as root; only disk images owned by you can be mounted");

	signal(SIGPIPE, SIG_IGN);
	signal(SIGTERM, on_term);
	signal(SIGINT, on_term);

	g_session = DASessionCreate(kCFAllocatorDefault);
	if (!g_session) {
		q_log("cannot create a DiskArbitration session");
		return 1;
	}
	DARegisterDiskMountApprovalCallback(g_session, NULL, on_mount_approval, NULL);
	DARegisterDiskAppearedCallback(g_session, NULL, on_appeared, NULL);
	DARegisterDiskDisappearedCallback(g_session, NULL, on_disappeared, NULL);
	DASessionScheduleWithRunLoop(g_session, CFRunLoopGetMain(), kCFRunLoopDefaultMode);

	timer = CFRunLoopTimerCreate(kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + 1, 1.0, 0, 0, on_timer, NULL);
	CFRunLoopAddTimer(CFRunLoopGetMain(), timer, kCFRunLoopDefaultMode);
	if (geteuid() == 0)
		start_control_socket();

	q_log("daemon %s ready", QUILLMOUNT_VERSION);
	CFRunLoopRun();

	/* Shutting down: ask every worker to unmount and flush, then wait for them. */
	q_log("stopping, releasing all volumes");
	pthread_mutex_lock(&g_lock);
	for (i = 0; i < MAX_VOLS; i++)
		if (g_vols[i].bsd[0] && g_vols[i].pid)
			kill(g_vols[i].pid, SIGTERM);
	pthread_mutex_unlock(&g_lock);
	for (i = 0; i < 100; i++) {
		int status;

		if (waitpid(-1, &status, WNOHANG) < 0 && errno == ECHILD)
			break;
		usleep(100 * 1000);
	}
	unlink(CONTROL_SOCKET);
	return 0;
}
