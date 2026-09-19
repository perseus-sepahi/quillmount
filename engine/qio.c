/*
 * qio - block device backend for libntfs-3g (see qio.h).
 *
 * Copyright (c) 2026 Perseus Sepahi
 * Licensed under the GNU GPL v2 or later (links against libntfs-3g).
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/disk.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>

#include "types.h"
#include "device.h"
#include "logging.h"

#include "qio.h"

#define QIO_BOUNCE_SIZE (1u << 20) /* must be a multiple of any sector size */

struct qio {
	int src_fd;      /* adopted descriptor, or -1 */
	int fd;          /* descriptor in use while the device is open */
	int aligned;     /* raw device: I/O must be sector aligned */
	uint32_t bs;     /* sector size when aligned */
	s64 pos;         /* position for the seek/read/write interface */
	u8 *bounce;
};

static int qio_open(struct ntfs_device *dev, int flags)
{
	struct qio *q = dev->d_private;
	struct stat st;
	int want_write = (flags & O_ACCMODE) != O_RDONLY;

	if (NDevOpen(dev)) {
		errno = EBUSY;
		return -1;
	}
	if (q->src_fd >= 0) {
		int mode = fcntl(q->src_fd, F_GETFL);
		if (mode < 0)
			return -1;
		if (want_write && (mode & O_ACCMODE) == O_RDONLY) {
			errno = EROFS; /* lets NTFS_MNT_MAY_RDONLY fall back */
			return -1;
		}
		q->fd = dup(q->src_fd);
	} else {
		q->fd = open(dev->d_name, (want_write ? O_RDWR : O_RDONLY) | O_CLOEXEC);
	}
	if (q->fd < 0)
		return -1;
	fcntl(q->fd, F_SETFD, FD_CLOEXEC);

	if (fstat(q->fd, &st)) {
		int e = errno;
		close(q->fd);
		q->fd = -1;
		errno = e;
		return -1;
	}
	q->aligned = 0;
	q->bs = 512;
	if (S_ISBLK(st.st_mode) || S_ISCHR(st.st_mode)) {
		uint32_t bs = 0;
		NDevSetBlock(dev);
		if (ioctl(q->fd, DKIOCGETBLOCKSIZE, &bs) == 0 && bs >= 512
		    && !(bs & (bs - 1)) && bs <= QIO_BOUNCE_SIZE)
			q->bs = bs;
		q->aligned = S_ISCHR(st.st_mode);
	} else if (S_ISREG(st.st_mode)) {
		/* An image file: refuse to serve it twice. */
		if (flock(q->fd, (want_write ? LOCK_EX : LOCK_SH) | LOCK_NB)) {
			close(q->fd);
			q->fd = -1;
			errno = EBUSY;
			return -1;
		}
	}
	if (q->aligned && !q->bounce
	    && posix_memalign((void **)&q->bounce, 16384, QIO_BOUNCE_SIZE)) {
		close(q->fd);
		q->fd = -1;
		errno = ENOMEM;
		return -1;
	}
	if (!want_write)
		NDevSetReadOnly(dev);
	q->pos = 0;
	NDevSetOpen(dev);
	return 0;
}

static int qio_sync(struct ntfs_device *dev)
{
	struct qio *q = dev->d_private;
	int res = 0;

	if (NDevReadOnly(dev) || !NDevDirty(dev))
		return 0;
	if (NDevBlock(dev)) {
		/* Flush the buffer cache (block node) and the drive cache. */
		if (fsync(q->fd) && errno != EINVAL && errno != ENOTSUP)
			res = -1;
		if (ioctl(q->fd, DKIOCSYNCHRONIZECACHE) && errno != ENOTTY
		    && errno != ENOTSUP && errno != EINVAL && errno != ENODEV)
			res = -1;
	} else if (fsync(q->fd)) {
		res = -1;
	}
	if (!res)
		NDevClearDirty(dev);
	return res;
}

static int qio_close(struct ntfs_device *dev)
{
	struct qio *q = dev->d_private;
	int res = 0;

	if (!NDevOpen(dev)) {
		errno = EBADF;
		return -1;
	}
	if (NDevDirty(dev) && qio_sync(dev))
		res = -1;
	if (!NDevBlock(dev) && !NDevReadOnly(dev))
		fcntl(q->fd, F_FULLFSYNC);
	if (close(q->fd))
		res = -1;
	q->fd = -1;
	NDevClearOpen(dev);
	return res;
}

static s64 xfer_full(int fd, void *buf, s64 count, s64 off, int wr)
{
	s64 done = 0;

	while (done < count) {
		ssize_t n = wr ? pwrite(fd, (u8 *)buf + done, count - done, off + done)
			       : pread(fd, (u8 *)buf + done, count - done, off + done);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return done ? done : -1;
		}
		if (n == 0)
			break;
		done += n;
	}
	return done;
}

