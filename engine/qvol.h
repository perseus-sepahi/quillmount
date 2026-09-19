/*
 * qvol - inode-addressed file system operations on top of libntfs-3g.
 *
 * Every object is addressed by its 64-bit MFT reference (48-bit record number
 * plus 16-bit sequence number), which is exactly what a stateless protocol
 * such as NFS needs for a file handle: the sequence number changes whenever a
 * record is reused, so stale handles are detected for free.
 *
 * The layer is not thread safe; callers serialise access per volume.
 * All functions return 0 or a positive errno value.
 */
#ifndef QVOL_H
#define QVOL_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

typedef struct qvol qvol;

/* Object types use the NFSv3 ftype3 numbering. */
enum { QT_REG = 1, QT_DIR = 2, QT_BLK = 3, QT_CHR = 4, QT_LNK = 5, QT_SOCK = 6, QT_FIFO = 7 };

typedef struct {
	uint64_t ref;       /* MFT reference including the sequence number */
	int ad;             /* the object is the AppleDouble stream of `ref`, see below */
	int type;
	uint32_t nlink;
	uint64_t size;
	uint64_t used;
	uint32_t winattr;   /* FILE_ATTR_* flags */
	struct timespec atime, mtime, ctime, crtime;
} qattr;

typedef struct {
	int fd;                  /* adopted descriptor, or -1 to open the path */
	int readonly;            /* force a read-only mount */
	const char *mountpoint;  /* used to resolve absolute junction targets */
} qvol_opts;

typedef struct {
	uint64_t total_bytes, free_bytes;
	uint64_t total_files, free_files;
	uint32_t cluster_size;
} qstatfs;

#define QSET_SIZE  1
#define QSET_ATIME 2
#define QSET_MTIME 4

typedef struct {
	int mask;
	uint64_t size;
	struct timespec atime, mtime;
} qsetattr;

/*
 * AppleDouble mapping. NFSv3 cannot carry extended attributes, so macOS keeps
 * them in a "._name" sidecar file. Rather than litter the volume (and the
 * user's Windows desktop) with those, a "._name" whose base "name" exists is
 * stored as the named data stream "name:AppleDouble". The stream then follows
 * the file through renames, moves and deletes by itself. Such an object is
 * addressed by the base file's reference plus the `ad` flag.
 */

/* Return non-zero from the callback to stop; that entry is not consumed. */
typedef int (*qdir_cb)(void *ctx, const char *name, uint64_t ref, int type,
		uint64_t next_cookie);

qvol *qvol_open(const char *device, const qvol_opts *opts, char *err, size_t errlen);
int qvol_close(qvol *v);

void qvol_set_mountpoint(qvol *v, const char *mountpoint);
uint64_t qvol_root(qvol *v);
int qvol_readonly(qvol *v);
const char *qvol_label(qvol *v);
uint64_t qvol_serial(qvol *v);
/* Why a read-write request ended up read-only, or NULL. */
const char *qvol_ro_reason(qvol *v);

int qv_getattr(qvol *v, uint64_t ref, int ad, qattr *out);
int qv_lookup(qvol *v, uint64_t dir, const char *name, qattr *out);
int qv_readlink(qvol *v, uint64_t ref, char **target);
int qv_read(qvol *v, uint64_t ref, int ad, uint64_t off, void *buf, uint32_t len,
		uint32_t *nread, int *eof);
int qv_write(qvol *v, uint64_t ref, int ad, uint64_t off, const void *buf, uint32_t len,
		qattr *post);
int qv_setattr(qvol *v, uint64_t ref, int ad, const qsetattr *set, qattr *post);
int qv_create(qvol *v, uint64_t dir, const char *name, int type,
		const char *symlink_target, qattr *out);
int qv_remove(qvol *v, uint64_t dir, const char *name, int want_dir);
int qv_rename(qvol *v, uint64_t fromdir, const char *from, uint64_t todir,
		const char *to);
int qv_link(qvol *v, uint64_t ref, uint64_t dir, const char *name);
int qv_readdir(qvol *v, uint64_t dir, uint64_t cookie, qdir_cb cb, void *ctx,
		int *eof);
int qv_statfs(qvol *v, qstatfs *out);
int qv_sync(qvol *v);

#endif
