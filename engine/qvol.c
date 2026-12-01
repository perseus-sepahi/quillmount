/*
 * qvol - inode-addressed file system operations on top of libntfs-3g.
 *
 * Copyright (c) 2026 Perseus Sepahi
 * Licensed under the GNU GPL v2 or later (links against libntfs-3g).
 *
 * Rules inherited from libntfs-3g that shape this file:
 *   - an MFT record must never be open twice at the same time (each open
 *     yields a private copy of the record, the last writer would win), so no
 *     inode is ever kept open across operations and helpers reuse a pointer
 *     when two arguments name the same record;
 *   - a child is closed with ntfs_inode_close_in_dir() while its parent is
 *     open, because syncing the child's file name would otherwise open the
 *     parent a second time;
 *   - ntfs_delete() always closes both inodes it is given.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>

#include "types.h"
#include "layout.h"
#include "volume.h"
#include "inode.h"
#include "attrib.h"
#include "dir.h"
#include "unistr.h"
#include "reparse.h"
#include "ntfstime.h"
#include "cache.h"
#include "mft.h"
#include "logging.h"
#include "misc.h"

#include "qio.h"
#include "qvol.h"

struct qvol {
	ntfs_volume *vol;
	char *mountpoint;
	char *label;
	uint64_t serial;
	const char *ro_reason;
	unsigned tmp_seq;
	ntfschar *ad_name;   /* "AppleDouble" */
	int ad_len;
};

#define ERRNO() (errno ? errno : EIO)

/* ------------------------------------------------------------------ names */

/*
 * Characters Windows refuses in file names are stored in the Unicode private
 * use area, using the same table as Services for Macintosh, the macOS SMB
 * client and Linux cifs ("mapposix"). A Mac name such as "a:b" therefore
 * stays valid on Windows and round-trips unchanged.
 */
static ntfschar sfm_map(unsigned c)
{
	switch (c) {
	case '"': return 0xF020;
	case '*': return 0xF021;
	case ':': return 0xF022;
	case '<': return 0xF023;
	case '>': return 0xF024;
	case '?': return 0xF025;
	case '\\': return 0xF026;
	case '|': return 0xF027;
	}
	if (c >= 1 && c < 0x20)
		return 0xF000 + c;
	return 0;
}

static unsigned sfm_unmap(unsigned c)
{
	static const char tbl[] = { '"', '*', ':', '<', '>', '?', '\\', '|', ' ', '.' };

	if (c >= 0xF001 && c <= 0xF01F)
		return c - 0xF000;
	if (c >= 0xF020 && c <= 0xF029)
		return (unsigned char)tbl[c - 0xF020];
	return c;
}

/*
 * Convert a client name to UTF-16. *mapped receives the Windows-safe form,
 * *literal (optional) the untranslated form when it differs, so that files
 * created elsewhere with raw reserved characters can still be reached.
 */
static int name_in(const char *utf8, ntfschar **mapped, ntfschar **literal)
{
	char *nfc = NULL;
	ntfschar *u = NULL;
	int len, i, changed = 0;

	if (literal)
		*literal = NULL;
	*mapped = NULL;
	/* Windows expects precomposed names; macOS callers often send NFD. */
	if (ntfs_macosx_normalize_utf8(utf8, &nfc, 1) < 0)
		nfc = NULL;
	len = ntfs_mbstoucs(nfc ? nfc : utf8, &u);
	free(nfc);
	if (len < 0)
		return -ERRNO();
	if (len == 0 || len > NTFS_MAX_NAME_LEN) {
		free(u);
		return len ? -ENAMETOOLONG : -EINVAL;
	}
	if (literal) {
		*literal = malloc(len * sizeof(ntfschar));
		if (!*literal) {
			free(u);
			return -ENOMEM;
		}
		memcpy(*literal, u, len * sizeof(ntfschar));
	}
	for (i = 0; i < len; i++) {
		ntfschar m = sfm_map(le16_to_cpu(u[i]));
		if (m) {
			u[i] = cpu_to_le16(m);
			changed = 1;
		}
	}
	/* A trailing dot or space is silently dropped by Win32. */
	if (le16_to_cpu(u[len - 1]) == ' ') {
		u[len - 1] = cpu_to_le16(0xF028);
		changed = 1;
	} else if (le16_to_cpu(u[len - 1]) == '.' && !(len == 1)
		   && !(len == 2 && le16_to_cpu(u[0]) == '.')) {
		u[len - 1] = cpu_to_le16(0xF029);
		changed = 1;
	}
	if (literal && !changed) {
		free(*literal);
		*literal = NULL;
	}
	*mapped = u;
	return len;
}

static char *name_out(const ntfschar *name, int len)
{
	ntfschar *tmp = malloc((len ? len : 1) * sizeof(ntfschar));
	char *out = NULL;
	int i;

	if (!tmp)
		return NULL;
	for (i = 0; i < len; i++)
		tmp[i] = cpu_to_le16(sfm_unmap(le16_to_cpu(name[i])));
	if (ntfs_ucstombs(tmp, len, &out, 0) < 0)
		out = NULL;
	free(tmp);
	return out;
}

/* ----------------------------------------------------------------- inodes */

static uint64_t ref_of(ntfs_inode *ni)
{
	return MK_MREF(ni->mft_no, le16_to_cpu(ni->mrec->sequence_number));
}

static int is_dir(ntfs_inode *ni)
{
	return (ni->mrec->flags & MFT_RECORD_IS_DIRECTORY) != 0;
}

static ntfs_inode *iopen(qvol *v, uint64_t ref, int *err)
{
	u64 no = MREF(ref);
	u16 seq = MSEQNO(ref);
	ntfs_inode *ni;

	/* System files ($MFT, $Bitmap, ...) are never reachable. */
	if (no != FILE_root && no < FILE_first_user) {
		*err = ESTALE;
		return NULL;
	}
	ni = ntfs_inode_open(v->vol, no);
	if (!ni) {
		*err = (errno == ENOMEM) ? ENOMEM : (errno == EIO ? EIO : ESTALE);
		return NULL;
	}
	if (ni->mrec->base_mft_record
	    || (seq && le16_to_cpu(ni->mrec->sequence_number) != seq)) {
		ntfs_inode_close(ni);
		*err = ESTALE;
		return NULL;
	}
	return ni;
}

