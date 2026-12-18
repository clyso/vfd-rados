/*
 * h5rados: list and manage files stored by h5fd-rados (and the GDAL
 * /vsirados/ prototype, which uses the same layout) in a RADOS pool.
 *
 * Copyright (c) 2026 Clyso Technologies Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 *   h5rados [-c ceph.conf] [-i id] [-p pool] [-N namespace] COMMAND ...
 *
 *   ls [-l] [-R] [PREFIX]   list files; "dir/" levels fold unless -R
 *   stat NAME...            size, stripe unit, stripes, lockers, index entry
 *   get NAME LOCALFILE      copy out to a local file (then any tool opens it)
 *   put LOCALFILE NAME      copy a local file in  [-s stripe_unit] [-f]
 *   rm [-f] NAME...         remove (refuses a locked file without -f)
 *   reindex                 rebuild the index from a scan of the namespace
 *   reshard [-t KEYS]       split directories whose fragments hold over KEYS
 *   check                   verify the index against the files and its layout
 *   mkdir [-f FRAGS] DIR    make DIR with FRAGS index fragments, for many writers
 *
 * Pool, namespace, conf and id default as in the driver: $H5FD_RADOS_POOL
 * (else "hdf5"), $H5FD_RADOS_NAMESPACE, $CEPH_CONF, $H5FD_RADOS_ID. A NAME
 * may be "rados://pool/name"; leading slashes are dropped, as in the driver.
 */
#include "rados_index.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define XATTR_SIZE   "h5.size"
#define XATTR_SU     "h5.su"
#define LOCK_NAME    "hdf5"
#define DEFAULT_SU   ((uint64_t)4 << 20)
#define STRIPE0_SFX  ".0000000000000000"
#define INFLIGHT     16
#ifndef H5FD_RADOS_VERSION
#define H5FD_RADOS_VERSION "unknown"
#endif

static rados_t       cluster;
static rados_ioctx_t io;
static char          pool[256], nspace[256];

static void die(const char *what, int r)
{
    fprintf(stderr, "h5rados: %s: %s\n", what, strerror(-r));
    exit(1);
}

static const char *norm(const char *name)
{
    if (!strncmp(name, "rados://", 8)) {
        const char *p = name + 8, *slash = strchr(p, '/');
        if (slash && slash != p) {
            fprintf(stderr, "h5rados: give the pool with -p, not in %s\n", name);
            exit(2);
        }
        name = p;
    }
    while (*name == '/')
        name++;
    return name;
}

static void stripe_oid(char *buf, size_t n, const char *name, uint64_t i)
{
    snprintf(buf, n, "%s.%016" PRIx64, name, i);
}

static int get_u64(const char *oid, const char *key, uint64_t *v)
{
    unsigned char b[8];
    int           r = rados_getxattr(io, oid, key, (char *)b, sizeof b);
    if (r < 0)
        return r;
    if (r != 8)
        return -EINVAL;
    *v = rindex_get_le64(b);
    return 0;
}

static int set_u64(const char *oid, const char *key, uint64_t v)
{
    unsigned char b[8];
    rindex_le64(b, v);
    return rados_setxattr(io, oid, key, (const char *)b, 8);
}

/* A file's truth: stripe 0's xattrs. */
static int file_meta(const char *name, uint64_t *size, uint64_t *su)
{
    char oid[1024];
    stripe_oid(oid, sizeof oid, name, 0);
    int r = get_u64(oid, XATTR_SIZE, size);
    if (r < 0)
        return r == -ENODATA ? -EINVAL : r;
    if (get_u64(oid, XATTR_SU, su) < 0 || *su == 0)
        *su = DEFAULT_SU;
    return 0;
}

static void human(char *buf, size_t n, uint64_t v)
{
    const char *u[] = {"B", "K", "M", "G", "T", "P"};
    double      d   = (double)v;
    int         i   = 0;
    while (d >= 1024 && i < 5) {
        d /= 1024;
        i++;
    }
    if (i == 0)
        snprintf(buf, n, "%" PRIu64 "B", v);
    else
        snprintf(buf, n, "%.1f%s", d, u[i]);
}

static void fmt_time(char *buf, size_t n, uint64_t ms)
{
    time_t    t = (time_t)(ms / 1000);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(buf, n, "%Y-%m-%d %H:%M", &tm);
}

/* ---------------------------------------------------------------- ls */

/* One fragment of a directory, read a page at a time. */
typedef struct {
    char           oid[RIDX_OIDLEN];
    char           after[1024];
    char         **keys;
    unsigned char *vals; /* RIDX_VAL_LEN each */
    int            n, pos, done;
} frag_rd_t;

