/*
 * The file index shared by the vfd-rados driver and the h5rados tool: one
 * index per directory, split into fragments as it grows.
 *
 * Copyright (c) 2026 Clyso Technologies Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Directory D (the part of a file name before its last '/', "" at the top)
 * has fragments
 *     h5rados.d.<16 hex digits of FNV-1a-64(D)>          fragment 0
 *     h5rados.d.<16 hex digits of FNV-1a-64(D)>.0001     fragment 1, ...
 * in the files' pool namespace. Each fragment carries xattrs "nfrags" (u64 LE,
 * the directory's fragment count; a power of two) and "path" (D). An entry
 * with name N lives in fragment FNV-1a-64(N) % nfrags; its omap key is N and
 * its value 25 bytes: type ('f' file, 'd' subdirectory), size, stripe unit,
 * mtime in ms since the epoch (u64 LE each; zero for a directory).
 *
 * Every update is one RADOS op: "nfrags is still what I think" (cmpxattr)
 * plus the omap change. A writer with a stale count gets ECANCELED, re-reads
 * the count from fragment 0 and retries, so a split never loses an update.
 *
 * A split doubles nfrags under an exclusive RADOS lock on fragment 0: create
 * the new fragments, set the new count on every old fragment (fragment 0
 * first, so retrying writers learn it at once), then move the entries whose
 * hash now selects a new fragment: copy, then remove. A listing during a split
 * may see an entry twice (merges drop duplicates), never miss one.
 *
 * Writers and deleters reach the new fragment as soon as the count is bumped,
 * so the copy must not overwrite what they did. It copies an entry only if
 * the key is absent from the new fragment, checked in the same op (omap_cmp
 * compares a missing key as empty). And as files are deleted objects first,
 * index entry second, a copied file whose stripe 0 is gone afterwards was
 * deleted during the move: its copy is removed again, guarded by "the value
 * is still what was copied".
 *
 * Splits start at RIDX_SPLIT_KEYS entries in a fragment (RGW's default per
 * bucket-index shard; Ceph warns at 200000 keys per object). The driver
 * checks a sample of its updates; "h5rados reshard" checks everything.
 *
 * The index is a convenience: stripe 0's xattrs are the truth. A failed
 * update never fails file I/O, and "h5rados reindex" rebuilds the index.
 */
#ifndef RADOS_INDEX_H
#define RADOS_INDEX_H

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <rados/librados.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#define RIDX_PREFIX      "h5rados.d."
#define RIDX_OIDLEN      48
#define RIDX_VAL_LEN     25
#define RIDX_NFRAGS      "nfrags"
#define RIDX_FMT         "fmt" /* the index format version, on every fragment */
#define RIDX_PATH        "path"
#define RIDX_SPLIT_LOCK  "h5rados.split"
#define RIDX_SPLITTING   "splitting" /* xattr on fragment 0 while a split runs: the old count */
#define RIDX_SPLIT_POS   "split_pos" /* ... and how far its moves got: u64 fragment + last key */
#define RIDX_SLICE_PAGES 2           /* pages a driver moves per sampled update during a split */
#define RIDX_SAMPLE_SPLITTING 64     /* and how often it samples while a split is unfinished */
#define RIDX_SPLIT_LEASE 60          /* seconds the split lock lasts unless renewed */
#define RIDX_SPLIT_KEYS  100000
#define RIDX_MAX_FRAGS   65536
#define RIDX_SAMPLE      4096 /* the driver checks 1 update in this many */
/* The longest file name (its path in the pool) the index takes: a file's
 * stripe objects are named 17 bytes longer, which keeps them within RADOS'
 * default osd_max_object_name_len (2048). Longer names get -ENAMETOOLONG. */
#define RIDX_NAME_MAX    2000

#define RIDX_UNUSED __attribute__((unused))

/* ------------------------------------------------------------ encoding */

static inline void rindex_le64(unsigned char *p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (unsigned char)(v >> (8 * i));
}

static inline uint64_t rindex_get_le64(const unsigned char *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static inline uint64_t rindex_now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000 + (uint64_t)tv.tv_usec / 1000;
}

static inline uint64_t rindex_fnv(const char *s, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull; /* the standard FNV-1a 64-bit offset basis */
    for (size_t i = 0; i < n; i++)
        h = (h ^ (unsigned char)s[i]) * 1099511628211ull;
    return h;
}

static inline void rindex_val(unsigned char *v, char type, uint64_t size, uint64_t su, uint64_t mtime_ms)
{
    v[0] = (unsigned char)type;
    rindex_le64(v + 1, size);
    rindex_le64(v + 9, su);
    rindex_le64(v + 17, mtime_ms);
}

/* ------------------------------------------------------ format versions
 *
 * The layout this header (and the drivers) read and write is version 1 of
 * two formats, each recorded where a reader looks first:
 *   a file:      xattr "h5.fmt" (u64 LE) on stripe 0;
 *   the index:   xattr "fmt" (u64 LE) on each directory fragment.
 * Writers record the version when they create the object; an object without
 * it is version 1 (everything written before the marker existed). Readers
 * refuse a newer version (-EPROTONOSUPPORT) rather than misread it.
 */
#define RFMT_FILE_XATTR   "h5.fmt"
#define RFMT_FILE_VERSION 1
#define RIDX_FORMAT       1

static inline int rfmt_parse(const char *v, size_t len, uint64_t newest)
{
    if (len != 8)
        return -EINVAL;
    uint64_t ver = rindex_get_le64((const unsigned char *)v);
    return ver >= 1 && ver <= newest ? 0 : -EPROTONOSUPPORT;
}

/* A file's stripe-0 metadata in one read: size, stripe unit (0 if not
 * recorded), format checked. -ENOENT: no object; -ENODATA: an object that is
 * not a file (no h5.size); -EPROTONOSUPPORT: a newer format. */
static inline RIDX_UNUSED int rfmt_read_file_meta(rados_ioctx_t io, const char *oid0, uint64_t *size, uint64_t *su)
{
    rados_xattrs_iter_t it;
    int                 rval = 0;
    rados_read_op_t     op   = rados_create_read_op();
    rados_read_op_getxattrs(op, &it, &rval);
    int r = rados_read_op_operate(op, io, oid0, 0);
    rados_release_read_op(op);
    if (r < 0)
        return r;
    int         have_size = 0;
    const char *name, *val;
    size_t      len;
    *su = 0;
    while (rados_getxattrs_next(it, &name, &val, &len) == 0 && name) {
        if (!strcmp(name, "h5.size") && len == 8) {
            *size     = rindex_get_le64((const unsigned char *)val);
            have_size = 1;
        }
        else if (!strcmp(name, "h5.su") && len == 8)
            *su = rindex_get_le64((const unsigned char *)val);
        else if (!strcmp(name, RFMT_FILE_XATTR) && r == 0)
            r = rfmt_parse(val, len, RFMT_FILE_VERSION);
    }
    rados_getxattrs_end(it);
    if (r < 0)
        return r;
    return have_size ? 0 : -ENODATA;
}