static int intx_symlink(ntfs_inode *ni, char **target)
{
	ntfs_attr *na;
	INTX_FILE *intx;
	int res = 0;

	*target = NULL;
	na = ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0);
	if (!na)
		return 0;
	if ((u64)na->data_size > sizeof(INTX_FILE_TYPES)
	    && (u64)na->data_size <= sizeof(INTX_FILE_TYPES) + sizeof(ntfschar) * PATH_MAX) {
		intx = malloc(na->data_size);
		if (intx && ntfs_attr_pread(na, 0, na->data_size, intx) == na->data_size
		    && intx->magic == INTX_SYMBOLIC_LINK) {
			int n = ntfs_ucstombs(intx->target,
					(na->data_size - offsetof(INTX_FILE, target)) / sizeof(ntfschar),
					target, 0);
			if (n >= 0)
				res = 1;
			else
				*target = NULL;
		}
		free(intx);
	}
	ntfs_attr_close(na);
	return res;
}

/* Returns 1 and the target when the inode is some flavour of symlink. */
static int symlink_target(qvol *v, ntfs_inode *ni, char **target)
{
	*target = NULL;
	if (ni->flags & FILE_ATTR_REPARSE_POINT) {
		/* Junctions, native symlinks and WSL symlinks. */
		*target = ntfs_make_symlink(ni, v->mountpoint ? v->mountpoint : "/");
		return *target != NULL;
	}
	if (!is_dir(ni) && (ni->flags & FILE_ATTR_SYSTEM))
		return intx_symlink(ni, target);
	return 0;
}

static void fill_attr(qvol *v, ntfs_inode *ni, qattr *a)
{
	char *target;

	memset(a, 0, sizeof(*a));
	a->ref = ref_of(ni);
	a->winattr = le32_to_cpu(ni->flags);
	a->atime = ntfs2timespec(ni->last_access_time);
	a->mtime = ntfs2timespec(ni->last_data_change_time);
	a->ctime = ntfs2timespec(ni->last_mft_change_time);
	a->crtime = ntfs2timespec(ni->creation_time);

	if (symlink_target(v, ni, &target)) {
		a->type = QT_LNK;
		a->nlink = 1;
		a->size = strlen(target);
		free(target);
		return;
	}
	if (is_dir(ni)) {
		ntfs_attr *na = ntfs_attr_open(ni, AT_INDEX_ALLOCATION, NTFS_INDEX_I30, 4);

		a->type = QT_DIR;
		a->nlink = 1; /* "unknown" for tools that use it to prune walks */
		a->size = ni->vol->cluster_size;
		if (na) {
			a->size = na->data_size;
			a->used = na->allocated_size;
			ntfs_attr_close(na);
		}
		return;
	}
	a->type = QT_REG;
	a->nlink = le16_to_cpu(ni->mrec->link_count);
	if (!a->nlink)
		a->nlink = 1;
	a->size = ni->data_size;
	a->used = ni->allocated_size;
}

/* Attributes of the AppleDouble stream of an open inode; ENOENT if it has none. */
static int fill_attr_ad(qvol *v, ntfs_inode *ni, qattr *a)
{
	ntfs_attr *na = ntfs_attr_open(ni, AT_DATA, v->ad_name, v->ad_len);

	if (!na)
		return errno == ENOENT ? ENOENT : ERRNO();
	memset(a, 0, sizeof(*a));
	a->ref = ref_of(ni);
	a->ad = 1;
	a->type = QT_REG;
	a->nlink = 1;
	a->size = na->data_size;
	a->used = na->allocated_size;
	a->atime = ntfs2timespec(ni->last_access_time);
	a->mtime = ntfs2timespec(ni->last_mft_change_time);
	a->ctime = a->mtime;
	a->crtime = ntfs2timespec(ni->creation_time);
	ntfs_attr_close(na);
	return 0;
}

static int is_ad_name(const char *name)
{
	return name[0] == '.' && name[1] == '_' && name[2];
}

/*
 * Look a name up in an open directory. On success *found is the UTF-16 form
 * that matched (mapped or literal) and *inum the MFT reference.
 * On ENOENT *found is the mapped form, ready to be used for a create.
 */
static int lookup_in(ntfs_inode *dir_ni, const char *name, ntfschar **found,
		int *found_len, u64 *inum)
{
	ntfschar *mapped, *literal;
	int len = name_in(name, &mapped, &literal);
	u64 r;

	*found = NULL;
	if (len < 0)
		return -len;
	r = ntfs_inode_lookup_by_name(dir_ni, mapped, len);
	if (r == (u64)-1 && literal) {
		r = ntfs_inode_lookup_by_name(dir_ni, literal, len);
		if (r != (u64)-1) {
			free(mapped);
			mapped = literal;
			literal = NULL;
		}
	}
	free(literal);
	*found = mapped;
	*found_len = len;
	if (r == (u64)-1)
		return errno == ENOENT ? ENOENT : ERRNO();
	*inum = r;
	return 0;
}

/* ------------------------------------------------------------ open / close */

