/*
 * h5rados: list and manage files stored by h5fd-rados (and the GDAL
 * /vsirados/ prototype, which uses the same layout) in a RADOS pool.
 *
 * Copyright (c) 2026 Clyso Technologies Inc.
 *
 *   h5rados [-c ceph.conf] [-i id] [-p pool] [-N namespace] COMMAND ...
 *
 *   ls [-l] [-R] [PREFIX]   list files; "dir/" levels fold unless -R
 *   stat NAME...            size, stripe unit, stripes, lockers, index entry
 *   get NAME LOCALFILE      copy out to a local file (then any tool opens it)
 *   put LOCALFILE NAME      copy a local file in  [-s stripe_unit] [-f]
 *   rm [-f] NAME...         remove (refuses a locked file without -f)
 *   reindex                 rebuild h5rados.index from a scan of the namespace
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

typedef struct {
    char         *key;
    unsigned char val[RADOS_INDEX_VAL_LEN];
    int           hasval;
} ent_t;

static int cmp_ent(const void *a, const void *b)
{
    return strcmp(((const ent_t *)a)->key, ((const ent_t *)b)->key);
}

static int cmd_ls(int argc, char **argv)
{
    int         lng = 0, rec = 0, opt;
    const char *arg = "";
    optind      = 1;
    while ((opt = getopt(argc, argv, "lR")) != -1) {
        if (opt == 'l')
            lng = 1;
        else if (opt == 'R')
            rec = 1;
        else
            return 2;
    }
    if (optind < argc)
        arg = norm(argv[optind]);

    char prefix[1024];
    snprintf(prefix, sizeof prefix, "%s", arg);
    /* "run1" lists the file run1 if there is one, else the directory run1/ */
    if (prefix[0] && prefix[strlen(prefix) - 1] != '/') {
        uint64_t size, su;
        if (file_meta(prefix, &size, &su) == 0) {
            if (lng) {
                char h[32];
                human(h, sizeof h, size);
                printf("%10s  %s\n", h, prefix);
            }
            else
                printf("%s\n", prefix);
            return 0;
        }
        strncat(prefix, "/", sizeof prefix - strlen(prefix) - 1);
    }

    size_t plen = strlen(prefix);

    /* gather the matching entries of every shard, then sort them */
    ent_t *ents = NULL;
    size_t nents = 0, cap = 0;
    int    missing = 0;
    for (unsigned sh = 0; sh < RADOS_INDEX_SHARDS; sh++) {
        char oid[RADOS_INDEX_OIDLEN], after[1024] = "";
        rindex_shard_oid(sh, oid);
        for (;;) {
            rados_omap_iter_t it;
            int               rval = 0;
            unsigned char     more = 0;
            rados_read_op_t   op   = rados_create_read_op();
            rados_read_op_omap_get_vals2(op, after, prefix, 1000, &it, &more, &rval);
            int r = rados_read_op_operate(op, io, oid, 0);
            rados_release_read_op(op);
            if (r == -ENOENT) {
                missing++;
                break;
            }
            if (r < 0)
                die("reading the index", r);
            char  *key, *val;
            size_t vlen;
            int    n = 0;
            while (rados_omap_get_next(it, &key, &val, &vlen) == 0 && key) {
                n++;
                snprintf(after, sizeof after, "%s", key);
                if (nents == cap) {
                    cap  = cap ? cap * 2 : 1024;
                    ents = realloc(ents, cap * sizeof *ents);
                }
                ents[nents].key    = strdup(key);
                ents[nents].hasval = vlen >= RADOS_INDEX_VAL_LEN;
                if (ents[nents].hasval)
                    memcpy(ents[nents].val, val, RADOS_INDEX_VAL_LEN);
                nents++;
            }
            rados_omap_get_end(it);
            if (!more || n == 0)
                break;
        }
    }
    if (missing == RADOS_INDEX_SHARDS) {
        fprintf(stderr, "h5rados: no index in pool %s%s%s; run 'h5rados reindex'\n", pool,
                nspace[0] ? " namespace " : "", nspace);
        return 1;
    }
    if (nents)
        qsort(ents, nents, sizeof *ents, cmp_ent);

    char lastdir[1024] = "";
    long nfiles = 0, ndirs = 0;
    for (size_t e = 0; e < nents; e++) {
        const char *key   = ents[e].key;
        const char *rest  = key + plen;
        const char *slash = rec ? NULL : strchr(rest, '/');
        if (slash) {
            size_t dl = (size_t)(slash - rest) + 1;
            if (strlen(lastdir) != dl || strncmp(lastdir, rest, dl)) {
                snprintf(lastdir, sizeof lastdir, "%.*s", (int)dl, rest);
                printf(lng ? "%10s  %s%s\n" : "%.0s%s%s\n", "-", prefix, lastdir);
                ndirs++;
            }
            continue;
        }
        if (lng && ents[e].hasval) {
            char h[32], t[32], su[32];
            human(h, sizeof h, rindex_get_le64(ents[e].val));
            human(su, sizeof su, rindex_get_le64(ents[e].val + 8));
            fmt_time(t, sizeof t, rindex_get_le64(ents[e].val + 16));
            printf("%10s  %s  su=%-5s %s\n", h, t, su, key);
        }
        else
            printf("%s\n", key);
        nfiles++;
    }
    for (size_t e = 0; e < nents; e++)
        free(ents[e].key);
    free(ents);
    fflush(stdout);
    if (lng)
        fprintf(stderr, "%ld file(s), %ld dir(s)\n", nfiles, ndirs);
    return 0;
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
        rados_omap_iter_t it;
        int               rval = 0;
        const char       *keys[1] = {name};
        rados_read_op_t   op      = rados_create_read_op();
        rados_read_op_omap_get_vals_by_keys(op, keys, 1, &it, &rval);
        char ioid[RADOS_INDEX_OIDLEN];
        rindex_oid(name, ioid);
        r = rados_read_op_operate(op, io, ioid, 0);
        rados_release_read_op(op);
        char  *key = NULL, *val = NULL;
        size_t vlen = 0;
        if (r == 0 && rados_omap_get_next(it, &key, &val, &vlen) == 0 && key && vlen >= RADOS_INDEX_VAL_LEN) {
            uint64_t isz = rindex_get_le64((unsigned char *)val);
            char     t[32];
            fmt_time(t, sizeof t, rindex_get_le64((unsigned char *)val + 16));
            printf("  index: size %" PRIu64 ", modified %s%s\n", isz, t,
                   isz == size ? "" : "  (STALE: run 'h5rados reindex')");
        }
        else
            printf("  index: no entry (run 'h5rados reindex')\n");
        if (r == 0)
            rados_omap_get_end(it);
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

