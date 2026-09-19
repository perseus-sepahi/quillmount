/*
 * nfs3 - a small single-export NFSv3 + MOUNTv3 server over stream sockets.
 *
 * Copyright (c) 2026 Perseus Sepahi
 * Licensed under the GNU GPL v2 or later (links against libntfs-3g).
 *
 * Protocol references: RFC 5531 (ONC RPC), RFC 4506 (XDR), RFC 1813 (NFSv3
 * and MOUNTv3). Both programs are answered on the same socket.
 *
 * Concurrency: one thread per connection; every volume operation runs under
 * a single lock because libntfs-3g is not thread safe.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include "nfs3.h"

#define PROG_NFS    100003
#define PROG_MOUNT  100005

#define MAX_IO      (1u << 20)          /* rtmax / wtmax */
#define MAX_RECORD  (MAX_IO + 65536)    /* largest RPC record accepted */
#define MAX_NAME    1024                /* bytes of UTF-8 in one component */
#define MAX_PATH    4096
#define FH_SIZE     16
#define FH_MAGIC    0x514e5446u         /* "QNTF" */
#define FH_MAGIC_AD 0x514e4144u         /* "QNAD": AppleDouble stream of a file */

enum {
	NFS3_OK = 0, NFS3ERR_PERM = 1, NFS3ERR_NOENT = 2, NFS3ERR_IO = 5, NFS3ERR_NXIO = 6,
	NFS3ERR_ACCES = 13, NFS3ERR_EXIST = 17, NFS3ERR_XDEV = 18, NFS3ERR_NODEV = 19,
	NFS3ERR_NOTDIR = 20, NFS3ERR_ISDIR = 21, NFS3ERR_INVAL = 22, NFS3ERR_FBIG = 27,
	NFS3ERR_NOSPC = 28, NFS3ERR_ROFS = 30, NFS3ERR_MLINK = 31, NFS3ERR_NAMETOOLONG = 63,
	NFS3ERR_NOTEMPTY = 66, NFS3ERR_DQUOT = 69, NFS3ERR_STALE = 70, NFS3ERR_BADHANDLE = 10001,
	NFS3ERR_NOTSUPP = 10004, NFS3ERR_SERVERFAULT = 10006,
};

enum { ACCESS3_READ = 1, ACCESS3_LOOKUP = 2, ACCESS3_MODIFY = 4, ACCESS3_EXTEND = 8,
       ACCESS3_DELETE = 16, ACCESS3_EXECUTE = 32 };

struct nfs_server {
	nfs_config cfg;
	int listen_fd;
	char *sock_path;
	pthread_t accept_thread;
	pthread_mutex_t lock;       /* serialises every volume operation */
	int stopping;
	int mounted, unmounted;
	unsigned long ops;
	uint32_t fh_tag;
	uint8_t write_verf[8];
	pthread_mutex_t conn_lock;
	int conn_fds[64];
};