qvol *qvol_open(const char *device, const qvol_opts *opts, char *err, size_t errlen)
{
	struct ntfs_device *dev;
	ntfs_volume *vol;
	qvol *v;
	u8 boot[512];
	unsigned long flags = NTFS_MNT_RECOVER;

	ntfs_log_set_handler(ntfs_log_handler_stderr);
	ntfs_set_locale();
	/*
	 * libntfs-3g's macOS default decomposes (NFD) every name it returns, as
	 * HFS+ did. Like APFS we return names exactly as stored; composing on the
	 * way in is done explicitly by name_in().
	 */
	ntfs_macosx_normalize_filenames(0);

	dev = qio_device_new(device, opts->fd);
	if (!dev) {
		snprintf(err, errlen, "out of memory");
		return NULL;
	}
	flags |= opts->readonly ? NTFS_MNT_RDONLY : NTFS_MNT_MAY_RDONLY;
	vol = ntfs_device_mount(dev, flags);
	if (!vol) {
		int e = errno;

		ntfs_device_free(dev);
		switch (ntfs_volume_error(e)) {
		case NTFS_VOLUME_NOT_NTFS:
			snprintf(err, errlen, "not an NTFS volume");
			break;
		case NTFS_VOLUME_CORRUPT:
			snprintf(err, errlen, "the volume is corrupt; run chkdsk /f on Windows");
			break;
		case NTFS_VOLUME_HIBERNATED:
			snprintf(err, errlen, "Windows is hibernated on this volume");
			break;
		case NTFS_VOLUME_UNCLEAN_UNMOUNT:
			snprintf(err, errlen, "the volume was not cleanly unmounted");
			break;
		case NTFS_VOLUME_LOCKED:
			snprintf(err, errlen, "the device is busy (already mounted?)");
			break;
		default:
			snprintf(err, errlen, "cannot open volume: %s", strerror(e));
		}
		return NULL;
	}
	v = calloc(1, sizeof(*v));
	if (!v) {
		ntfs_umount(vol, TRUE);
		snprintf(err, errlen, "out of memory");
		return NULL;
	}
	v->vol = vol;
	ntfs_create_lru_caches(vol);
	NVolClearCompression(vol);
	ntfs_set_shown_files(vol, FALSE, TRUE, FALSE);
	/* Windows semantics: names are case preserving but not case sensitive. */
	ntfs_set_ignore_case(vol);
	if (ntfs_volume_get_free_space(vol)) {
		snprintf(err, errlen, "cannot read the cluster bitmap: %s", strerror(errno));
		qvol_close(v);
		return NULL;
	}
	vol->free_mft_records = ntfs_attr_get_free_bits(vol->mftbmp_na);
	if (vol->free_mft_records >= 0)
		vol->free_mft_records +=
			(vol->mftbmp_na->allocated_size - vol->mftbmp_na->data_size) << 3;

	if (NVolReadOnly(vol) && !opts->readonly)
		v->ro_reason = NDevReadOnly(vol->dev)
			? "the device is write protected"
			: "Windows is hibernated or used Fast Startup; shut Windows down "
			  "fully (shutdown /s /f /t 0) to enable writing";
	if (opts->mountpoint)
		v->mountpoint = strdup(opts->mountpoint);
	v->label = strdup(vol->vol_name && vol->vol_name[0] ? vol->vol_name : "Untitled");
	if (vol->dev->d_ops->pread(vol->dev, boot, sizeof(boot), 0) == sizeof(boot))
		memcpy(&v->serial, boot + 0x48, 8);
	v->tmp_seq = (unsigned)getpid() << 12;
	v->ad_len = ntfs_mbstoucs("AppleDouble", &v->ad_name);
	if (v->ad_len < 0) {
		snprintf(err, errlen, "out of memory");
		qvol_close(v);
		return NULL;
	}
	return v;
}

int qvol_close(qvol *v)
{
	int res = 0;

	if (!v)
		return 0;
	if (v->vol && ntfs_umount(v->vol, FALSE)) {
		res = ERRNO();
		ntfs_umount(v->vol, TRUE);
	}
	free(v->mountpoint);
	free(v->label);
	free(v->ad_name);
	free(v);
	return res;
}

void qvol_set_mountpoint(qvol *v, const char *mountpoint)
{
	free(v->mountpoint);
	v->mountpoint = mountpoint ? strdup(mountpoint) : NULL;
}

uint64_t qvol_root(qvol *v)
{
	int err;
	ntfs_inode *ni = iopen(v, FILE_root, &err);
	uint64_t ref = FILE_root;

	if (ni) {
		ref = ref_of(ni);
		ntfs_inode_close(ni);
	}
	return ref;
}

int qvol_readonly(qvol *v) { return NVolReadOnly(v->vol) != 0; }
const char *qvol_label(qvol *v) { return v->label; }
uint64_t qvol_serial(qvol *v) { return v->serial; }
const char *qvol_ro_reason(qvol *v) { return v->ro_reason; }

/* -------------------------------------------------------------- operations */

int qv_getattr(qvol *v, uint64_t ref, int ad, qattr *out)
{
	int err = 0;
	ntfs_inode *ni = iopen(v, ref, &err);

	if (!ni)
		return err;
	if (ad)
		err = fill_attr_ad(v, ni, out) ? ESTALE : 0;
	else
		fill_attr(v, ni, out);
	ntfs_inode_close(ni);
	return err;
}

int qv_lookup(qvol *v, uint64_t dir, const char *name, qattr *out)
{
	int err, len, want_ad = 0;
	ntfs_inode *dir_ni, *ni;
	ntfschar *found;
	u64 inum;

	dir_ni = iopen(v, dir, &err);
	if (!dir_ni)
		return err;
	if (!is_dir(dir_ni)) {
		ntfs_inode_close(dir_ni);
		return ENOTDIR;
	}
	if (!strcmp(name, ".")) {
		fill_attr(v, dir_ni, out);
		ntfs_inode_close(dir_ni);
		return 0;
	}
	if (!strcmp(name, "..")) {
		if (dir_ni->mft_no == FILE_root) {
			fill_attr(v, dir_ni, out);
			ntfs_inode_close(dir_ni);
			return 0;
		}
		ni = ntfs_dir_parent_inode(dir_ni);
		err = ni ? 0 : ERRNO();
		if (ni) {
			fill_attr(v, ni, out);
			ntfs_inode_close(ni);
		}
		ntfs_inode_close(dir_ni);
		return err;
	}
	err = lookup_in(dir_ni, name, &found, &len, &inum);
	free(found);
	if (err == ENOENT && is_ad_name(name)) {
		/* No real "._name" file: is there a stream on "name"? */
		want_ad = 1;
		err = lookup_in(dir_ni, name + 2, &found, &len, &inum);
		free(found);
	}
	if (!err) {
		if (MREF(inum) < FILE_first_user) {
			err = ENOENT;
		} else if (MREF(inum) == dir_ni->mft_no) {
			if (want_ad)
				err = ENOENT;
			else
				fill_attr(v, dir_ni, out);
		} else {
			ni = ntfs_inode_open(v->vol, MREF(inum));
			if (ni) {
				if (want_ad)
					err = fill_attr_ad(v, ni, out);
				else
					fill_attr(v, ni, out);
				ntfs_inode_close_in_dir(ni, dir_ni);
			} else {
				err = ERRNO();
			}
		}
	}
	ntfs_inode_close(dir_ni);
	return err;
}

