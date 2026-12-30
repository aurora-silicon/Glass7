/*
 * g7ntfs.c - Pure-userspace NTFS partition-slice inspector, injector, and verifier.
 *
 * Operates strictly on a bounded byte slice [offset, offset + length) of a
 * regular file via libntfs-3g with a custom bounds-clamped ntfs_device_operations
 * backend. Never mounts any OS filesystem, never touches block/char devices,
 * never follows symlinks, never replays journals, never overwrites existing
 * guest files, refuses NTFS reparse points / EFS-encrypted target directories,
 * and refuses dirty or hibernated NTFS volumes.
 */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#if defined(__APPLE__) || defined(__DARWIN__)
#include <CommonCrypto/CommonDigest.h>
#include <sys/disk.h>
#endif

#include <ntfs-3g/attrib.h>
#include <ntfs-3g/cache.h>
#include <ntfs-3g/device.h>
#include <ntfs-3g/dir.h>
#include <ntfs-3g/endians.h>
#include <ntfs-3g/inode.h>
#include <ntfs-3g/layout.h>
#include <ntfs-3g/logfile.h>
#include <ntfs-3g/logging.h>
#include <ntfs-3g/types.h>
#include <ntfs-3g/volume.h>

#define SECTOR_SIZE 512ULL
#define MIN_PART_BYTES (1ULL * 1024ULL * 1024ULL)
#define MAX_MANIFEST_BYTES (16ULL * 1024ULL * 1024ULL)
#define IO_CHUNK_BYTES (64ULL * 1024ULL)
#define SAFETY_FREE_BYTES (512ULL * 1024ULL)
#define SAFETY_FREE_CLUSTERS 64ULL
#define MAX_PRESERVED_FILE_HASH_BYTES (64ULL * 1024ULL * 1024ULL)

/* ---------------- SHA-256 abstraction ---------------- */

#if defined(__APPLE__) || defined(__DARWIN__)

typedef CC_SHA256_CTX sha256_ctx_t;

static void sha256_init(sha256_ctx_t *ctx) {
    CC_SHA256_Init(ctx);
}

static void sha256_update(sha256_ctx_t *ctx, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    while (len > 0) {
        CC_LONG chunk = (len > 0x40000000U) ? 0x40000000U : (CC_LONG)len;
        CC_SHA256_Update(ctx, p, chunk);
        p += chunk;
        len -= chunk;
    }
}

static void sha256_final_hex(sha256_ctx_t *ctx, char hex_out[65]) {
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    static const char digits[] = "0123456789abcdef";
    CC_SHA256_Final(digest, ctx);
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; ++i) {
        hex_out[i * 2] = digits[(digest[i] >> 4) & 0xFU];
        hex_out[i * 2 + 1] = digits[digest[i] & 0xFU];
    }
    hex_out[64] = '\0';
}

#else
#error "g7ntfs requires macOS CommonCrypto SHA-256"
#endif

/* ---------------- Bounds-clamped partition-slice device ---------------- */

typedef struct {
    int fd;
    uint64_t base_offset;
    uint64_t length;
    int64_t pos;
    int readonly;
} slice_ctx_t;

static int slice_fsync_fd(int fd) {
    int rc;
#if defined(__APPLE__) || defined(__DARWIN__)
    rc = fcntl(fd, F_FULLFSYNC, 0);
    if (rc != 0) {
        rc = fsync(fd);
    }
#else
    rc = fsync(fd);
#endif
    return rc;
}

static int slice_open(struct ntfs_device *dev, int flags) {
    slice_ctx_t *ctx = (slice_ctx_t *)dev->d_private;
    struct stat st;
    struct flock flk;
    int want_rw;
    int open_flags;
    int fd;
    int err;

    if (!ctx) {
        errno = EINVAL;
        return -1;
    }
    if (NDevOpen(dev)) {
        errno = EBUSY;
        return -1;
    }
    want_rw = ((flags & O_ACCMODE) == O_RDWR) || ((flags & O_ACCMODE) == O_WRONLY);
    if (want_rw && ctx->readonly) {
        errno = EROFS;
        return -1;
    }

    open_flags = (want_rw ? O_RDWR : O_RDONLY) | O_NOFOLLOW | O_NONBLOCK;
    fd = open(dev->d_name, open_flags);
    if (fd < 0) {
        return -1;
    }

    if (fstat(fd, &st) != 0) {
        err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        close(fd);
        errno = EINVAL;
        return -1;
    }
    if (st.st_size < 0 ||
        (uint64_t)st.st_size < ctx->base_offset ||
        (uint64_t)st.st_size - ctx->base_offset < ctx->length) {
        close(fd);
        errno = EINVAL;
        return -1;
    }

    memset(&flk, 0, sizeof(flk));
    flk.l_type = want_rw ? F_WRLCK : F_RDLCK;
    flk.l_whence = SEEK_SET;
    flk.l_start = 0;
    flk.l_len = 0;
    if (fcntl(fd, F_SETLK, &flk) != 0) {
        err = errno;
        close(fd);
        errno = err;
        return -1;
    }

    ctx->fd = fd;
    ctx->pos = 0;
    if (!want_rw) {
        NDevSetReadOnly(dev);
    } else {
        NDevClearReadOnly(dev);
    }
    NDevClearDirty(dev);
    NDevSetOpen(dev);
    return 0;
}

static int slice_close(struct ntfs_device *dev) {
    slice_ctx_t *ctx = (slice_ctx_t *)dev->d_private;
    struct flock flk;
    int ret = 0;
    int saved_errno = 0;

    if (!ctx || !NDevOpen(dev)) {
        errno = EBADF;
        return -1;
    }

    if (!NDevReadOnly(dev) && NDevDirty(dev)) {
        if (slice_fsync_fd(ctx->fd) != 0) {
            ret = -1;
            saved_errno = errno;
        } else {
            NDevClearDirty(dev);
        }
    }

    memset(&flk, 0, sizeof(flk));
    flk.l_type = F_UNLCK;
    flk.l_whence = SEEK_SET;
    flk.l_start = 0;
    flk.l_len = 0;
    (void)fcntl(ctx->fd, F_SETLK, &flk);

    if (close(ctx->fd) != 0 && ret == 0) {
        ret = -1;
        saved_errno = errno;
    }
    ctx->fd = -1;
    ctx->pos = 0;
    NDevClearOpen(dev);
    if (ret != 0) {
        errno = saved_errno;
    }
    return ret;
}

static s64 slice_seek(struct ntfs_device *dev, s64 offset, int whence) {
    slice_ctx_t *ctx = (slice_ctx_t *)dev->d_private;
    int64_t base;
    int64_t next;

    if (!ctx || !NDevOpen(dev)) {
        errno = EBADF;
        return -1;
    }
    switch (whence) {
    case SEEK_SET:
        base = 0;
        break;
    case SEEK_CUR:
        base = ctx->pos;
        break;
    case SEEK_END:
        if (ctx->length > (uint64_t)INT64_MAX) {
            errno = EOVERFLOW;
            return -1;
        }
        base = (int64_t)ctx->length;
        break;
    default:
        errno = EINVAL;
        return -1;
    }

    if ((offset > 0 && base > INT64_MAX - offset) ||
        (offset < 0 && base < INT64_MIN - offset)) {
        errno = EOVERFLOW;
        return -1;
    }
    next = base + offset;
    if (next < 0 || (uint64_t)next > ctx->length) {
        errno = EINVAL;
        return -1;
    }
    ctx->pos = next;
    return (s64)next;
}

static s64 slice_pread(struct ntfs_device *dev, void *buf, s64 count, s64 offset) {
    slice_ctx_t *ctx = (slice_ctx_t *)dev->d_private;
    uint64_t avail;
    uint64_t to_read;
    uint64_t done = 0;
    uint8_t *dst = (uint8_t *)buf;

    if (!ctx || !NDevOpen(dev)) {
        errno = EBADF;
        return -1;
    }
    if (offset < 0 || count < 0) {
        errno = EINVAL;
        return -1;
    }
    if (count == 0 || (uint64_t)offset >= ctx->length) {
        return 0;
    }
    avail = ctx->length - (uint64_t)offset;
    to_read = ((uint64_t)count < avail) ? (uint64_t)count : avail;

    while (done < to_read) {
        uint64_t chunk = to_read - done;
        if (chunk > (uint64_t)SSIZE_MAX) {
            chunk = (uint64_t)SSIZE_MAX;
        }
        ssize_t n = pread(ctx->fd, dst + done, (size_t)chunk,
                          (off_t)(ctx->base_offset + (uint64_t)offset + done));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            break;
        }
        done += (uint64_t)n;
    }
    return (s64)done;
}

static s64 slice_pwrite(struct ntfs_device *dev, const void *buf, s64 count, s64 offset) {
    slice_ctx_t *ctx = (slice_ctx_t *)dev->d_private;
    uint64_t done = 0;
    const uint8_t *src = (const uint8_t *)buf;

    if (!ctx || !NDevOpen(dev)) {
        errno = EBADF;
        return -1;
    }
    if (NDevReadOnly(dev) || ctx->readonly) {
        errno = EROFS;
        return -1;
    }
    if (offset < 0 || count < 0) {
        errno = EINVAL;
        return -1;
    }
    /* Strict fail-closed slice bounds: never write outside [0, ctx->length). */
    if ((uint64_t)offset > ctx->length ||
        (uint64_t)count > ctx->length - (uint64_t)offset) {
        errno = ENOSPC;
        return -1;
    }
    if (count == 0) {
        return 0;
    }

    NDevSetDirty(dev);
    while (done < (uint64_t)count) {
        uint64_t chunk = (uint64_t)count - done;
        if (chunk > (uint64_t)SSIZE_MAX) {
            chunk = (uint64_t)SSIZE_MAX;
        }
        ssize_t n = pwrite(ctx->fd, src + done, (size_t)chunk,
                           (off_t)(ctx->base_offset + (uint64_t)offset + done));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            errno = EIO;
            return -1;
        }
        done += (uint64_t)n;
    }
    return (s64)done;
}