static void vlog(nfs_server *s, const char *fmt, ...)
{
	va_list ap;

	if (!s->cfg.verbose)
		return;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

/* -------------------------------------------------------------------- XDR */

typedef struct {
	const uint8_t *p, *end;
	int err;
} xin;

typedef struct {
	uint8_t *buf;
	size_t len, cap;
	int err;
} xout;

static uint32_t i_u32(xin *x)
{
	uint32_t v;

	if (x->err || x->end - x->p < 4) {
		x->err = 1;
		return 0;
	}
	memcpy(&v, x->p, 4);
	x->p += 4;
	return ntohl(v);
}

static uint64_t i_u64(xin *x)
{
	uint64_t hi = i_u32(x);

	return (hi << 32) | i_u32(x);
}

static const uint8_t *i_fixed(xin *x, uint32_t len)
{
	const uint8_t *p = x->p;
	uint32_t padded = (len + 3) & ~3u;

	if (x->err || padded < len || (size_t)(x->end - x->p) < padded) {
		x->err = 1;
		return NULL;
	}
	x->p += padded;
	return p;
}

static const uint8_t *i_opaque(xin *x, uint32_t *len, uint32_t max)
{
	*len = i_u32(x);
	if (*len > max) {
		x->err = 1;
		return NULL;
	}
	return i_fixed(x, *len);
}

/* A file name or path; returns a NUL-terminated copy or NULL. */
static char *i_string(xin *x, uint32_t max, int is_name)
{
	uint32_t len;
	const uint8_t *p = i_opaque(x, &len, max);
	char *s;

	if (!p)
		return NULL;
	if (memchr(p, 0, len) || (is_name && (len == 0 || memchr(p, '/', len)))) {
		x->err = 2;
		return NULL;
	}
	s = malloc(len + 1);
	if (!s) {
		x->err = 1;
		return NULL;
	}
	memcpy(s, p, len);
	s[len] = 0;
	return s;
}

static uint8_t *o_reserve(xout *o, size_t n)
{
	uint8_t *p;

	if (o->err)
		return NULL;
	if (o->len + n > o->cap) {
		size_t cap = o->cap ? o->cap : 1024;
		uint8_t *nb;

		while (cap < o->len + n)
			cap *= 2;
		nb = realloc(o->buf, cap);
		if (!nb) {
			o->err = 1;
			return NULL;
		}
		o->buf = nb;
		o->cap = cap;
	}
	p = o->buf + o->len;
	o->len += n;
	return p;
}

static void o_u32(xout *o, uint32_t v)
{
	uint8_t *p = o_reserve(o, 4);

	if (p) {
		v = htonl(v);
		memcpy(p, &v, 4);
	}
}

static void o_u64(xout *o, uint64_t v)
{
	o_u32(o, v >> 32);
	o_u32(o, (uint32_t)v);
}

static void o_fixed(xout *o, const void *data, uint32_t len)
{
	uint32_t padded = (len + 3) & ~3u;
	uint8_t *p = o_reserve(o, padded);

	if (p) {
		memcpy(p, data, len);
		memset(p + len, 0, padded - len);
	}
}

static void o_opaque(xout *o, const void *data, uint32_t len)
{
	o_u32(o, len);
	o_fixed(o, data, len);
}

/* ---------------------------------------------------------------- helpers */

static uint32_t nfs_err(int e)
{
	switch (e) {
	case 0: return NFS3_OK;
	case EPERM: return NFS3ERR_PERM;
	case ENOENT: return NFS3ERR_NOENT;
	case EIO: return NFS3ERR_IO;
	case ENXIO: return NFS3ERR_NXIO;
	case EACCES: return NFS3ERR_ACCES;
	case EEXIST: return NFS3ERR_EXIST;
	case EXDEV: return NFS3ERR_XDEV;
	case ENODEV: return NFS3ERR_NODEV;
	case ENOTDIR: return NFS3ERR_NOTDIR;
	case EISDIR: return NFS3ERR_ISDIR;
	case EINVAL: return NFS3ERR_INVAL;
	case EFBIG: return NFS3ERR_FBIG;
	case ENOSPC: return NFS3ERR_NOSPC;
	case EROFS: return NFS3ERR_ROFS;
	case EMLINK: return NFS3ERR_MLINK;
	case ENAMETOOLONG: return NFS3ERR_NAMETOOLONG;
	case ENOTEMPTY: return NFS3ERR_NOTEMPTY;
	case EDQUOT: return NFS3ERR_DQUOT;
	case ESTALE: return NFS3ERR_STALE;
	case ENOTSUP: return NFS3ERR_NOTSUPP;
	case ENOMEM: return NFS3ERR_SERVERFAULT;
	case EILSEQ: return NFS3ERR_INVAL;
	}
	return NFS3ERR_IO;
}

static void o_fh(xout *o, nfs_server *s, uint64_t ref, int ad)
{
	uint8_t fh[FH_SIZE];
	uint32_t magic = htonl(ad ? FH_MAGIC_AD : FH_MAGIC), tag = htonl(s->fh_tag);
	uint32_t hi = htonl(ref >> 32), lo = htonl((uint32_t)ref);

	memcpy(fh, &magic, 4);
	memcpy(fh + 4, &tag, 4);
	memcpy(fh + 8, &hi, 4);
	memcpy(fh + 12, &lo, 4);
	o_opaque(o, fh, FH_SIZE);
}

/*
 * Returns 0 and the reference, or an nfsstat3. `ad` is NULL where a stream
 * handle makes no sense (directory arguments and the like).
 */
static uint32_t i_fh_ad(xin *x, nfs_server *s, uint64_t *ref, int *ad)
{
	uint32_t len, w[4];
	const uint8_t *p = i_opaque(x, &len, 64);

	if (!p)
		return NFS3ERR_BADHANDLE;
	if (len != FH_SIZE)
		return NFS3ERR_BADHANDLE;
	memcpy(w, p, 16);
	if (ntohl(w[0]) != FH_MAGIC && ntohl(w[0]) != FH_MAGIC_AD)
		return NFS3ERR_BADHANDLE;
	if (ntohl(w[1]) != s->fh_tag)
		return NFS3ERR_STALE; /* handle from another volume or server run */
	*ref = ((uint64_t)ntohl(w[2]) << 32) | ntohl(w[3]);
	if (ntohl(w[0]) == FH_MAGIC_AD) {
		if (!ad)
			return NFS3ERR_NOTDIR;
		*ad = 1;
	} else if (ad) {
		*ad = 0;
	}
	return 0;
}

static uint32_t i_fh(xin *x, nfs_server *s, uint64_t *ref)
{
	return i_fh_ad(x, s, ref, NULL);
}

static void o_time(xout *o, struct timespec t)
{
	o_u32(o, t.tv_sec < 0 ? 0 : (uint32_t)t.tv_sec);
	o_u32(o, (uint32_t)t.tv_nsec);
}

static void o_fattr(xout *o, nfs_server *s, const qattr *a)
{
	int ro = qvol_readonly(s->cfg.vol);
	uint32_t mode = a->type == QT_LNK ? 0777 : (ro ? 0555 : 0755);

	o_u32(o, a->type);
	o_u32(o, mode);
	o_u32(o, a->nlink);
	o_u32(o, s->cfg.uid);
	o_u32(o, s->cfg.gid);
	o_u64(o, a->size);
	o_u64(o, a->used);
	o_u32(o, 0); /* rdev */
	o_u32(o, 0);
	o_u64(o, s->fh_tag);                   /* fsid */
	/* fileid: the MFT record number; stream objects get a bit no record can have */
	o_u64(o, (a->ref & 0xffffffffffffULL) | (a->ad ? 1ULL << 56 : 0));
	o_time(o, a->atime);
	o_time(o, a->mtime);
	o_time(o, a->ctime);
}

static void o_post_attr(xout *o, nfs_server *s, const qattr *a)
{
	o_u32(o, a != NULL);
	if (a)
		o_fattr(o, s, a);
}

static void o_post_ref_ad(xout *o, nfs_server *s, uint64_t ref, int ad)
{
	qattr a;

	o_post_attr(o, s, qv_getattr(s->cfg.vol, ref, ad, &a) ? NULL : &a);
}

static void o_post_ref(xout *o, nfs_server *s, uint64_t ref)
{
	o_post_ref_ad(o, s, ref, 0);
}

typedef struct {
	int valid;
	qattr a;
} preattr;

static void pre_get_ad(nfs_server *s, uint64_t ref, int ad, preattr *pre)
{
	pre->valid = !qv_getattr(s->cfg.vol, ref, ad, &pre->a);
}

static void pre_get(nfs_server *s, uint64_t ref, preattr *pre)
{
	pre_get_ad(s, ref, 0, pre);
}

static void o_wcc_ad(xout *o, nfs_server *s, const preattr *pre, uint64_t ref, int ad)
{
	o_u32(o, pre && pre->valid);
	if (pre && pre->valid) {
		o_u64(o, pre->a.size);
		o_time(o, pre->a.mtime);
		o_time(o, pre->a.ctime);
	}
	o_post_ref_ad(o, s, ref, ad);
}

static void o_wcc(xout *o, nfs_server *s, const preattr *pre, uint64_t ref)
{
	o_wcc_ad(o, s, pre, ref, 0);
}

typedef struct {
	int set_size, set_atime, set_mtime; /* times: 1 = server time, 2 = client time */
	uint64_t size;
	struct timespec atime, mtime;
} sattr;

static void i_sattr(xin *x, sattr *sa)
{
	int i;

	memset(sa, 0, sizeof(*sa));
	for (i = 0; i < 3; i++) /* mode, uid, gid: NTFS ownership is not mapped */
		if (i_u32(x))
			i_u32(x);
	sa->set_size = i_u32(x);
	if (sa->set_size)
		sa->size = i_u64(x);
	sa->set_atime = i_u32(x);
	if (sa->set_atime == 2) {
		sa->atime.tv_sec = i_u32(x);
		sa->atime.tv_nsec = i_u32(x);
	}
	sa->set_mtime = i_u32(x);
	if (sa->set_mtime == 2) {
		sa->mtime.tv_sec = i_u32(x);
		sa->mtime.tv_nsec = i_u32(x);
	}
}

static int apply_sattr(nfs_server *s, uint64_t ref, int ad, const sattr *sa)
{
	qsetattr q;
	struct timespec now;

	memset(&q, 0, sizeof(q));
	clock_gettime(CLOCK_REALTIME, &now);
	if (sa->set_size) {
		q.mask |= QSET_SIZE;
		q.size = sa->size;
	}
	if (sa->set_atime) {
		q.mask |= QSET_ATIME;
		q.atime = sa->set_atime == 2 ? sa->atime : now;
	}
	if (sa->set_mtime) {
		q.mask |= QSET_MTIME;
		q.mtime = sa->set_mtime == 2 ? sa->mtime : now;
	}
	return q.mask ? qv_setattr(s->cfg.vol, ref, ad, &q, NULL) : 0;
}

/* ------------------------------------------------------------- procedures */

typedef struct {
	nfs_server *s;
	uid_t uid;       /* AUTH_SYS caller, (uid_t)-1 when absent */
} call_ctx;

static int may_write(const call_ctx *c)
{
	return c->uid == 0 || c->uid == c->s->cfg.uid;
}

#define NEED_WRITE(c, o, pre_ref)                                  \
	do {                                                       \
		if (!may_write(c)) {                               \
			o_u32(o, NFS3ERR_ACCES);                   \
			o_wcc(o, (c)->s, NULL, pre_ref);           \
			return;                                    \
		}                                                  \
	} while (0)

static void p_getattr(call_ctx *c, xin *x, xout *o)
{
	uint64_t ref;
	int ad = 0;
	qattr a;
	uint32_t st = i_fh_ad(x, c->s, &ref, &ad);

	if (!st)
		st = nfs_err(qv_getattr(c->s->cfg.vol, ref, ad, &a));
	o_u32(o, st);
	if (!st)
		o_fattr(o, c->s, &a);
}

static void p_setattr(call_ctx *c, xin *x, xout *o)
{
	uint64_t ref;
	int ad = 0;
	sattr sa;
	preattr pre = { 0 };
	uint32_t st = i_fh_ad(x, c->s, &ref, &ad);
	uint32_t guard, gsec = 0, gnsec = 0;

	i_sattr(x, &sa);
	guard = i_u32(x);
	if (guard) {
		gsec = i_u32(x);
		gnsec = i_u32(x);
	}
	if (st || x->err) {
		o_u32(o, st ? st : NFS3ERR_INVAL);
		o_wcc(o, c->s, NULL, 0);
		return;
	}
	if (!may_write(c)) {
		o_u32(o, NFS3ERR_ACCES);
		o_wcc_ad(o, c->s, NULL, ref, ad);
		return;
	}
	pre_get_ad(c->s, ref, ad, &pre);
	if (guard && pre.valid && ((uint32_t)pre.a.ctime.tv_sec != gsec
				   || (uint32_t)pre.a.ctime.tv_nsec != gnsec))
		st = 10002; /* NFS3ERR_NOT_SYNC */
	else
		st = nfs_err(apply_sattr(c->s, ref, ad, &sa));
	o_u32(o, st);
	o_wcc_ad(o, c->s, &pre, ref, ad);
}

static void p_lookup(call_ctx *c, xin *x, xout *o)
{
	uint64_t dir = 0;
	qattr a;
	uint32_t st = i_fh(x, c->s, &dir);
	char *name = i_string(x, MAX_NAME, 1);

	if (!st && !name)
		st = x->err == 2 ? NFS3ERR_INVAL : NFS3ERR_NAMETOOLONG;
	if (!st)
		st = nfs_err(qv_lookup(c->s->cfg.vol, dir, name, &a));
	o_u32(o, st);
	if (!st) {
		o_fh(o, c->s, a.ref, a.ad);
		o_post_attr(o, c->s, &a);
	}
	o_post_ref(o, c->s, dir);
	free(name);
}

static void p_access(call_ctx *c, xin *x, xout *o)
{
	uint64_t ref;
	int ad = 0;
	qattr a;
	uint32_t st = i_fh_ad(x, c->s, &ref, &ad);
	uint32_t want = i_u32(x), grant;

	if (!st)
		st = nfs_err(qv_getattr(c->s->cfg.vol, ref, ad, &a));
	o_u32(o, st);
	o_post_attr(o, c->s, st ? NULL : &a);
	if (st)
		return;
	grant = ACCESS3_READ | ACCESS3_LOOKUP | ACCESS3_EXECUTE;
	if (may_write(c) && !qvol_readonly(c->s->cfg.vol))
		grant |= ACCESS3_MODIFY | ACCESS3_EXTEND | ACCESS3_DELETE;
	o_u32(o, want & grant);
}

static void p_readlink(call_ctx *c, xin *x, xout *o)
{
	uint64_t ref = 0;
	char *target = NULL;
	uint32_t st = i_fh(x, c->s, &ref);

	if (!st)
		st = nfs_err(qv_readlink(c->s->cfg.vol, ref, &target));
	o_u32(o, st);
	o_post_ref(o, c->s, ref);
	if (!st)
		o_opaque(o, target, strlen(target));
	free(target);
}

static void p_read(call_ctx *c, xin *x, xout *o)
{
	uint64_t ref = 0, off;
	uint32_t count, nread = 0, padded;
	int eof = 0, err, ad = 0;
	size_t attr_at, hdr_at;
	uint8_t *data;
	uint32_t st = i_fh_ad(x, c->s, &ref, &ad);

	off = i_u64(x);
	count = i_u32(x);
	if (count > MAX_IO)
		count = MAX_IO;
	if (st || x->err) {
		o_u32(o, st ? st : NFS3ERR_INVAL);
		o_post_attr(o, c->s, NULL);
		return;
	}
	/*
	 * The data is read straight into the reply buffer. Attributes come first
	 * on the wire, so space is laid out now and the header patched afterwards.
	 */
	attr_at = o->len;
	o_u32(o, NFS3_OK);
	o_post_ref_ad(o, c->s, ref, ad);
	hdr_at = o->len;
	o_u32(o, 0); /* count */
	o_u32(o, 0); /* eof */
	o_u32(o, 0); /* opaque length */
	data = o_reserve(o, (count + 3) & ~3u);
	if (!data)
		return;
	err = qv_read(c->s->cfg.vol, ref, ad, off, data, count, &nread, &eof);
	if (err) {
		o->len = attr_at;
		o_u32(o, nfs_err(err));
		o_post_ref_ad(o, c->s, ref, ad);
		return;
	}
	padded = (nread + 3) & ~3u;
	memset(data + nread, 0, padded - nread);
	o->len = hdr_at;
	o_u32(o, nread);
	o_u32(o, eof);
	o_u32(o, nread);
	o->len += padded;
}

static void p_write(call_ctx *c, xin *x, xout *o)
{
	uint64_t ref = 0, off;
	uint32_t count, stable, len = 0;
	const uint8_t *data;
	preattr pre = { 0 };
	int err, ad = 0;
	uint32_t st = i_fh_ad(x, c->s, &ref, &ad);

	off = i_u64(x);
	count = i_u32(x);
	stable = i_u32(x);
	data = i_opaque(x, &len, MAX_IO);
	if (st || x->err || !data) {
		o_u32(o, st ? st : NFS3ERR_INVAL);
		o_wcc(o, c->s, NULL, 0);
		return;
	}
	if (!may_write(c)) {
		o_u32(o, NFS3ERR_ACCES);
		o_wcc_ad(o, c->s, NULL, ref, ad);
		return;
	}
	if (count < len)
		len = count;
	pre_get_ad(c->s, ref, ad, &pre);
	err = qv_write(c->s->cfg.vol, ref, ad, off, data, len, NULL);
	if (!err && stable)
		err = qv_sync(c->s->cfg.vol);
	o_u32(o, nfs_err(err));
	o_wcc_ad(o, c->s, &pre, ref, ad);
	if (err)
		return;
	o_u32(o, len);
	o_u32(o, stable ? 2 : 0); /* FILE_SYNC or UNSTABLE */
	o_fixed(o, c->s->write_verf, 8);
}

/* CREATE, MKDIR and SYMLINK share their result layout. */
static void create_result(call_ctx *c, xout *o, int err, const qattr *a,
		const preattr *pre, uint64_t dir)
{
	o_u32(o, nfs_err(err));
	if (!err) {
		o_u32(o, 1);
		o_fh(o, c->s, a->ref, a->ad);
		o_post_ref_ad(o, c->s, a->ref, a->ad);
	}
	o_wcc(o, c->s, pre, dir);
}

static void p_create(call_ctx *c, xin *x, xout *o)
{
	uint64_t dir = 0;
	sattr sa;
	qattr a;
	preattr pre = { 0 };
	const uint8_t *verf = NULL;
	int err;
	uint32_t st = i_fh(x, c->s, &dir);
	char *name = i_string(x, MAX_NAME, 1);
	uint32_t how = i_u32(x);

	memset(&sa, 0, sizeof(sa));
	if (how == 2)
		verf = i_fixed(x, 8);
	else
		i_sattr(x, &sa);
	if (st || x->err || !name) {
		o_u32(o, st ? st : (x->err == 2 ? NFS3ERR_INVAL : NFS3ERR_NAMETOOLONG));
		o_wcc(o, c->s, NULL, 0);
		free(name);
		return;
	}
	if (!may_write(c)) {
		free(name);
		NEED_WRITE(c, o, dir);
	}
	pre_get(c->s, dir, &pre);
	err = qv_create(c->s->cfg.vol, dir, name, QT_REG, NULL, &a);
	if (how == 2) {
		/*
		 * EXCLUSIVE: the verifier is parked in the timestamps so that a
		 * retransmitted request is recognised; the client sets real
		 * times with a SETATTR straight afterwards.
		 */
		struct timespec va, vm;
		uint32_t w[2];

		memcpy(w, verf, 8);
		va.tv_sec = ntohl(w[0]) & 0x7fffffff;
		va.tv_nsec = 0;
		vm.tv_sec = ntohl(w[1]) & 0x7fffffff;
		vm.tv_nsec = 0;
		if (!err && !a.ad) {
			qsetattr q = { .mask = QSET_ATIME | QSET_MTIME, .atime = va, .mtime = vm };

			err = qv_setattr(c->s->cfg.vol, a.ref, 0, &q, NULL);
		} else if (err == EEXIST && !qv_lookup(c->s->cfg.vol, dir, name, &a)
			   && a.type == QT_REG && !a.ad && a.atime.tv_sec == va.tv_sec
			   && a.mtime.tv_sec == vm.tv_sec) {
			err = 0;
		}
	} else if (err == EEXIST && how == 0) {
		/* UNCHECKED: reuse the existing file, honouring a size change. */
		err = qv_lookup(c->s->cfg.vol, dir, name, &a);
		if (!err && a.type == QT_DIR)
			err = EISDIR;
		if (!err && sa.set_size) {
			sattr only_size = { .set_size = 1, .size = sa.size };

			err = apply_sattr(c->s, a.ref, a.ad, &only_size);
		}
	} else if (!err && sa.set_size && sa.size) {
		sattr only_size = { .set_size = 1, .size = sa.size };

		err = apply_sattr(c->s, a.ref, a.ad, &only_size);
	}
	create_result(c, o, err, &a, &pre, dir);
	free(name);
}

static void p_mkdir(call_ctx *c, xin *x, xout *o)
{
	uint64_t dir = 0;
	sattr sa;
	qattr a;
	preattr pre = { 0 };
	int err;
	uint32_t st = i_fh(x, c->s, &dir);
	char *name = i_string(x, MAX_NAME, 1);

	i_sattr(x, &sa);
	if (st || x->err || !name) {
		o_u32(o, st ? st : (x->err == 2 ? NFS3ERR_INVAL : NFS3ERR_NAMETOOLONG));
		o_wcc(o, c->s, NULL, 0);
		free(name);
		return;
	}
	if (!may_write(c)) {
		free(name);
		NEED_WRITE(c, o, dir);
	}
	pre_get(c->s, dir, &pre);
	err = qv_create(c->s->cfg.vol, dir, name, QT_DIR, NULL, &a);
	create_result(c, o, err, &a, &pre, dir);
	free(name);
}

static void p_symlink(call_ctx *c, xin *x, xout *o)
{
	uint64_t dir = 0;
	sattr sa;
	qattr a;
	preattr pre = { 0 };
	int err;
	uint32_t st = i_fh(x, c->s, &dir);
	char *name = i_string(x, MAX_NAME, 1), *target;

	i_sattr(x, &sa);
	target = i_string(x, MAX_PATH, 0);
	if (st || x->err || !name || !target) {
		o_u32(o, st ? st : (x->err == 2 ? NFS3ERR_INVAL : NFS3ERR_NAMETOOLONG));
		o_wcc(o, c->s, NULL, 0);
		goto done;
	}
	if (!may_write(c)) {
		o_u32(o, NFS3ERR_ACCES);
		o_wcc(o, c->s, NULL, dir);
		goto done;
	}
	pre_get(c->s, dir, &pre);
	err = qv_create(c->s->cfg.vol, dir, name, QT_LNK, target, &a);
	create_result(c, o, err, &a, &pre, dir);
done:
	free(name);
	free(target);
}

static void p_mknod(call_ctx *c, xin *x, xout *o)
{
	uint64_t dir = 0;

	i_fh(x, c->s, &dir);
	o_u32(o, NFS3ERR_NOTSUPP);
	o_wcc(o, c->s, NULL, dir);
}

static void p_remove(call_ctx *c, xin *x, xout *o, int want_dir)
{
	uint64_t dir = 0;
	preattr pre = { 0 };
	uint32_t st = i_fh(x, c->s, &dir);
	char *name = i_string(x, MAX_NAME, 1);

	if (st || x->err || !name) {
		o_u32(o, st ? st : (x->err == 2 ? NFS3ERR_INVAL : NFS3ERR_NAMETOOLONG));
		o_wcc(o, c->s, NULL, 0);
		free(name);
		return;
	}
	if (!may_write(c)) {
		free(name);
		NEED_WRITE(c, o, dir);
	}
	pre_get(c->s, dir, &pre);
	st = nfs_err(qv_remove(c->s->cfg.vol, dir, name, want_dir));
	o_u32(o, st);
	o_wcc(o, c->s, &pre, dir);
	free(name);
}

static void p_rename(call_ctx *c, xin *x, xout *o)
{
	uint64_t fdir = 0, tdir = 0;
	preattr fpre = { 0 }, tpre = { 0 };
	uint32_t st = i_fh(x, c->s, &fdir), st2;
	char *from = i_string(x, MAX_NAME, 1), *to;

	st2 = i_fh(x, c->s, &tdir);
	to = i_string(x, MAX_NAME, 1);
	if (!st)
		st = st2;
	if (!st && (x->err || !from || !to))
		st = x->err == 2 ? NFS3ERR_INVAL : NFS3ERR_NAMETOOLONG;
	if (!st && !may_write(c))
		st = NFS3ERR_ACCES;
	if (!st) {
		pre_get(c->s, fdir, &fpre);
		pre_get(c->s, tdir, &tpre);
		st = nfs_err(qv_rename(c->s->cfg.vol, fdir, from, tdir, to));
	}
	o_u32(o, st);
	o_wcc(o, c->s, &fpre, fdir);
	o_wcc(o, c->s, &tpre, tdir);
	free(from);
	free(to);
}

static void p_link(call_ctx *c, xin *x, xout *o)
{
	uint64_t ref = 0, dir = 0;
	preattr pre = { 0 };
	uint32_t st = i_fh(x, c->s, &ref), st2 = i_fh(x, c->s, &dir);
	char *name = i_string(x, MAX_NAME, 1);

	if (!st)
		st = st2;
	if (!st && (x->err || !name))
		st = x->err == 2 ? NFS3ERR_INVAL : NFS3ERR_NAMETOOLONG;
	if (!st && !may_write(c))
		st = NFS3ERR_ACCES;
	if (!st) {
		pre_get(c->s, dir, &pre);
		st = nfs_err(qv_link(c->s->cfg.vol, ref, dir, name));
	}
	o_u32(o, st);
	o_post_ref(o, c->s, ref);
	o_wcc(o, c->s, &pre, dir);
	free(name);
}

struct dirent_item {
	char *name;
	uint64_t ref, cookie;
};

struct dir_collect {
	struct dirent_item *items;
	size_t n, cap;
	size_t bytes, max_bytes, per_entry;
	int failed;
};

static int dir_collect_cb(void *ctx, const char *name, uint64_t ref, int type, uint64_t next)
{
	struct dir_collect *d = ctx;
	size_t need = d->per_entry + ((strlen(name) + 3) & ~3u);

	(void)type;
	if (d->bytes + need > d->max_bytes)
		return 1;
	if (d->n == d->cap) {
		size_t cap = d->cap ? d->cap * 2 : 64;
		struct dirent_item *ni = realloc(d->items, cap * sizeof(*ni));

		if (!ni) {
			d->failed = 1;
			return 1;
		}
		d->items = ni;
		d->cap = cap;
	}
	d->items[d->n].name = strdup(name);
	if (!d->items[d->n].name) {
		d->failed = 1;
		return 1;
	}
	d->items[d->n].ref = ref;
	d->items[d->n].cookie = next;
	d->n++;
	d->bytes += need;
	return 0;
}

static void p_readdir(call_ctx *c, xin *x, xout *o, int plus)
{
	uint64_t dir = 0, cookie;
	uint32_t maxcount;
	struct dir_collect d;
	int eof = 0, err;
	size_t i;
	uint32_t st = i_fh(x, c->s, &dir);

	memset(&d, 0, sizeof(d));
	cookie = i_u64(x);
	i_fixed(x, 8); /* cookie verifier: positions stay valid, nothing to check */
	if (plus)
		i_u32(x); /* dircount */
	maxcount = i_u32(x);
	if (st || x->err) {
		o_u32(o, st ? st : NFS3ERR_INVAL);
		o_post_attr(o, c->s, NULL);
		return;
	}
	if (maxcount > MAX_IO)
		maxcount = MAX_IO;
	/* Fixed reply overhead: status, dir attributes, verifier, list end, eof. */
	d.bytes = 4 + 4 + 84 + 8 + 4 + 4;
	d.max_bytes = maxcount;
	/* entry: present flag, fileid, name length, cookie (+ attributes and handle) */
	d.per_entry = 4 + 8 + 4 + 8 + (plus ? 4 + 84 + 4 + 4 + FH_SIZE : 0);

	err = qv_readdir(c->s->cfg.vol, dir, cookie, dir_collect_cb, &d, &eof);
	if (!err && d.failed)
		err = ENOMEM;
	if (!err && !d.n && !eof)
		err = EINVAL; /* NFS3ERR_TOOSMALL would be more exact; never seen in practice */
	o_u32(o, nfs_err(err));
	o_post_ref(o, c->s, dir);
	if (!err) {
		uint8_t verf[8] = { 0 };

		o_fixed(o, verf, 8);
		for (i = 0; i < d.n; i++) {
			o_u32(o, 1);
			o_u64(o, d.items[i].ref & 0xffffffffffffULL);
			o_opaque(o, d.items[i].name, strlen(d.items[i].name));
			o_u64(o, d.items[i].cookie);
			if (plus) {
				qattr a;
				int ok = !qv_getattr(c->s->cfg.vol, d.items[i].ref, 0, &a);

				o_post_attr(o, c->s, ok ? &a : NULL);
				o_u32(o, ok);
				if (ok)
					o_fh(o, c->s, a.ref, 0);
			}
		}
		o_u32(o, 0);
		o_u32(o, eof);
	}
	for (i = 0; i < d.n; i++)
		free(d.items[i].name);
	free(d.items);
}

static void p_fsstat(call_ctx *c, xin *x, xout *o)
{
	uint64_t ref = 0;
	int ad = 0;
	qstatfs f;
	uint32_t st = i_fh_ad(x, c->s, &ref, &ad);

	if (!st)
		st = nfs_err(qv_statfs(c->s->cfg.vol, &f));
	o_u32(o, st);
	o_post_ref_ad(o, c->s, ref, ad);
	if (st)
		return;
	o_u64(o, f.total_bytes);
	o_u64(o, f.free_bytes);
	o_u64(o, f.free_bytes);
	o_u64(o, f.total_files);
	o_u64(o, f.free_files);
	o_u64(o, f.free_files);
	o_u32(o, 0); /* invarsec */
}

static void p_fsinfo(call_ctx *c, xin *x, xout *o)
{
	uint64_t ref = 0;
	int ad = 0;
	uint32_t st = i_fh_ad(x, c->s, &ref, &ad);

	o_u32(o, st);
	o_post_ref_ad(o, c->s, ref, ad);
	if (st)
		return;
	o_u32(o, MAX_IO);   /* rtmax */
	o_u32(o, MAX_IO);   /* rtpref */
	o_u32(o, 4096);     /* rtmult */
	o_u32(o, MAX_IO);   /* wtmax */
	o_u32(o, MAX_IO);   /* wtpref */
	o_u32(o, 4096);     /* wtmult */
	o_u32(o, 65536);    /* dtpref */
	o_u64(o, 0x7fffffffffffffffULL); /* maxfilesize */
	o_u32(o, 0);        /* time_delta: NTFS keeps 100 ns */
	o_u32(o, 100);
	o_u32(o, 0x1 | 0x2 | 0x8 | 0x10); /* LINK | SYMLINK | HOMOGENEOUS | CANSETTIME */
}

static void p_pathconf(call_ctx *c, xin *x, xout *o)
{
	uint64_t ref = 0;
	int ad = 0;
	uint32_t st = i_fh_ad(x, c->s, &ref, &ad);

	o_u32(o, st);
	o_post_ref_ad(o, c->s, ref, ad);
	if (st)
		return;
	o_u32(o, 1024); /* linkmax */
	o_u32(o, 255);  /* name_max (UTF-16 units on disk) */
	o_u32(o, 1);    /* no_trunc */
	o_u32(o, 1);    /* chown_restricted */
	o_u32(o, 1);    /* case_insensitive */
	o_u32(o, 1);    /* case_preserving */
}

static void p_commit(call_ctx *c, xin *x, xout *o)
{
	uint64_t ref = 0;
	int ad = 0;
	preattr pre = { 0 };
	uint32_t st = i_fh_ad(x, c->s, &ref, &ad);

	i_u64(x);
	i_u32(x);
	if (!st) {
		pre_get_ad(c->s, ref, ad, &pre);
		st = pre.valid ? nfs_err(qv_sync(c->s->cfg.vol)) : NFS3ERR_STALE;
	}
	o_u32(o, st);
	o_wcc_ad(o, c->s, &pre, ref, ad);
	if (!st)
		o_fixed(o, c->s->write_verf, 8);
}

static const char *const proc_names[] = {
	"NULL", "GETATTR", "SETATTR", "LOOKUP", "ACCESS", "READLINK", "READ", "WRITE",
	"CREATE", "MKDIR", "SYMLINK", "MKNOD", "REMOVE", "RMDIR", "RENAME", "LINK",
	"READDIR", "READDIRPLUS", "FSSTAT", "FSINFO", "PATHCONF", "COMMIT",
};

/* Returns an RPC accept_stat: 0 success, 3 procedure unavailable. */
static int nfs_dispatch(call_ctx *c, uint32_t proc, xin *x, xout *o)
{
	if (proc > 21)
		return 3;
	if (proc == 0)
		return 0;
	pthread_mutex_lock(&c->s->lock);
	if (c->s->stopping) {
		pthread_mutex_unlock(&c->s->lock);
		return -1;
	}
	c->s->ops++;
	switch (proc) {
	case 1: p_getattr(c, x, o); break;
	case 2: p_setattr(c, x, o); break;
	case 3: p_lookup(c, x, o); break;
	case 4: p_access(c, x, o); break;
	case 5: p_readlink(c, x, o); break;
	case 6: p_read(c, x, o); break;
	case 7: p_write(c, x, o); break;
	case 8: p_create(c, x, o); break;
	case 9: p_mkdir(c, x, o); break;
	case 10: p_symlink(c, x, o); break;
	case 11: p_mknod(c, x, o); break;
	case 12: p_remove(c, x, o, 0); break;
	case 13: p_remove(c, x, o, 1); break;
	case 14: p_rename(c, x, o); break;
	case 15: p_link(c, x, o); break;
	case 16: p_readdir(c, x, o, 0); break;
	case 17: p_readdir(c, x, o, 1); break;
	case 18: p_fsstat(c, x, o); break;
	case 19: p_fsinfo(c, x, o); break;
	case 20: p_pathconf(c, x, o); break;
	case 21: p_commit(c, x, o); break;
	}
	pthread_mutex_unlock(&c->s->lock);
	return 0;
}

static int mount_dispatch(call_ctx *c, uint32_t proc, xin *x, xout *o)
{
	nfs_server *s = c->s;
	char *path;

	switch (proc) {
	case 0: /* NULL */
		return 0;
	case 1: /* MNT */
		path = i_string(x, MAX_PATH, 0);
		free(path);
		pthread_mutex_lock(&s->lock);
		if (s->stopping) {
			pthread_mutex_unlock(&s->lock);
			return -1;
		}
		o_u32(o, 0);
		o_fh(o, s, qvol_root(s->cfg.vol), 0);
		o_u32(o, 1); /* one auth flavour: AUTH_SYS */
		o_u32(o, 1);
		s->mounted = 1;
		s->unmounted = 0;
		pthread_mutex_unlock(&s->lock);
		vlog(s, "mount: MNT");
		return 0;
	case 2: /* DUMP */
	case 5: /* EXPORT */
		o_u32(o, 0);
		return 0;
	case 3: /* UMNT */
	case 4: /* UMNTALL */
		pthread_mutex_lock(&s->lock);
		if (s->mounted)
			s->unmounted = 1;
		pthread_mutex_unlock(&s->lock);
		vlog(s, "mount: UMNT");
		return 0;
	}
	return 3;
}

/* -------------------------------------------------------------- transport */

static int read_full(int fd, void *buf, size_t len)
{
	size_t done = 0;

	while (done < len) {
		ssize_t n = read(fd, (char *)buf + done, len - done);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		done += n;
	}
	return 0;
}

static int write_full(int fd, const void *buf, size_t len)
{
	size_t done = 0;

	while (done < len) {
		ssize_t n = write(fd, (const char *)buf + done, len - done);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		done += n;
	}
	return 0;
}

/* Reads one RPC record (possibly several fragments). Returns length or -1. */
static ssize_t read_record(int fd, uint8_t **buf, size_t *cap)
{
	size_t len = 0;

	for (;;) {
		uint32_t mark, flen;

		if (read_full(fd, &mark, 4))
			return -1;
		mark = ntohl(mark);
		flen = mark & 0x7fffffff;
		if (len + flen > MAX_RECORD)
			return -1;
		if (len + flen > *cap) {
			size_t ncap = len + flen + 4096;
			uint8_t *nb = realloc(*buf, ncap);

			if (!nb)
				return -1;
			*buf = nb;
			*cap = ncap;
		}
		if (read_full(fd, *buf + len, flen))
			return -1;
		len += flen;
		if (mark & 0x80000000u)
			return (ssize_t)len;
	}
}

static void handle_call(nfs_server *s, int fd, const uint8_t *msg, size_t len, xout *o)
{
	xin x = { msg, msg + len, 0 };
	call_ctx c = { s, (uid_t)-1 };
	uint32_t xid, mtype, rpcvers, prog, vers, proc, flavor, clen, mark;
	const uint8_t *cred;
	size_t stat_at;
	int rc;

	xid = i_u32(&x);
	mtype = i_u32(&x);
	rpcvers = i_u32(&x);
	prog = i_u32(&x);
	vers = i_u32(&x);
	proc = i_u32(&x);
	flavor = i_u32(&x);
	cred = i_opaque(&x, &clen, 400);
	if (x.err || mtype != 0)
		return; /* not a call: ignore */
	if (flavor == 1 && cred) {
		/* AUTH_SYS: stamp, machine name, uid, gid, gids */
		xin cx = { cred, cred + clen, 0 };
		uint32_t nlen;

		i_u32(&cx);
		i_opaque(&cx, &nlen, 255);
		c.uid = i_u32(&cx);
		if (cx.err)
			c.uid = (uid_t)-1;
	}
	i_u32(&x); /* verifier */
	i_opaque(&x, &clen, 400);

	o->len = 0;
	o->err = 0;
	o_u32(o, 0); /* record mark, patched below */
	o_u32(o, xid);
	o_u32(o, 1); /* REPLY */
	if (rpcvers != 2) {
		o_u32(o, 1); /* MSG_DENIED */
		o_u32(o, 0); /* RPC_MISMATCH */
		o_u32(o, 2);
		o_u32(o, 2);
		goto send;
	}
	o_u32(o, 0); /* MSG_ACCEPTED */
	o_u32(o, 0); /* verifier: AUTH_NONE */
	o_u32(o, 0);
	stat_at = o->len;
	o_u32(o, 0); /* accept_stat */

	if (x.err) {
		rc = 4; /* GARBAGE_ARGS */
	} else if (prog == PROG_NFS || prog == PROG_MOUNT) {
		if (vers != 3) {
			rc = 2; /* PROG_MISMATCH */
		} else if (prog == PROG_NFS) {
			rc = nfs_dispatch(&c, proc, &x, o);
			if (s->cfg.verbose > 1 && proc <= 21 && !rc && o->len >= stat_at + 8) {
				uint32_t st;

				memcpy(&st, o->buf + stat_at + 4, 4);
				if (proc && (ntohl(st) || s->cfg.verbose > 2))
					vlog(s, "nfs: %-11s uid=%-5d -> %u", proc_names[proc], (int)c.uid, ntohl(st));
			}
		} else {
			rc = mount_dispatch(&c, proc, &x, o);
		}
	} else {
		rc = 1; /* PROG_UNAVAIL */
	}
	if (rc < 0)
		return; /* shutting down: drop the call, the client will see a dead server */
	if (rc) {
		uint32_t v = htonl((uint32_t)rc);

		o->len = stat_at + 4;
		memcpy(o->buf + stat_at, &v, 4);
		if (rc == 2) {
			o_u32(o, 3);
			o_u32(o, 3);
		}
	}
send:
	if (o->err)
		return;
	mark = htonl(0x80000000u | (uint32_t)(o->len - 4));
	memcpy(o->buf, &mark, 4);
	write_full(fd, o->buf, o->len);
}

struct conn_arg {
	nfs_server *s;
	int fd, slot;
};

static void *conn_main(void *arg)
{
	struct conn_arg *ca = arg;
	nfs_server *s = ca->s;
	uint8_t *in = NULL;
	size_t in_cap = 0;
	xout o = { 0 };

	for (;;) {
		ssize_t n = read_record(ca->fd, &in, &in_cap);

		if (n < 0)
			break;
		handle_call(s, ca->fd, in, (size_t)n, &o);
		if (o.cap > 4 * 1024 * 1024) { /* do not hold on to a rare huge reply buffer */
			free(o.buf);
			memset(&o, 0, sizeof(o));
		}
	}
	pthread_mutex_lock(&s->conn_lock);
	s->conn_fds[ca->slot] = -1;
	pthread_mutex_unlock(&s->conn_lock);
	close(ca->fd);
	free(in);
	free(o.buf);
	free(ca);
	return NULL;
}

static void *accept_main(void *arg)
{
	nfs_server *s = arg;

	for (;;) {
		struct pollfd pfd = { .fd = s->listen_fd, .events = POLLIN };
		int fd, one = 1, slot, stopping;
		struct conn_arg *ca;
		pthread_t t;
		pthread_attr_t attr;

		/* close() does not wake a blocked accept() on macOS, so poll with a timeout. */
		if (poll(&pfd, 1, 250) < 0 && errno != EINTR)
			return NULL;
		pthread_mutex_lock(&s->conn_lock);
		stopping = s->stopping;
		pthread_mutex_unlock(&s->conn_lock);
		if (stopping)
			return NULL;
		if (!(pfd.revents & POLLIN))
			continue;
		fd = accept(s->listen_fd, NULL, NULL);
		if (fd < 0) {
			if (errno == EINTR || errno == ECONNABORTED || errno == EAGAIN)
				continue;
			return NULL;
		}
		fcntl(fd, F_SETFD, FD_CLOEXEC);
		fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
		setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
		setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));

		pthread_mutex_lock(&s->conn_lock);
		for (slot = 0; slot < 64 && s->conn_fds[slot] >= 0; slot++)
			;
		if (slot < 64 && !s->stopping)
			s->conn_fds[slot] = fd;
		else
			slot = -1;
		pthread_mutex_unlock(&s->conn_lock);
		ca = slot >= 0 ? malloc(sizeof(*ca)) : NULL;
		if (!ca) {
			if (slot >= 0) {
				pthread_mutex_lock(&s->conn_lock);
				s->conn_fds[slot] = -1;
				pthread_mutex_unlock(&s->conn_lock);
			}
			close(fd);
			continue;
		}
		ca->s = s;
		ca->fd = fd;
		ca->slot = slot;
		pthread_attr_init(&attr);
		pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
		if (pthread_create(&t, &attr, conn_main, ca)) {
			pthread_mutex_lock(&s->conn_lock);
			s->conn_fds[slot] = -1;
			pthread_mutex_unlock(&s->conn_lock);
			close(fd);
			free(ca);
		}
		pthread_attr_destroy(&attr);
	}
}