/* Record the file format on a stripe 0 being created. */
static inline RIDX_UNUSED void rfmt_set_file(rados_write_op_t op)
{
    unsigned char b[8];
    rindex_le64(b, RFMT_FILE_VERSION);
    rados_write_op_setxattr(op, RFMT_FILE_XATTR, (const char *)b, 8);
}

static inline int rindex_name_ok(const char *name)
{
    return strlen(name) <= RIDX_NAME_MAX;
}

/* "a/b/c.h5" -> dir "a/b", base "c.h5"; "c.h5" -> dir "", base "c.h5".
 * NULL if dir does not fit in dirlen bytes (never truncated). */
static inline const char *rindex_split(const char *name, char *dir, size_t dirlen)
{
    const char *slash = strrchr(name, '/');
    if (!slash) {
        dir[0] = '\0';
        return name;
    }
    if ((size_t)(slash - name) >= dirlen)
        return NULL;
    memcpy(dir, name, (size_t)(slash - name));
    dir[slash - name] = '\0';
    return slash + 1;
}

/* Page cursor: the last key seen. A key that does not fit (never written by
 * this code) would make paging loop on it, so it is an error instead. */
static inline int rindex_set_after(char *after, const char *key, size_t klen)
{
    if (klen > RIDX_NAME_MAX)
        return -ENAMETOOLONG;
    memcpy(after, key, klen);
    after[klen] = '\0';
    return 0;
}

static inline void rindex_frag_oid(const char *dir, uint64_t k, char *buf)
{
    uint64_t h = rindex_fnv(dir, strlen(dir));
    if (k == 0)
        snprintf(buf, RIDX_OIDLEN, RIDX_PREFIX "%016" PRIx64, h);
    else
        snprintf(buf, RIDX_OIDLEN, RIDX_PREFIX "%016" PRIx64 ".%04" PRIx64, h, k);
}

static inline uint64_t rindex_frag_of(const char *base, uint64_t nfrags)
{
    return rindex_fnv(base, strlen(base)) % nfrags;
}

/* ------------------------------------------- per-process cache of nfrags */

typedef struct {
    uint64_t key;        /* pool, namespace and directory, hashed */
    uint64_t nfrags;     /* 0: unknown */
    int      dir_listed; /* the directory's own entry in its parent exists */
} rindex_cache_t;

static rindex_cache_t  rindex_cache_g[4096];
static pthread_mutex_t rindex_cache_mu = PTHREAD_MUTEX_INITIALIZER;

static inline uint64_t rindex_cache_key(rados_ioctx_t io, const char *dir)
{
    char ns[256] = "";
    rados_ioctx_get_namespace(io, ns, sizeof ns);
    uint64_t k = rindex_fnv(dir, strlen(dir));
    k ^= rindex_fnv(ns, strlen(ns)) * 31;
    k ^= (uint64_t)rados_ioctx_get_id(io) * 1099511628211ull;
    return k ? k : 1;
}

static inline rindex_cache_t *rindex_cache_slot(uint64_t key)
{
    return &rindex_cache_g[key % (sizeof rindex_cache_g / sizeof rindex_cache_g[0])];
}

static inline uint64_t rindex_cache_get(uint64_t key)
{
    pthread_mutex_lock(&rindex_cache_mu);
    rindex_cache_t *s = rindex_cache_slot(key);
    uint64_t        n = s->key == key ? s->nfrags : 0;
    pthread_mutex_unlock(&rindex_cache_mu);
    return n;
}

static inline void rindex_cache_set(uint64_t key, uint64_t nfrags)
{
    pthread_mutex_lock(&rindex_cache_mu);
    rindex_cache_t *s = rindex_cache_slot(key);
    if (s->key != key) {
        s->key        = key;
        s->dir_listed = 0;
    }
    s->nfrags = nfrags;
    pthread_mutex_unlock(&rindex_cache_mu);
}

/* ------------------------------------------------------------ fragments */

/* The directory's fragment count, or 0 if it has no fragment yet. */
static inline int rindex_read_nfrags(rados_ioctx_t io, const char *dir, uint64_t *n)
{
    char oid[RIDX_OIDLEN];
    rindex_frag_oid(dir, 0, oid);
    rados_xattrs_iter_t it;
    int                 rval = 0;
    rados_read_op_t     op   = rados_create_read_op();
    rados_read_op_getxattrs(op, &it, &rval);
    int r = rados_read_op_operate(op, io, oid, 0);
    rados_release_read_op(op);
    *n = 0;
    if (r == -ENOENT)
        return 0;
    if (r < 0)
        return r;
    const char *name, *val;
    size_t      len;
    int         have = 0;
    while (rados_getxattrs_next(it, &name, &val, &len) == 0 && name) {
        if (!strcmp(name, RIDX_NFRAGS)) {
            if (len != 8)
                r = -EINVAL;
            else {
                *n   = rindex_get_le64((const unsigned char *)val);
                have = 1;
            }
        }
        else if (!strcmp(name, RIDX_FMT) && r == 0)
            r = rfmt_parse(val, len, RIDX_FORMAT);
    }
    rados_getxattrs_end(it);
    if (r < 0) {
        *n = 0;
        return r;
    }
    if (!have)
        return 0;
    return *n ? 0 : -EINVAL;
}

/* The xattrs of a new fragment of dir, for a directory of n fragments. */
static inline RIDX_UNUSED void rindex_new_frag(rados_write_op_t op, const char *dir, const unsigned char *nb)
{
    unsigned char fb[8];
    rindex_le64(fb, RIDX_FORMAT);
    rados_write_op_setxattr(op, RIDX_NFRAGS, (const char *)nb, 8);
    rados_write_op_setxattr(op, RIDX_PATH, dir, strlen(dir));
    rados_write_op_setxattr(op, RIDX_FMT, (const char *)fb, 8);
}