int qv_readlink(qvol *v, uint64_t ref, char **target)
{
	int err;
	ntfs_inode *ni = iopen(v, ref, &err);

	if (!ni)
		return err;
	err = symlink_target(v, ni, target) ? 0 : EINVAL;
	ntfs_inode_close(ni);
	return err;
}

int qv_read(qvol *v, uint64_t ref, int ad, uint64_t off, void *buf, uint32_t len,
		uint32_t *nread, int *eof)
{
	int err = 0;
	ntfs_inode *ni = iopen(v, ref, &err);
	ntfs_attr *na;
	uint32_t total = 0;

	*nread = 0;
	*eof = 1;
	if (!ni)
		return err;
	if (is_dir(ni) && !ad) {
		ntfs_inode_close(ni);
		return EISDIR;
	}
	na = ad ? ntfs_attr_open(ni, AT_DATA, v->ad_name, v->ad_len)
		: ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0);
	if (!na) {
		/* no unnamed data stream: an empty file; no AppleDouble stream: gone */
		err = (errno == ENOENT) ? (ad ? ESTALE : 0) : ERRNO();
		ntfs_inode_close(ni);
		return err;
	}
	if ((na->data_flags & ATTR_IS_ENCRYPTED) && !(na->data_flags & ATTR_COMPRESSION_MASK)) {
		err = EACCES; /* EFS: only ciphertext is on disk */
		goto out;
	}
	if ((s64)off < na->data_size) {
		if (off + len > (uint64_t)na->data_size)
			len = na->data_size - off;
		while (len) {
			s64 r = ntfs_attr_pread(na, off, len, (u8 *)buf + total);
			if (r < 0 || (r == 0 && len)) {
				if (r < 0 && !total)
					err = ERRNO();
				break;
			}
			total += r;
			off += r;
			len -= r;
		}
	}
	*nread = total;
	*eof = (s64)off >= na->data_size;
out:
	ntfs_attr_close(na);
	ntfs_inode_close(ni);
	return err;
}

int qv_write(qvol *v, uint64_t ref, int ad, uint64_t off, const void *buf, uint32_t len,
		qattr *post)
{
	int err = 0;
	ntfs_inode *ni;
	ntfs_attr *na;
	uint32_t total = 0;

	if (NVolReadOnly(v->vol))
		return EROFS;
	ni = iopen(v, ref, &err);
	if (!ni)
		return err;
	if (is_dir(ni) && !ad) {
		ntfs_inode_close(ni);
		return EISDIR;
	}
	if (ad) {
		na = ntfs_attr_open(ni, AT_DATA, v->ad_name, v->ad_len);
		if (!na && errno == ENOENT)
			errno = ESTALE;
	} else {
		na = ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0);
		if (!na && errno == ENOENT
		    && !ntfs_attr_add(ni, AT_DATA, AT_UNNAMED, 0, NULL, 0))
			na = ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0);
	}
	if (!na) {
		err = ERRNO();
		ntfs_inode_close(ni);
		return err;
	}
	if (na->data_flags & ATTR_IS_ENCRYPTED) {
		err = EACCES;
		goto out;
	}
	while (total < len) {
		s64 r = ntfs_attr_pwrite(na, off + total, len - total, (const u8 *)buf + total);
		if (r <= 0) {
			err = r < 0 ? ERRNO() : ENOSPC;
			break;
		}
		total += r;
	}
	if ((na->data_flags & ATTR_COMPRESSION_MASK) && ntfs_attr_pclose(na) && !err)
		err = ERRNO();
	if (total && ad) {
		/* Like a native xattr change: the file's own mtime is left alone. */
		ntfs_inode_update_times(ni, NTFS_UPDATE_CTIME);
	} else if (total) {
		ntfs_inode_update_times(ni, NTFS_UPDATE_MCTIME);
		ni->flags |= FILE_ATTR_ARCHIVE;
	}
out:
	ntfs_attr_close(na);
	if (post && (!ad || fill_attr_ad(v, ni, post)))
		fill_attr(v, ni, post);
	if (ntfs_inode_close(ni) && !err)
		err = ERRNO();
	return err;
}

int qv_setattr(qvol *v, uint64_t ref, int ad, const qsetattr *set, qattr *post)
{
	int err = 0;
	ntfs_inode *ni;

	if (NVolReadOnly(v->vol))
		return EROFS;
	ni = iopen(v, ref, &err);
	if (!ni)
		return err;
	if (set->mask & QSET_SIZE) {
		ntfs_attr *na;

		if (is_dir(ni) && !ad) {
			err = EISDIR;
			goto out;
		}
		if (ad) {
			na = ntfs_attr_open(ni, AT_DATA, v->ad_name, v->ad_len);
			if (!na && errno == ENOENT)
				errno = ESTALE;
		} else {
			na = ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0);
			if (!na && errno == ENOENT
			    && !ntfs_attr_add(ni, AT_DATA, AT_UNNAMED, 0, NULL, 0))
				na = ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0);
		}
		if (!na) {
			err = ERRNO();
			goto out;
		}
		if ((uint64_t)na->data_size != set->size) {
			if (ntfs_attr_truncate(na, set->size))
				err = ERRNO();
			else
				ntfs_inode_update_times(ni, ad ? NTFS_UPDATE_CTIME : NTFS_UPDATE_MCTIME);
			if ((na->data_flags & ATTR_COMPRESSION_MASK) && !err)
				ntfs_attr_pclose(na);
		}
		ntfs_attr_close(na);
		if (err)
			goto out;
	}
	if (!ad && (set->mask & (QSET_ATIME | QSET_MTIME))) {
		if (set->mask & QSET_ATIME)
			ni->last_access_time = timespec2ntfs(set->atime);
		if (set->mask & QSET_MTIME)
			ni->last_data_change_time = timespec2ntfs(set->mtime);
		ntfs_inode_update_times(ni, NTFS_UPDATE_CTIME);
	}