static s64 slice_read(struct ntfs_device *dev, void *buf, s64 count) {
    slice_ctx_t *ctx = (slice_ctx_t *)dev->d_private;
    s64 n;

    if (!ctx || !NDevOpen(dev)) {
        errno = EBADF;
        return -1;
    }
    n = slice_pread(dev, buf, count, (s64)ctx->pos);
    if (n > 0) {
        ctx->pos += n;
    }
    return n;
}

static s64 slice_write(struct ntfs_device *dev, const void *buf, s64 count) {
    slice_ctx_t *ctx = (slice_ctx_t *)dev->d_private;
    s64 n;

    if (!ctx || !NDevOpen(dev)) {
        errno = EBADF;
        return -1;
    }
    n = slice_pwrite(dev, buf, count, (s64)ctx->pos);
    if (n > 0) {
        ctx->pos += n;
    }
    return n;
}

static int slice_sync(struct ntfs_device *dev) {
    slice_ctx_t *ctx = (slice_ctx_t *)dev->d_private;

    if (!ctx || !NDevOpen(dev)) {
        errno = EBADF;
        return -1;
    }
    if (!NDevReadOnly(dev)) {
        if (slice_fsync_fd(ctx->fd) != 0) {
            return -1;
        }
        NDevClearDirty(dev);
    }
    return 0;
}

static int slice_stat(struct ntfs_device *dev, struct stat *buf) {
    slice_ctx_t *ctx = (slice_ctx_t *)dev->d_private;

    if (!ctx || !NDevOpen(dev)) {
        errno = EBADF;
        return -1;
    }
    if (fstat(ctx->fd, buf) != 0) {
        return -1;
    }
    buf->st_size = (off_t)ctx->length;
    return 0;
}

static int slice_ioctl(struct ntfs_device *dev, unsigned long request, void *argp) {
    slice_ctx_t *ctx = (slice_ctx_t *)dev->d_private;

    if (!ctx || !NDevOpen(dev) || !argp) {
        errno = EINVAL;
        return -1;
    }
#if defined(__APPLE__) || defined(__DARWIN__)
    if (request == DKIOCGETBLOCKSIZE) {
        *(uint32_t *)argp = (uint32_t)SECTOR_SIZE;
        return 0;
    }
    if (request == DKIOCGETBLOCKCOUNT) {
        *(uint64_t *)argp = ctx->length / SECTOR_SIZE;
        return 0;
    }
#else
    (void)request;
#endif
    errno = ENOTTY;
    return -1;
}

static struct ntfs_device_operations slice_io_ops = {
    .open = slice_open,
    .close = slice_close,
    .seek = slice_seek,
    .read = slice_read,
    .write = slice_write,
    .pread = slice_pread,
    .pwrite = slice_pwrite,
    .sync = slice_sync,
    .stat = slice_stat,
    .ioctl = slice_ioctl,
};

/* ---------------- UTF-8 -> UTF-16LE (locale-independent) ---------------- */

static int utf8_to_ntfschar(const char *s, size_t len, ntfschar *out, size_t max_units,
                            size_t *out_len) {
    size_t i = 0;
    size_t j = 0;

    if (!s || len == 0) {
        return -1;
    }
    while (i < len) {
        uint8_t c = (uint8_t)s[i];
        uint32_t cp = 0;

        if (c == 0) {
            return -1;
        } else if (c < 0x80U) {
            cp = c;
            i += 1;
        } else if ((c & 0xE0U) == 0xC0U) {
            if (i + 1 >= len) return -1;
            uint8_t c1 = (uint8_t)s[i + 1];
            if ((c1 & 0xC0U) != 0x80U) return -1;
            cp = ((uint32_t)(c & 0x1FU) << 6) | (uint32_t)(c1 & 0x3FU);
            if (cp < 0x80U) return -1;
            i += 2;
        } else if ((c & 0xF0U) == 0xE0U) {
            if (i + 2 >= len) return -1;
            uint8_t c1 = (uint8_t)s[i + 1];
            uint8_t c2 = (uint8_t)s[i + 2];
            if ((c1 & 0xC0U) != 0x80U || (c2 & 0xC0U) != 0x80U) return -1;
            cp = ((uint32_t)(c & 0x0FU) << 12) |
                 ((uint32_t)(c1 & 0x3FU) << 6) |
                 (uint32_t)(c2 & 0x3FU);
            if (cp < 0x800U || (cp >= 0xD800U && cp <= 0xDFFFU)) return -1;
            i += 3;
        } else if ((c & 0xF8U) == 0xF0U) {
            if (i + 3 >= len) return -1;
            uint8_t c1 = (uint8_t)s[i + 1];
            uint8_t c2 = (uint8_t)s[i + 2];
            uint8_t c3 = (uint8_t)s[i + 3];
            if ((c1 & 0xC0U) != 0x80U || (c2 & 0xC0U) != 0x80U ||
                (c3 & 0xC0U) != 0x80U) return -1;
            cp = ((uint32_t)(c & 0x07U) << 18) |
                 ((uint32_t)(c1 & 0x3FU) << 12) |
                 ((uint32_t)(c2 & 0x3FU) << 6) |
                 (uint32_t)(c3 & 0x3FU);
            if (cp < 0x10000U || cp > 0x10FFFFU) return -1;
            i += 4;
        } else {
            return -1;
        }

        if (cp <= 0xFFFFU) {
            if (j >= max_units) return -1;
            out[j++] = cpu_to_le16((uint16_t)cp);
        } else {
            uint32_t u = cp - 0x10000U;
            if (j + 1 >= max_units) return -1;
            out[j++] = cpu_to_le16((uint16_t)(0xD800U + (u >> 10)));
            out[j++] = cpu_to_le16((uint16_t)(0xDC00U + (u & 0x3FFU)));
        }
    }

    if (j == 0 || j > 255) {
        return -1;
    }
    *out_len = j;
    return 0;
}

/* ---------------- NTFS path & volume helpers ---------------- */

static int parse_u64_strict(const char *s, uint64_t *out) {
    char *end = NULL;
    unsigned long long v;

    if (!s || s[0] == '\0' || !isdigit((unsigned char)s[0])) {
        return -1;
    }
    errno = 0;
    v = strtoull(s, &end, 10);
    if (errno != 0 || !end || *end != '\0') {
        return -1;
    }
    *out = (uint64_t)v;
    return 0;
}

static int validate_guest_component(const char *comp, size_t len) {
    if (len == 0 || len > 255) {
        return -1;
    }
    if ((len == 1 && comp[0] == '.') ||
        (len == 2 && comp[0] == '.' && comp[1] == '.')) {
        return -1;
    }
    if (comp[0] == ' ' || comp[len - 1] == ' ' || comp[len - 1] == '.') {
        return -1;
    }
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)comp[i];
        if (c < 0x20 || c == 0x7F ||
            c == '<' || c == '>' || c == ':' || c == '"' ||
            c == '/' || c == '\\' || c == '|' || c == '?' || c == '*') {
            return -1;
        }
    }
    return 0;
}

static int validate_guest_rel_path(const char *path) {
    size_t len;
    const char *p;

    if (!path || path[0] == '\0' || path[0] == '/') {
        return -1;
    }
    len = strlen(path);
    if (len > 240 || path[len - 1] == '/') {
        return -1;
    }
    p = path;
    while (*p != '\0') {
        const char *slash = strchr(p, '/');
        size_t clen = slash ? (size_t)(slash - p) : strlen(p);
        if (validate_guest_component(p, clen) != 0) {
            return -1;
        }
        p = slash ? (slash + 1) : (p + clen);
    }
    return 0;
}

static int is_safe_regular_dir_inode(const ntfs_inode *ni) {
    if (!ni || !ni->mrec) {
        return 0;
    }
    if (!(ni->mrec->flags & MFT_RECORD_IS_DIRECTORY)) {
        return 0;
    }
    if (ni->flags & FILE_ATTR_REPARSE_POINT) {
        return 0;
    }
    if (ni->flags & FILE_ATTR_ENCRYPTED) {
        return 0;
    }
    return 1;
}

/*
 * Resolve a clean relative path component-by-component using the volume's
 * case-insensitive lookup. Refuses traversing through any non-directory,
 * NTFS reparse point (junction/symlink), or EFS-encrypted directory.
 */
static ntfs_inode *lookup_rel_path(ntfs_volume *vol, const char *rel_path) {
    ntfs_inode *cur = ntfs_inode_open(vol, FILE_root);
    const char *p = rel_path;

    if (!cur) {
        return NULL;
    }
    if (!rel_path || rel_path[0] == '\0') {
        return cur;
    }
    while (*p != '\0') {
        const char *slash = strchr(p, '/');
        size_t clen = slash ? (size_t)(slash - p) : strlen(p);
        ntfschar ucomp[256];
        size_t ulen = 0;
        u64 mref;
        ntfs_inode *next;

        if (!(cur->mrec->flags & MFT_RECORD_IS_DIRECTORY)) {
            ntfs_inode_close(cur);
            errno = ENOTDIR;
            return NULL;
        }
        if (cur->flags & FILE_ATTR_REPARSE_POINT) {
            ntfs_inode_close(cur);
            errno = ELOOP;
            return NULL;
        }
        if (cur->flags & FILE_ATTR_ENCRYPTED) {
            ntfs_inode_close(cur);
            errno = EACCES;
            return NULL;
        }
        if (utf8_to_ntfschar(p, clen, ucomp, 255, &ulen) != 0) {
            ntfs_inode_close(cur);
            errno = EINVAL;
            return NULL;
        }
        mref = ntfs_inode_lookup_by_name(cur, ucomp, (int)ulen);
        ntfs_inode_close(cur);
        if (mref == (u64)-1) {
            return NULL;
        }
        next = ntfs_inode_open(vol, MREF(mref));
        if (!next) {
            return NULL;
        }
        cur = next;
        p = slash ? (slash + 1) : (p + clen);
    }
    return cur;
}

typedef struct {
    int exists;
    int is_dir;
    int is_reparse;
    int is_encrypted;
} probe_info_t;