/* Apply one entry change (val NULL: remove) to directory dir. */
static inline int rindex_apply(rados_ioctx_t io, const char *dir, const char *base, const unsigned char *val)
{
    uint64_t key = rindex_cache_key(io, dir);
    for (int attempt = 0; attempt < 50; attempt++) {
        uint64_t n = rindex_cache_get(key);
        int      r;
        if (!n) {
            if ((r = rindex_read_nfrags(io, dir, &n)) < 0)
                return r;
            if (n)
                rindex_cache_set(key, n);
        }
        char             oid[RIDX_OIDLEN];
        unsigned char    nb[8];
        const char      *keys[1] = {base};
        const char      *vals[1] = {(const char *)val};
        size_t           lens[1] = {RIDX_VAL_LEN};
        rados_write_op_t op      = rados_create_write_op();
        if (!n) {
            /* a new directory: create fragment 0, unless someone just did */
            if (!val) {
                rados_release_write_op(op);
                return 0;
            }
            rindex_frag_oid(dir, 0, oid);
            rindex_le64(nb, 1);
            rados_write_op_create(op, LIBRADOS_CREATE_EXCLUSIVE, NULL);
            rindex_new_frag(op, dir, nb);
            rados_write_op_omap_set(op, keys, vals, lens, 1);
            r = rados_write_op_operate(op, io, oid, NULL, 0);
            rados_release_write_op(op);
            if (r == 0) {
                rindex_cache_set(key, 1);
                return 0;
            }
            if (r != -EEXIST)
                return r;
            continue;
        }
        rindex_frag_oid(dir, rindex_frag_of(base, n), oid);
        rindex_le64(nb, n);
        rados_write_op_cmpxattr(op, RIDX_NFRAGS, LIBRADOS_CMPXATTR_OP_EQ, (const char *)nb, 8);
        if (val)
            rados_write_op_omap_set(op, keys, vals, lens, 1);
        else
            rados_write_op_omap_rm_keys(op, keys, 1);
        r = rados_write_op_operate(op, io, oid, NULL, 0);
        rados_release_write_op(op);
        if (r == 0)
            return 0;
        if (r != -ECANCELED && r != -ENOENT && r != -ENODATA)
            return r;
        rindex_cache_set(key, 0); /* stale: the directory was split (or removed) */
        if (attempt > 3)
            usleep(1000u << (attempt > 10 ? 10 : attempt - 3));
    }
    return -EAGAIN;
}

/* Make sure every ancestor directory of dir lists its child ("a/b/c" puts
 * "a" in "", "b" in "a", "c" in "a/b"). Once per directory per process. */
static inline int rindex_ensure_dirs(rados_ioctx_t io, const char *dir)
{
    if (!rindex_name_ok(dir))
        return -ENAMETOOLONG;
    if (!dir[0])
        return 0;
    uint64_t key = rindex_cache_key(io, dir);
    pthread_mutex_lock(&rindex_cache_mu);
    rindex_cache_t *s     = rindex_cache_slot(key);
    int             known = s->key == key && s->dir_listed;
    pthread_mutex_unlock(&rindex_cache_mu);
    if (known)
        return 0;

    char          parent[RIDX_NAME_MAX + 1];
    const char   *base = rindex_split(dir, parent, sizeof parent);
    if (!base)
        return -ENAMETOOLONG;
    int r = rindex_ensure_dirs(io, parent);
    unsigned char v[RIDX_VAL_LEN];
    rindex_val(v, 'd', 0, 0, 0);
    if (r == 0)
        r = rindex_apply(io, parent, base, v);
    if (r == 0) {
        pthread_mutex_lock(&rindex_cache_mu);
        if (s->key != key) {
            s->key    = key;
            s->nfrags = 0;
        }
        s->dir_listed = 1;
        pthread_mutex_unlock(&rindex_cache_mu);
    }
    return r;
}

/* Record a file (create or new size). */
static inline RIDX_UNUSED int rindex_put(rados_ioctx_t io, const char *name, uint64_t size, uint64_t su,
                                         uint64_t mtime_ms)
{
    if (!rindex_name_ok(name))
        return -ENAMETOOLONG;
    char          dir[RIDX_NAME_MAX + 1];
    const char   *base = rindex_split(name, dir, sizeof dir);
    unsigned char v[RIDX_VAL_LEN];
    int           r = rindex_ensure_dirs(io, dir);
    if (r < 0)
        return r;
    rindex_val(v, 'f', size, su, mtime_ms);
    return rindex_apply(io, dir, base, v);
}

/* Drop a file's entry (a missing entry or directory is not an error). */
static inline RIDX_UNUSED int rindex_del(rados_ioctx_t io, const char *name)
{
    if (!rindex_name_ok(name))
        return -ENAMETOOLONG;
    char        dir[RIDX_NAME_MAX + 1];
    const char *base = rindex_split(name, dir, sizeof dir);
    int         r    = rindex_apply(io, dir, base, NULL);
    if (r < 0)
        return r;
    /* During a split from m to 2m fragments the entry may not have moved to
     * its new fragment yet: remove it from the old one too. If the split
     * has copied it meanwhile, the copy is dropped by the split's own check
     * (stripe 0 is gone; deletes remove it before the entry). */
    char          oid[RIDX_OIDLEN];
    unsigned char mb[8], nb[8];
    rindex_frag_oid(dir, 0, oid);
    if (rados_getxattr(io, oid, RIDX_SPLITTING, (char *)mb, sizeof mb) != 8)
        return 0;
    uint64_t m = rindex_get_le64(mb), home = rindex_frag_of(base, 2 * m);
    if (home < m)
        return 0; /* the entry does not move */
    rindex_frag_oid(dir, home - m, oid);
    rindex_le64(nb, 2 * m);
    const char      *keys[1] = {base};
    rados_write_op_t op      = rados_create_write_op();
    rados_write_op_cmpxattr(op, RIDX_NFRAGS, LIBRADOS_CMPXATTR_OP_EQ, (const char *)nb, 8);
    rados_write_op_omap_rm_keys(op, keys, 1);
    r = rados_write_op_operate(op, io, oid, NULL, 0);
    rados_release_write_op(op);
    return r == -ECANCELED || r == -ENOENT ? 0 : r; /* that split is over */
}

/* The asynchronous fast path for the driver: one guarded op with the cached
 * fragment count. Returns 1 if there is no cached count (call rindex_put
 * instead), 0 when submitted (wait on *c, then release *c and *op; on
 * ECANCELED, ENOENT or ENODATA redo it with rindex_put), or -errno. */
static inline RIDX_UNUSED int rindex_put_aio(rados_ioctx_t io, const char *name, uint64_t size, uint64_t su,
                                             uint64_t mtime_ms, rados_write_op_t *op, rados_completion_t *c)
{
    if (!rindex_name_ok(name))
        return -ENAMETOOLONG;
    char        dir[RIDX_NAME_MAX + 1];
    const char *base = rindex_split(name, dir, sizeof dir);
    uint64_t    n    = rindex_cache_get(rindex_cache_key(io, dir));
    if (!n || rindex_ensure_dirs(io, dir) < 0)
        return 1;
    char          oid[RIDX_OIDLEN];
    unsigned char nb[8], v[RIDX_VAL_LEN];
    rindex_val(v, 'f', size, su, mtime_ms);
    rindex_le64(nb, n);
    rindex_frag_oid(dir, rindex_frag_of(base, n), oid);
    const char *keys[1] = {base};
    const char *vals[1] = {(const char *)v};
    size_t      lens[1] = {sizeof v};
    *op                 = rados_create_write_op();
    rados_write_op_cmpxattr(*op, RIDX_NFRAGS, LIBRADOS_CMPXATTR_OP_EQ, (const char *)nb, 8);
    rados_write_op_omap_set(*op, keys, vals, lens, 1); /* copies the buffers */
    rados_aio_create_completion2(NULL, NULL, c);
    int r = rados_aio_write_op_operate(*op, io, *c, oid, NULL, 0);
    if (r < 0) {
        rados_aio_release(*c);
        rados_release_write_op(*op);
    }
    return r;
}