static void fr_free(frag_rd_t *f)
{
    for (int i = 0; i < f->n; i++)
        free(f->keys[i]);
    free(f->keys);
    free(f->vals);
    f->keys = NULL;
    f->vals = NULL;
    f->n = f->pos = 0;
}

/* Make f->pos < f->n unless the fragment is exhausted. */
static int fr_fill(frag_rd_t *f)
{
    if (f->pos < f->n || f->done)
        return 0;
    fr_free(f);
    rados_omap_iter_t it;
    int               rval = 0;
    unsigned char     more = 0;
    rados_read_op_t   op   = rados_create_read_op();
    rados_read_op_omap_get_vals2(op, f->after, "", 1000, &it, &more, &rval);
    int r = rados_read_op_operate(op, io, f->oid, 0);
    rados_release_read_op(op);
    if (r == -ENOENT) {
        f->done = 1;
        return 0;
    }
    if (r < 0)
        return r;
    f->keys = malloc(1000 * sizeof *f->keys);
    f->vals = calloc(1000, RIDX_VAL_LEN);
    char  *key, *val;
    size_t klen, vlen;
    while (f->n < 1000 && rados_omap_get_next2(it, &key, &val, &klen, &vlen) == 0 && key) {
        f->keys[f->n] = strndup(key, klen);
        memcpy(f->vals + (size_t)f->n * RIDX_VAL_LEN, val, vlen < RIDX_VAL_LEN ? vlen : RIDX_VAL_LEN);
        snprintf(f->after, sizeof f->after, "%s", f->keys[f->n]);
        f->n++;
    }
    rados_omap_get_end(it);
    if (!more || f->n == 0)
        f->done = 1;
    return 0;
}

typedef int (*visit_fn)(const char *path, const unsigned char *val, void *ctx);

/* Visit the entries of directory dir in name order: a streaming merge of its
 * fragments, a page of each in memory at a time. Duplicates (an entry being
 * moved by a split) are visited once. -ENOENT if dir has no index. */
static int walk_dir(const char *dir, visit_fn fn, void *ctx)
{
    uint64_t n = 0;
    int      r = rindex_read_nfrags(io, dir, &n);
    if (r < 0)
        return r;
    if (n == 0)
        return -ENOENT;
    frag_rd_t *fr = calloc(n, sizeof *fr);
    for (uint64_t k = 0; k < n; k++)
        rindex_frag_oid(dir, k, fr[k].oid);
    for (;;) {
        int best = -1;
        for (uint64_t k = 0; k < n; k++) {
            if ((r = fr_fill(&fr[k])) < 0)
                goto out;
            if (fr[k].pos < fr[k].n &&
                (best < 0 || strcmp(fr[k].keys[fr[k].pos], fr[best].keys[fr[best].pos]) < 0))
                best = (int)k;
        }
        if (best < 0)
            break;
        char path[2048];
        char *key = fr[best].keys[fr[best].pos];
        snprintf(path, sizeof path, "%s%s%s", dir, dir[0] ? "/" : "", key);
        unsigned char val[RIDX_VAL_LEN];
        memcpy(val, fr[best].vals + (size_t)fr[best].pos * RIDX_VAL_LEN, RIDX_VAL_LEN);
        /* skip this key in every fragment (a split may hold it twice) */
        char *dup = strdup(key);
        for (uint64_t k = 0; k < n; k++)
            if (fr[k].pos < fr[k].n && !strcmp(fr[k].keys[fr[k].pos], dup))
                fr[k].pos++;
        free(dup);
        if ((r = fn(path, val, ctx)) < 0)
            goto out;
    }
    r = 0;
out:
    for (uint64_t k = 0; k < n; k++)
        fr_free(&fr[k]);
    free(fr);
    return r;
}

typedef struct {
    int  lng, rec;
    long nfiles, ndirs;
} ls_ctx_t;

static void print_entry(const char *path, const unsigned char *val, int lng)
{
    if (val[0] == 'd') {
        if (lng)
            printf("%10s  %16s  %-9s %s/\n", "-", "", "", path);
        else
            printf("%s/\n", path);
        return;
    }
    if (lng) {
        char h[32], t[32], su[32];
        human(h, sizeof h, rindex_get_le64(val + 1));
        human(su, sizeof su, rindex_get_le64(val + 9));
        fmt_time(t, sizeof t, rindex_get_le64(val + 17));
        printf("%10s  %s  su=%-5s %s\n", h, t, su, path);
    }
    else
        printf("%s\n", path);
}