nfs_server *nfs_server_start(const nfs_config *cfg, const char *sock_path, int *tcp_port)
{
	nfs_server *s = calloc(1, sizeof(*s));
	struct timespec now;
	uint64_t serial;
	int i, one = 1;

	if (!s)
		return NULL;
	s->cfg = *cfg;
	s->listen_fd = -1;
	for (i = 0; i < 64; i++)
		s->conn_fds[i] = -1;
	pthread_mutex_init(&s->lock, NULL);
	pthread_mutex_init(&s->conn_lock, NULL);
	clock_gettime(CLOCK_REALTIME, &now);
	serial = qvol_serial(cfg->vol);
	/* Handles are tied to this volume and this server run. */
	s->fh_tag = (uint32_t)(serial ^ (serial >> 32)) ^ (uint32_t)now.tv_sec ^ ((uint32_t)getpid() << 16);
	memcpy(s->write_verf, &now.tv_sec, 4);
	memcpy(s->write_verf + 4, &now.tv_nsec, 4);

	if (sock_path) {
		struct sockaddr_un sun;

		if (strlen(sock_path) >= sizeof(sun.sun_path)) {
			errno = ENAMETOOLONG;
			goto fail;
		}
		memset(&sun, 0, sizeof(sun));
		sun.sun_family = AF_UNIX;
		strcpy(sun.sun_path, sock_path);
		unlink(sock_path);
		s->listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
		if (s->listen_fd < 0)
			goto fail;
		if (bind(s->listen_fd, (struct sockaddr *)&sun, sizeof(sun)))
			goto fail;
		chmod(sock_path, 0600);
		s->sock_path = strdup(sock_path);
	} else {
		struct sockaddr_in sin;
		socklen_t slen = sizeof(sin);

		memset(&sin, 0, sizeof(sin));
		sin.sin_family = AF_INET;
		sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		sin.sin_port = htons((uint16_t)*tcp_port);
		s->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
		if (s->listen_fd < 0)
			goto fail;
		setsockopt(s->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		if (bind(s->listen_fd, (struct sockaddr *)&sin, sizeof(sin))
		    || getsockname(s->listen_fd, (struct sockaddr *)&sin, &slen))
			goto fail;
		*tcp_port = ntohs(sin.sin_port);
	}
	fcntl(s->listen_fd, F_SETFD, FD_CLOEXEC);
	fcntl(s->listen_fd, F_SETFL, O_NONBLOCK);
	if (listen(s->listen_fd, 16))
		goto fail;
	if (pthread_create(&s->accept_thread, NULL, accept_main, s))
		goto fail;
	return s;
fail:
	if (s->listen_fd >= 0)
		close(s->listen_fd);
	free(s->sock_path);
	free(s);
	return NULL;
}

int nfs_server_was_mounted(nfs_server *s)
{
	int v;

	pthread_mutex_lock(&s->lock);
	v = s->mounted;
	pthread_mutex_unlock(&s->lock);
	return v;
}

int nfs_server_was_unmounted(nfs_server *s)
{
	int v;

	pthread_mutex_lock(&s->lock);
	v = s->unmounted;
	pthread_mutex_unlock(&s->lock);
	return v;
}

unsigned long nfs_server_ops(nfs_server *s)
{
	unsigned long v;

	pthread_mutex_lock(&s->lock);
	v = s->ops;
	pthread_mutex_unlock(&s->lock);
	return v;
}

void nfs_server_stop(nfs_server *s)
{
	int i;

	/* Taking the lock waits for the operation in flight, if any. */
	pthread_mutex_lock(&s->lock);
	pthread_mutex_lock(&s->conn_lock);
	s->stopping = 1;
	pthread_mutex_unlock(&s->conn_lock);
	pthread_mutex_unlock(&s->lock);

	pthread_join(s->accept_thread, NULL);
	close(s->listen_fd);
	pthread_mutex_lock(&s->conn_lock);
	for (i = 0; i < 64; i++)
		if (s->conn_fds[i] >= 0)
			shutdown(s->conn_fds[i], SHUT_RDWR);
	pthread_mutex_unlock(&s->conn_lock);
	if (s->sock_path) {
		unlink(s->sock_path);
		free(s->sock_path);
	}
	/* The server object is intentionally not freed: detached connection
	 * threads may still be unwinding and the process is about to exit. */
}