/* ------------------------------------------------------------- reading */

/* One fragment of a directory, read a page at a time. */
typedef struct {
    char           oid[RIDX_OIDLEN];
    char           after[RIDX_NAME_MAX + 1];
    char         **keys;
    unsigned char *vals; /* RIDX_VAL_LEN each */
    int            n, pos, done, page;
    /* a page being read (rindex_fr_start .. rindex_fr_finish) */
    rados_read_op_t    op;
    rados_completion_t c;
    rados_omap_iter_t  it;
    unsigned char      more;
    int                rval;
} rindex_frag_rd_t;

static inline void rindex_fr_free(rindex_frag_rd_t *f)
{
    for (int i = 0; i < f->n; i++)
        free(f->keys[i]);
    free(f->keys);
    free(f->vals);
    f->keys = NULL;
    f->vals = NULL;
    f->n = f->pos = 0;
}

static inline int rindex_fr_need(const rindex_frag_rd_t *f)
{
    return f->pos >= f->n && !f->done;
}

/* Start reading f's next page, if it needs one. */
static inline int rindex_fr_start(rados_ioctx_t io, rindex_frag_rd_t *f)
{
    if (!rindex_fr_need(f) || f->op)
        return 0;
    int r = rados_aio_create_completion2(NULL, NULL, &f->c);
    if (r < 0)
        return r;
    f->op   = rados_create_read_op();
    f->rval = 0;
    f->more = 0;
    rados_read_op_omap_get_vals2(f->op, f->after, "", f->page ? f->page : 1000, &f->it, &f->more, &f->rval);
    r = rados_aio_read_op_operate(f->op, io, f->c, f->oid, 0);
    if (r < 0) {
        rados_release_read_op(f->op);
        rados_aio_release(f->c);
        f->op = NULL;
    }
    return r;
}

/* Wait for the page rindex_fr_start started and take its entries. */
static inline int rindex_fr_finish(rindex_frag_rd_t *f)
{
    if (!f->op)
        return 0;
    rados_aio_wait_for_complete(f->c);
    int r = rados_aio_get_return_value(f->c);
    rados_aio_release(f->c);
    if (r == -ENOENT) {
        rados_release_read_op(f->op);
        f->op   = NULL;
        f->done = 1;
        return 0;
    }
    if (r < 0) {
        rados_release_read_op(f->op);
        f->op = NULL;
        return r;
    }
    rindex_fr_free(f);
    int cap = f->page ? f->page : 1000;
    f->keys = malloc((size_t)cap * sizeof *f->keys);
    f->vals = calloc((size_t)cap, RIDX_VAL_LEN);
    char  *key, *val;
    size_t klen, vlen;
    while (f->n < cap && rados_omap_get_next2(f->it, &key, &val, &klen, &vlen) == 0 && key) {
        if ((r = rindex_set_after(f->after, key, klen)) < 0)
            break;
        f->keys[f->n] = strndup(key, klen);
        memcpy(f->vals + (size_t)f->n * RIDX_VAL_LEN, val, vlen < RIDX_VAL_LEN ? vlen : RIDX_VAL_LEN);
        f->n++;
    }
    rados_omap_get_end(f->it);
    rados_release_read_op(f->op);
    f->op = NULL;
    if (r < 0)
        return r;
    if (!f->more || f->n == 0)
        f->done = 1;
    return 0;
}

/* Make f->pos < f->n unless the fragment is exhausted. */
static inline int rindex_fr_fill(rados_ioctx_t io, rindex_frag_rd_t *f)
{
    int r = rindex_fr_start(io, f);
    return r < 0 ? r : rindex_fr_finish(f);
}

/* Fill every fragment that needs a page, up to 64 reads in flight. */
static inline int rindex_fr_fill_all(rados_ioctx_t io, rindex_frag_rd_t *fr, uint64_t n)
{
    int r = 0;
    for (uint64_t a = 0; a < n; a += 64) {
        uint64_t b = a + 64 < n ? a + 64 : n;
        for (uint64_t k = a; k < b && r >= 0; k++)
            r = rindex_fr_start(io, &fr[k]);
        for (uint64_t k = a; k < b; k++) {
            int r2 = rindex_fr_finish(&fr[k]);
            if (r >= 0 && r2 < 0)
                r = r2;
        }
        if (r < 0)
            return r;
    }
    return 0;
}

typedef int (*rindex_visit_fn)(const char *path, const unsigned char *val, void *ctx);

/* Is a split of dir under way, or unfinished (its splitter died)? The next split resumes it. */
static inline RIDX_UNUSED int rindex_split_pending(rados_ioctx_t io, const char *dir)
{
    char          oid0[RIDX_OIDLEN];
    unsigned char b[8];
    rindex_frag_oid(dir, 0, oid0);
    return rados_getxattr(io, oid0, RIDX_SPLITTING, (char *)b, sizeof b) == 8;
}

/* Did the directory change shape since n was read (a split ran)? */
static inline int rindex_walk_raced(rados_ioctx_t io, const char *dir, uint64_t n)
{
    uint64_t n2 = 0;
    return rindex_read_nfrags(io, dir, &n2) < 0 || n2 != n;
}

/* Visit with the full path; fn's result as rindex_walk documents it. */
static inline int rindex_visit(const char *dir, const char *key, const unsigned char *v, rindex_visit_fn fn, void *ctx)
{
    char path[2 * RIDX_NAME_MAX + 2];
    snprintf(path, sizeof path, "%s%s%s", dir, dir[0] ? "/" : "", key);
    unsigned char val[RIDX_VAL_LEN];
    memcpy(val, v, RIDX_VAL_LEN);
    return fn(path, val, ctx);
}

/* Key order; for a key in two fragments (a split moving it), the higher
 * fragment first: its copy is the one writers update. */
static inline int rindex_heap_less(rindex_frag_rd_t *fr, uint32_t a, uint32_t b)
{
    int c = strcmp(fr[a].keys[fr[a].pos], fr[b].keys[fr[b].pos]);
    return c < 0 || (c == 0 && a > b);
}