static int probe_rel_path(ntfs_volume *vol, const char *rel_path, probe_info_t *out) {
    ntfs_inode *ni;

    memset(out, 0, sizeof(*out));
    errno = 0;
    ni = lookup_rel_path(vol, rel_path);
    if (!ni) {
        if (errno == ENOENT || errno == ENOTDIR) {
            return 0;
        }
        return -1;
    }
    out->exists = 1;
    out->is_dir = (ni->mrec->flags & MFT_RECORD_IS_DIRECTORY) ? 1 : 0;
    out->is_reparse = (ni->flags & FILE_ATTR_REPARSE_POINT) ? 1 : 0;
    out->is_encrypted = (ni->flags & FILE_ATTR_ENCRYPTED) ? 1 : 0;
    if (ntfs_inode_close(ni) != 0) {
        return -1;
    }
    return 0;
}

static ntfs_volume *mount_slice(const char *image_path, uint64_t offset,
                                uint64_t length, int readonly,
                                slice_ctx_t **ctx_out) {
    slice_ctx_t *ctx;
    struct ntfs_device *dev;
    ntfs_volume *vol;
    ntfs_mount_flags flags = readonly ? NTFS_MNT_RDONLY : 0;

    if (offset % SECTOR_SIZE != 0 || length % SECTOR_SIZE != 0 ||
        length < MIN_PART_BYTES) {
        fprintf(stderr, "g7ntfs: invalid partition slice geometry\n");
        return NULL;
    }

    ctx = (slice_ctx_t *)calloc(1, sizeof(*ctx));
    if (!ctx) {
        fprintf(stderr, "g7ntfs: out of memory\n");
        return NULL;
    }
    ctx->fd = -1;
    ctx->base_offset = offset;
    ctx->length = length;
    ctx->pos = 0;
    ctx->readonly = readonly ? 1 : 0;

    dev = ntfs_device_alloc(image_path, 0, &slice_io_ops, ctx);
    if (!dev) {
        free(ctx);
        fprintf(stderr, "g7ntfs: failed to allocate ntfs device\n");
        return NULL;
    }

    vol = ntfs_device_mount(dev, flags);
    if (!vol) {
        int saved = errno;
        ntfs_device_free(dev);
        free(ctx);
        fprintf(stderr, "g7ntfs: failed to open NTFS volume (%s): %s\n",
                readonly ? "read-only" : "read-write", strerror(saved));
        return NULL;
    }

    ntfs_create_lru_caches(vol);
    NVolClearCompression(vol);
    if (ntfs_set_ignore_case(vol) != 0) {
        ntfs_umount(vol, FALSE);
        free(ctx);
        fprintf(stderr, "g7ntfs: failed to configure case-insensitive lookup\n");
        return NULL;
    }

    *ctx_out = ctx;
    return vol;
}

static int unmount_slice(ntfs_volume *vol, slice_ctx_t *ctx) {
    int rc = ntfs_umount(vol, FALSE);
    free(ctx);
    return rc;
}

static int check_volume_logfile(ntfs_volume *vol) {
    ntfs_inode *ni;
    ntfs_attr *na = NULL;
    RESTART_PAGE_HEADER *rp = NULL;
    int rc = 0;

    ni = ntfs_inode_open(vol, FILE_LogFile);
    if (!ni) {
        return -1;
    }
    na = ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0);
    if (!na) {
        ntfs_inode_close(ni);
        return -1;
    }
    if (!ntfs_check_logfile(na, &rp) || !ntfs_is_logfile_clean(na, rp)) {
        rc = -1;
    }
    if (rp &&
        rp->major_ver == const_cpu_to_le16(2) &&
        rp->minor_ver == const_cpu_to_le16(0)) {
        rc = -1;
    }
    free(rp);
    ntfs_attr_close(na);
    if (ntfs_inode_close(ni) != 0) {
        rc = -1;
    }
    return rc;
}

static int check_clean_volume(ntfs_volume *vol, int require_windows,
                              int *has_windows_out, int *has_boot_bcd_out) {
    probe_info_t win_p;
    probe_info_t bcd_p;

    if (vol->flags & VOLUME_IS_DIRTY) {
        fprintf(stderr, "g7ntfs: refusing dirty NTFS volume (VOLUME_IS_DIRTY is set)\n");
        return -1;
    }
    if (ntfs_volume_check_hiberfile(vol, 0) < 0) {
        fprintf(stderr, "g7ntfs: refusing hibernated NTFS volume (active hiberfil.sys)\n");
        return -1;
    }
    if (check_volume_logfile(vol) < 0) {
        fprintf(stderr, "g7ntfs: refusing NTFS volume with unclean $LogFile journal\n");
        return -1;
    }
    if (ntfs_volume_get_free_space(vol) != 0) {
        fprintf(stderr, "g7ntfs: failed to determine NTFS free space\n");
        return -1;
    }
    if (vol->free_clusters < 0 || vol->nr_clusters <= 0 || vol->cluster_size == 0) {
        fprintf(stderr, "g7ntfs: invalid NTFS cluster accounting\n");
        return -1;
    }

    if (probe_rel_path(vol, "Windows", &win_p) != 0) {
        fprintf(stderr, "g7ntfs: error probing /Windows on NTFS volume\n");
        return -1;
    }
    if (probe_rel_path(vol, "Boot/BCD", &bcd_p) != 0) {
        fprintf(stderr, "g7ntfs: error probing /Boot/BCD on NTFS volume\n");
        return -1;
    }

    if (bcd_p.exists && !bcd_p.is_dir && !(win_p.exists && win_p.is_dir)) {
        fprintf(stderr,
                "g7ntfs: active partition contains /Boot/BCD without /Windows "
                "(appears to be Windows System Reserved, not C:\\)\n");
        return -1;
    }
    if (require_windows && !(win_p.exists && win_p.is_dir)) {
        fprintf(stderr, "g7ntfs: required /Windows directory not found on active partition\n");
        return -1;
    }

    if (has_windows_out) *has_windows_out = (win_p.exists && win_p.is_dir) ? 1 : 0;
    if (has_boot_bcd_out) *has_boot_bcd_out = (bcd_p.exists && !bcd_p.is_dir) ? 1 : 0;
    return 0;
}

/* ---------------- Manifest parser ---------------- */

typedef enum {
    REC_DIR = 1,
    REC_FILE = 2,
} rec_kind_t;

typedef struct {
    rec_kind_t kind;
    const char *guest_path;
    uint64_t size;
    const char *sha256_hex;
    const char *host_path;
} manifest_rec_t;

typedef struct {
    char *raw;
    size_t raw_len;
    manifest_rec_t *recs;
    size_t count;
    size_t dir_count;
    size_t file_count;
    uint64_t total_bytes;
} manifest_t;

static void manifest_free(manifest_t *m) {
    free(m->recs);
    free(m->raw);
    memset(m, 0, sizeof(*m));
}

static int next_nul_field(const char *buf, size_t len, size_t *pos, const char **out) {
    size_t start = *pos;
    size_t i;

    if (start >= len) {
        return -1;
    }
    for (i = start; i < len; ++i) {
        if (buf[i] == '\0') {
            *out = buf + start;
            *pos = i + 1;
            return 0;
        }
    }
    return -1;
}

static int is_valid_sha256_hex(const char *s) {
    if (!s || strlen(s) != 64) {
        return 0;
    }
    for (int i = 0; i < 64; ++i) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return 0;
        }
    }
    return 1;
}

static int load_manifest(const char *path, manifest_t *m) {
    int fd;
    struct stat st;
    char *buf;
    size_t got = 0;
    size_t pos = 0;
    size_t cap = 32;

    memset(m, 0, sizeof(*m));
    fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        fprintf(stderr, "g7ntfs: failed to open manifest: %s\n", strerror(errno));
        return -1;
    }
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        fprintf(stderr, "g7ntfs: manifest must be a regular file\n");
        return -1;
    }
    if (st.st_size <= 0 || (uint64_t)st.st_size > MAX_MANIFEST_BYTES) {
        close(fd);
        fprintf(stderr, "g7ntfs: manifest size out of bounds\n");
        return -1;
    }

    buf = (char *)malloc((size_t)st.st_size);
    if (!buf) {
        close(fd);
        fprintf(stderr, "g7ntfs: out of memory reading manifest\n");
        return -1;
    }
    while (got < (size_t)st.st_size) {
        ssize_t n = read(fd, buf + got, (size_t)st.st_size - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            free(buf);
            close(fd);
            fprintf(stderr, "g7ntfs: failed reading manifest\n");
            return -1;
        }
        if (n == 0) {
            free(buf);
            close(fd);
            fprintf(stderr, "g7ntfs: unexpected EOF reading manifest\n");
            return -1;
        }
        got += (size_t)n;
    }
    close(fd);

    m->raw = buf;
    m->raw_len = got;
    m->recs = (manifest_rec_t *)calloc(cap, sizeof(manifest_rec_t));
    if (!m->recs) {
        manifest_free(m);
        return -1;
    }

    while (pos < got) {
        const char *tag = NULL;
        manifest_rec_t rec;
        memset(&rec, 0, sizeof(rec));

        if (next_nul_field(buf, got, &pos, &tag) != 0) {
            fprintf(stderr, "g7ntfs: truncated manifest record tag\n");
            manifest_free(m);
            return -1;
        }
        if (strcmp(tag, "D") == 0) {
            rec.kind = REC_DIR;
            if (next_nul_field(buf, got, &pos, &rec.guest_path) != 0 ||
                validate_guest_rel_path(rec.guest_path) != 0) {
                fprintf(stderr, "g7ntfs: invalid directory record in manifest\n");
                manifest_free(m);
                return -1;
            }
            m->dir_count++;
        } else if (strcmp(tag, "F") == 0) {
            const char *size_str = NULL;
            rec.kind = REC_FILE;
            if (next_nul_field(buf, got, &pos, &rec.guest_path) != 0 ||
                next_nul_field(buf, got, &pos, &size_str) != 0 ||
                next_nul_field(buf, got, &pos, &rec.sha256_hex) != 0 ||
                next_nul_field(buf, got, &pos, &rec.host_path) != 0) {
                fprintf(stderr, "g7ntfs: truncated file record in manifest\n");
                manifest_free(m);
                return -1;
            }
            if (validate_guest_rel_path(rec.guest_path) != 0 ||
                parse_u64_strict(size_str, &rec.size) != 0 ||
                !is_valid_sha256_hex(rec.sha256_hex) ||
                rec.host_path[0] == '\0') {
                fprintf(stderr, "g7ntfs: invalid file record in manifest\n");
                manifest_free(m);
                return -1;
            }
            if (UINT64_MAX - m->total_bytes < rec.size) {
                fprintf(stderr, "g7ntfs: manifest byte total overflow\n");
                manifest_free(m);
                return -1;
            }
            m->total_bytes += rec.size;
            m->file_count++;
        } else {
            fprintf(stderr, "g7ntfs: unknown manifest record type\n");
            manifest_free(m);
            return -1;
        }

        if (m->count == cap) {
            size_t new_cap = cap * 2;
            manifest_rec_t *nr = (manifest_rec_t *)realloc(m->recs, new_cap * sizeof(manifest_rec_t));
            if (!nr) {
                manifest_free(m);
                return -1;
            }
            m->recs = nr;
            cap = new_cap;
        }
        m->recs[m->count++] = rec;
    }

    if (m->count == 0 || m->recs[0].kind != REC_DIR || m->file_count == 0) {
        fprintf(stderr, "g7ntfs: manifest must begin with target directory and contain files\n");
        manifest_free(m);
        return -1;
    }
    return 0;
}