/* ----------------------------------------------------------- reindex */

static int cmd_reindex(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    rados_list_ctx_t lc;
    int              r = rados_nobjects_list_open(io, &lc);
    if (r < 0)
        die("listing the pool", r);
    /* rebuild into a fresh index: drop the old one first (and the single
     * pre-shard object, if one is left over) */
    for (unsigned sh = 0; sh <= RADOS_INDEX_SHARDS; sh++) {
        char oid[RADOS_INDEX_OIDLEN];
        if (sh < RADOS_INDEX_SHARDS)
            rindex_shard_oid(sh, oid);
        else
            snprintf(oid, sizeof oid, "h5rados.index");
        r = rados_remove(io, oid);
        if (r < 0 && r != -ENOENT)
            die("removing the old index", r);
    }
    const char *entry, *key, *ns;
    long        nobj = 0, nfiles = 0, bad = 0;
    size_t      sfx  = strlen(STRIPE0_SFX);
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
    fprintf(stderr, "scanned %ld objects: %ld file(s) indexed%s", nobj, nfiles, bad ? ", " : "\n");
    if (bad)
        fprintf(stderr, "%ld stripe-0 object(s) without h5.size skipped\n", bad);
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
            "  reindex                 rebuild the index from a scan\n");
    exit(2);
}

int main(int argc, char **argv)
{
    const char *conf = getenv("CEPH_CONF"), *id = getenv("H5FD_RADOS_ID"), *e;
    snprintf(pool, sizeof pool, "%s", (e = getenv("H5FD_RADOS_POOL")) ? e : "hdf5");
    snprintf(nspace, sizeof nspace, "%s", (e = getenv("H5FD_RADOS_NAMESPACE")) ? e : "");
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
    else
        usage();
    if (ret == 2)
        usage();
    rados_ioctx_destroy(io);
    rados_shutdown(cluster);
    return ret;
}