static int ls_visit(const char *path, const unsigned char *val, void *_c)
{
    ls_ctx_t *c = _c;
    print_entry(path, val, c->lng);
    if (val[0] == 'd') {
        c->ndirs++;
        if (c->rec) {
            int r = walk_dir(path, ls_visit, c);
            if (r < 0 && r != -ENOENT)
                return r;
        }
    }
    else
        c->nfiles++;
    return 0;
}

static int cmd_ls(int argc, char **argv)
{
    ls_ctx_t c = {0, 0, 0, 0};
    int      opt;
    optind   = 1;
    while ((opt = getopt(argc, argv, "lR")) != -1) {
        if (opt == 'l')
            c.lng = 1;
        else if (opt == 'R')
            c.rec = 1;
        else
            return 2;
    }
    char path[1024];
    snprintf(path, sizeof path, "%s", optind < argc ? norm(argv[optind]) : "");
    while (path[0] && path[strlen(path) - 1] == '/')
        path[strlen(path) - 1] = '\0';

    /* a file? */
    uint64_t size, su;
    if (path[0] && file_meta(path, &size, &su) == 0) {
        unsigned char v[RIDX_VAL_LEN];
        rindex_val(v, 'f', size, su, 0);
        print_entry(path, v, 0);
        if (c.lng)
            fprintf(stderr, "(use 'h5rados stat %s' for details)\n", path);
        return 0;
    }
    int r = walk_dir(path, ls_visit, &c);
    fflush(stdout);
    if (r == -ENOENT) {
        if (path[0])
            fprintf(stderr, "h5rados: %s: no such file or directory\n", path);
        else
            fprintf(stderr, "h5rados: no index in pool %s%s%s; run 'h5rados reindex'\n", pool,
                    nspace[0] ? " namespace " : "", nspace);
        return 1;
    }
    if (r < 0)
        die("reading the index", r);
    if (c.lng)
        fprintf(stderr, "%ld file(s), %ld dir(s)\n", c.nfiles, c.ndirs);
    return 0;
}