out:
	if (post && (!ad || fill_attr_ad(v, ni, post)))
		fill_attr(v, ni, post);
	if (ntfs_inode_close(ni) && !err)
		err = ERRNO();
	return err;
}

/*
 * AppleDouble helpers working on the base file "name" for a given "._name".
 * op: 0 = create the stream, 1 = remove it, 2 = only test for it.
 * Returns ENOENT when the base file or (for 1 and 2) the stream is missing.
 */
static int ad_op(qvol *v, ntfs_inode *dir_ni, const char *adname, int op, qattr *out)
{
	ntfschar *found;
	int len, err;
	u64 inum;
	ntfs_inode *ni;

	err = lookup_in(dir_ni, adname + 2, &found, &len, &inum);
	free(found);
	if (err)
		return err;
	if (MREF(inum) < FILE_first_user || MREF(inum) == dir_ni->mft_no)
		return ENOENT;
	ni = ntfs_inode_open(v->vol, MREF(inum));
	if (!ni)
		return ERRNO();
	if (ntfs_attr_exist(ni, AT_DATA, v->ad_name, v->ad_len)) {
		if (op == 0)
			err = EEXIST;
		else if (op == 1 && ntfs_attr_remove(ni, AT_DATA, v->ad_name, v->ad_len))
			err = ERRNO();
	} else if (op == 0) {
		if (ntfs_attr_add(ni, AT_DATA, v->ad_name, v->ad_len, NULL, 0))
			err = ERRNO();
	} else {
		err = ENOENT;
	}
	if (!err && op != 2)
		ntfs_inode_update_times(ni, NTFS_UPDATE_CTIME);
	if (!err && out && op != 1)
		err = fill_attr_ad(v, ni, out);
	if (ntfs_inode_close_in_dir(ni, dir_ni) && !err)
		err = ERRNO();
	return err;
}

int qv_create(qvol *v, uint64_t dir, const char *name, int type,
		const char *symlink_target_path, qattr *out)
{
	int err, len;
	ntfs_inode *dir_ni, *ni = NULL;
	ntfschar *uname = NULL, *utarget = NULL;
	u64 inum;

	if (NVolReadOnly(v->vol))
		return EROFS;
	if (type != QT_REG && type != QT_DIR && type != QT_LNK)
		return ENOTSUP;
	dir_ni = iopen(v, dir, &err);
	if (!dir_ni)
		return err;
	if (!is_dir(dir_ni)) {
		err = ENOTDIR;
		goto out;
	}
	if (dir_ni->flags & FILE_ATTR_REPARSE_POINT) {
		err = ENOTSUP;
		goto out;
	}
	err = lookup_in(dir_ni, name, &uname, &len, &inum);
	if (!err) {
		err = EEXIST;
		goto out;
	}
	if (err != ENOENT)
		goto out;
	if (type == QT_REG && is_ad_name(name)) {
		/* Becomes a stream when the base file exists, a plain file otherwise. */
		err = ad_op(v, dir_ni, name, 0, out);
		if (err != ENOENT)
			goto out;
	}
	err = 0;
	/* Reserved device names (CON, NUL, COM1, ...) cannot be mapped away. */
	if (ntfs_forbidden_names(v->vol, uname, len, TRUE)) {
		err = EINVAL;
		goto out;
	}
	ni = ntfs_create(dir_ni, const_cpu_to_le32(0), uname, len,
			type == QT_DIR ? S_IFDIR : S_IFREG);
	if (!ni) {
		err = ERRNO();
		goto out;
	}
	if (type == QT_LNK) {
		/* WSL-style symlink: a reparse point Windows tolerates and WSL follows. */
		int tlen = ntfs_mbstoucs(symlink_target_path, &utarget);

		if (tlen < 0 || ntfs_reparse_set_wsl_symlink(ni, utarget, tlen)) {
			err = ERRNO();
			ntfs_delete(v->vol, NULL, ni, dir_ni, uname, len);
			ni = dir_ni = NULL;
			goto out;
		}
	}
	if (type == QT_REG)
		ni->flags |= FILE_ATTR_ARCHIVE;
	NInoSetDirty(ni);
	if (out)
		fill_attr(v, ni, out);
	if (ntfs_inode_close_in_dir(ni, dir_ni))
		err = ERRNO();
	ntfs_inode_update_times(dir_ni, NTFS_UPDATE_MCTIME);
out:
	free(uname);
	free(utarget);
	if (dir_ni && ntfs_inode_close(dir_ni) && !err)
		err = ERRNO();
	return err;
}

/* Remove one name. type_check: 0 = file expected, 1 = directory, -1 = any. */
static int k_unlink(qvol *v, uint64_t dir, const ntfschar *uname, int len, int type_check)
{
	int err;
	ntfs_inode *dir_ni, *ni;
	u64 inum;

	dir_ni = iopen(v, dir, &err);
	if (!dir_ni)
		return err;
	if (dir_ni->mft_no == FILE_Extend) {
		ntfs_inode_close(dir_ni);
		return EPERM;
	}
	inum = ntfs_inode_lookup_by_name(dir_ni, uname, len);
	if (inum == (u64)-1) {
		err = ERRNO();
		ntfs_inode_close(dir_ni);
		return err;
	}
	if (MREF(inum) < FILE_first_user || MREF(inum) == dir_ni->mft_no) {
		ntfs_inode_close(dir_ni);
		return EPERM;
	}
	ni = ntfs_inode_open(v->vol, MREF(inum));
	if (!ni) {
		err = ERRNO();
		ntfs_inode_close(dir_ni);
		return err;
	}
	if (type_check >= 0 && is_dir(ni) != type_check) {
		/* A directory symlink (junction) is removed like a file. */
		if (!(type_check == 0 && (ni->flags & FILE_ATTR_REPARSE_POINT))) {
			err = is_dir(ni) ? EISDIR : ENOTDIR;
			ntfs_inode_close_in_dir(ni, dir_ni);
			ntfs_inode_close(dir_ni);
			return err;
		}
	}
	/* ntfs_delete() closes both inodes whatever happens. */
	if (ntfs_delete(v->vol, NULL, ni, dir_ni, uname, len))
		return ERRNO();
	return 0;
}