/* ---------------- Pre-existing entry snapshot & preservation ---------------- */

typedef struct {
    u64 mft_no;
    uint16_t seq_no;
    int is_dir;
    int hashed;
    uint64_t size;
    char sha256_hex[65];
} preserved_entry_t;

typedef struct {
    preserved_entry_t *items;
    size_t count;
    size_t cap;
    int oom;
} dir_entries_ctx_t;

static int collect_filldir(void *dirent, const ntfschar *name, const int name_len,
                           const int name_type, const s64 pos, const MFT_REF mref,
                           const unsigned dt_type) {
    dir_entries_ctx_t *ctx = (dir_entries_ctx_t *)dirent;
    u64 inum = MREF(mref);
    uint16_t seq = MSEQNO(mref);
    (void)name_type;
    (void)pos;

    if (name_len == 1 && le16_to_cpu(name[0]) == '.') {
        return 0;
    }
    if (name_len == 2 && le16_to_cpu(name[0]) == '.' && le16_to_cpu(name[1]) == '.') {
        return 0;
    }
    for (size_t i = 0; i < ctx->count; ++i) {
        if (ctx->items[i].mft_no == inum) {
            return 0; /* Dual DOS + Win32 name pointing to same inode. */
        }
    }
    if (ctx->count == ctx->cap) {
        size_t new_cap = ctx->cap ? ctx->cap * 2 : 32;
        preserved_entry_t *next =
            (preserved_entry_t *)realloc(ctx->items, new_cap * sizeof(preserved_entry_t));
        if (!next) {
            ctx->oom = 1;
            return -1;
        }
        ctx->items = next;
        ctx->cap = new_cap;
    }
    memset(&ctx->items[ctx->count], 0, sizeof(preserved_entry_t));
    ctx->items[ctx->count].mft_no = inum;
    ctx->items[ctx->count].seq_no = seq;
    ctx->items[ctx->count].is_dir = (dt_type == NTFS_DT_DIR) ? 1 : 0;
    ctx->count++;
    return 0;
}

static int collect_dir_children(ntfs_inode *dir_ni, dir_entries_ctx_t *out) {
    s64 pos = 0;
    int rc;

    memset(out, 0, sizeof(*out));
    rc = ntfs_readdir(dir_ni, &pos, out, collect_filldir);
    if (rc != 0 || out->oom) {
        free(out->items);
        memset(out, 0, sizeof(*out));
        return -1;
    }
    return 0;
}

static int hash_ntfs_inode_data(ntfs_inode *ni, uint8_t *io_buf,
                                uint64_t *size_out, char hex_out[65]) {
    ntfs_attr *na;
    sha256_ctx_t sha;
    uint64_t pos = 0;
    uint64_t total;

    na = ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0);
    if (!na) {
        return -1;
    }
    if (na->data_size < 0) {
        ntfs_attr_close(na);
        return -1;
    }
    total = (uint64_t)na->data_size;
    if (total > MAX_PRESERVED_FILE_HASH_BYTES) {
        ntfs_attr_close(na);
        *size_out = total;
        hex_out[0] = '\0';
        return 1; /* Too large to hash quickly; size still verified. */
    }
    sha256_init(&sha);
    while (pos < total) {
        uint64_t rem = total - pos;
        s64 want = (rem > IO_CHUNK_BYTES) ? (s64)IO_CHUNK_BYTES : (s64)rem;
        s64 br = ntfs_attr_pread(na, (s64)pos, want, io_buf);
        if (br != want) {
            ntfs_attr_close(na);
            return -1;
        }
        sha256_update(&sha, io_buf, (size_t)br);
        pos += (uint64_t)br;
    }
    sha256_final_hex(&sha, hex_out);
    ntfs_attr_close(na);
    *size_out = total;
    return 0;
}

/*
 * Snapshot format (NUL-delimited, private temp file written by preflight and
 * verified by verify; never published in receipts):
 *   R\0<dir_guest_path>\0<preexisting_child_count>\0
 *   P\0<mft_no>\0<seq_no>\0<is_dir:0|1>\0<size>\0<sha256_or_dash>\0
 */