static inline void rindex_heap_down(rindex_frag_rd_t *fr, uint32_t *h, size_t len, size_t i)
{
    for (;;) {
        size_t l = 2 * i + 1, m = i;
        if (l < len && rindex_heap_less(fr, h[l], h[m]))
            m = l;
        if (l + 1 < len && rindex_heap_less(fr, h[l + 1], h[m]))
            m = l + 1;
        if (m == i)
            return;
        uint32_t t = h[i];
        h[i]       = h[m];
        h[m]       = t;
        i          = m;
    }
}

/* Visit the entries of directory dir in name order: a heap merge of its
 * fragments, a page of each in memory (smaller pages for many fragments,
 * about 64k entries in all), first pages read in parallel. Duplicates (an
 * entry being moved by a split) are visited once. fn returning < 0 stops the
 * walk with that value, > 0 stops it with 0. -ENOENT if dir has no index;
 * -EAGAIN, after visiting, if a split started during the walk (entries
 * may have been missed: walk again). */
static inline RIDX_UNUSED int rindex_walk(rados_ioctx_t io, const char *dir, rindex_visit_fn fn, void *ctx)
{
    if (!rindex_name_ok(dir))
        return -ENAMETOOLONG;
    uint64_t n = 0;
    int      r = rindex_read_nfrags(io, dir, &n);
    if (r < 0)
        return r;
    if (n == 0)
        return -ENOENT;
    int page = n <= 64 ? 1000 : (int)(65536 / n) < 32 ? 32 : (int)(65536 / n);
    rindex_frag_rd_t *fr = calloc(n, sizeof *fr);
    uint32_t         *h  = malloc(n * sizeof *h);
    size_t            len = 0;
    for (uint64_t k = 0; k < n; k++) {
        rindex_frag_oid(dir, k, fr[k].oid);
        fr[k].page = page;
    }
    if ((r = rindex_fr_fill_all(io, fr, n)) < 0)
        goto out;
    for (uint64_t k = 0; k < n; k++)
        if (fr[k].pos < fr[k].n)
            h[len++] = (uint32_t)k;
    for (size_t i = len / 2; i-- > 0;)
        rindex_heap_down(fr, h, len, i);
    char *last = NULL;
    while (len) {
        rindex_frag_rd_t *f = &fr[h[0]];
        if (!last || strcmp(f->keys[f->pos], last)) { /* a split may hold a key twice */
            free(last);
            last = strdup(f->keys[f->pos]);
            if ((r = rindex_visit(dir, f->keys[f->pos], f->vals + (size_t)f->pos * RIDX_VAL_LEN, fn, ctx)) != 0) {
                free(last);
                if (r > 0)
                    r = 0;
                goto out;
            }
        }
        f->pos++;
        if ((r = rindex_fr_fill(io, f)) < 0) {
            free(last);
            goto out;
        }
        if (f->pos >= f->n)
            h[0] = h[--len];
        rindex_heap_down(fr, h, len, 0);
    }
    free(last);
    r = rindex_walk_raced(io, dir, n) ? -EAGAIN : 0;
out:
    for (uint64_t k = 0; k < n; k++) {
        rindex_fr_finish(&fr[k]);
        rindex_fr_free(&fr[k]);
    }
    free(fr);
    free(h);
    return r;
}

/* Visit the entries of dir in no particular order, one fragment after
 * another, a page in memory and the next fragment's first page read ahead:
 * for a directory listing that need not be sorted (GDAL, a mount). While a
 * split is under way it is rindex_walk. Same results as rindex_walk,
 * including -EAGAIN. */
static inline RIDX_UNUSED int rindex_walk_unordered(rados_ioctx_t io, const char *dir, rindex_visit_fn fn, void *ctx)
{
    if (!rindex_name_ok(dir))
        return -ENAMETOOLONG;
    uint64_t n = 0;
    int      r = rindex_read_nfrags(io, dir, &n);
    if (r < 0)
        return r;
    if (n == 0)
        return -ENOENT;
    if (rindex_split_pending(io, dir))
        return rindex_walk(io, dir, fn, ctx); /* entries may be in two fragments */
    rindex_frag_rd_t fr[2];
    memset(fr, 0, sizeof fr);
    rindex_frag_oid(dir, 0, fr[0].oid);
    for (uint64_t k = 0; k < n && r == 0; k++) {
        rindex_frag_rd_t *f = &fr[k & 1], *next = &fr[(k + 1) & 1];
        if (k + 1 < n) {
            memset(next, 0, sizeof *next);
            rindex_frag_oid(dir, k + 1, next->oid);
            if ((r = rindex_fr_start(io, next)) < 0)
                break;
        }
        while ((r = rindex_fr_fill(io, f)) == 0 && f->pos < f->n) {
            for (; f->pos < f->n; f->pos++)
                if ((r = rindex_visit(dir, f->keys[f->pos], f->vals + (size_t)f->pos * RIDX_VAL_LEN, fn, ctx)) != 0)
                    break;
            if (r)
                break;
        }
        rindex_fr_free(f);
    }
    for (int i = 0; i < 2; i++) {
        rindex_fr_finish(&fr[i]);
        rindex_fr_free(&fr[i]);
    }
    if (r > 0)
        return 0;
    if (r < 0)
        return r;
    return rindex_walk_raced(io, dir, n) || rindex_split_pending(io, dir) ? -EAGAIN : 0;
}

/* An entry's index value; during a split it may still be in the old fragment. */
static inline RIDX_UNUSED int rindex_lookup(rados_ioctx_t io, const char *name, unsigned char *out)
{
    if (!rindex_name_ok(name))
        return -ENAMETOOLONG;
    char        dir[RIDX_NAME_MAX + 1];
    const char *base = rindex_split(name, dir, sizeof dir);
    uint64_t    n    = 0;
    int         r    = rindex_read_nfrags(io, dir, &n);
    if (r < 0)
        return r;
    for (uint64_t m = n; m >= 1; m /= 2) {
        char oid[RIDX_OIDLEN];
        rindex_frag_oid(dir, rindex_frag_of(base, m), oid);
        rados_omap_iter_t it;
        int               rval    = 0;
        const char       *keys[1] = {base};
        rados_read_op_t   op      = rados_create_read_op();
        rados_read_op_omap_get_vals_by_keys(op, keys, 1, &it, &rval);
        r = rados_read_op_operate(op, io, oid, 0);
        rados_release_read_op(op);
        if (r == 0) {
            char  *k, *v;
            size_t vl;
            int    found = rados_omap_get_next(it, &k, &v, &vl) == 0 && k && vl >= RIDX_VAL_LEN;
            if (found)
                memcpy(out, v, RIDX_VAL_LEN);
            rados_omap_get_end(it);
            if (found)
                return 0;
        }
        if (m == 1)
            break;
    }
    return -ENOENT;
}

/* Remove directory dir's own index: its entry in its parent and its
 * fragments. The caller checks that it is empty. */