/*
 * Unaligned access to a raw device goes through the bounce buffer in chunks.
 * For writes the partial head and tail sectors are read first so that bytes
 * outside the requested range are preserved.
 */
static s64 bounce_xfer(struct qio *q, void *buf, s64 count, s64 off, int wr)
{
	const s64 mask = (s64)q->bs - 1;
	s64 done = 0;

	while (done < count) {
		s64 cur = off + done;
		s64 a_start = cur & ~mask;
		s64 head = cur - a_start;
		s64 want = count - done;
		s64 span, a_len, n;

		if (head + want > QIO_BOUNCE_SIZE)
			want = QIO_BOUNCE_SIZE - head;
		span = head + want;
		a_len = (span + mask) & ~mask;

		if (!wr) {
			n = xfer_full(q->fd, q->bounce, a_len, a_start, 0);
			if (n < 0)
				return done ? done : -1;
			if (n <= head)
				break;
			if (n < span)
				want = n - head;
			memcpy((u8 *)buf + done, q->bounce + head, want);
			done += want;
			if (n < span)
				break;
		} else {
			if (head || (span & mask)) {
				/* Preload the sectors that are only partly overwritten. */
				if (xfer_full(q->fd, q->bounce, q->bs, a_start, 0) != q->bs)
					return done ? done : -1;
				if (a_len > q->bs
				    && xfer_full(q->fd, q->bounce + a_len - q->bs, q->bs,
						 a_start + a_len - q->bs, 0) != q->bs)
					return done ? done : -1;
			}
			memcpy(q->bounce + head, (const u8 *)buf + done, want);
			n = xfer_full(q->fd, q->bounce, a_len, a_start, 1);
			if (n != a_len)
				return done ? done : -1;
			done += want;
		}
	}
	return done;
}

static s64 qio_pread(struct ntfs_device *dev, void *buf, s64 count, s64 off)
{
	struct qio *q = dev->d_private;

	if (count <= 0)
		return 0;
	if (q->aligned && ((off | count) & (q->bs - 1)))
		return bounce_xfer(q, buf, count, off, 0);
	return xfer_full(q->fd, buf, count, off, 0);
}

static s64 qio_pwrite(struct ntfs_device *dev, const void *buf, s64 count, s64 off)
{
	struct qio *q = dev->d_private;

	if (NDevReadOnly(dev)) {
		errno = EROFS;
		return -1;
	}
	if (count <= 0)
		return 0;
	NDevSetDirty(dev);
	if (q->aligned && ((off | count) & (q->bs - 1)))
		return bounce_xfer(q, (void *)buf, count, off, 1);
	return xfer_full(q->fd, (void *)buf, count, off, 1);
}

static s64 qio_seek(struct ntfs_device *dev, s64 offset, int whence)
{
	struct qio *q = dev->d_private;

	switch (whence) {
	case SEEK_SET:
		q->pos = offset;
		break;
	case SEEK_CUR:
		q->pos += offset;
		break;
	default:
		errno = EINVAL;
		return -1;
	}
	return q->pos;
}

static s64 qio_read(struct ntfs_device *dev, void *buf, s64 count)
{
	struct qio *q = dev->d_private;
	s64 n = qio_pread(dev, buf, count, q->pos);

	if (n > 0)
		q->pos += n;
	return n;
}

static s64 qio_write(struct ntfs_device *dev, const void *buf, s64 count)
{
	struct qio *q = dev->d_private;
	s64 n = qio_pwrite(dev, buf, count, q->pos);

	if (n > 0)
		q->pos += n;
	return n;
}

static int qio_stat(struct ntfs_device *dev, struct stat *buf)
{
	struct qio *q = dev->d_private;

	return fstat(q->fd, buf);
}

static int qio_ioctl(struct ntfs_device *dev, unsigned long request, void *argp)
{
	struct qio *q = dev->d_private;

	return ioctl(q->fd, request, argp);
}

static struct ntfs_device_operations qio_ops = {
	.open = qio_open,
	.close = qio_close,
	.seek = qio_seek,
	.read = qio_read,
	.write = qio_write,
	.pread = qio_pread,
	.pwrite = qio_pwrite,
	.sync = qio_sync,
	.stat = qio_stat,
	.ioctl = qio_ioctl,
};

struct ntfs_device *qio_device_new(const char *name, int fd)
{
	struct qio *q = calloc(1, sizeof(*q));
	struct ntfs_device *dev;

	if (!q)
		return NULL;
	q->src_fd = fd;
	q->fd = -1;
	dev = ntfs_device_alloc(name, 0, &qio_ops, q);
	if (!dev)
		free(q);
	return dev;
}