static int k_link(qvol *v, u64 inum, uint64_t dir, const ntfschar *uname, int len)
{
	int err = 0;
	ntfs_inode *dir_ni, *ni;

	if (MREF(inum) == MREF(dir))
		return EINVAL;
	dir_ni = iopen(v, dir, &err);
	if (!dir_ni)
		return err;
	if (!is_dir(dir_ni)) {
		ntfs_inode_close(dir_ni);
		return ENOTDIR;
	}
	ni = ntfs_inode_open(v->vol, MREF(inum));
	if (!ni) {
		err = ERRNO();
		ntfs_inode_close(dir_ni);
		return err;
	}
	if (ntfs_link(ni, dir_ni, uname, len)) {
		err = ERRNO();
	} else {
		ntfs_inode_update_times(ni, NTFS_UPDATE_CTIME);
		ntfs_inode_update_times(dir_ni, NTFS_UPDATE_MCTIME);
	}
	if (ntfs_inode_close_in_dir(ni, dir_ni) && !err)
		err = ERRNO();
	if (ntfs_inode_close(dir_ni) && !err)
		err = ERRNO();
	return err;
}

int qv_remove(qvol *v, uint64_t dir, const char *name, int want_dir)
{
	int err, len;
	ntfs_inode *dir_ni;
	ntfschar *uname = NULL;
	u64 inum;

	if (NVolReadOnly(v->vol))
		return EROFS;
	if (!strcmp(name, ".") || !strcmp(name, ".."))
		return EINVAL;
	dir_ni = iopen(v, dir, &err);
	if (!dir_ni)
		return err;
	err = is_dir(dir_ni) ? lookup_in(dir_ni, name, &uname, &len, &inum) : ENOTDIR;
	if (err == ENOENT && !want_dir && is_ad_name(name)) {
		err = ad_op(v, dir_ni, name, 1, NULL);
		ntfs_inode_close(dir_ni);
		free(uname);
		return err;
	}
	ntfs_inode_close(dir_ni);
	if (!err)
		err = k_unlink(v, dir, uname, len, want_dir);
	free(uname);
	return err;
}

int qv_link(qvol *v, uint64_t ref, uint64_t dir, const char *name)
{
	int err, len;
	ntfs_inode *ni;
	ntfschar *uname = NULL;
	u64 inum;

	if (NVolReadOnly(v->vol))
		return EROFS;
	ni = iopen(v, ref, &err);
	if (!ni)
		return err;
	err = is_dir(ni) ? EPERM : 0;
	ntfs_inode_close(ni);
	if (err)
		return err;
	ni = iopen(v, dir, &err);
	if (!ni)
		return err;
	err = is_dir(ni) ? lookup_in(ni, name, &uname, &len, &inum) : ENOTDIR;
	ntfs_inode_close(ni);
	if (!err)
		err = EEXIST;
	else if (err == ENOENT)
		err = ntfs_forbidden_names(v->vol, uname, len, TRUE) ? EINVAL
			: k_link(v, ref, dir, uname, len);
	free(uname);
	return err;
}

struct name_info {
	ntfschar *uname;
	int len;
	u64 inum;
	int exists, dir, empty;
};

static int resolve(qvol *v, uint64_t dir, const char *name, struct name_info *n)
{
	int err;
	ntfs_inode *dir_ni, *ni;

	memset(n, 0, sizeof(*n));
	dir_ni = iopen(v, dir, &err);
	if (!dir_ni)
		return err;
	if (!is_dir(dir_ni)) {
		ntfs_inode_close(dir_ni);
		return ENOTDIR;
	}
	err = lookup_in(dir_ni, name, &n->uname, &n->len, &n->inum);
	if (!err) {
		n->exists = 1;
		if (MREF(n->inum) < FILE_first_user || MREF(n->inum) == dir_ni->mft_no) {
			err = EPERM;
		} else if ((ni = ntfs_inode_open(v->vol, MREF(n->inum)))) {
			n->dir = is_dir(ni) && !(ni->flags & FILE_ATTR_REPARSE_POINT);
			n->empty = n->dir ? ntfs_check_empty_dir(ni) == 0 : 1;
			ntfs_inode_close_in_dir(ni, dir_ni);
		} else {
			err = ERRNO();
		}
	} else if (err == ENOENT && n->uname) {
		err = 0;
	}
	ntfs_inode_close(dir_ni);
	if (err) {
		free(n->uname);
		n->uname = NULL;
	}
	return err;
}

/* Find the AppleDouble stream behind "._name" in a directory (no real file). */
static int ad_find(qvol *v, uint64_t dir, const char *adname, int create, qattr *out)
{
	int err;
	ntfs_inode *dir_ni = iopen(v, dir, &err);

	if (!dir_ni)
		return err;
	err = is_dir(dir_ni) ? ad_op(v, dir_ni, adname, create ? 0 : 2, out) : ENOTDIR;
	ntfs_inode_close(dir_ni);
	return err;
}

/*
 * Rename of a "._a" that only exists as a stream. After "a" was renamed to
 * "b" the stream already sits on "b", so the usual follow-up rename of the
 * sidecar has nothing left to do. Otherwise the stream is moved by copy.
 */
