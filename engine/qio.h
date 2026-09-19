/*
 * qio - block device backend for libntfs-3g.
 *
 * Differs from the stock unix_io backend in two ways that matter on macOS:
 *   - it can adopt an already-open file descriptor, so a privileged helper
 *     can open /dev/rdiskN and hand the descriptor to an unprivileged server;
 *   - it performs sector-aligned I/O, so the (much faster) raw character
 *     device can be used instead of the buffered block device.
 */
#ifndef QIO_H
#define QIO_H

struct ntfs_device;

/*
 * Create a device. If fd >= 0 the descriptor is adopted (it is dup()ed on
 * every open, the original stays owned by the caller). If fd < 0 the path
 * in `name` is opened.
 */
struct ntfs_device *qio_device_new(const char *name, int fd);

#endif