static inline RIDX_UNUSED int rindex_rmdir(rados_ioctx_t io, const char *dir)
{
    if (!rindex_name_ok(dir))
        return -ENAMETOOLONG;
    uint64_t n = 0;
    int      r = rindex_read_nfrags(io, dir, &n);
    if (r < 0)
        return r;
    for (uint64_t k = n; k-- > 0;) { /* fragment 0, which holds nfrags, last */
        char oid[RIDX_OIDLEN];
        rindex_frag_oid(dir, k, oid);
        if ((r = rados_remove(io, oid)) < 0 && r != -ENOENT)
            return r;
    }
    uint64_t key = rindex_cache_key(io, dir);
    pthread_mutex_lock(&rindex_cache_mu);
    rindex_cache_t *s = rindex_cache_slot(key);
    if (s->key == key) {
        s->nfrags     = 0;
        s->dir_listed = 0;
    }
    pthread_mutex_unlock(&rindex_cache_mu);
    return dir[0] ? rindex_del(io, dir) : 0;
}

/* ---------------------------------------------------------------- splits */

/* Number of keys in one fragment, counting no further than limit+1. */
static inline long rindex_count_keys(rados_ioctx_t io, const char *oid, long limit)
{
    char after[RIDX_NAME_MAX + 1] = "";
    long n           = 0;
    for (;;) {
        rados_omap_iter_t it;
        int               rval = 0;
        unsigned char     more = 0;
        rados_read_op_t   op   = rados_create_read_op();
        rados_read_op_omap_get_keys2(op, after, 1000, &it, &more, &rval);
        int r = rados_read_op_operate(op, io, oid, 0);
        rados_release_read_op(op);
        if (r < 0)
            return r == -ENOENT ? 0 : r;
        char  *key;
        size_t klen;
        int    got = 0;
        while (rados_omap_get_next2(it, &key, NULL, &klen, NULL) == 0 && key) {
            if ((r = rindex_set_after(after, key, klen)) < 0)
                break;
            got++;
        }
        rados_omap_get_end(it);
        if (r < 0)
            return r;
        n += got;
        if (!more || !got || n > limit)
            return n;
    }
}

/* Copy n entries into fragment dest, each only where dest lacks the key. */
static inline int rindex_copy_absent(rados_ioctx_t io, const char *dest, char **keys, char **vals, size_t *lens,
                                     size_t n)
{
    rados_write_op_t op = rados_create_write_op();
    int             *pr = calloc(n, sizeof *pr);
    for (size_t i = 0; i < n; i++)
        rados_write_op_omap_cmp2(op, keys[i], LIBRADOS_CMPXATTR_OP_EQ, "", strlen(keys[i]), 0, &pr[i]);
    rados_write_op_omap_set(op, (const char *const *)keys, (const char *const *)vals, lens, n);
    int r = rados_write_op_operate(op, io, dest, NULL, 0);
    rados_release_write_op(op);
    free(pr);
    if (r != -ECANCELED)
        return r;
    /* some keys are there already (newer): one at a time, skip those */
    for (size_t i = 0; i < n; i++) {
        op = rados_create_write_op();
        int pr1;
        rados_write_op_omap_cmp2(op, keys[i], LIBRADOS_CMPXATTR_OP_EQ, "", strlen(keys[i]), 0, &pr1);
        rados_write_op_omap_set(op, (const char *const *)&keys[i], (const char *const *)&vals[i], &lens[i], 1);
        r = rados_write_op_operate(op, io, dest, NULL, 0);
        rados_release_write_op(op);
        if (r < 0 && r != -ECANCELED)
            return r;
    }
    return 0;
}

/* Remove again copies of files deleted during the move (see above). */
static inline int rindex_unghost(rados_ioctx_t io, const char *dir, const char *dest, char **keys, char **vals,
                                 size_t *lens, size_t n)
{
    rados_completion_t *c = calloc(n, sizeof *c);
    uint64_t            psize;
    time_t              pm;
    for (size_t i = 0; i < n; i++) {
        if (vals[i][0] != 'f')
            continue;
        char oid[RIDX_NAME_MAX + 32];
        snprintf(oid, sizeof oid, "%s%s%s.0000000000000000", dir, dir[0] ? "/" : "", keys[i]);
        rados_aio_create_completion2(NULL, NULL, &c[i]);
        if (rados_aio_stat(io, oid, c[i], &psize, &pm) < 0) {
            rados_aio_release(c[i]);
            c[i] = NULL;
        }
    }
    int ret = 0;
    for (size_t i = 0; i < n; i++) {
        if (!c[i])
            continue;
        rados_aio_wait_for_complete(c[i]);
        int gone = rados_aio_get_return_value(c[i]) == -ENOENT;
        rados_aio_release(c[i]);
        if (!gone)
            continue;
        rados_write_op_t op = rados_create_write_op();
        int              pr1;
        rados_write_op_omap_cmp2(op, keys[i], LIBRADOS_CMPXATTR_OP_EQ, vals[i], strlen(keys[i]), lens[i], &pr1);
        rados_write_op_omap_rm_keys(op, (const char *const *)&keys[i], 1);
        int r = rados_write_op_operate(op, io, dest, NULL, 0);
        rados_release_write_op(op);
        if (r < 0 && r != -ECANCELED && !ret)
            ret = r;
    }
    free(c);
    return ret;
}

/* The split lock is a lease: it expires RIDX_SPLIT_LEASE seconds after it was
 * last taken or renewed, so a splitter that dies does not block the
 * directory for good. A splitter renews it as it goes, and stops (-ENOLCK)
 * if it lost it. */
typedef struct {
    rados_ioctx_t  io;
    const char    *oid0, *cookie;
    struct timeval dur;
    uint64_t       renewed_ms;
} rindex_lease_t;

static inline long rindex_split_lease(void)
{
    const char *e = getenv("H5RADOS_SPLIT_LEASE"); /* for tests */
    long        v = e ? atol(e) : 0;
    return v > 0 ? v : RIDX_SPLIT_LEASE;
}

static inline int rindex_lease_keep(rindex_lease_t *l)
{
    uint64_t now = rindex_now_ms();
    if (now - l->renewed_ms < (uint64_t)l->dur.tv_sec * 1000 / 3)
        return 0;
    if (rados_lock_exclusive(l->io, l->oid0, RIDX_SPLIT_LOCK, l->cookie, "h5rados split", &l->dur,
                             LIBRADOS_LOCK_FLAG_MUST_RENEW) < 0)
        return -ENOLCK;
    l->renewed_ms = now;
    return 0;
}