static int ad_rename(qvol *v, uint64_t fromdir, const char *from, uint64_t todir, const char *to)
{
	qattr sa, ta;
	qsetattr zero = { .mask = QSET_SIZE, .size = 0 };
	int serr, terr, err, eof = 0;
	uint64_t off = 0;
	uint32_t n;
	uint8_t *buf;

	if (!is_ad_name(to))
		return EPERM;
	serr = ad_find(v, fromdir, from, 0, &sa);
	terr = ad_find(v, todir, to, 0, &ta);
	if (serr == ENOENT)
		return terr ? ENOENT : 0;
	if (serr)
		return serr;
	if (!terr && ta.ref == sa.ref)
		return 0;
	if (terr == ENOENT)
		err = ad_find(v, todir, to, 1, &ta);
	else
		err = terr ? terr : qv_setattr(v, ta.ref, 1, &zero, NULL);
	if (err)
		return err == ENOENT ? EPERM : err;
	buf = malloc(1 << 20);
	if (!buf)
		return ENOMEM;
	while (!err && !eof) {
		err = qv_read(v, sa.ref, 1, off, buf, 1 << 20, &n, &eof);
		if (!err && n)
			err = qv_write(v, ta.ref, 1, off, buf, n, NULL);
		off += n;
		if (!n)
			break;
	}
	free(buf);
	if (!err) {
		int e2;
		ntfs_inode *dir_ni = iopen(v, fromdir, &e2);

		if (dir_ni) {
			ad_op(v, dir_ni, from, 1, NULL);
			ntfs_inode_close(dir_ni);
		}
	}
	return err;
}

/*
 * Would moving `moved` into `dir` put it inside itself? Walks from `dir` up
 * to the root through the parent recorded in each FILE_NAME attribute.
 * Local file systems make this check themselves; over NFS it is the server's
 * job, and without it the moved directory ends up detached in a loop.
 * Returns 0 when the move is safe, EINVAL when it is not.
 */
static int moves_into_itself(qvol *v, u64 moved, uint64_t dir)
{
	u64 cur = MREF(dir);
	int depth;

	for (depth = 0; depth < 4096; depth++) {
		ntfs_inode *ni;
		ntfs_attr_search_ctx *ctx;
		u64 parent = (u64)-1;
		int err = 0;

		if (cur == MREF(moved))
			return EINVAL;
		if (cur == FILE_root)
			return 0;
		ni = ntfs_inode_open(v->vol, cur);
		if (!ni)
			return ERRNO();
		ctx = ntfs_attr_get_search_ctx(ni, NULL);
		if (!ctx) {
			err = ERRNO();
		} else {
			if (!ntfs_attr_lookup(AT_FILE_NAME, AT_UNNAMED, 0, CASE_SENSITIVE,
					0, NULL, 0, ctx)) {
				FILE_NAME_ATTR *fn = (FILE_NAME_ATTR *)((u8 *)ctx->attr
						+ le16_to_cpu(ctx->attr->value_offset));
				parent = le64_to_cpu(fn->parent_directory);
			} else {
				err = ERRNO();
			}
			ntfs_attr_put_search_ctx(ctx);
		}
		ntfs_inode_close(ni);
		if (err)
			return err;
		if (parent == (u64)-1 || MREF(parent) == cur)
			return EIO; /* damaged chain: refuse rather than guess */
		cur = MREF(parent);
	}
	return EINVAL; /* deeper than any real tree: assume a loop */
}

/*
 * NTFS has no atomic rename: like ntfs-3g this adds the new name first and
 * removes the old one afterwards, so an interruption leaves an extra name
 * rather than a lost file. A replaced target is parked under a temporary
 * name until the new link is in place.
 */
int qv_rename(qvol *v, uint64_t fromdir, const char *from, uint64_t todir, const char *to)
{
	struct name_info s, d;
	ntfschar *tmp = NULL;
	char tmpname[48];
	int err, tmplen = 0;

	if (NVolReadOnly(v->vol))
		return EROFS;
	if (!strcmp(from, ".") || !strcmp(from, "..") || !strcmp(to, ".") || !strcmp(to, ".."))
		return EINVAL;
	err = resolve(v, fromdir, from, &s);
	if (err)
		return err;
	if (!s.exists) {
		free(s.uname);
		return is_ad_name(from) ? ad_rename(v, fromdir, from, todir, to) : ENOENT;
	}
	if (MREF(fromdir) != MREF(todir)) {
		err = moves_into_itself(v, s.inum, todir);
		if (err) {
			free(s.uname);
			return err;
		}
	}
	err = resolve(v, todir, to, &d);
	if (err) {
		free(s.uname);
		return err;
	}
	if (!d.exists && ntfs_forbidden_names(v->vol, d.uname, d.len, TRUE)) {
		err = EINVAL;
		goto out;
	}
	if (d.exists && MREF(d.inum) == MREF(s.inum)) {
		ntfschar *want = NULL;
		int wlen;

		/* Same file. Only a change of case in place needs any work. */
		if (MREF(fromdir) != MREF(todir))
			goto out;
		wlen = name_in(to, &want, NULL);
		if (wlen < 0) {
			err = -wlen;
			goto out;
		}
		if (wlen == s.len && !memcmp(want, s.uname, wlen * sizeof(ntfschar))) {
			free(want);
			goto out;
		}
		if (!ntfs_names_are_equal(want, wlen, s.uname, s.len, IGNORE_CASE,
				v->vol->upcase, v->vol->upcase_len)) {
			free(want);
			goto out; /* two hard links to one file: POSIX says do nothing */
		}
		free(d.uname);
		d.uname = want;
		d.len = wlen;
	}
	if (d.exists) {
		if (MREF(d.inum) != MREF(s.inum)) {
			if (s.dir && !d.dir) {
				err = ENOTDIR;
				goto out;
			}
			if (!s.dir && d.dir) {
				err = EISDIR;
				goto out;
			}
			if (d.dir && !d.empty) {
				err = ENOTEMPTY;
				goto out;
			}
		}
		snprintf(tmpname, sizeof(tmpname), ".quillmount-rename-%08x", ++v->tmp_seq);
		tmplen = name_in(tmpname, &tmp, NULL);
		if (tmplen < 0) {
			err = -tmplen;
			goto out;
		}
	}

	if (!d.exists) {
		err = k_link(v, s.inum, todir, d.uname, d.len);
		if (!err) {
			err = k_unlink(v, fromdir, s.uname, s.len, -1);
			if (err)
				k_unlink(v, todir, d.uname, d.len, -1);
		}
	} else if (MREF(d.inum) == MREF(s.inum)) {
		/* Case change: park under a temporary name so a link always exists. */
		err = k_link(v, s.inum, todir, tmp, tmplen);
		if (!err) {
			err = k_unlink(v, fromdir, s.uname, s.len, -1);
			if (!err) {
				err = k_link(v, s.inum, todir, d.uname, d.len);
				if (err)
					k_link(v, s.inum, fromdir, s.uname, s.len);
			}
			k_unlink(v, todir, tmp, tmplen, -1);
		}
	} else {
		ntfschar *dname = NULL;
		int dlen = name_in(to, &dname, NULL);

		if (dlen < 0) {
			err = -dlen;
			goto out;
		}
		err = k_link(v, d.inum, todir, tmp, tmplen);
		if (!err) {
			err = k_unlink(v, todir, d.uname, d.len, -1);
			if (!err) {
				err = k_link(v, s.inum, todir, dname, dlen);
				if (!err) {
					err = k_unlink(v, fromdir, s.uname, s.len, -1);
					if (err)
						k_unlink(v, todir, dname, dlen, -1);
				}
				if (err)
					k_link(v, d.inum, todir, d.uname, d.len);
			}
			/* Drops the replaced file, or the spare name after a rollback. */
			k_unlink(v, todir, tmp, tmplen, -1);
		}
		free(dname);
	}
out:
	free(tmp);
	free(s.uname);
	free(d.uname);
	return err;
}

