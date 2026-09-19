/*
 * nfs3 - a small single-export NFSv3 + MOUNTv3 server over stream sockets.
 *
 * The macOS kernel NFS client is the only intended peer: it lets an
 * unprivileged process provide a real, Finder-visible volume without any
 * kernel or system extension.
 */
#ifndef NFS3_H
#define NFS3_H

#include <sys/types.h>
#include "qvol.h"

typedef struct nfs_server nfs_server;

typedef struct {
	qvol *vol;
	uid_t uid;          /* owner shown for every file; only this uid and root may write */
	gid_t gid;
	int verbose;
} nfs_config;

/*
 * Listen on a Unix domain socket (sock_path != NULL) or on a loopback TCP
 * port (*tcp_port, 0 = pick one; the chosen port is stored back).
 */
nfs_server *nfs_server_start(const nfs_config *cfg, const char *sock_path, int *tcp_port);

int nfs_server_was_mounted(nfs_server *s);   /* a MNT call has been served */
int nfs_server_was_unmounted(nfs_server *s); /* a UMNT call has been served */
unsigned long nfs_server_ops(nfs_server *s); /* number of NFS calls served */

/* Stop serving. Returns once no operation is running on the volume. */
void nfs_server_stop(nfs_server *s);

#endif