/* Steps 1 and 2 of a split from n to 2n fragments, 64 operations in flight:
 * create fragments n..2n-1 at count 2n, then set 2n on fragments 0..n-1,
 * fragment 0 first (it is what writers read). Both can be redone. They run
 * in one call, never in slices: a writer that has read 2n from fragment 0
 * but meets an old fragment still saying n retries until it says 2n. */
static inline int rindex_split_grow(rados_ioctx_t io, const char *dir, uint64_t n, rindex_lease_t *lease)
{
    unsigned char nb[8];
    rindex_le64(nb, 2 * n);
    char oid[RIDX_OIDLEN];
    int  r = 0;
    for (int step = 1; step <= 2 && r >= 0; step++) {
        if (step == 2) { /* fragment 0 alone, first */
            rindex_frag_oid(dir, 0, oid);
            if ((r = rados_setxattr(io, oid, RIDX_NFRAGS, (const char *)nb, 8)) < 0)
                break;
        }
        uint64_t from = step == 1 ? n : 1, to = step == 1 ? 2 * n : n;
        for (uint64_t a = from; a < to && r >= 0; a += 64) {
            if ((r = rindex_lease_keep(lease)) < 0)
                break;
            uint64_t           b = a + 64 < to ? a + 64 : to;
            rados_completion_t c[64];
            rados_write_op_t   op[64];
            uint64_t           k;
            for (k = a; k < b; k++) {
                rindex_frag_oid(dir, k, oid);
                op[k - a] = rados_create_write_op();
                if (step == 1) {
                    rados_write_op_create(op[k - a], LIBRADOS_CREATE_IDEMPOTENT, NULL);
                    rindex_new_frag(op[k - a], dir, nb);
                }
                else {
                    rados_write_op_assert_exists(op[k - a]);
                    rados_write_op_setxattr(op[k - a], RIDX_NFRAGS, (const char *)nb, 8);
                }
                rados_aio_create_completion2(NULL, NULL, &c[k - a]);
                int r2 = rados_aio_write_op_operate(op[k - a], io, c[k - a], oid, NULL, 0);
                if (r2 < 0) {
                    rados_aio_release(c[k - a]);
                    rados_release_write_op(op[k - a]);
                    r = r2;
                    break;
                }
            }
            for (uint64_t j = a; j < k; j++) {
                rados_aio_wait_for_complete(c[j - a]);
                int r2 = rados_aio_get_return_value(c[j - a]);
                if (r2 < 0 && r2 != -ENOENT && r >= 0) /* an old fragment that never existed */
                    r = r2;
                rados_aio_release(c[j - a]);
                rados_release_write_op(op[j - a]);
            }
        }
    }
    rindex_cache_set(rindex_cache_key(io, dir), 0);
    return r;
}

static inline int rindex_split_page(void)
{
    const char *e = getenv("H5RADOS_SPLIT_PAGE"); /* for tests: entries moved per page */
    int         v = e ? atoi(e) : 0;
    return v > 0 && v < 1000 ? v : 1000;
}

static inline int rindex_split_save_pos(rados_ioctx_t io, const char *oid0, uint64_t k, const char *after)
{
    size_t        len = strlen(after);
    unsigned char b[8 + RIDX_NAME_MAX];
    rindex_le64(b, k);
    memcpy(b + 8, after, len);
    return rados_setxattr(io, oid0, RIDX_SPLIT_POS, (const char *)b, 8 + len);
}

/* Double the directory's fragments, or carry on with a split that is
 * under way. Fragment 0 carries RIDX_SPLITTING (the old count) from before
 * the first change until the last, and RIDX_SPLIT_POS (how far the moves
 * got) once the new count is in place, so a split can stop after any page
 * (on purpose, or because its process died) and the next call picks it up
 * there. pages: the most pages (1000 entries) to move in this call; 0 for
 * no limit. Returns 1 if the split is done, 2 if it is unfinished (call
 * again), 0 if someone else is working on it (or the directory is at the
 * limit), -errno on error. */
static inline RIDX_UNUSED int rindex_split_dir(rados_ioctx_t io, const char *dir, long pages)
{
    char oid0[RIDX_OIDLEN], cookie[64];
    rindex_frag_oid(dir, 0, oid0);
    snprintf(cookie, sizeof cookie, "%ld-%p", (long)getpid(), (void *)&cookie);
    rindex_lease_t lease = {io, oid0, cookie, {rindex_split_lease(), 0}, rindex_now_ms()};
    int            r     = rados_lock_exclusive(io, oid0, RIDX_SPLIT_LOCK, cookie, "h5rados split", &lease.dur, 0);
    if (r == -EBUSY || r == -EEXIST)
        return 0;
    if (r < 0)
        return r;

    uint64_t      n = 0, m = 0, k0 = 0;
    unsigned char mb[8], pb[8 + RIDX_NAME_MAX];
    char          after[RIDX_NAME_MAX + 1] = "";
    int           have_pos = 0;
    if ((r = rindex_read_nfrags(io, dir, &n)) < 0 || n == 0)
        goto out;
    if (rados_getxattr(io, oid0, RIDX_SPLITTING, (char *)mb, sizeof mb) == 8)
        m = rindex_get_le64(mb);
    int plen = m ? rados_getxattr(io, oid0, RIDX_SPLIT_POS, (char *)pb, sizeof pb) : -ENODATA;
    if (m && plen >= 8 && n == 2 * m) { /* moving: resume where it stopped */
        k0 = rindex_get_le64(pb);
        memcpy(after, pb + 8, (size_t)plen - 8);
        after[plen - 8] = '\0';
        have_pos        = 1;
    }
    if (m && (n == m || n == 2 * m))
        n = m;
    else if (n * 2 > RIDX_MAX_FRAGS) {
        r = 0;
        goto out;
    }
    else {
        rindex_le64(mb, n);
        if ((r = rados_setxattr(io, oid0, RIDX_SPLITTING, (const char *)mb, 8)) < 0)
            goto out;
    }
    uint64_t n2 = n * 2;
    if (!have_pos) { /* steps 1 and 2, then record that moving can start */
        if ((r = rindex_split_grow(io, dir, n, &lease)) < 0 ||
            (r = rindex_split_save_pos(io, oid0, 0, "")) < 0)
            goto out;
    }

    /* 3: move what now hashes to fragment k+n: copy, then remove */
    long moved_pages = 0;
    int  done        = 1;
    int  page        = rindex_split_page();
    for (uint64_t k = k0; k < n && r >= 0; k++) {
        char from[RIDX_OIDLEN], to[RIDX_OIDLEN];
        if (k != k0)
            after[0] = '\0';
        rindex_frag_oid(dir, k, from);
        rindex_frag_oid(dir, k + n, to);
        for (;;) {
            if (pages > 0 && moved_pages >= pages) {
                done = 0;
                break;
            }
            if ((r = rindex_lease_keep(&lease)) < 0)
                break;
            rados_omap_iter_t it;
            int               rval = 0;
            unsigned char     more = 0;
            rados_read_op_t   rop  = rados_create_read_op();
            rados_read_op_omap_get_vals2(rop, after, "", (uint64_t)page, &it, &more, &rval);
            r = rados_read_op_operate(rop, io, from, 0);
            rados_release_read_op(rop);
            if (r == -ENOENT) {
                r = 0;
                break;
            }
            if (r < 0)
                break;
            char  *keys[1000], *vals[1000];
            size_t lens[1000];
            size_t nmove = 0;
            int    got   = 0;
            char  *key, *val;
            size_t klen, vlen;
            while (rados_omap_get_next2(it, &key, &val, &klen, &vlen) == 0 && key) {
                if ((r = rindex_set_after(after, key, klen)) < 0)
                    break;
                got++;
                if (rindex_fnv(key, klen) % n2 != k) {
                    keys[nmove] = strndup(key, klen);
                    vals[nmove] = malloc(vlen ? vlen : 1);
                    memcpy(vals[nmove], val, vlen);
                    lens[nmove] = vlen;
                    nmove++;
                }
            }
            rados_omap_get_end(it);
            if (nmove && r >= 0) {
                r = rindex_copy_absent(io, to, keys, vals, lens, nmove);
                if (r >= 0)
                    r = rindex_unghost(io, dir, to, keys, vals, lens, nmove);
                rados_write_op_t op;
                if (r >= 0) {
                    op = rados_create_write_op();
                    rados_write_op_omap_rm_keys(op, (const char *const *)keys, nmove);
                    r = rados_write_op_operate(op, io, from, NULL, 0);
                    rados_release_write_op(op);
                }
            }
            for (size_t i = 0; i < nmove; i++) {
                free(keys[i]);
                free(vals[i]);
            }
            moved_pages++;
            if (r >= 0 && got) /* where to pick up: after this page */
                r = more ? rindex_split_save_pos(io, oid0, k, after) : rindex_split_save_pos(io, oid0, k + 1, "");
            if (getenv("H5RADOS_TEST_SPLIT_CRASH")) /* tests: die mid-split, lock held */
                _exit(99);
            if (r < 0 || !more || !got)
                break;
        }
        if (!done)
            break;
    }
    if (r >= 0 && done) {
        rados_rmxattr(io, oid0, RIDX_SPLIT_POS);
        r = rados_rmxattr(io, oid0, RIDX_SPLITTING);
        if (r >= 0)
            r = 1;
    }
    else if (r >= 0)
        r = 2;
out:
    rados_unlock(io, oid0, RIDX_SPLIT_LOCK, cookie);
    return r;
}