/* ---------------------------------------------------------------- readdir */

struct rd_ctx {
	qvol *v;
	qdir_cb cb;
	void *cb_ctx;
	int at_root;
	int stopped;
	/* one entry is held back until the position of its successor is known */
	char *pend_name;
	uint64_t pend_ref;
	int pend_type;
};

static int hidden_at_root(const char *name)
{
	return !strcasecmp(name, "$RECYCLE.BIN") || !strcasecmp(name, "System Volume Information")
		|| !strcasecmp(name, "RECYCLER") || !strcasecmp(name, "$Extend");
}

static int rd_flush(struct rd_ctx *c, uint64_t next_cookie)
{
	int stop = 0;

	if (c->pend_name) {
		stop = c->cb(c->cb_ctx, c->pend_name, c->pend_ref, c->pend_type, next_cookie);
		if (!stop) {
			free(c->pend_name);
			c->pend_name = NULL;
		}
	}
	return stop;
}

static int rd_filler(void *dirent, const ntfschar *name, const int name_len,
		const int name_type, const s64 pos, const MFT_REF mref, const unsigned dt_type)
{
	struct rd_ctx *c = dirent;
	char *out;

	if (name_type == FILE_NAME_DOS)
		return 0;
	if (MREF(mref) < FILE_first_user && MREF(mref) != FILE_root)
		return 0;
	out = name_out(name, name_len);
	if (!out)
		return 0; /* unrepresentable name: skip it rather than fail the listing */
	if ((c->at_root && hidden_at_root(out)) || !strncmp(out, ".quillmount-rename-", 19)) {
		free(out);
		return 0;
	}
	if (rd_flush(c, (uint64_t)pos)) {
		free(out);
		c->stopped = 1;
		return 1;
	}
	c->pend_name = out;
	c->pend_ref = mref;
	c->pend_type = dt_type == NTFS_DT_DIR ? QT_DIR : dt_type == NTFS_DT_LNK ? QT_LNK : QT_REG;
	return 0;
}

int qv_readdir(qvol *v, uint64_t dir, uint64_t cookie, qdir_cb cb, void *ctx, int *eof)
{
	int err = 0;
	struct rd_ctx c = { .v = v, .cb = cb, .cb_ctx = ctx };
	ntfs_inode *dir_ni = iopen(v, dir, &err);
	s64 pos = (s64)cookie;

	*eof = 0;
	if (!dir_ni)
		return err;
	if (!is_dir(dir_ni)) {
		ntfs_inode_close(dir_ni);
		return ENOTDIR;
	}
	c.at_root = dir_ni->mft_no == FILE_root;
	/*
	 * In ignore-case mode libntfs-3g lower-cases every name it lists. NTFS is
	 * case preserving, so listings are produced in case-sensitive mode; only
	 * lookups are case-insensitive. (Safe: the volume lock is held.)
	 */
	NVolSetCaseSensitive(v->vol);
	if (ntfs_readdir(dir_ni, &pos, &c, rd_filler) && !c.stopped)
		err = ERRNO();
	NVolClearCaseSensitive(v->vol);
	if (!err && !c.stopped) {
		/* pos is now the end-of-directory marker: a valid resume point. */
		if (!rd_flush(&c, (uint64_t)pos))
			*eof = 1;
	}
	free(c.pend_name);
	ntfs_inode_close(dir_ni);
	return err;
}

/* ------------------------------------------------------------------- misc */

int qv_statfs(qvol *v, qstatfs *out)
{
	ntfs_volume *vol = v->vol;
	s64 free_clusters = vol->free_clusters < 0 ? 0 : vol->free_clusters;
	s64 free_recs = vol->free_mft_records < 0 ? 0 : vol->free_mft_records;
	int shift = vol->cluster_size_bits - vol->mft_record_size_bits;
	s64 room = shift >= 0 ? free_clusters << shift : free_clusters >> -shift;

	out->cluster_size = vol->cluster_size;
	out->total_bytes = (uint64_t)vol->nr_clusters << vol->cluster_size_bits;
	out->free_bytes = (uint64_t)free_clusters << vol->cluster_size_bits;
	out->free_files = free_recs + room;
	out->total_files = (vol->mftbmp_na->allocated_size << 3) + room;
	return 0;
}

int qv_sync(qvol *v)
{
	if (NVolReadOnly(v->vol))
		return 0;
	return ntfs_device_sync(v->vol->dev) ? ERRNO() : 0;
}