static int write_all_fd(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t done = 0;

    while (done < len) {
        ssize_t n = write(fd, p + done, len - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

static int write_nul_str(int fd, const char *s) {
    return write_all_fd(fd, s, strlen(s) + 1);
}

static int snapshot_reused_dirs(ntfs_volume *vol, const manifest_t *m,
                                const char *snapshot_path, uint8_t *io_buf,
                                size_t *reused_dirs_out,
                                size_t *preserved_entries_out) {
    int fd = -1;
    size_t reused_dirs = 0;
    size_t preserved_entries = 0;
    int rc = -1;

    if (snapshot_path) {
        fd = open(snapshot_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (fd < 0) {
            fprintf(stderr, "g7ntfs: failed to create snapshot file: %s\n", strerror(errno));
            return -1;
        }
    }

    for (size_t i = 0; i < m->count; ++i) {
        const manifest_rec_t *rec = &m->recs[i];
        ntfs_inode *dir_ni;
        dir_entries_ctx_t entries;

        if (rec->kind != REC_DIR) {
            continue;
        }
        errno = 0;
        dir_ni = lookup_rel_path(vol, rec->guest_path);
        if (!dir_ni) {
            if (errno == ENOENT || errno == ENOTDIR) {
                continue; /* Will be created fresh. */
            }
            fprintf(stderr, "g7ntfs: unsafe or unreadable parent along '%s': %s\n",
                    rec->guest_path, strerror(errno));
            goto cleanup;
        }
        if (!is_safe_regular_dir_inode(dir_ni)) {
            fprintf(stderr,
                    "g7ntfs: existing target '%s' is not a regular non-reparse directory\n",
                    rec->guest_path);
            ntfs_inode_close(dir_ni);
            goto cleanup;
        }

        reused_dirs++;
        if (collect_dir_children(dir_ni, &entries) != 0) {
            fprintf(stderr, "g7ntfs: failed reading existing entries in '%s'\n",
                    rec->guest_path);
            ntfs_inode_close(dir_ni);
            goto cleanup;
        }
        ntfs_inode_close(dir_ni);

        if (fd >= 0) {
            char count_buf[32];
            snprintf(count_buf, sizeof(count_buf), "%zu", entries.count);
            if (write_nul_str(fd, "R") != 0 ||
                write_nul_str(fd, rec->guest_path) != 0 ||
                write_nul_str(fd, count_buf) != 0) {
                free(entries.items);
                goto cleanup;
            }
        }

        for (size_t j = 0; j < entries.count; ++j) {
            preserved_entry_t *pe = &entries.items[j];
            ntfs_inode *cni = ntfs_inode_open(vol, pe->mft_no);
            char sha_buf[65] = "-";
            uint64_t fsize = 0;
            int is_dir = 0;

            if (!cni) {
                fprintf(stderr, "g7ntfs: failed opening pre-existing entry in '%s'\n",
                        rec->guest_path);
                free(entries.items);
                goto cleanup;
            }
            is_dir = (cni->mrec->flags & MFT_RECORD_IS_DIRECTORY) ? 1 : 0;
            if (!is_dir && !(cni->flags & FILE_ATTR_REPARSE_POINT) &&
                !(cni->flags & FILE_ATTR_ENCRYPTED)) {
                int hrc = hash_ntfs_inode_data(cni, io_buf, &fsize, sha_buf);
                if (hrc < 0) {
                    fprintf(stderr, "g7ntfs: failed hashing pre-existing file in '%s'\n",
                            rec->guest_path);
                    ntfs_inode_close(cni);
                    free(entries.items);
                    goto cleanup;
                }
                if (hrc > 0) {
                    strcpy(sha_buf, "-");
                }
            }
            ntfs_inode_close(cni);
            preserved_entries++;

            if (fd >= 0) {
                char mft_buf[32];
                char seq_buf[16];
                char dir_buf[4];
                char size_buf[32];
                snprintf(mft_buf, sizeof(mft_buf), "%" PRIu64, (uint64_t)pe->mft_no);
                snprintf(seq_buf, sizeof(seq_buf), "%u", (unsigned)pe->seq_no);
                snprintf(dir_buf, sizeof(dir_buf), "%d", is_dir);
                snprintf(size_buf, sizeof(size_buf), "%" PRIu64, fsize);
                if (write_nul_str(fd, "P") != 0 ||
                    write_nul_str(fd, mft_buf) != 0 ||
                    write_nul_str(fd, seq_buf) != 0 ||
                    write_nul_str(fd, dir_buf) != 0 ||
                    write_nul_str(fd, size_buf) != 0 ||
                    write_nul_str(fd, sha_buf) != 0) {
                    free(entries.items);
                    goto cleanup;
                }
            }
        }
        free(entries.items);
    }

    if (fd >= 0 && slice_fsync_fd(fd) != 0) {
        goto cleanup;
    }
    if (reused_dirs_out) *reused_dirs_out = reused_dirs;
    if (preserved_entries_out) *preserved_entries_out = preserved_entries;
    rc = 0;

cleanup:
    if (fd >= 0) close(fd);
    return rc;
}

typedef struct {
    const char *dir_path;
    size_t preexisting_count;
} reused_dir_snap_t;

typedef struct {
    uint64_t mft_no;
    uint16_t seq_no;
    int is_dir;
    uint64_t size;
    const char *sha256_or_dash;
} preserved_snap_t;

typedef struct {
    char *raw;
    size_t raw_len;
    reused_dir_snap_t *dirs;
    size_t dir_count;
    preserved_snap_t *entries;
    size_t entry_count;
} snapshot_t;

static void snapshot_free(snapshot_t *s) {
    free(s->dirs);
    free(s->entries);
    free(s->raw);
    memset(s, 0, sizeof(*s));
}

static int load_snapshot(const char *path, snapshot_t *s) {
    int fd;
    struct stat st;
    char *buf = NULL;
    size_t got = 0;
    size_t pos = 0;
    size_t dcap = 8;
    size_t ecap = 16;

    memset(s, 0, sizeof(*s));
    fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        fprintf(stderr, "g7ntfs: failed to open snapshot: %s\n", strerror(errno));
        return -1;
    }
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        fprintf(stderr, "g7ntfs: snapshot must be a regular file\n");
        return -1;
    }
    if (st.st_size < 0 || (uint64_t)st.st_size > MAX_MANIFEST_BYTES) {
        close(fd);
        fprintf(stderr, "g7ntfs: snapshot size out of bounds\n");
        return -1;
    }
    if (st.st_size == 0) {
        close(fd);
        return 0; /* No reused dirs; valid empty snapshot. */
    }

    buf = (char *)malloc((size_t)st.st_size);
    if (!buf) {
        close(fd);
        return -1;
    }
    while (got < (size_t)st.st_size) {
        ssize_t n = read(fd, buf + got, (size_t)st.st_size - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            free(buf);
            close(fd);
            return -1;
        }
        if (n == 0) {
            free(buf);
            close(fd);
            return -1;
        }
        got += (size_t)n;
    }
    close(fd);

    s->raw = buf;
    s->raw_len = got;
    s->dirs = (reused_dir_snap_t *)calloc(dcap, sizeof(reused_dir_snap_t));
    s->entries = (preserved_snap_t *)calloc(ecap, sizeof(preserved_snap_t));
    if (!s->dirs || !s->entries) {
        snapshot_free(s);
        return -1;
    }

    while (pos < got) {
        const char *tag = NULL;
        if (next_nul_field(buf, got, &pos, &tag) != 0) {
            snapshot_free(s);
            return -1;
        }
        if (strcmp(tag, "R") == 0) {
            const char *dpath = NULL;
            const char *cstr = NULL;
            uint64_t cval = 0;
            if (next_nul_field(buf, got, &pos, &dpath) != 0 ||
                next_nul_field(buf, got, &pos, &cstr) != 0 ||
                validate_guest_rel_path(dpath) != 0 ||
                parse_u64_strict(cstr, &cval) != 0) {
                snapshot_free(s);
                return -1;
            }
            if (s->dir_count == dcap) {
                dcap *= 2;
                reused_dir_snap_t *nd = (reused_dir_snap_t *)realloc(s->dirs, dcap * sizeof(*nd));
                if (!nd) {
                    snapshot_free(s);
                    return -1;
                }
                s->dirs = nd;
            }
            s->dirs[s->dir_count].dir_path = dpath;
            s->dirs[s->dir_count].preexisting_count = (size_t)cval;
            s->dir_count++;
        } else if (strcmp(tag, "P") == 0) {
            const char *mstr = NULL, *sstr = NULL, *dstr = NULL, *szstr = NULL, *shastr = NULL;
            uint64_t mval = 0, sval = 0, dval = 0, szval = 0;
            if (next_nul_field(buf, got, &pos, &mstr) != 0 ||
                next_nul_field(buf, got, &pos, &sstr) != 0 ||
                next_nul_field(buf, got, &pos, &dstr) != 0 ||
                next_nul_field(buf, got, &pos, &szstr) != 0 ||
                next_nul_field(buf, got, &pos, &shastr) != 0 ||
                parse_u64_strict(mstr, &mval) != 0 ||
                parse_u64_strict(sstr, &sval) != 0 ||
                parse_u64_strict(dstr, &dval) != 0 ||
                parse_u64_strict(szstr, &szval) != 0 ||
                (strcmp(shastr, "-") != 0 && !is_valid_sha256_hex(shastr))) {
                snapshot_free(s);
                return -1;
            }
            if (s->entry_count == ecap) {
                ecap *= 2;
                preserved_snap_t *ne = (preserved_snap_t *)realloc(s->entries, ecap * sizeof(*ne));
                if (!ne) {
                    snapshot_free(s);
                    return -1;
                }
                s->entries = ne;
            }
            s->entries[s->entry_count].mft_no = mval;
            s->entries[s->entry_count].seq_no = (uint16_t)sval;
            s->entries[s->entry_count].is_dir = dval ? 1 : 0;
            s->entries[s->entry_count].size = szval;
            s->entries[s->entry_count].sha256_or_dash = shastr;
            s->entry_count++;
        } else {
            snapshot_free(s);
            return -1;
        }
    }
    return 0;
}

static size_t lookup_reused_preexisting_count(const snapshot_t *s, const char *dir_path,
                                              int *was_reused_out) {
    for (size_t i = 0; i < s->dir_count; ++i) {
        if (strcmp(s->dirs[i].dir_path, dir_path) == 0) {
            if (was_reused_out) *was_reused_out = 1;
            return s->dirs[i].preexisting_count;
        }
    }
    if (was_reused_out) *was_reused_out = 0;
    return 0;
}

/* ---------------- Manifest preflight against live read-only volume ---------------- */

static int preflight_manifest_on_volume(ntfs_volume *vol, const manifest_t *m,
                                        size_t *new_dirs_out, size_t *reused_dirs_out) {
    uint64_t needed_clusters = SAFETY_FREE_CLUSTERS;
    uint64_t free_bytes;
    size_t new_dirs = 0;
    size_t reused_dirs = 0;

    for (size_t i = 0; i < m->count; ++i) {
        const manifest_rec_t *rec = &m->recs[i];
        probe_info_t p;

        if (probe_rel_path(vol, rec->guest_path, &p) != 0) {
            fprintf(stderr, "g7ntfs: unsafe or unreadable path on NTFS volume: '%s' (%s)\n",
                    rec->guest_path, strerror(errno));
            return -1;
        }

        if (rec->kind == REC_DIR) {
            if (p.exists) {
                if (!p.is_dir) {
                    fprintf(stderr,
                            "g7ntfs: target directory '%s' collides with an existing file\n",
                            rec->guest_path);
                    return -1;
                }
                if (p.is_reparse) {
                    fprintf(stderr,
                            "g7ntfs: refusing existing NTFS reparse point / junction at '%s'\n",
                            rec->guest_path);
                    return -1;
                }
                if (p.is_encrypted) {
                    fprintf(stderr,
                            "g7ntfs: refusing existing EFS-encrypted directory at '%s'\n",
                            rec->guest_path);
                    return -1;
                }
                reused_dirs++;
            } else {
                new_dirs++;
                needed_clusters += 4ULL;
            }
        } else {
            uint64_t csz = (uint64_t)vol->cluster_size;
            uint64_t fcl;
            if (p.exists) {
                fprintf(stderr,
                        "g7ntfs: refusing to overwrite existing guest %s: '%s'\n",
                        p.is_dir ? "directory" : "file", rec->guest_path);
                return -1;
            }
            fcl = (rec->size / csz) + ((rec->size % csz) ? 1ULL : 0ULL);
            needed_clusters += fcl + 2ULL;
        }
    }

    free_bytes = (uint64_t)vol->free_clusters * (uint64_t)vol->cluster_size;
    if ((uint64_t)vol->free_clusters < needed_clusters ||
        free_bytes < SAFETY_FREE_BYTES ||
        free_bytes - SAFETY_FREE_BYTES < m->total_bytes) {
        fprintf(stderr,
                "g7ntfs: insufficient NTFS free space (need >= %" PRIu64
                " clusters / %" PRIu64 " bytes + reserve, have %" PRIu64
                " clusters / %" PRIu64 " bytes)\n",
                needed_clusters, m->total_bytes,
                (uint64_t)vol->free_clusters, free_bytes);
        return -1;
    }

    if (new_dirs_out) *new_dirs_out = new_dirs;
    if (reused_dirs_out) *reused_dirs_out = reused_dirs;
    return 0;
}

/* ---------------- Split parent/leaf helper ---------------- */

static int open_parent_and_leaf(ntfs_volume *vol, const char *guest_path,
                                int allow_existing_dir,
                                ntfs_inode **parent_out, ntfschar uleaf[256],
                                size_t *uleaf_len_out, int *already_dir_out) {
    const char *slash = strrchr(guest_path, '/');
    const char *leaf;
    ntfs_inode *parent;
    u64 existing_mref;

    if (already_dir_out) *already_dir_out = 0;

    if (!slash) {
        leaf = guest_path;
        parent = ntfs_inode_open(vol, FILE_root);
    } else {
        size_t plen = (size_t)(slash - guest_path);
        char parent_buf[256];
        if (plen == 0 || plen >= sizeof(parent_buf)) {
            return -1;
        }
        memcpy(parent_buf, guest_path, plen);
        parent_buf[plen] = '\0';
        leaf = slash + 1;
        parent = lookup_rel_path(vol, parent_buf);
    }

    if (!parent) {
        fprintf(stderr, "g7ntfs: parent directory missing or unsafe for '%s'\n", guest_path);
        return -1;
    }
    if (!is_safe_regular_dir_inode(parent)) {
        ntfs_inode_close(parent);
        fprintf(stderr, "g7ntfs: parent is not a regular non-reparse directory for '%s'\n",
                guest_path);
        return -1;
    }
    if (utf8_to_ntfschar(leaf, strlen(leaf), uleaf, 255, uleaf_len_out) != 0) {
        ntfs_inode_close(parent);
        fprintf(stderr, "g7ntfs: invalid UTF-8 leaf name for '%s'\n", guest_path);
        return -1;
    }

    errno = 0;
    existing_mref = ntfs_inode_lookup_by_name(parent, uleaf, (int)(*uleaf_len_out));
    if (existing_mref != (u64)-1) {
        if (!allow_existing_dir) {
            ntfs_inode_close(parent);
            fprintf(stderr, "g7ntfs: refusing to overwrite existing path: '%s'\n", guest_path);
            return -1;
        }
        ntfs_inode *existing = ntfs_inode_open(vol, MREF(existing_mref));
        if (!existing) {
            ntfs_inode_close(parent);
            fprintf(stderr, "g7ntfs: failed to open existing directory '%s'\n", guest_path);
            return -1;
        }
        if (!is_safe_regular_dir_inode(existing)) {
            ntfs_inode_close(existing);
            ntfs_inode_close(parent);
            fprintf(stderr,
                    "g7ntfs: existing '%s' is not a safe regular directory\n",
                    guest_path);
            return -1;
        }
        ntfs_inode_close(existing);
        ntfs_inode_close(parent);
        if (already_dir_out) *already_dir_out = 1;
        *parent_out = NULL;
        return 0;
    }
    if (errno != ENOENT) {
        ntfs_inode_close(parent);
        fprintf(stderr, "g7ntfs: lookup error before creating '%s': %s\n",
                guest_path, strerror(errno));
        return -1;
    }

    *parent_out = parent;
    return 0;
}

/* ---------------- Subcommands ---------------- */

static int cmd_inspect(const char *image_path, uint64_t offset, uint64_t length,
                       int require_windows, const char *target_dir) {
    slice_ctx_t *ctx = NULL;
    ntfs_volume *vol;
    int has_windows = 0;
    int has_bcd = 0;
    int target_exists = 0;
    uint64_t free_bytes;

    vol = mount_slice(image_path, offset, length, 1, &ctx);
    if (!vol) {
        return 1;
    }
    if (check_clean_volume(vol, require_windows, &has_windows, &has_bcd) != 0) {
        unmount_slice(vol, ctx);
        return 1;
    }
    if (target_dir && target_dir[0] != '\0') {
        probe_info_t tp;
        if (validate_guest_rel_path(target_dir) != 0) {
            fprintf(stderr, "g7ntfs: invalid --target-dir path\n");
            unmount_slice(vol, ctx);
            return 1;
        }
        if (probe_rel_path(vol, target_dir, &tp) != 0) {
            fprintf(stderr, "g7ntfs: error probing target dir '%s'\n", target_dir);
            unmount_slice(vol, ctx);
            return 1;
        }
        if (tp.exists) {
            if (!tp.is_dir || tp.is_reparse || tp.is_encrypted) {
                fprintf(stderr,
                        "g7ntfs: existing '%s' is not a safe regular directory\n",
                        target_dir);
                unmount_slice(vol, ctx);
                return 1;
            }
            target_exists = 1;
        }
    }

    free_bytes = (uint64_t)vol->free_clusters * (uint64_t)vol->cluster_size;
    printf("{\n"
           "  \"ntfs_major\": %u,\n"
           "  \"ntfs_minor\": %u,\n"
           "  \"cluster_size\": %" PRIu32 ",\n"
           "  \"nr_clusters\": %" PRIu64 ",\n"
           "  \"free_clusters\": %" PRIu64 ",\n"
           "  \"free_bytes\": %" PRIu64 ",\n"
           "  \"free_mft_records\": %" PRIu64 ",\n"
           "  \"has_windows\": %s,\n"
           "  \"has_boot_bcd\": %s,\n"
           "  \"target_dir_exists\": %s,\n"
           "  \"clean\": true\n"
           "}\n",
           (unsigned)vol->major_ver,
           (unsigned)vol->minor_ver,
           (uint32_t)vol->cluster_size,
           (uint64_t)vol->nr_clusters,
           (uint64_t)vol->free_clusters,
           free_bytes,
           (uint64_t)vol->free_mft_records,
           has_windows ? "true" : "false",
           has_bcd ? "true" : "false",
           target_exists ? "true" : "false");

    if (unmount_slice(vol, ctx) != 0) {
        fprintf(stderr, "g7ntfs: clean read-only unmount failed\n");
        return 1;
    }
    return 0;
}

static int cmd_preflight(const char *image_path, uint64_t offset, uint64_t length,
                         const char *manifest_path, const char *snapshot_path,
                         int require_windows) {
    manifest_t m;
    slice_ctx_t *ctx = NULL;
    ntfs_volume *vol = NULL;
    uint8_t *io_buf = NULL;
    int has_windows = 0;
    int has_bcd = 0;
    size_t new_dirs = 0;
    size_t reused_dirs = 0;
    size_t snap_reused = 0;
    size_t preserved_entries = 0;
    uint64_t free_bytes;

    if (load_manifest(manifest_path, &m) != 0) {
        return 1;
    }
    io_buf = (uint8_t *)malloc(IO_CHUNK_BYTES);
    if (!io_buf) {
        manifest_free(&m);
        return 1;
    }

    vol = mount_slice(image_path, offset, length, 1, &ctx);
    if (!vol) {
        free(io_buf);
        manifest_free(&m);
        return 1;
    }
    if (check_clean_volume(vol, require_windows, &has_windows, &has_bcd) != 0 ||
        preflight_manifest_on_volume(vol, &m, &new_dirs, &reused_dirs) != 0 ||
        snapshot_reused_dirs(vol, &m, snapshot_path, io_buf, &snap_reused,
                             &preserved_entries) != 0) {
        unmount_slice(vol, ctx);
        free(io_buf);
        manifest_free(&m);
        return 1;
    }
    free_bytes = (uint64_t)vol->free_clusters * (uint64_t)vol->cluster_size;

    printf("{\n"
           "  \"ntfs_major\": %u,\n"
           "  \"ntfs_minor\": %u,\n"
           "  \"cluster_size\": %" PRIu32 ",\n"
           "  \"nr_clusters\": %" PRIu64 ",\n"
           "  \"free_clusters\": %" PRIu64 ",\n"
           "  \"free_bytes\": %" PRIu64 ",\n"
           "  \"free_mft_records\": %" PRIu64 ",\n"
           "  \"has_windows\": %s,\n"
           "  \"has_boot_bcd\": %s,\n"
           "  \"dirs_to_create\": %zu,\n"
           "  \"dirs_reused\": %zu,\n"
           "  \"preexisting_entries\": %zu,\n"
           "  \"clean\": true\n"
           "}\n",
           (unsigned)vol->major_ver,
           (unsigned)vol->minor_ver,
           (uint32_t)vol->cluster_size,
           (uint64_t)vol->nr_clusters,
           (uint64_t)vol->free_clusters,
           free_bytes,
           (uint64_t)vol->free_mft_records,
           has_windows ? "true" : "false",
           has_bcd ? "true" : "false",
           new_dirs,
           reused_dirs,
           preserved_entries);

    free(io_buf);
    if (unmount_slice(vol, ctx) != 0) {
        fprintf(stderr, "g7ntfs: preflight read-only unmount failed\n");
        manifest_free(&m);
        return 1;
    }
    manifest_free(&m);
    return 0;
}

static int inject_one_file(ntfs_volume *vol, const manifest_rec_t *rec,
                           uint8_t *io_buf) {
    int hfd = -1;
    struct stat hst;
    ntfs_inode *parent = NULL;
    ntfs_inode *child = NULL;
    ntfs_attr *na = NULL;
    ntfschar uleaf[256];
    size_t uleaf_len = 0;
    sha256_ctx_t sha;
    char actual_hex[65];
    uint64_t written = 0;
    int rc = -1;

    hfd = open(rec->host_path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (hfd < 0) {
        fprintf(stderr, "g7ntfs: failed to open payload file for '%s': %s\n",
                rec->guest_path, strerror(errno));
        return -1;
    }
    if (fstat(hfd, &hst) != 0 || !S_ISREG(hst.st_mode)) {
        fprintf(stderr, "g7ntfs: payload for '%s' is not a regular file\n",
                rec->guest_path);
        goto cleanup;
    }
    if (hst.st_size < 0 || (uint64_t)hst.st_size != rec->size) {
        fprintf(stderr, "g7ntfs: payload size changed for '%s'\n", rec->guest_path);
        goto cleanup;
    }

    if (open_parent_and_leaf(vol, rec->guest_path, 0, &parent, uleaf,
                             &uleaf_len, NULL) != 0) {
        goto cleanup;
    }

    child = ntfs_create(parent, const_cpu_to_le32(0), uleaf, (u8)uleaf_len, S_IFREG);
    if (!child) {
        fprintf(stderr, "g7ntfs: ntfs_create failed for file '%s': %s\n",
                rec->guest_path, strerror(errno));
        goto cleanup;
    }

    na = ntfs_attr_open(child, AT_DATA, AT_UNNAMED, 0);
    if (!na) {
        fprintf(stderr, "g7ntfs: failed to open $DATA for '%s': %s\n",
                rec->guest_path, strerror(errno));
        goto cleanup;
    }

    if (rec->size > 0) {
        if (ntfs_attr_truncate_solid(na, (s64)rec->size) != 0) {
            fprintf(stderr, "g7ntfs: failed to allocate %" PRIu64 " bytes for '%s': %s\n",
                    rec->size, rec->guest_path, strerror(errno));
            goto cleanup;
        }
    }

    sha256_init(&sha);
    while (written < rec->size) {
        uint64_t rem = rec->size - written;
        size_t want = (rem > IO_CHUNK_BYTES) ? (size_t)IO_CHUNK_BYTES : (size_t)rem;
        ssize_t br = read(hfd, io_buf, want);
        if (br < 0) {
            if (errno == EINTR) continue;
            fprintf(stderr, "g7ntfs: read error on payload for '%s': %s\n",
                    rec->guest_path, strerror(errno));
            goto cleanup;
        }
        if (br == 0) {
            fprintf(stderr, "g7ntfs: payload truncated mid-read for '%s'\n", rec->guest_path);
            goto cleanup;
        }
        sha256_update(&sha, io_buf, (size_t)br);
        s64 bw = ntfs_attr_pwrite(na, (s64)written, (s64)br, io_buf);
        if (bw != (s64)br) {
            fprintf(stderr, "g7ntfs: ntfs_attr_pwrite short write for '%s': %s\n",
                    rec->guest_path, strerror(errno));
            goto cleanup;
        }
        written += (uint64_t)bw;
    }

    {
        uint8_t extra;
        ssize_t br = read(hfd, &extra, 1);
        if (br != 0) {
            fprintf(stderr, "g7ntfs: payload grew during read for '%s'\n", rec->guest_path);
            goto cleanup;
        }
    }

    sha256_final_hex(&sha, actual_hex);
    if (strcmp(actual_hex, rec->sha256_hex) != 0) {
        fprintf(stderr, "g7ntfs: payload digest changed during write for '%s'\n",
                rec->guest_path);
        goto cleanup;
    }

    ntfs_attr_close(na);
    na = NULL;

    if (ntfs_inode_close_in_dir(child, parent) != 0) {
        child = NULL;
        fprintf(stderr, "g7ntfs: failed to sync/close file inode '%s': %s\n",
                rec->guest_path, strerror(errno));
        goto cleanup;
    }
    child = NULL;

    if (ntfs_inode_close(parent) != 0) {
        parent = NULL;
        fprintf(stderr, "g7ntfs: failed to close parent inode for '%s': %s\n",
                rec->guest_path, strerror(errno));
        goto cleanup;
    }
    parent = NULL;
    rc = 0;

cleanup:
    if (na) ntfs_attr_close(na);
    if (child && parent) {
        (void)ntfs_inode_close_in_dir(child, parent);
    } else if (child) {
        (void)ntfs_inode_close(child);
    }
    if (parent) (void)ntfs_inode_close(parent);
    if (hfd >= 0) close(hfd);
    return rc;
}

static int cmd_inject(const char *image_path, uint64_t offset, uint64_t length,
                      const char *manifest_path, int require_windows) {
    manifest_t m;
    slice_ctx_t *ctx = NULL;
    ntfs_volume *vol = NULL;
    uint8_t *io_buf = NULL;
    size_t dirs_created = 0;
    size_t dirs_reused = 0;

    if (load_manifest(manifest_path, &m) != 0) {
        return 1;
    }

    /* Phase 1: Read-only preflight on target image before opening RW. */
    vol = mount_slice(image_path, offset, length, 1, &ctx);
    if (!vol) {
        manifest_free(&m);
        return 1;
    }
    if (check_clean_volume(vol, require_windows, NULL, NULL) != 0 ||
        preflight_manifest_on_volume(vol, &m, NULL, NULL) != 0) {
        unmount_slice(vol, ctx);
        manifest_free(&m);
        return 1;
    }
    if (unmount_slice(vol, ctx) != 0) {
        fprintf(stderr, "g7ntfs: preflight unmount failed\n");
        manifest_free(&m);
        return 1;
    }
    vol = NULL;
    ctx = NULL;

    /* Phase 2: Read-write injection into the private copy's active partition slice. */
    io_buf = (uint8_t *)malloc(IO_CHUNK_BYTES);
    if (!io_buf) {
        fprintf(stderr, "g7ntfs: out of memory\n");
        manifest_free(&m);
        return 1;
    }

    vol = mount_slice(image_path, offset, length, 0, &ctx);
    if (!vol) {
        free(io_buf);
        manifest_free(&m);
        return 1;
    }
    if (check_clean_volume(vol, require_windows, NULL, NULL) != 0) {
        unmount_slice(vol, ctx);
        free(io_buf);
        manifest_free(&m);
        return 1;
    }

    for (size_t i = 0; i < m.count; ++i) {
        const manifest_rec_t *rec = &m.recs[i];
        if (rec->kind == REC_DIR) {
            ntfs_inode *parent = NULL;
            ntfs_inode *child = NULL;
            ntfschar uleaf[256];
            size_t uleaf_len = 0;
            int already_dir = 0;

            if (open_parent_and_leaf(vol, rec->guest_path, 1, &parent, uleaf,
                                     &uleaf_len, &already_dir) != 0) {
                unmount_slice(vol, ctx);
                free(io_buf);
                manifest_free(&m);
                return 1;
            }
            if (already_dir) {
                dirs_reused++;
                continue;
            }
            child = ntfs_create(parent, const_cpu_to_le32(0), uleaf, (u8)uleaf_len,
                                S_IFDIR);
            if (!child) {
                fprintf(stderr, "g7ntfs: ntfs_create failed for dir '%s': %s\n",
                        rec->guest_path, strerror(errno));
                ntfs_inode_close(parent);
                unmount_slice(vol, ctx);
                free(io_buf);
                manifest_free(&m);
                return 1;
            }
            if (ntfs_inode_close_in_dir(child, parent) != 0) {
                fprintf(stderr, "g7ntfs: failed to close dir '%s': %s\n",
                        rec->guest_path, strerror(errno));
                ntfs_inode_close(parent);
                unmount_slice(vol, ctx);
                free(io_buf);
                manifest_free(&m);
                return 1;
            }
            if (ntfs_inode_close(parent) != 0) {
                fprintf(stderr, "g7ntfs: failed to close parent for '%s': %s\n",
                        rec->guest_path, strerror(errno));
                unmount_slice(vol, ctx);
                free(io_buf);
                manifest_free(&m);
                return 1;
            }
            dirs_created++;
        } else {
            if (inject_one_file(vol, rec, io_buf) != 0) {
                unmount_slice(vol, ctx);
                free(io_buf);
                manifest_free(&m);
                return 1;
            }
        }
    }

    free(io_buf);
    io_buf = NULL;

    if (unmount_slice(vol, ctx) != 0) {
        fprintf(stderr, "g7ntfs: clean read-write unmount failed\n");
        manifest_free(&m);
        return 1;
    }

    printf("{\n"
           "  \"dirs_created\": %zu,\n"
           "  \"dirs_reused\": %zu,\n"
           "  \"files_written\": %zu,\n"
           "  \"bytes_written\": %" PRIu64 "\n"
           "}\n",
           dirs_created, dirs_reused, m.file_count, m.total_bytes);

    manifest_free(&m);
    return 0;
}

static size_t expected_new_direct_children(const manifest_t *m, const snapshot_t *snap,
                                           const char *dir_path) {
    size_t dlen = strlen(dir_path);
    size_t count = 0;

    for (size_t i = 0; i < m->count; ++i) {
        const char *p = m->recs[i].guest_path;
        if (strncmp(p, dir_path, dlen) == 0 && p[dlen] == '/') {
            const char *rest = p + dlen + 1;
            if (strchr(rest, '/') == NULL) {
                /* If this child is a directory that already existed, it was already counted
                   in preexisting_count. */
                if (m->recs[i].kind == REC_DIR) {
                    int was_reused = 0;
                    (void)lookup_reused_preexisting_count(snap, p, &was_reused);
                    if (was_reused) {
                        continue;
                    }
                }
                count++;
            }
        }
    }
    return count;
}

static int cmd_verify(const char *image_path, uint64_t offset, uint64_t length,
                      const char *manifest_path, const char *snapshot_path,
                      int require_windows) {
    manifest_t m;
    snapshot_t snap;
    slice_ctx_t *ctx = NULL;
    ntfs_volume *vol = NULL;
    uint8_t *io_buf = NULL;
    size_t preserved_verified = 0;

    memset(&snap, 0, sizeof(snap));
    if (load_manifest(manifest_path, &m) != 0) {
        return 1;
    }
    if (snapshot_path && load_snapshot(snapshot_path, &snap) != 0) {
        manifest_free(&m);
        return 1;
    }

    io_buf = (uint8_t *)malloc(IO_CHUNK_BYTES);
    if (!io_buf) {
        fprintf(stderr, "g7ntfs: out of memory\n");
        snapshot_free(&snap);
        manifest_free(&m);
        return 1;
    }

    vol = mount_slice(image_path, offset, length, 1, &ctx);
    if (!vol) {
        free(io_buf);
        snapshot_free(&snap);
        manifest_free(&m);
        return 1;
    }
    if (check_clean_volume(vol, require_windows, NULL, NULL) != 0) {
        unmount_slice(vol, ctx);
        free(io_buf);
        snapshot_free(&snap);
        manifest_free(&m);
        return 1;
    }

    /* 1. Verify every staged directory and file in the manifest. */
    for (size_t i = 0; i < m.count; ++i) {
        const manifest_rec_t *rec = &m.recs[i];
        ntfs_inode *ni = lookup_rel_path(vol, rec->guest_path);
        if (!ni) {
            fprintf(stderr, "g7ntfs: verify missing '%s': %s\n",
                    rec->guest_path, strerror(errno));
            unmount_slice(vol, ctx);
            free(io_buf);
            snapshot_free(&snap);
            manifest_free(&m);
            return 1;
        }
        if (rec->kind == REC_DIR) {
            dir_entries_ctx_t entries;
            int was_reused = 0;
            size_t pre_count = lookup_reused_preexisting_count(&snap, rec->guest_path, &was_reused);
            size_t new_children = expected_new_direct_children(&m, &snap, rec->guest_path);
            size_t want_children = pre_count + new_children;

            if (!is_safe_regular_dir_inode(ni)) {
                fprintf(stderr, "g7ntfs: verify expected safe directory at '%s'\n",
                        rec->guest_path);
                ntfs_inode_close(ni);
                unmount_slice(vol, ctx);
                free(io_buf);
                snapshot_free(&snap);
                manifest_free(&m);
                return 1;
            }
            if (collect_dir_children(ni, &entries) != 0) {
                fprintf(stderr, "g7ntfs: verify failed listing '%s'\n", rec->guest_path);
                ntfs_inode_close(ni);
                unmount_slice(vol, ctx);
                free(io_buf);
                snapshot_free(&snap);
                manifest_free(&m);
                return 1;
            }
            ntfs_inode_close(ni);

            if (entries.count != want_children) {
                fprintf(stderr,
                        "g7ntfs: verify child count mismatch in '%s' (got %zu, want %zu)\n",
                        rec->guest_path, entries.count, want_children);
                free(entries.items);
                unmount_slice(vol, ctx);
                free(io_buf);
                snapshot_free(&snap);
                manifest_free(&m);
                return 1;
            }
            free(entries.items);
        } else {
            ntfs_attr *na;
            sha256_ctx_t sha;
            char actual_hex[65];
            uint64_t pos = 0;

            if (ni->mrec->flags & MFT_RECORD_IS_DIRECTORY) {
                fprintf(stderr, "g7ntfs: verify expected file at '%s', got directory\n",
                        rec->guest_path);
                ntfs_inode_close(ni);
                unmount_slice(vol, ctx);
                free(io_buf);
                snapshot_free(&snap);
                manifest_free(&m);
                return 1;
            }
            na = ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0);
            if (!na) {
                fprintf(stderr, "g7ntfs: verify failed to open $DATA for '%s'\n",
                        rec->guest_path);
                ntfs_inode_close(ni);
                unmount_slice(vol, ctx);
                free(io_buf);
                snapshot_free(&snap);
                manifest_free(&m);
                return 1;
            }
            if (na->data_size < 0 || (uint64_t)na->data_size != rec->size) {
                fprintf(stderr,
                        "g7ntfs: verify size mismatch for '%s' (got %" PRId64 ", want %" PRIu64 ")\n",
                        rec->guest_path, (int64_t)na->data_size, rec->size);
                ntfs_attr_close(na);
                ntfs_inode_close(ni);
                unmount_slice(vol, ctx);
                free(io_buf);
                snapshot_free(&snap);
                manifest_free(&m);
                return 1;
            }

            sha256_init(&sha);
            while (pos < rec->size) {
                uint64_t rem = rec->size - pos;
                s64 want = (rem > IO_CHUNK_BYTES) ? (s64)IO_CHUNK_BYTES : (s64)rem;
                s64 br = ntfs_attr_pread(na, (s64)pos, want, io_buf);
                if (br != want) {
                    fprintf(stderr, "g7ntfs: verify readback failed for '%s'\n",
                            rec->guest_path);
                    ntfs_attr_close(na);
                    ntfs_inode_close(ni);
                    unmount_slice(vol, ctx);
                    free(io_buf);
                    snapshot_free(&snap);
                    manifest_free(&m);
                    return 1;
                }
                sha256_update(&sha, io_buf, (size_t)br);
                pos += (uint64_t)br;
            }
            sha256_final_hex(&sha, actual_hex);
            ntfs_attr_close(na);
            ntfs_inode_close(ni);

            if (strcmp(actual_hex, rec->sha256_hex) != 0) {
                fprintf(stderr, "g7ntfs: verify SHA-256 mismatch for '%s'\n",
                        rec->guest_path);
                unmount_slice(vol, ctx);
                free(io_buf);
                snapshot_free(&snap);
                manifest_free(&m);
                return 1;
            }
        }
    }

    /* 2. Verify every pre-existing entry inside reused directories remained untouched. */
    for (size_t i = 0; i < snap.entry_count; ++i) {
        const preserved_snap_t *pe = &snap.entries[i];
        ntfs_inode *ni = ntfs_inode_open(vol, pe->mft_no);
        int is_dir;

        if (!ni) {
            fprintf(stderr, "g7ntfs: verify pre-existing entry missing (mft %" PRIu64 ")\n",
                    pe->mft_no);
            unmount_slice(vol, ctx);
            free(io_buf);
            snapshot_free(&snap);
            manifest_free(&m);
            return 1;
        }
        if (le16_to_cpu(ni->mrec->sequence_number) != pe->seq_no ||
            !(ni->mrec->flags & MFT_RECORD_IN_USE) ||
            le16_to_cpu(ni->mrec->link_count) == 0) {
            fprintf(stderr, "g7ntfs: verify pre-existing entry missing or unlinked\n");
            ntfs_inode_close(ni);
            unmount_slice(vol, ctx);
            free(io_buf);
            snapshot_free(&snap);
            manifest_free(&m);
            return 1;
        }
        is_dir = (ni->mrec->flags & MFT_RECORD_IS_DIRECTORY) ? 1 : 0;
        if (is_dir != pe->is_dir) {
            fprintf(stderr, "g7ntfs: verify pre-existing entry type changed\n");
            ntfs_inode_close(ni);
            unmount_slice(vol, ctx);
            free(io_buf);
            snapshot_free(&snap);
            manifest_free(&m);
            return 1;
        }
        if (!is_dir && strcmp(pe->sha256_or_dash, "-") != 0) {
            uint64_t actual_size = 0;
            char actual_hex[65];
            int hrc = hash_ntfs_inode_data(ni, io_buf, &actual_size, actual_hex);
            if (hrc != 0 || actual_size != pe->size ||
                strcmp(actual_hex, pe->sha256_or_dash) != 0) {
                fprintf(stderr, "g7ntfs: verify pre-existing file was modified\n");
                ntfs_inode_close(ni);
                unmount_slice(vol, ctx);
                free(io_buf);
                snapshot_free(&snap);
                manifest_free(&m);
                return 1;
            }
        }
        ntfs_inode_close(ni);
        preserved_verified++;
    }

    free(io_buf);
    if (unmount_slice(vol, ctx) != 0) {
        fprintf(stderr, "g7ntfs: verify clean unmount failed\n");
        snapshot_free(&snap);
        manifest_free(&m);
        return 1;
    }

    printf("{\n"
           "  \"verified\": true,\n"
           "  \"dirs_verified\": %zu,\n"
           "  \"files_verified\": %zu,\n"
           "  \"bytes_verified\": %" PRIu64 ",\n"
           "  \"preexisting_entries_verified\": %zu,\n"
           "  \"clean\": true\n"
           "}\n",
           m.dir_count, m.file_count, m.total_bytes, preserved_verified);

    snapshot_free(&snap);
    manifest_free(&m);
    return 0;
}

static void usage(void) {
    fprintf(stderr,
            "Usage:\n"
            "  g7ntfs inspect   --image PATH --offset BYTES --length BYTES [--require-windows] [--target-dir RELPATH]\n"
            "  g7ntfs preflight --image PATH --offset BYTES --length BYTES --manifest PATH [--snapshot PATH] [--require-windows]\n"
            "  g7ntfs inject    --image PATH --offset BYTES --length BYTES --manifest PATH [--require-windows]\n"
            "  g7ntfs verify    --image PATH --offset BYTES --length BYTES --manifest PATH [--snapshot PATH] [--require-windows]\n");
}

int main(int argc, char **argv) {
    const char *cmd;
    const char *image_path = NULL;
    const char *manifest_path = NULL;
    const char *snapshot_path = NULL;
    const char *target_dir = NULL;
    uint64_t offset = 0;
    uint64_t length = 0;
    int has_offset = 0;
    int has_length = 0;
    int require_windows = 0;

    if (argc < 2) {
        usage();
        return 2;
    }
    cmd = argv[1];

    /* Send libntfs-3g logs strictly to stderr so stdout remains clean JSON. */
    ntfs_log_set_handler(ntfs_log_handler_stderr);

    for (int i = 2; i < argc; ++i) {
        if (strcmp(argv[i], "--image") == 0 && i + 1 < argc) {
            image_path = argv[++i];
        } else if (strcmp(argv[i], "--offset") == 0 && i + 1 < argc) {
            if (parse_u64_strict(argv[++i], &offset) != 0) {
                fprintf(stderr, "g7ntfs: invalid --offset\n");
                return 2;
            }
            has_offset = 1;
        } else if (strcmp(argv[i], "--length") == 0 && i + 1 < argc) {
            if (parse_u64_strict(argv[++i], &length) != 0) {
                fprintf(stderr, "g7ntfs: invalid --length\n");
                return 2;
            }
            has_length = 1;
        } else if (strcmp(argv[i], "--manifest") == 0 && i + 1 < argc) {
            manifest_path = argv[++i];
        } else if (strcmp(argv[i], "--snapshot") == 0 && i + 1 < argc) {
            snapshot_path = argv[++i];
        } else if (strcmp(argv[i], "--target-dir") == 0 && i + 1 < argc) {
            target_dir = argv[++i];
        } else if (strcmp(argv[i], "--require-windows") == 0) {
            require_windows = 1;
        } else {
            fprintf(stderr, "g7ntfs: unknown or incomplete option: %s\n", argv[i]);
            usage();
            return 2;
        }
    }

    if (!image_path || !has_offset || !has_length) {
        usage();
        return 2;
    }

    if (strcmp(cmd, "inspect") == 0) {
        return cmd_inspect(image_path, offset, length, require_windows, target_dir);
    } else if (strcmp(cmd, "preflight") == 0) {
        if (!manifest_path) {
            fprintf(stderr, "g7ntfs: preflight requires --manifest\n");
            return 2;
        }
        return cmd_preflight(image_path, offset, length, manifest_path, snapshot_path,
                             require_windows);
    } else if (strcmp(cmd, "inject") == 0) {
        if (!manifest_path) {
            fprintf(stderr, "g7ntfs: inject requires --manifest\n");
            return 2;
        }
        return cmd_inject(image_path, offset, length, manifest_path, require_windows);
    } else if (strcmp(cmd, "verify") == 0) {
        if (!manifest_path) {
            fprintf(stderr, "g7ntfs: verify requires --manifest\n");
            return 2;
        }
        return cmd_verify(image_path, offset, length, manifest_path, snapshot_path,
                          require_windows);
    }

    fprintf(stderr, "g7ntfs: unknown command: %s\n", cmd);
    usage();
    return 2;
}