/* The drivers' sampled check, on the update of a file name: carry on with
 * an unfinished split of its directory a slice at a time (RIDX_SLICE_PAGES
 * pages), or start one if the fragment name lands in is over limit (doing
 * only the first slice). Bounded work either way, so an application never
 * waits for a whole split. Returns 2 while a split remains unfinished (the
 * caller then samples more often), 0 or 1 otherwise, -errno on error. */
static inline RIDX_UNUSED int rindex_maybe_split(rados_ioctx_t io, const char *name, long limit)
{
    if (!rindex_name_ok(name))
        return -ENAMETOOLONG;
    char        dir[RIDX_NAME_MAX + 1];
    const char *base = rindex_split(name, dir, sizeof dir);
    uint64_t    n    = 0;
    int         r    = rindex_read_nfrags(io, dir, &n);
    if (r < 0 || n == 0)
        return r;
    if (!rindex_split_pending(io, dir)) {
        char oid[RIDX_OIDLEN];
        rindex_frag_oid(dir, rindex_frag_of(base, n), oid);
        if (rindex_count_keys(io, oid, limit) <= limit)
            return 0;
    }
    r = rindex_split_dir(io, dir, RIDX_SLICE_PAGES);
    if (r == 0 && rindex_split_pending(io, dir))
        return 2; /* someone else is on it: keep checking */
    return r;
}

/* How many updates until the next rindex_maybe_split, given its last result. */
static inline RIDX_UNUSED long rindex_split_sample(int last)
{
    const char *e = getenv("H5RADOS_SPLIT_SAMPLE"); /* for tests */
    long        v = e ? atol(e) : 0;
    if (last == 2)
        return v > 0 && v < RIDX_SAMPLE_SPLITTING ? v : RIDX_SAMPLE_SPLITTING;
    return v > 0 ? v : RIDX_SAMPLE;
}

static inline RIDX_UNUSED long rindex_split_limit(void)
{
    const char *e = getenv("H5RADOS_SPLIT_KEYS"); /* for tests */
    long        v = e ? atol(e) : 0;
    return v > 0 ? v : RIDX_SPLIT_KEYS;
}

/* A process's split sampling (one per process): every RIDX_SAMPLE updates
 * it checks the updated file's directory; while a split it started or met
 * is unfinished, every RIDX_SAMPLE_SPLITTING updates it moves the next slice
 * of that split (whatever file the update was for). */
typedef struct {
    pthread_mutex_t mu;
    long            left;
    int             pending;
    const void     *io;
    char            dir[RIDX_NAME_MAX + 1];
} rindex_sampler_t;
#define RINDEX_SAMPLER_INIT {PTHREAD_MUTEX_INITIALIZER, -1, 0, NULL, ""}

/* Call on each index update of name. Returns what the split work returned
 * when some ran (< 0: an error to report), else 0. */
static inline RIDX_UNUSED int rindex_sample(rindex_sampler_t *s, rados_ioctx_t io, const char *name)
{
    char dir[RIDX_NAME_MAX + 1];
    int  cont = 0;
    pthread_mutex_lock(&s->mu);
    if (s->left < 0)
        s->left = rindex_split_sample(0);
    int due = --s->left <= 0;
    if (due) {
        s->left = 1 << 30; /* until this check is done (another thread may update meanwhile) */
        if (s->pending && s->io == (const void *)io) {
            memcpy(dir, s->dir, sizeof dir);
            cont = 1;
        }
    }
    pthread_mutex_unlock(&s->mu);
    if (!due)
        return 0;
    int r;
    if (cont) {
        r = rindex_split_dir(io, dir, RIDX_SLICE_PAGES);
        if (r == 0 && rindex_split_pending(io, dir))
            r = 2;
    }
    else {
        if (!rindex_name_ok(name) || !rindex_split(name, dir, sizeof dir))
            dir[0] = '\0';
        r = rindex_maybe_split(io, name, rindex_split_limit());
    }
    pthread_mutex_lock(&s->mu);
    s->left    = rindex_split_sample(r);
    s->pending = r == 2;
    s->io      = io;
    memcpy(s->dir, dir, sizeof dir);
    pthread_mutex_unlock(&s->mu);
    return r;
}


#endif