/* An entry's index value; during a split it may still be in the old fragment. */
static int index_lookup(const char *name, unsigned char *out)
{
    char        dir[1024];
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

/* -------------------------------------------------------------- stat */

static int cmd_stat(int argc, char **argv)
{
    int ret = 0;
    for (int a = 1; a < argc; a++) {
        const char *name = norm(argv[a]);
        uint64_t    size, su;
        int         r = file_meta(name, &size, &su);
        if (r < 0) {
            fprintf(stderr, "h5rados: %s: %s\n", name, r == -EINVAL ? "not an h5fd-rados file" : strerror(-r));
            ret = 1;
            continue;
        }
        uint64_t nstr = (size + su - 1) / su, present = 0, bytes = 0;
        char     oid[1024];
        for (uint64_t i = 0; i < nstr; i++) {
            uint64_t psize;
            time_t   pm;
            stripe_oid(oid, sizeof oid, name, i);
            if (rados_stat(io, oid, &psize, &pm) == 0) {
                present++;
                bytes += psize;
            }
        }
        char h[32], hs[32];
        human(h, sizeof h, size);
        human(hs, sizeof hs, su);
        printf("%s\n  size %" PRIu64 " (%s), stripe unit %s, stripes %" PRIu64 " (%" PRIu64
               " stored, %" PRIu64 " bytes; holes read as zeros)\n",
               name, size, h, hs, nstr, present, bytes);

        /* lockers */
        char   tag[256], clients[4096], cookies[4096], addrs[4096];
        size_t tl = sizeof tag, cl = sizeof clients, kl = sizeof cookies, al = sizeof addrs;
        int    excl = 0;
        stripe_oid(oid, sizeof oid, name, 0);
        ssize_t n = rados_list_lockers(io, oid, LOCK_NAME, &excl, tag, &tl, clients, &cl, cookies, &kl, addrs, &al);
        if (n > 0) {
            printf("  locked (%s) by", excl ? "exclusive: a writer" : "shared: readers");
            const char *c = clients, *ad = addrs;
            for (ssize_t i = 0; i < n; i++) {
                printf(" %s@%s", c, ad);
                c += strlen(c) + 1;
                ad += strlen(ad) + 1;
            }
            printf("\n");
        }
        else
            printf("  not locked\n");

        /* index entry */
        unsigned char v[RIDX_VAL_LEN];
        char          dir[1024];
        rindex_split(name, dir, sizeof dir);
        uint64_t nf = 0;
        rindex_read_nfrags(io, dir, &nf);
        if (index_lookup(name, v) == 0) {
            uint64_t isz = rindex_get_le64(v + 1);
            char     t[32];
            fmt_time(t, sizeof t, rindex_get_le64(v + 17));
            printf("  index: size %" PRIu64 ", modified %s (directory in %" PRIu64 " fragment%s)%s\n", isz, t,
                   nf, nf == 1 ? "" : "s", isz == size ? "" : "  STALE: run 'h5rados reindex'");
        }
        else
            printf("  index: no entry (run 'h5rados reindex')\n");
    }
    return ret;
}

/* ------------------------------------------------------- get and put */

typedef struct {
    rados_completion_t c;
    char              *buf;
    uint64_t           off, len;
    int                busy;
} slot_t;

static int wait_slot(slot_t *s, int fd, int is_get)
{
    rados_aio_wait_for_complete(s->c);
    int r = rados_aio_get_return_value(s->c);
    rados_aio_release(s->c);
    s->busy = 0;
    if (is_get) {
        if (r == -ENOENT)
            r = 0; /* a hole */
        if (r < 0)
            return r;
        if ((uint64_t)r < s->len)
            memset(s->buf + r, 0, s->len - (uint64_t)r);
        if (pwrite(fd, s->buf, s->len, (off_t)s->off) != (ssize_t)s->len)
            return -errno;
    }
    return r < 0 ? r : 0;
}

static int cmd_get(int argc, char **argv)
{
    if (argc != 3)
        return 2;
    const char *name = norm(argv[1]);
    uint64_t    size, su;
    int         r = file_meta(name, &size, &su);
    if (r < 0)
        die(name, r == -EINVAL ? -EBADF : r);
    int fd = open(argv[2], O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        die(argv[2], -errno);
    if (ftruncate(fd, (off_t)size) < 0)
        die(argv[2], -errno);
    slot_t s[INFLIGHT] = {0};
    char   oid[1024];
    uint64_t nstr = (size + su - 1) / su;
    for (uint64_t i = 0; i < nstr; i++) {
        slot_t *sl = &s[i % INFLIGHT];
        if (sl->busy && (r = wait_slot(sl, fd, 1)) < 0)
            die("reading", r);
        if (!sl->buf)
            sl->buf = malloc(su);
        sl->off = i * su;
        sl->len = size - sl->off < su ? size - sl->off : su;
        stripe_oid(oid, sizeof oid, name, i);
        rados_aio_create_completion2(NULL, NULL, &sl->c);
        if ((r = rados_aio_read(io, oid, sl->c, sl->buf, sl->len, 0)) < 0)
            die("reading", r);
        sl->busy = 1;
    }
    for (int i = 0; i < INFLIGHT; i++) {
        if (s[i].busy && (r = wait_slot(&s[i], fd, 1)) < 0)
            die("reading", r);
        free(s[i].buf);
    }
    if (close(fd) < 0)
        die(argv[2], -errno);
    char h[32];
    human(h, sizeof h, size);
    fprintf(stderr, "%s -> %s (%s)\n", name, argv[2], h);
    return 0;
}

static int remove_file(const char *name, int force);

static int cmd_put(int argc, char **argv)
{
    int      force = 0, opt;
    uint64_t su    = DEFAULT_SU;
    optind         = 1;
    while ((opt = getopt(argc, argv, "fs:")) != -1) {
        if (opt == 'f')
            force = 1;
        else if (opt == 's') {
            char *e;
            su = strtoull(optarg, &e, 10);
            if (*e == 'k' || *e == 'K')
                su <<= 10;
            else if (*e == 'm' || *e == 'M')
                su <<= 20;
        }
        else
            return 2;
    }
    if (argc - optind != 2 || su == 0)
        return 2;
    const char *local = argv[optind], *name = norm(argv[optind + 1]);
    uint64_t    osize, osu;
    if (file_meta(name, &osize, &osu) == 0) {
        if (!force) {
            fprintf(stderr, "h5rados: %s exists (use -f to replace it)\n", name);
            return 1;
        }
        if (remove_file(name, 0) < 0)
            return 1;
    }
    int fd = open(local, O_RDONLY);
    if (fd < 0)
        die(local, -errno);
    struct stat st;
    fstat(fd, &st);
    uint64_t size = (uint64_t)st.st_size;

    /* stripe 0 first, with size 0: a half-done upload never looks complete */
    char oid[1024];
    stripe_oid(oid, sizeof oid, name, 0);
    unsigned char    z[8], b[8];
    rados_write_op_t op = rados_create_write_op();
    rindex_le64(z, 0);
    rindex_le64(b, su);
    rados_write_op_create(op, LIBRADOS_CREATE_IDEMPOTENT, NULL);
    rados_write_op_truncate(op, 0);
    rados_write_op_setxattr(op, XATTR_SIZE, (const char *)z, 8);
    rados_write_op_setxattr(op, XATTR_SU, (const char *)b, 8);
    int r = rados_write_op_operate(op, io, oid, NULL, 0);
    rados_release_write_op(op);
    if (r < 0)
        die("creating stripe 0", r);

    slot_t   s[INFLIGHT] = {0};
    uint64_t nstr        = (size + su - 1) / su;
    for (uint64_t i = 0; i < nstr; i++) {
        slot_t *sl = &s[i % INFLIGHT];
        if (sl->busy && (r = wait_slot(sl, -1, 0)) < 0)
            die("writing", r);
        if (!sl->buf)
            sl->buf = malloc(su);
        sl->off = i * su;
        sl->len = size - sl->off < su ? size - sl->off : su;
        if (pread(fd, sl->buf, sl->len, (off_t)sl->off) != (ssize_t)sl->len)
            die(local, -EIO);
        stripe_oid(oid, sizeof oid, name, i);
        rados_aio_create_completion2(NULL, NULL, &sl->c);
        if ((r = rados_aio_write(io, oid, sl->c, sl->buf, sl->len, 0)) < 0)
            die("writing", r);
        sl->busy = 1;
    }
    for (int i = 0; i < INFLIGHT; i++) {
        if (s[i].busy && (r = wait_slot(&s[i], -1, 0)) < 0)
            die("writing", r);
        free(s[i].buf);
    }
    close(fd);
    stripe_oid(oid, sizeof oid, name, 0);
    if ((r = set_u64(oid, XATTR_SIZE, size)) < 0)
        die("recording the size", r);
    if ((r = rindex_put(io, name, size, su, rindex_now_ms())) < 0)
        fprintf(stderr, "h5rados: warning: index not updated: %s\n", strerror(-r));
    char h[32];
    human(h, sizeof h, size);
    fprintf(stderr, "%s -> %s (%s)\n", local, name, h);
    return 0;
}

/* ---------------------------------------------------------------- rm */

static int remove_file(const char *name, int force)
{
    uint64_t size, su;
    int      r = file_meta(name, &size, &su);
    if (r < 0) {
        fprintf(stderr, "h5rados: %s: %s\n", name, r == -EINVAL ? "not an h5fd-rados file" : strerror(-r));
        return -1;
    }
    char oid[1024];
    stripe_oid(oid, sizeof oid, name, 0);
    if (!force) {
        char   tag[256], c[1024], k[1024], ad[1024];
        size_t tl = sizeof tag, cl = sizeof c, kl = sizeof k, al = sizeof ad;
        int    excl = 0;
        if (rados_list_lockers(io, oid, LOCK_NAME, &excl, tag, &tl, c, &cl, k, &kl, ad, &al) > 0) {
            fprintf(stderr, "h5rados: %s is open (locked by %s); use -f to remove it anyway\n", name, c);
            return -1;
        }
    }
    uint64_t nstr = (size + su - 1) / su;
    for (uint64_t i = nstr; i-- > 1;) {
        stripe_oid(oid, sizeof oid, name, i);
        r = rados_remove(io, oid);
        if (r < 0 && r != -ENOENT) {
            fprintf(stderr, "h5rados: removing %s: %s\n", oid, strerror(-r));
            return -1;
        }
    }
    stripe_oid(oid, sizeof oid, name, 0);
    if ((r = rados_remove(io, oid)) < 0 && r != -ENOENT) {
        fprintf(stderr, "h5rados: removing %s: %s\n", oid, strerror(-r));
        return -1;
    }
    if ((r = rindex_del(io, name)) < 0)
        fprintf(stderr, "h5rados: warning: index not updated: %s\n", strerror(-r));
    return 0;
}

static int cmd_rm(int argc, char **argv)
{
    int force = 0, opt, ret = 0;
    optind    = 1;
    while ((opt = getopt(argc, argv, "f")) != -1) {
        if (opt == 'f')
            force = 1;
        else
            return 2;
    }
    for (int a = optind; a < argc; a++)
        if (remove_file(norm(argv[a]), force) < 0)
            ret = 1;
    return ret;
}

/* --------------------------------------------------- reindex, reshard */

typedef struct {
    long limit, dirs, splits;
} rs_ctx_t;

/* Split dir until no fragment is over the limit, then its subdirectories. */
static int reshard_visit(const char *path, const unsigned char *val, void *_c);

static int reshard_dir(const char *dir, rs_ctx_t *c)
{
    c->dirs++;
    for (int rounds = 0; rounds < 20; rounds++) {
        uint64_t n = 0;
        int      r = rindex_read_nfrags(io, dir, &n);
        if (r < 0 || n == 0)
            return r;
        int over = 0;
        for (uint64_t k = 0; k < n && !over; k++) {
            char oid[RIDX_OIDLEN];
            rindex_frag_oid(dir, k, oid);
            over = rindex_count_keys(io, oid, c->limit) > c->limit;
        }
        if (!over)
            break;
        if ((r = rindex_split_dir(io, dir)) < 0)
            return r;
        if (r == 0)
            break; /* someone else is splitting it, or at the limit */
        c->splits++;
        fprintf(stderr, "split %s%s to %" PRIu64 " fragments\n", dir[0] ? dir : "(top)", dir[0] ? "/" : "", n * 2);
    }
    int r = walk_dir(dir, reshard_visit, c);
    return r == -ENOENT ? 0 : r;
}

static int reshard_visit(const char *path, const unsigned char *val, void *_c)
{
    return val[0] == 'd' ? reshard_dir(path, _c) : 0;
}

static int cmd_reshard(int argc, char **argv)
{
    rs_ctx_t c = {rindex_split_limit(), 0, 0};
    int      opt;
    optind   = 1;
    while ((opt = getopt(argc, argv, "t:")) != -1) {
        if (opt == 't')
            c.limit = atol(optarg);
        else
            return 2;
    }
    int r = reshard_dir("", &c);
    if (r < 0)
        die("resharding", r);
    fprintf(stderr, "%ld directories checked, %ld split(s) (limit %ld keys a fragment)\n", c.dirs, c.splits,
            c.limit);
    return 0;
}

/* mkdir: make a directory with at least FRAGS index fragments up front, for a
 * directory many writers will fill at once (like presizing an RGW bucket). */
static int cmd_mkdir(int argc, char **argv)
{
    long frags = 1;
    int  opt;
    optind = 1;
    while ((opt = getopt(argc, argv, "f:")) != -1) {
        if (opt == 'f')
            frags = atol(optarg);
        else
            return 2;
    }
    if (optind >= argc || frags < 1 || frags > RIDX_MAX_FRAGS || (frags & (frags - 1))) {
        fprintf(stderr, "usage: h5rados mkdir [-f FRAGS (a power of two)] DIR...\n");
        return 2;
    }
    for (; optind < argc; optind++) {
        char dir[1024];
        snprintf(dir, sizeof dir, "%s", norm(argv[optind]));
        while (dir[0] && dir[strlen(dir) - 1] == '/')
            dir[strlen(dir) - 1] = '\0';
        if (!dir[0]) {
            fprintf(stderr, "h5rados: mkdir needs a directory name\n");
            return 2;
        }
        int r = rindex_ensure_dirs(io, dir);
        if (r < 0)
            die("adding the directory to its parent", r);
        uint64_t n = 0;
        if ((r = rindex_read_nfrags(io, dir, &n)) < 0)
            die("reading the directory", r);
        if (n == 0) { /* fragment 0, empty (unless a writer beat us to it) */
            char          oid[RIDX_OIDLEN];
            unsigned char nb[8];
            rindex_frag_oid(dir, 0, oid);
            rindex_le64(nb, 1);
            rados_write_op_t op = rados_create_write_op();
            rados_write_op_create(op, LIBRADOS_CREATE_EXCLUSIVE, NULL);
            rados_write_op_setxattr(op, RIDX_NFRAGS, (const char *)nb, 8);
            rados_write_op_setxattr(op, RIDX_PATH, dir, strlen(dir));
            r = rados_write_op_operate(op, io, oid, NULL, 0);
            rados_release_write_op(op);
            if (r < 0 && r != -EEXIST)
                die("creating the directory", r);
            n = 1;
        }
        for (int tries = 0; (long)n < frags && tries < 100; tries++) {
            if ((r = rindex_split_dir(io, dir)) < 0)
                die("splitting the directory", r);
            if (r == 0)
                usleep(100000); /* someone else is splitting it */
            if ((r = rindex_read_nfrags(io, dir, &n)) < 0)
                die("reading the directory", r);
        }
        printf("%s/: %" PRIu64 " fragment%s\n", dir, n, n == 1 ? "" : "s");
    }
    return 0;
}

static int is_index_oid(const char *oid)
{
    return !strncmp(oid, RIDX_PREFIX, strlen(RIDX_PREFIX)) || !strncmp(oid, "h5rados.index", 13);
}

/* check: the index agrees with the files, and with its own layout */
typedef struct {
    long files, dirs, misplaced, dups, ghosts, stale, frags;
} ck_ctx_t;

static int check_dir(const char *dir, ck_ctx_t *c)
{
    uint64_t n = 0;
    int      r = rindex_read_nfrags(io, dir, &n);
    if (r < 0)
        return r;
    if (n == 0)
        return 0;
    c->frags += (long)n;
    for (uint64_t k = 0; k < n; k++) {
        frag_rd_t f;
        memset(&f, 0, sizeof f);
        rindex_frag_oid(dir, k, f.oid);
        for (;;) {
            if ((r = fr_fill(&f)) < 0)
                return r;
            if (f.pos >= f.n)
                break;
            const char          *key = f.keys[f.pos];
            const unsigned char *v   = f.vals + (size_t)f.pos * RIDX_VAL_LEN;
            f.pos++;
            if (rindex_frag_of(key, n) != k) {
                c->misplaced++;
                fprintf(stderr, "misplaced: %s/%s in fragment %" PRIu64 " of %" PRIu64 "\n", dir, key, k, n);
                continue;
            }
            char path[2048];
            snprintf(path, sizeof path, "%s%s%s", dir, dir[0] ? "/" : "", key);
            if (v[0] == 'd') {
                c->dirs++;
                if ((r = check_dir(path, c)) < 0)
                    return r;
                continue;
            }
            c->files++;
            uint64_t size, su;
            if (file_meta(path, &size, &su) < 0) {
                c->ghosts++;
                fprintf(stderr, "ghost (indexed, no file): %s\n", path);
            }
            else if (size != rindex_get_le64(v + 1)) {
                c->stale++;
                fprintf(stderr, "stale size: %s index %" PRIu64 " file %" PRIu64 "\n", path,
                        rindex_get_le64(v + 1), size);
            }
        }
        fr_free(&f);
    }
    return 0;
}

static int cmd_check(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    ck_ctx_t c;
    memset(&c, 0, sizeof c);
    int r = check_dir("", &c);
    if (r < 0)
        die("checking", r);
    /* files in the pool: the truth */
    rados_list_ctx_t lc;
    const char      *entry, *key, *ns;
    long             inpool = 0;
    size_t           sfx    = strlen(STRIPE0_SFX);
    if ((r = rados_nobjects_list_open(io, &lc)) < 0)
        die("listing the pool", r);
    while (rados_nobjects_list_next(lc, &entry, &key, &ns) == 0) {
        size_t len = strlen(entry);
        if (len > sfx && !strcmp(entry + len - sfx, STRIPE0_SFX) && !is_index_oid(entry))
            inpool++;
    }
    rados_nobjects_list_close(lc);
    /* duplicates: an entry in two fragments is misplaced in one of them */
    c.dups = c.misplaced;
    long missing = inpool - (c.files - c.ghosts);
    printf("%ld files in the pool; index: %ld files, %ld dirs, %ld fragments; misplaced %ld, ghosts %ld, "
           "stale %ld, unindexed %ld\n",
           inpool, c.files, c.dirs, c.frags, c.misplaced, c.ghosts, c.stale, missing);
    return c.misplaced || c.ghosts || c.stale || missing ? 1 : 0;
}


static int cmd_reindex(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    const char *entry, *key, *ns;
    rados_list_ctx_t lc;
    long        nobj = 0, nfiles = 0, bad = 0, removed = 0;
    size_t      sfx  = strlen(STRIPE0_SFX);
    int         r;

    /* pass 1: drop the old index (and the pre-directory formats) */
    if ((r = rados_nobjects_list_open(io, &lc)) < 0)
        die("listing the pool", r);
    while (rados_nobjects_list_next(lc, &entry, &key, &ns) == 0)
        if (is_index_oid(entry)) {
            if ((r = rados_remove(io, entry)) < 0 && r != -ENOENT)
                die("removing the old index", r);
            removed++;
        }
    rados_nobjects_list_close(lc);

    /* pass 2: one entry per file, from stripe 0 (the truth) */
    if ((r = rados_nobjects_list_open(io, &lc)) < 0)
        die("listing the pool", r);
    while (rados_nobjects_list_next(lc, &entry, &key, &ns) == 0) {
        nobj++;
        size_t len = strlen(entry);
        if (len <= sfx || strcmp(entry + len - sfx, STRIPE0_SFX))
            continue;
        char name[1024];
        snprintf(name, sizeof name, "%.*s", (int)(len - sfx), entry);
        uint64_t size, su;
        if (file_meta(name, &size, &su) < 0) {
            bad++;
            continue;
        }
        uint64_t psize;
        time_t   mtime = 0;
        rados_stat(io, entry, &psize, &mtime);
        if ((r = rindex_put(io, name, size, su, (uint64_t)mtime * 1000)) < 0)
            die("writing the index", r);
        nfiles++;
    }
    rados_nobjects_list_close(lc);
    fprintf(stderr, "removed %ld old index object(s); scanned %ld objects: %ld file(s) indexed\n", removed, nobj,
            nfiles);
    if (bad)
        fprintf(stderr, "%ld stripe-0 object(s) without h5.size skipped\n", bad);
    /* big directories went in as one fragment: split them now */
    rs_ctx_t c = {rindex_split_limit(), 0, 0};
    if ((r = reshard_dir("", &c)) < 0)
        die("resharding", r);
    if (c.splits)
        fprintf(stderr, "%ld split(s)\n", c.splits);
    return 0;
}

/* --------------------------------------------------------------- main */

static void usage(void)
{
    fprintf(stderr,
            "usage: h5rados [-c ceph.conf] [-i id] [-p pool] [-N namespace] COMMAND ...\n"
            "  ls [-l] [-R] [PREFIX]   list files (directory levels fold unless -R)\n"
            "  stat NAME...            size, stripes, lockers, index entry\n"
            "  get NAME LOCALFILE      copy out to a local file\n"
            "  put [-f] [-s SU] LOCALFILE NAME   copy a local file in\n"
            "  rm [-f] NAME...         remove (a locked file only with -f)\n"
            "  reindex                 rebuild the index from a scan\n"
            "  reshard [-t KEYS]       split directories with fragments over KEYS entries\n"
            "  check                   verify the index against the files and its layout\n"
            "  mkdir [-f FRAGS] DIR    make DIR with FRAGS index fragments, for many writers\n");
    exit(2);
}

int main(int argc, char **argv)
{
    const char *conf = getenv("CEPH_CONF"), *id = getenv("H5FD_RADOS_ID"), *e;
    snprintf(pool, sizeof pool, "%s", (e = getenv("H5FD_RADOS_POOL")) ? e : "hdf5");
    snprintf(nspace, sizeof nspace, "%s", (e = getenv("H5FD_RADOS_NAMESPACE")) ? e : "");
    if (argc > 1 && (!strcmp(argv[1], "--version") || !strcmp(argv[1], "-V"))) {
        printf("h5rados %s\n", H5FD_RADOS_VERSION);
        return 0;
    }
    int opt;
    while ((opt = getopt(argc, argv, "+c:i:p:N:h")) != -1) {
        switch (opt) {
            case 'c': conf = optarg; break;
            case 'i': id = optarg; break;
            case 'p': snprintf(pool, sizeof pool, "%s", optarg); break;
            case 'N': snprintf(nspace, sizeof nspace, "%s", optarg); break;
            default: usage();
        }
    }
    if (optind >= argc)
        usage();
    char **cargv = argv + optind;
    int    cargc = argc - optind;

    int r;
    if ((r = rados_create(&cluster, id)) < 0)
        die("rados_create", r);
    if ((r = rados_conf_read_file(cluster, conf)) < 0)
        die("reading ceph config", r);
    rados_conf_parse_env(cluster, NULL);
    if ((r = rados_connect(cluster)) < 0)
        die("connecting", r);
    if ((r = rados_ioctx_create(cluster, pool, &io)) < 0)
        die(pool, r);
    if (nspace[0])
        rados_ioctx_set_namespace(io, nspace);

    int ret;
    const char *c = cargv[0];
    if (!strcmp(c, "ls"))
        ret = cmd_ls(cargc, cargv);
    else if (!strcmp(c, "stat"))
        ret = cmd_stat(cargc, cargv);
    else if (!strcmp(c, "get"))
        ret = cmd_get(cargc, cargv);
    else if (!strcmp(c, "put"))
        ret = cmd_put(cargc, cargv);
    else if (!strcmp(c, "rm"))
        ret = cmd_rm(cargc, cargv);
    else if (!strcmp(c, "reindex"))
        ret = cmd_reindex(cargc, cargv);
    else if (!strcmp(c, "reshard"))
        ret = cmd_reshard(cargc, cargv);
    else if (!strcmp(c, "mkdir"))
        ret = cmd_mkdir(cargc, cargv);
    else if (!strcmp(c, "check"))
        ret = cmd_check(cargc, cargv);
    else
        usage();
    if (ret == 2)
        usage();
    rados_ioctx_destroy(io);
    rados_shutdown(cluster);
    return ret;
}
