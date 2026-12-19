/*
 * H5FDrados: an HDF5 virtual file driver that stores an HDF5 file in RADOS.
 *
 * Copyright (c) 2026 Clyso Technologies Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Layout: the file's byte space is cut into fixed-size stripes, one RADOS
 * object each, named "<name>.<16 hex digits of the stripe index>". Stripe 0
 * also carries the file's metadata as xattrs (h5.size, h5.su). The bytes are
 * exactly those of an ordinary HDF5 file: concatenating the stripes (holes as
 * zeros) gives a file any HDF5 tool opens with the default driver.
 *
 * Unlike an S3 driver, writes are in place: HDF5 rewrites metadata and chunks
 * at arbitrary offsets, which RADOS objects allow and S3 objects do not.
 *
 * Use it unmodified from any HDF5 1.14 application (h5py, netCDF-4, xarray):
 *   HDF5_PLUGIN_PATH=<dir of libhdf5_vfd_rados.so> HDF5_DRIVER=rados \
 *   HDF5_DRIVER_CONFIG="pool=hdf5" h5dump myfile.h5
 * or link it and call H5Pset_fapl_rados().
 *
 * Parallel HDF5 (builds with H5_HAVE_PARALLEL): with mpi=1 in the config (or
 * H5Pset_fapl_rados_mpi()), all ranks open one shared file collectively.
 * Rank 0 creates, truncates, locks and records the size; every rank reads and
 * writes the stripes directly (RADOS applies each op to an object atomically,
 * so ranks writing different ranges of one stripe cannot lose each other's
 * bytes). Metadata writes are synchronous, so that what one rank wrote is
 * there when another reads it after HDF5's barriers; raw data keeps
 * write-behind and is drained at flush, truncate and close, as MPI-IO
 * applications already expect (H5Fflush plus a barrier).
 */
#include "H5FDrados.h"
#include "rados_index.h"

#include <H5FDdevelop.h>
#include <H5PLextern.h>
#include <rados/librados.h>

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define RADOS_MAXADDR       ((haddr_t)(((uint64_t)1 << 62) - 1))
#define DEFAULT_STRIPE_UNIT ((uint64_t)4 << 20)
#define MAX_STRIPE_UNIT     ((uint64_t)64 << 20)
#define MAX_INFLIGHT        64
#define WB_SMALL            ((size_t)64 << 10) /* vector/selection writes up to this go write-behind */
#define XATTR_SIZE          "h5.size"
#define XATTR_SU            "h5.su"
#define LOCK_NAME           "hdf5"

static hid_t H5FD_RADOS_g = H5I_INVALID_HID;

/* ---------------------------------------------------------------- errors */

static int debug_level(void)
{
    static int lvl = -1;
    if (lvl < 0) {
        const char *e = getenv("H5FD_RADOS_DEBUG");
        lvl = e ? atoi(e) : 0;
    }
    return lvl;
}

static void push_err(const char *func, int line, hid_t minor, const char *fmt, ...)
{
    char    msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    H5Epush2(H5E_DEFAULT, __FILE__, func, (unsigned)line, H5E_ERR_CLS, H5E_VFL, minor, "%s", msg);
    if (debug_level())
        fprintf(stderr, "vfd-rados: %s: %s\n", func, msg);
}
#define ERR(minor, ...) push_err(__func__, __LINE__, minor, __VA_ARGS__)

/* ----------------------------------------------------------- connections */

/* One cluster connection per (conf, id), shared by all files of a process:
 * connecting costs tens of milliseconds, far more than opening a file. */
typedef struct conn_t {
    char           conf[H5FD_RADOS_STR_MAX];
    char           id[H5FD_RADOS_STR_MAX];
    rados_t        cluster;
    struct conn_t *next;
} conn_t;

static conn_t         *conns;

/* Open files, so that the exit handler can flush them before librados goes. */
struct H5FD_rados_t;
static struct H5FD_rados_t *open_files[256];
static int                  n_open;
static void                 detach_all(void);
static pthread_mutex_t conns_lock = PTHREAD_MUTEX_INITIALIZER;

static void shutdown_all(void)
{
    pthread_mutex_lock(&conns_lock);
    while (conns) {
        conn_t *c = conns;
        conns     = c->next;
        rados_shutdown(c->cluster);
        free(c);
    }
    pthread_mutex_unlock(&conns_lock);
}

/* librados is loaded by this plugin, after HDF5 registered its own exit
 * cleanup. At exit, librados' global destructors therefore run before
 * HDF5 terminates this driver, and a rados_shutdown() from there crashes.
 * Registering our own handler after librados is loaded makes it run first. */
static void at_exit(void)
{
    if (debug_level())
        fprintf(stderr, "vfd-rados: exit: %d open file(s)\n", n_open);
    /* Let HDF5 flush and close what is still open while librados is alive
     * (HDF5 would do the same at exit, only too late for us). */
    if (n_open > 0)
        H5close();
    detach_all(); /* anything HDF5 could not close */
    shutdown_all();
}

static rados_t get_cluster(const char *conf, const char *id)
{
    static int registered;
    if (!registered) {
        registered = 1;
        atexit(at_exit);
    }
    rados_t cluster = NULL;
    int     r;

    pthread_mutex_lock(&conns_lock);
    for (conn_t *c = conns; c; c = c->next)
        if (!strcmp(c->conf, conf) && !strcmp(c->id, id)) {
            cluster = c->cluster;
            goto out;
        }
    if ((r = rados_create(&cluster, id[0] ? id : NULL)) < 0) {
        ERR(H5E_CANTINIT, "rados_create: %s", strerror(-r));
        cluster = NULL;
        goto out;
    }
    if ((r = rados_conf_read_file(cluster, conf[0] ? conf : NULL)) < 0) {
        ERR(H5E_CANTINIT, "reading ceph config %s: %s", conf[0] ? conf : "(default)", strerror(-r));
        goto fail;
    }
    rados_conf_parse_env(cluster, NULL);
    if ((r = rados_connect(cluster)) < 0) {
        ERR(H5E_CANTINIT, "rados_connect: %s", strerror(-r));
        goto fail;
    }
    conn_t *c = calloc(1, sizeof *c);
    snprintf(c->conf, sizeof c->conf, "%s", conf);
    snprintf(c->id, sizeof c->id, "%s", id);
    c->cluster = cluster;
    c->next    = conns;
    conns      = c;
    goto out;
fail:
    rados_shutdown(cluster);
    cluster = NULL;
out:
    pthread_mutex_unlock(&conns_lock);
    return cluster;
}

/* ---------------------------------------------------------------- config */

static uint64_t parse_size(const char *s)
{
    char    *end;
    uint64_t v = strtoull(s, &end, 10);
    switch (*end) {
        case 'k': case 'K': v <<= 10; break;
        case 'm': case 'M': v <<= 20; break;
        case 'g': case 'G': v <<= 30; break;
    }
    return v;
}

static void set_key(H5FD_rados_fapl_t *fa, const char *k, const char *v)
{
    if (!strcmp(k, "conf"))
        snprintf(fa->conf, sizeof fa->conf, "%s", v);
    else if (!strcmp(k, "id") || !strcmp(k, "user"))
        snprintf(fa->id, sizeof fa->id, "%s", v);
    else if (!strcmp(k, "pool"))
        snprintf(fa->pool, sizeof fa->pool, "%s", v);
    else if (!strcmp(k, "namespace") || !strcmp(k, "ns"))
        snprintf(fa->nspace, sizeof fa->nspace, "%s", v);
    else if (!strcmp(k, "stripe_unit") || !strcmp(k, "su"))
        fa->stripe_unit = parse_size(v);
    else if (!strcmp(k, "writeback"))
        fa->writeback = !(strcmp(v, "0") == 0 || strcasecmp(v, "false") == 0 || strcasecmp(v, "off") == 0);
    else if (!strcmp(k, "locking"))
        fa->locking = !(strcmp(v, "0") == 0 || strcasecmp(v, "false") == 0 || strcasecmp(v, "off") == 0);
    else if (!strcmp(k, "index"))
        fa->index = !(strcmp(v, "0") == 0 || strcasecmp(v, "false") == 0 || strcasecmp(v, "off") == 0);
    else if (!strcmp(k, "mpi"))
        fa->mpi = !(strcmp(v, "0") == 0 || strcasecmp(v, "false") == 0 || strcasecmp(v, "off") == 0);
    else if (debug_level())
        fprintf(stderr, "vfd-rados: ignoring unknown config key '%s'\n", k);
}

/* "key=value;key=value" (',' also separates). Only fills fields still unset. */
static void apply_config_str(H5FD_rados_fapl_t *fa, const char *str)
{
    H5FD_rados_fapl_t parsed;
    memset(&parsed, 0, sizeof parsed);
    parsed.locking   = -1;
    parsed.writeback = -1;
    parsed.mpi       = -1;
    parsed.index     = -1;

    char *dup = strdup(str), *save = NULL;
    for (char *tok = strtok_r(dup, ";,", &save); tok; tok = strtok_r(NULL, ";,", &save)) {
        while (*tok == ' ')
            tok++;
        char *eq = strchr(tok, '=');
        if (!eq)
            continue;
        *eq = '\0';
        set_key(&parsed, tok, eq + 1);
    }
    free(dup);

    if (!fa->conf[0])   memcpy(fa->conf, parsed.conf, sizeof fa->conf);
    if (!fa->id[0])     memcpy(fa->id, parsed.id, sizeof fa->id);
    if (!fa->pool[0])   memcpy(fa->pool, parsed.pool, sizeof fa->pool);
    if (!fa->nspace[0]) memcpy(fa->nspace, parsed.nspace, sizeof fa->nspace);
    if (!fa->stripe_unit) fa->stripe_unit = parsed.stripe_unit;
    if (fa->locking < 0)  fa->locking = parsed.locking;
    if (fa->writeback < 0) fa->writeback = parsed.writeback;
    if (fa->mpi < 0)       fa->mpi = parsed.mpi;
    if (fa->index < 0)     fa->index = parsed.index;
}

static void apply_env(H5FD_rados_fapl_t *fa)
{
    const char *e;
    if (!fa->conf[0] && (e = getenv("CEPH_CONF")))
        snprintf(fa->conf, sizeof fa->conf, "%s", e);
    if (!fa->id[0] && (e = getenv("H5FD_RADOS_ID")))
        snprintf(fa->id, sizeof fa->id, "%s", e);
    if (!fa->pool[0] && (e = getenv("H5FD_RADOS_POOL")))
        snprintf(fa->pool, sizeof fa->pool, "%s", e);
    if (!fa->nspace[0] && (e = getenv("H5FD_RADOS_NAMESPACE")))
        snprintf(fa->nspace, sizeof fa->nspace, "%s", e);
    if (fa->writeback < 0 && (e = getenv("H5FD_RADOS_WRITEBACK")))
        fa->writeback = !(strcasecmp(e, "FALSE") == 0 || strcmp(e, "0") == 0);
    if (!fa->stripe_unit && (e = getenv("H5FD_RADOS_STRIPE_UNIT")))
        fa->stripe_unit = parse_size(e);
    if (fa->mpi < 0 && (e = getenv("H5FD_RADOS_MPI")))
        fa->mpi = !(strcasecmp(e, "FALSE") == 0 || strcmp(e, "0") == 0);
    if (fa->locking < 0 && (e = getenv("HDF5_USE_FILE_LOCKING")))
        fa->locking = !(strcasecmp(e, "FALSE") == 0 || strcmp(e, "0") == 0);
}

/* Resolve the effective properties for a file access property list. */
static int resolve_fapl(hid_t fapl_id, H5FD_rados_fapl_t *out)
{
    const H5FD_rados_fapl_t *fa = NULL;

    memset(out, 0, sizeof *out);
    out->locking   = -1;
    out->writeback = -1;
    out->mpi       = -1;
    out->index     = -1;
    if (fapl_id != H5P_DEFAULT && fapl_id != H5I_INVALID_HID)
        H5E_BEGIN_TRY /* no driver info when set by name with a config string */
        {
            fa = H5Pget_driver_info(fapl_id);
        }
        H5E_END_TRY
    if (fa)
        *out = *fa;

    if (fapl_id != H5P_DEFAULT && fapl_id != H5I_INVALID_HID) {
        char    buf[2048];
        ssize_t n = H5Pget_driver_config_str(fapl_id, buf, sizeof buf);
        if (n > 0 && (size_t)n < sizeof buf)
            apply_config_str(out, buf);
    }
    {
        const char *cs = getenv("HDF5_DRIVER_CONFIG");
        if (cs)
            apply_config_str(out, cs);
    }
    apply_env(out);

    if (!out->pool[0])
        snprintf(out->pool, sizeof out->pool, "hdf5");
    if (!out->stripe_unit)
        out->stripe_unit = DEFAULT_STRIPE_UNIT;
    if (out->stripe_unit > MAX_STRIPE_UNIT) {
        ERR(H5E_BADVALUE, "stripe_unit %" PRIu64 " exceeds %" PRIu64, out->stripe_unit, MAX_STRIPE_UNIT);
        return -1;
    }
    if (out->locking < 0)
        out->locking = 1;
    if (out->writeback < 0)
        out->writeback = 1;
    if (out->index < 0)
        out->index = 1;
#ifdef H5_HAVE_PARALLEL
    if (out->mpi < 0)
        out->mpi = out->has_comm;
#else
    if (out->mpi > 0) {
        ERR(H5E_BADVALUE, "mpi=1 needs the driver built against a parallel HDF5");
        return -1;
    }
    out->mpi = 0;
#endif
    return 0;
}

/* "rados://pool/name" overrides the pool; anything else is the object name.
 * Leading slashes are dropped: the pool is the root, so "/run/a.h5" and
 * "run/a.h5" are the same file. Tools that make paths absolute (xarray does)
 * should be given "/run/a.h5"-style names. */
static const char *split_name(const char *name, H5FD_rados_fapl_t *fa)
{
    if (!strncmp(name, "rados://", 8)) {
        const char *p     = name + 8;
        const char *slash = strchr(p, '/');
        if (slash && slash != p) {
            snprintf(fa->pool, sizeof fa->pool, "%.*s", (int)(slash - p), p);
            name = slash + 1;
        } else
            name = p;
    }
    while (*name == '/')
        name++;
    return name;
}

/* ------------------------------------------------------------ the driver */

typedef struct H5FD_rados_t {
    H5FD_t            pub; /* must be first */
    H5FD_rados_fapl_t fa;
    rados_ioctx_t     io;
    int64_t           pool_id;
    char             *name;   /* object-name prefix */
    char             *oid0;   /* stripe 0: data and metadata */
    size_t            oidlen; /* buffer size for any stripe oid */
    uint64_t          su;
    haddr_t           eoa;
    haddr_t           eof;
    haddr_t           stored_size; /* size last persisted in h5.size */
    int               rdwr;
    int               locked;
    struct batch_s   *wb; /* write-behind: single writes in flight */
    int               detached; /* flushed and cut off by the exit handler */
    char              cookie[64];
    int               idx_pending; /* an index update in flight */
    uint64_t          idx_size, idx_mtime; /* what it records, for a retry */
    rados_completion_t idx_c;
    rados_write_op_t   idx_op;
    int               par;  /* parallel mode: shared file across comm */
    int               rank; /* 0 when not parallel */
    int               nranks;
#ifdef H5_HAVE_PARALLEL
    MPI_Comm          comm;  /* ours, for the driver's collectives */
    MPI_Comm          hcomm; /* HDF5's, handed out through ctl */
#endif
    /* statistics, printed with H5FD_RADOS_DEBUG=1 */
    uint64_t nread_ops, nwrite_ops, nread_bytes, nwrite_bytes, ncalls_read, ncalls_write;
    uint64_t nvector_calls, nselection_calls;
} H5FD_rados_t;

static void stripe_oid(const H5FD_rados_t *f, uint64_t idx, char *buf)
{
    snprintf(buf, f->oidlen, "%s.%016" PRIx64, f->name, idx);
}

static void put_le64(unsigned char *p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (unsigned char)(v >> (8 * i));
}
static uint64_t get_le64(const unsigned char *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static int read_u64_xattr(rados_ioctx_t io, const char *oid, const char *key, uint64_t *v)
{
    unsigned char buf[8];
    int           r = rados_getxattr(io, oid, key, (char *)buf, sizeof buf);
    if (r < 0)
        return r;
    if (r != 8)
        return -EINVAL;
    *v = get_le64(buf);
    return 0;
}

/* The index is a convenience: report a failure, never fail the I/O. Its
 * updates are asynchronous and overlap the file's own operations; the last
 * one is waited for at close. */
static void index_check_split(H5FD_rados_t *f)
{
    static unsigned long n;
    static long          sample = -1;
    if (sample < 0) {
        const char *e = getenv("H5RADOS_SPLIT_SAMPLE"); /* for tests */
        sample        = e && atol(e) > 0 ? atol(e) : RIDX_SAMPLE;
    }
    if (++n % (unsigned long)sample == 0) {
        int r = rindex_maybe_split(f->io, f->name, rindex_split_limit());
        if (r < 0 && debug_level())
            fprintf(stderr, "vfd-rados: splitting the index directory of %s: %s\n", f->name, strerror(-r));
    }
}

static void index_wait(H5FD_rados_t *f)
{
    if (!f->idx_pending)
        return;
    rados_aio_wait_for_complete(f->idx_c);
    int r = rados_aio_get_return_value(f->idx_c);
    rados_aio_release(f->idx_c);
    rados_release_write_op(f->idx_op);
    f->idx_pending = 0;
    if (r == -ECANCELED || r == -ENOENT || r == -ENODATA) /* the directory was split meanwhile */
        r = rindex_put(f->io, f->name, f->idx_size, f->su, f->idx_mtime);
    if (r < 0 && debug_level())
        fprintf(stderr, "vfd-rados: updating the index for %s: %s\n", f->name, strerror(-r));
    if (r == 0)
        index_check_split(f);
}

static void index_update(H5FD_rados_t *f)
{
    if (!f->fa.index || f->rank != 0)
        return;
    index_wait(f); /* updates of one file stay in order */
    f->idx_size  = f->eof;
    f->idx_mtime = rindex_now_ms();
    int r = rindex_put_aio(f->io, f->name, f->idx_size, f->su, f->idx_mtime, &f->idx_op, &f->idx_c);
    if (r == 0) {
        f->idx_pending = 1;
        return;
    }
    if (r == 1) /* no cached fragment count for this directory yet */
        r = rindex_put(f->io, f->name, f->idx_size, f->su, f->idx_mtime);
    if (r < 0 && debug_level())
        fprintf(stderr, "vfd-rados: updating the index for %s: %s\n", f->name, strerror(-r));
    if (r == 0)
        index_check_split(f);
}

static int persist_size(H5FD_rados_t *f)
{
    unsigned char buf[8];
    int           r;
    if (f->rank != 0 || f->eof == f->stored_size)
        return 0;
    put_le64(buf, f->eof);
    if ((r = rados_setxattr(f->io, f->oid0, XATTR_SIZE, (const char *)buf, sizeof buf)) < 0) {
        ERR(H5E_WRITEERROR, "persisting size of %s: %s", f->name, strerror(-r));
        return -1;
    }
    f->stored_size = f->eof;
    index_update(f);
    return 0;
}

/* Remove stripes [first, last). Stripe 0 is never removed here: it holds the
 * file's metadata; callers truncate it instead. */
static int remove_stripes(H5FD_rados_t *f, uint64_t first, uint64_t last)
{
    char *oid = malloc(f->oidlen);
    int   ret = 0;
    if (first == 0)
        first = 1;
    for (uint64_t i = first; i < last; i++) {
        stripe_oid(f, i, oid);
        int r = rados_remove(f->io, oid);
        if (r < 0 && r != -ENOENT) {
            ERR(H5E_CANTDELETE, "removing %s: %s", oid, strerror(-r));
            ret = -1;
        }
    }
    free(oid);
    return ret;
}

static uint64_t nstripes(const H5FD_rados_t *f, haddr_t size)
{
    return (size + f->su - 1) / f->su;
}

/* ------------------------------------------------------------- async I/O */

typedef struct {
    rados_completion_t c;
    char              *buf;
    size_t             len;
    int                is_read;
    char              *owned; /* freed once this slot completes */
} slot_t;

typedef struct batch_s {
    H5FD_rados_t *f;
    slot_t        slots[MAX_INFLIGHT];
    int           n;
    int           err;
    char         *oid;
} batch_t;

static void batch_drain(batch_t *b)
{
    for (int i = 0; i < b->n; i++) {
        slot_t *s = &b->slots[i];
        rados_aio_wait_for_complete(s->c);
        int r = rados_aio_get_return_value(s->c);
        rados_aio_release(s->c);
        free(s->owned);
        s->owned = NULL;
        if (s->is_read) {
            if (r == -ENOENT)
                r = 0; /* a hole: never written */
            if (r < 0) {
                if (!b->err)
                    ERR(H5E_READERROR, "read from %s: %s", b->f->name, strerror(-r));
                b->err = r;
            }
            else if ((size_t)r < s->len)
                memset(s->buf + r, 0, s->len - (size_t)r);
        }
        else if (r < 0) {
            if (!b->err)
                ERR(H5E_WRITEERROR, "write to %s: %s", b->f->name, strerror(-r));
            b->err = r;
        }
    }
    b->n = 0;
}

static void batch_init(batch_t *b, H5FD_rados_t *f)
{
    b->f   = f;
    b->n   = 0;
    b->err = 0;
    b->oid = malloc(f->oidlen);
}

static int batch_finish(batch_t *b)
{
    batch_drain(b);
    free(b->oid);
    return b->err;
}

/* Queue one extent of the file's address space, split at stripe boundaries. */
/* Returns the number of slots it queued. */
static int batch_add(batch_t *b, int is_read, haddr_t addr, size_t size, char *buf)
{
    H5FD_rados_t *f     = b->f;
    int           added = 0;

    if (is_read) {
        f->ncalls_read++;
        /* Past EOF reads as zeros without asking the cluster. In parallel mode
         * another rank may have written past what this rank knows as EOF:
         * ask (an unwritten stripe still reads as zeros). */
        if (!f->par && addr >= f->eof) {
            memset(buf, 0, size);
            return 0;
        }
        if (!f->par && addr + size > f->eof) {
            size_t valid = (size_t)(f->eof - addr);
            memset(buf + valid, 0, size - valid);
            size = valid;
        }
    }
    else
        f->ncalls_write++;

    while (size > 0) {
        uint64_t idx = addr / f->su;
        uint64_t off = addr % f->su;
        size_t   len = (size_t)(f->su - off);
        if (len > size)
            len = size;

        if (b->n == MAX_INFLIGHT)
            batch_drain(b);
        slot_t *s  = &b->slots[b->n];
        s->buf     = buf;
        s->len     = len;
        s->is_read = is_read;
        stripe_oid(f, idx, b->oid);
        rados_aio_create_completion2(NULL, NULL, &s->c);
        int r = is_read ? rados_aio_read(f->io, b->oid, s->c, buf, len, off)
                        : rados_aio_write(f->io, b->oid, s->c, buf, len, off);
        if (r < 0) {
            rados_aio_release(s->c);
            ERR(is_read ? H5E_READERROR : H5E_WRITEERROR, "submit to %s: %s", b->oid, strerror(-r));
            b->err = r;
            return added;
        }
        s->owned = NULL;
        b->n++;
        added++;
        if (is_read) {
            f->nread_ops++;
            f->nread_bytes += len;
        }
        else {
            f->nwrite_ops++;
            f->nwrite_bytes += len;
        }
        addr += len;
        buf += len;
        size -= len;
    }
    return added;
}

/* Queue a private copy of [src, src+size) for addr on write-behind; the copy
 * is freed when the last of its stripe extents completes. RADOS applies one
 * client's ops on an object in order, so a later write to the same range
 * cannot be overtaken; reads drain write-behind first. */
static void wb_add_copy(H5FD_rados_t *f, haddr_t addr, const void *src, size_t size)
{
    char *copy = malloc(size ? size : 1);
    memcpy(copy, src, size);
    if (batch_add(f->wb, 0, addr, size, copy) > 0)
        f->wb->slots[f->wb->n - 1].owned = copy;
    else
        free(copy);
}

/* Small raw data (and, outside parallel mode, any small write) may go
 * write-behind; parallel-mode metadata never does. */
static int wb_ok(const H5FD_rados_t *f, H5FD_mem_t type, size_t size)
{
    return f->wb && size <= WB_SMALL && (!f->par || type == H5FD_MEM_DRAW);
}

/* Wait for every write-behind write; report (and clear) a failure. */
static int wb_drain(H5FD_rados_t *f)
{
    if (!f->wb)
        return 0;
    batch_drain(f->wb);
    int err     = f->wb->err;
    f->wb->err  = 0;
    return err < 0 ? -1 : 0;
}

/* ------------------------------------------------------------- parallel */

#ifdef H5_HAVE_PARALLEL
/* Every rank learns rank 0's result; returns it. */
static int par_bcast_int(H5FD_rados_t *f, int v)
{
    if (f->par)
        MPI_Bcast(&v, 1, MPI_INT, 0, f->comm);
    return v;
}
/* The file's size is the largest any rank has written to. */
static void par_agree_eof(H5FD_rados_t *f)
{
    if (f->par) {
        uint64_t mine = f->eof, all = 0;
        MPI_Allreduce(&mine, &all, 1, MPI_UINT64_T, MPI_MAX, f->comm);
        f->eof = all;
    }
}
/* A failure anywhere is a failure everywhere. */
static int par_all_ok(H5FD_rados_t *f, int ok)
{
    if (f->par) {
        int all = 0;
        MPI_Allreduce(&ok, &all, 1, MPI_INT, MPI_LAND, f->comm);
        return all;
    }
    return ok;
}
#else
static int  par_bcast_int(H5FD_rados_t *f, int v) { (void)f; return v; }
static void par_agree_eof(H5FD_rados_t *f) { (void)f; }
static int  par_all_ok(H5FD_rados_t *f, int ok) { (void)f; return ok; }
#endif

/* ------------------------------------------------------------- callbacks */

static herr_t H5FD__rados_term(void)
{
    if (debug_level())
        fprintf(stderr, "vfd-rados: terminate (connections: %s)\n", conns ? "yes" : "none");
    shutdown_all();
    H5FD_RADOS_g = H5I_INVALID_HID;
    return 0;
}

static void *H5FD__rados_fapl_get(H5FD_t *_file)
{
    H5FD_rados_t      *f  = (H5FD_rados_t *)_file;
    H5FD_rados_fapl_t *fa = malloc(sizeof *fa);
    *fa                   = f->fa;
    return fa;
}

static void *H5FD__rados_fapl_copy(const void *old)
{
    H5FD_rados_fapl_t *fa = malloc(sizeof *fa);
    memcpy(fa, old, sizeof *fa);
    return fa;
}

static herr_t H5FD__rados_fapl_free(void *fa)
{
    free(fa);
    return 0;
}

static int open_ioctx(const H5FD_rados_fapl_t *fa, rados_ioctx_t *io)
{
    rados_t cluster = get_cluster(fa->conf, fa->id);
    if (!cluster)
        return -1;
    int r = rados_ioctx_create(cluster, fa->pool, io);
    if (r < 0) {
        ERR(H5E_CANTOPENFILE, "opening pool '%s': %s", fa->pool, strerror(-r));
        return -1;
    }
    if (fa->nspace[0])
        rados_ioctx_set_namespace(*io, fa->nspace);
    return 0;
}

/* Find, create or truncate the file's stripe 0 (rank 0 only in parallel mode).
 * Returns 0 with the file's size, or -1. */
static int lock_failed(H5FD_rados_t *f, int r)
{
    ERR(H5E_CANTLOCKFILE,
        "%s is locked by another client (%s); break a stale lock with "
        "'rados -p %s lock list %s' and 'lock break', or set HDF5_USE_FILE_LOCKING=FALSE",
        f->name, strerror(-r), f->fa.pool, f->oid0);
    return -1;
}

/* An open that may create or truncate takes the writer's lock first, so it
 * cannot empty a file another client has open (HDF5 itself asks for the
 * lock only after the open). H5FD__rados_lock then finds it held. */
static int open_meta(H5FD_rados_t *f, unsigned flags, int lock_early, uint64_t *sizep)
{
    uint64_t size = 0, su = 0;
    int      r, exists;

    if (lock_early && (flags & (H5F_ACC_CREAT | H5F_ACC_TRUNC))) {
        /* locking a missing object creates it, empty: read as "no file" below */
        r = rados_lock_exclusive(f->io, f->oid0, LOCK_NAME, f->cookie, "hdf5 writer", NULL, 0);
        if (r < 0)
            return lock_failed(f, r);
        f->locked = 1;
    }
    r = read_u64_xattr(f->io, f->oid0, XATTR_SIZE, &size);
    if (r == 0)
        exists = 1;
    else if (r == -ENOENT)
        exists = 0;
    else if (r == -ENODATA && (flags & (H5F_ACC_TRUNC | H5F_ACC_CREAT)))
        exists = 0; /* a stray object of the same name (or just our lock): overwrite it */
    else {
        ERR(H5E_CANTOPENFILE, "%s/%s: %s", f->fa.pool, f->oid0,
            r == -ENODATA ? "object exists but is not an vfd-rados file" : strerror(-r));
        return -1;
    }
    if (exists && read_u64_xattr(f->io, f->oid0, XATTR_SU, &su) == 0 && su > 0)
        f->su = su; /* an existing file keeps the stripe unit it was made with */

    if (exists && (flags & H5F_ACC_EXCL)) {
        ERR(H5E_FILEEXISTS, "%s/%s exists", f->fa.pool, f->name);
        return -1;
    }
    if (!exists && !(flags & H5F_ACC_CREAT)) {
        ERR(H5E_CANTOPENFILE, "%s/%s: no such file", f->fa.pool, f->name);
        return -1;
    }
    if (exists && (flags & H5F_ACC_TRUNC)) {
        if (remove_stripes(f, 1, nstripes(f, size)) < 0)
            return -1;
        exists = 0;
        f->su  = f->fa.stripe_unit;
    }
    if (!exists) {
        unsigned char    sz[8], sb[8];
        rados_write_op_t op = rados_create_write_op();
        put_le64(sz, 0);
        put_le64(sb, f->su);
        rados_write_op_create(op, LIBRADOS_CREATE_IDEMPOTENT, NULL);
        rados_write_op_truncate(op, 0);
        rados_write_op_setxattr(op, XATTR_SIZE, (const char *)sz, 8);
        rados_write_op_setxattr(op, XATTR_SU, (const char *)sb, 8);
        r = rados_write_op_operate(op, f->io, f->oid0, NULL, 0);
        rados_release_write_op(op);
        if (r < 0) {
            ERR(H5E_CANTCREATE, "creating %s/%s: %s", f->fa.pool, f->oid0, strerror(-r));
            return -1;
        }
        size = 0;
        f->eof = 0;
        index_update(f);
    }
    *sizep = size;
    return 0;
}

static H5FD_t *H5FD__rados_open(const char *name, unsigned flags, hid_t fapl_id, haddr_t maxaddr)
{
    H5FD_rados_t *f    = NULL;
    uint64_t      size = 0;

    if (!name || !*name) {
        ERR(H5E_BADVALUE, "empty file name");
        return NULL;
    }
    if (maxaddr == 0 || maxaddr == HADDR_UNDEF || maxaddr > RADOS_MAXADDR)
        maxaddr = RADOS_MAXADDR;

    f = calloc(1, sizeof *f);
    if (resolve_fapl(fapl_id, &f->fa) < 0)
        goto fail;
    const char *obj = split_name(name, &f->fa);
    if (!*obj) {
        ERR(H5E_BADVALUE, "no object name in '%s'", name);
        goto fail;
    }
    if (!rindex_name_ok(obj)) {
        ERR(H5E_BADVALUE, "file name longer than %d bytes: '%.40s...'", RIDX_NAME_MAX, obj);
        goto fail;
    }
    f->name   = strdup(obj);
    f->oidlen = strlen(obj) + 18;
    f->oid0   = malloc(f->oidlen);
    f->rdwr   = !!(flags & H5F_ACC_RDWR);
    snprintf(f->cookie, sizeof f->cookie, "%ld-%p", (long)getpid(), (void *)f);

    if (open_ioctx(&f->fa, &f->io) < 0)
        goto fail;
    f->pool_id = rados_ioctx_get_id(f->io);
    f->su      = f->fa.stripe_unit;
    stripe_oid(f, 0, f->oid0);

#ifdef H5_HAVE_PARALLEL
    if (f->fa.mpi) {
        int inited = 0;
        MPI_Initialized(&inited);
        if (!inited) {
            ERR(H5E_CANTOPENFILE, "mpi=1 but MPI is not initialized");
            goto fail;
        }
        MPI_Comm base = f->fa.has_comm ? f->fa.comm : MPI_COMM_WORLD;
        MPI_Comm_dup(base, &f->comm);
        MPI_Comm_dup(base, &f->hcomm);
        MPI_Comm_rank(f->comm, &f->rank);
        MPI_Comm_size(f->comm, &f->nranks);
        f->par = 1;
    }
#endif
    {
        /* the driver's setting, and the FAPL's (H5Pset_file_locking) */
        hbool_t use_locks = 1, ignore = 0;
        if (H5Pget_file_locking(fapl_id, &use_locks, &ignore) < 0)
            use_locks = 1;
        int ok = f->rank == 0 ? open_meta(f, flags, f->fa.locking && use_locks, &size) == 0 : 1;
        if (!par_bcast_int(f, ok)) {
            if (f->rank != 0)
                ERR(H5E_CANTOPENFILE, "rank 0 could not open %s/%s", f->fa.pool, f->name);
            goto fail;
        }
#ifdef H5_HAVE_PARALLEL
        if (f->par) {
            uint64_t v[2] = {size, f->su};
            MPI_Bcast(v, 2, MPI_UINT64_T, 0, f->comm);
            size  = v[0];
            f->su = v[1];
        }
#endif
    }
    f->eof = f->stored_size = size;
    f->eoa                  = 0;
    if (f->rdwr && f->fa.writeback) {
        f->wb = malloc(sizeof *f->wb);
        batch_init(f->wb, f);
    }
    pthread_mutex_lock(&conns_lock);
    if (n_open < (int)(sizeof open_files / sizeof open_files[0]))
        open_files[n_open++] = f;
    pthread_mutex_unlock(&conns_lock);

    if (debug_level())
        fprintf(stderr, "vfd-rados: open %s/%s size=%" PRIu64 " su=%" PRIu64 " %s%s\n", f->fa.pool,
                f->name, size, f->su, f->rdwr ? "rw" : "ro", f->par ? " parallel" : "");
    return (H5FD_t *)f;

fail:
    if (f) {
#ifdef H5_HAVE_PARALLEL
        if (f->par) {
            MPI_Comm_free(&f->comm);
            MPI_Comm_free(&f->hcomm);
        }
#endif
        index_wait(f);
        if (f->locked)
            rados_unlock(f->io, f->oid0, LOCK_NAME, f->cookie);
        if (f->io)
            rados_ioctx_destroy(f->io);
        free(f->name);
        free(f->oid0);
        free(f);
    }
    return NULL;
}

static void unregister_file(H5FD_rados_t *f)
{
    pthread_mutex_lock(&conns_lock);
    for (int i = 0; i < n_open; i++)
        if (open_files[i] == f) {
            open_files[i] = open_files[--n_open];
            break;
        }
    pthread_mutex_unlock(&conns_lock);
}

/* Flush and release one file's RADOS state. */
static herr_t file_release(H5FD_rados_t *f)
{
    herr_t ret = 0;
    if (wb_drain(f) < 0)
        ret = -1;
    if (f->wb) {
        free(f->wb->oid);
        free(f->wb);
        f->wb = NULL;
    }
    if (f->rdwr && persist_size(f) < 0)
        ret = -1;
    if (f->locked) {
        rados_unlock(f->io, f->oid0, LOCK_NAME, f->cookie);
        f->locked = 0;
    }
    index_wait(f);
    rados_ioctx_destroy(f->io);
    f->io = NULL;
    return ret;
}

static void detach_all(void)
{
    pthread_mutex_lock(&conns_lock);
    int n = n_open;
    H5FD_rados_t *files[256];
    memcpy(files, open_files, n * sizeof files[0]);
    pthread_mutex_unlock(&conns_lock);
    for (int i = 0; i < n; i++) {
        if (files[i]->detached)
            continue;
        if (file_release(files[i]) < 0)
            fprintf(stderr, "vfd-rados: flushing %s at exit failed\n", files[i]->name);
        files[i]->detached = 1;
    }
}

static herr_t H5FD__rados_close(H5FD_t *_file)
{
    H5FD_rados_t *f   = (H5FD_rados_t *)_file;
    herr_t        ret = 0;

    unregister_file(f);
    if (f->detached) {
        free(f->name);
        free(f->oid0);
        free(f);
        return 0;
    }

    if (f->par) {
        /* everyone's writes are in before rank 0 records the size and unlocks */
        int ok = wb_drain(f) == 0;
        par_agree_eof(f);
        if (!par_all_ok(f, ok))
            ret = -1;
    }
    if (file_release(f) < 0)
        ret = -1;
#ifdef H5_HAVE_PARALLEL
    if (f->par) {
        MPI_Comm_free(&f->comm);
        MPI_Comm_free(&f->hcomm);
    }
#endif
    if (debug_level())
        fprintf(stderr,
                "vfd-rados: close %s size=%" PRIu64 " reads: %" PRIu64 " calls %" PRIu64 " ops %" PRIu64
                " bytes; writes: %" PRIu64 " calls %" PRIu64 " ops %" PRIu64 " bytes; vector %" PRIu64
                " selection %" PRIu64 "\n",
                f->name, (uint64_t)f->eof, f->ncalls_read, f->nread_ops, f->nread_bytes, f->ncalls_write,
                f->nwrite_ops, f->nwrite_bytes, f->nvector_calls, f->nselection_calls);
    free(f->name);
    free(f->oid0);
    free(f);
    return ret;
}

static int H5FD__rados_cmp(const H5FD_t *_f1, const H5FD_t *_f2)
{
    const H5FD_rados_t *a = (const H5FD_rados_t *)_f1, *b = (const H5FD_rados_t *)_f2;
    int                 c;
    if (a->pool_id != b->pool_id)
        return a->pool_id < b->pool_id ? -1 : 1;
    if ((c = strcmp(a->fa.conf, b->fa.conf)))
        return c;
    if ((c = strcmp(a->fa.nspace, b->fa.nspace)))
        return c;
    return strcmp(a->name, b->name);
}

static herr_t H5FD__rados_query(const H5FD_t *_f, unsigned long *flags)
{
    const H5FD_rados_t *f = (const H5FD_rados_t *)_f;
    if (!flags)
        return 0;
    if (f && f->par)
        /* as MPI-IO: no metadata accumulator or sieve buffer, whose cached
         * bytes would go stale when another rank writes */
        *flags = H5FD_FEAT_AGGREGATE_METADATA | H5FD_FEAT_AGGREGATE_SMALLDATA | H5FD_FEAT_HAS_MPI |
                 H5FD_FEAT_DEFAULT_VFD_COMPATIBLE;
    else
        *flags = H5FD_FEAT_AGGREGATE_METADATA | H5FD_FEAT_ACCUMULATE_METADATA | H5FD_FEAT_DATA_SIEVE |
                 H5FD_FEAT_AGGREGATE_SMALLDATA | H5FD_FEAT_DEFAULT_VFD_COMPATIBLE;
    return 0;
}

static haddr_t H5FD__rados_get_eoa(const H5FD_t *_file, H5FD_mem_t type)
{
    (void)type;
    return ((const H5FD_rados_t *)_file)->eoa;
}

static herr_t H5FD__rados_set_eoa(H5FD_t *_file, H5FD_mem_t type, haddr_t addr)
{
    (void)type;
    ((H5FD_rados_t *)_file)->eoa = addr;
    return 0;
}

static haddr_t H5FD__rados_get_eof(const H5FD_t *_file, H5FD_mem_t type)
{
    (void)type;
    return ((const H5FD_rados_t *)_file)->eof;
}

static herr_t H5FD__rados_get_handle(H5FD_t *_file, hid_t fapl, void **handle)
{
    (void)fapl;
    *handle = &((H5FD_rados_t *)_file)->io;
    return 0;
}

static herr_t H5FD__rados_read(H5FD_t *_file, H5FD_mem_t type, hid_t dxpl, haddr_t addr, size_t size,
                               void *buf)
{
    H5FD_rados_t *f = (H5FD_rados_t *)_file;
    batch_t       b;
    (void)type;
    (void)dxpl;
    if (addr == HADDR_UNDEF || addr + size > f->pub.maxaddr) {
        ERR(H5E_OVERFLOW, "read at %" PRIu64 "+%zu out of range", (uint64_t)addr, size);
        return -1;
    }
    if (wb_drain(f) < 0)
        return -1;
    batch_init(&b, f);
    batch_add(&b, 1, addr, size, buf);
    return batch_finish(&b) < 0 ? -1 : 0;
}

static herr_t H5FD__rados_write(H5FD_t *_file, H5FD_mem_t type, hid_t dxpl, haddr_t addr, size_t size,
                                const void *buf)
{
    H5FD_rados_t *f = (H5FD_rados_t *)_file;
    batch_t       b;
    (void)dxpl;
    if (!f->rdwr) {
        ERR(H5E_WRITEERROR, "%s is open read-only", f->name);
        return -1;
    }
    if (addr == HADDR_UNDEF || addr + size > f->pub.maxaddr) {
        ERR(H5E_OVERFLOW, "write at %" PRIu64 "+%zu out of range", (uint64_t)addr, size);
        return -1;
    }
    /* parallel mode: metadata goes out synchronously (see top of file) */
    if (f->wb && !(f->par && type != H5FD_MEM_DRAW)) {
        /* write-behind: HDF5 may reuse buf once we return, so copy it */
        if (f->wb->err && wb_drain(f) < 0)
            return -1;
        wb_add_copy(f, addr, buf, size);
        if (f->wb->err)
            return wb_drain(f);
    }
    else {
        batch_init(&b, f);
        batch_add(&b, 0, addr, size, (char *)buf);
        if (batch_finish(&b) < 0)
            return -1;
    }
    if (addr + size > f->eof)
        f->eof = addr + size;
    return 0;
}

/* Vector I/O: HDF5 hands over many extents at once (e.g. all chunks of a
 * hyperslab). Every stripe extent of every element goes out in parallel. */
static herr_t rados_vector(H5FD_rados_t *f, int is_read, uint32_t count, H5FD_mem_t types[],
                           haddr_t addrs[], size_t sizes[], void *bufs[])
{
    batch_t    b;
    size_t     size = 0;
    haddr_t    end  = 0;
    int        sizes_done = 0, types_done = 0;
    H5FD_mem_t type = H5FD_MEM_DEFAULT;

    if (!is_read && !f->rdwr) {
        ERR(H5E_WRITEERROR, "%s is open read-only", f->name);
        return -1;
    }
    f->nvector_calls++;
    if (is_read ? wb_drain(f) < 0 : (f->wb && f->wb->err && wb_drain(f) < 0))
        return -1;
    batch_init(&b, f);
    for (uint32_t i = 0; i < count && !b.err; i++) {
        if (!types_done) {
            if (i > 0 && types[i] == H5FD_MEM_NOLIST)
                types_done = 1;
            else
                type = types[i];
        }
        /* HDF5 convention: a zero size means "the previous one for all the
         * rest", and the array may end there: never read on. */
        if (!sizes_done) {
            if (i > 0 && sizes[i] == 0)
                sizes_done = 1;
            else
                size = sizes[i];
        }
        if (!is_read && wb_ok(f, type, size))
            wb_add_copy(f, addrs[i], bufs[i], size);
        else
            batch_add(&b, is_read, addrs[i], size, bufs[i]);
        if (addrs[i] + size > end)
            end = addrs[i] + size;
    }
    if (batch_finish(&b) < 0)
        return -1;
    if (!is_read && end > f->eof)
        f->eof = end;
    return 0;
}

static herr_t H5FD__rados_read_vector(H5FD_t *_file, hid_t dxpl, uint32_t count, H5FD_mem_t types[],
                                      haddr_t addrs[], size_t sizes[], void *bufs[])
{
    (void)dxpl;
    return rados_vector((H5FD_rados_t *)_file, 1, count, types, addrs, sizes, bufs);
}

static herr_t H5FD__rados_write_vector(H5FD_t *_file, hid_t dxpl, uint32_t count, H5FD_mem_t types[],
                                       haddr_t addrs[], size_t sizes[], const void *bufs[])
{
    (void)dxpl;
    return rados_vector((H5FD_rados_t *)_file, 0, count, types, addrs, sizes, (void **)bufs);
}

/* Selection I/O. HDF5's own fallback turns a selection into a vector, cut
 * wherever either the file or the memory side is non-contiguous: a 1 MiB
 * chunk read into a wider array becomes hundreds of small reads. Here only
 * the file side decides: every file-contiguous run becomes one extent (one
 * RADOS op per stripe it touches), staged in a buffer and scattered into, or
 * gathered from, memory. All extents of all elements go out in parallel. */
typedef struct {
    hsize_t off;
    size_t  len;
} seq_t;

static int get_seqs(hid_t space, size_t elsz, size_t whole, seq_t **out, size_t *nout)
{
    seq_t *v = NULL;
    size_t n = 0, cap = 0;

    if (space == H5S_ALL || space == H5S_BLOCK) {
        v      = malloc(sizeof *v);
        v->off = 0;
        v->len = whole;
        *out   = v;
        *nout  = 1;
        return 0;
    }
    hid_t it = H5Ssel_iter_create(space, elsz, 0);
    if (it < 0)
        return -1;
    for (;;) {
        hsize_t offs[1024];
        size_t  lens[1024], nseq = 0, nelem = 0;
        if (H5Ssel_iter_get_seq_list(it, 1024, (size_t)-1, &nseq, &nelem, offs, lens) < 0) {
            H5Ssel_iter_close(it);
            free(v);
            return -1;
        }
        if (nseq == 0)
            break;
        for (size_t i = 0; i < nseq; i++) {
            if (n && v[n - 1].off + v[n - 1].len == offs[i]) {
                v[n - 1].len += lens[i];
                continue;
            }
            if (n == cap) {
                cap = cap ? cap * 2 : 64;
                v   = realloc(v, cap * sizeof *v);
            }
            v[n].off = offs[i];
            v[n].len = lens[i];
            n++;
        }
    }
    H5Ssel_iter_close(it);
    *out  = v;
    *nout = n;
    return 0;
}

typedef struct {
    char  *tmp; /* staging buffer, NULL when memory is one contiguous run */
    char  *buf;
    seq_t *mseq;
    size_t nm;
} stage_t;

static herr_t rados_selection(H5FD_rados_t *f, int is_read, H5FD_mem_t type, size_t count, hid_t mem_spaces[],
                              hid_t file_spaces[], haddr_t offsets[], size_t element_sizes[], void *bufs[])
{
    batch_t  b;
    stage_t *st   = calloc(count ? count : 1, sizeof *st);
    size_t   elsz = 0;
    void    *buf  = NULL;
    haddr_t  end  = 0;
    herr_t   ret  = 0;
    int      sizes_done = 0, bufs_done = 0;

    if (!is_read && !f->rdwr) {
        ERR(H5E_WRITEERROR, "%s is open read-only", f->name);
        free(st);
        return -1;
    }
    f->nselection_calls++;
    if (is_read ? wb_drain(f) < 0 : (f->wb && f->wb->err && wb_drain(f) < 0)) {
        free(st);
        return -1;
    }
    batch_init(&b, f);
    for (size_t i = 0; i < count && !b.err; i++) {
        /* HDF5 convention: a 0 size (or NULL buffer) means "the previous one
         * for all the rest", and the array may end there: never read on. */
        if (!sizes_done) {
            if (i > 0 && element_sizes[i] == 0)
                sizes_done = 1;
            else
                elsz = element_sizes[i];
        }
        if (!bufs_done) {
            if (i > 0 && bufs[i] == NULL)
                bufs_done = 1;
            else
                buf = bufs[i];
        }

        seq_t *fs = NULL;
        size_t nf = 0, total = 0;
        if (get_seqs(file_spaces[i], elsz, 0, &fs, &nf) < 0) {
            ERR(H5E_BADSELECT, "iterating file selection");
            ret = -1;
            break;
        }
        for (size_t k = 0; k < nf; k++)
            total += fs[k].len;
        if (debug_level() > 1)
            fprintf(stderr, "vfd-rados: %s sel %zu/%zu elsz=%zu off=%" PRIu64 " nf=%zu f0=%" PRIu64 "+%zu total=%zu\n",
                    is_read ? "read" : "write", i, count, elsz, (uint64_t)offsets[i], nf,
                    nf ? (uint64_t)fs[0].off : 0, nf ? fs[0].len : 0, total);
        if (get_seqs(mem_spaces[i], elsz, total, &st[i].mseq, &st[i].nm) < 0) {
            free(fs);
            ERR(H5E_BADSELECT, "iterating memory selection");
            ret = -1;
            break;
        }
        st[i].buf = buf;
        if (!is_read && wb_ok(f, type, total)) {
            /* small: gather into one copy, queue it, done with this element */
            char  *copy = malloc(total ? total : 1);
            size_t pos  = 0;
            for (size_t k = 0; k < st[i].nm; k++) {
                memcpy(copy + pos, (char *)buf + st[i].mseq[k].off, st[i].mseq[k].len);
                pos += st[i].mseq[k].len;
            }
            int added = 0;
            pos       = 0;
            for (size_t k = 0; k < nf; k++) {
                added += batch_add(f->wb, 0, offsets[i] + fs[k].off, fs[k].len, copy + pos);
                pos += fs[k].len;
                if (offsets[i] + fs[k].off + fs[k].len > end)
                    end = offsets[i] + fs[k].off + fs[k].len;
            }
            if (added > 0)
                f->wb->slots[f->wb->n - 1].owned = copy;
            else
                free(copy);
            free(fs);
            continue;
        }
        char *dst;
        if (st[i].nm == 1)
            dst = (char *)buf + st[i].mseq[0].off; /* contiguous: no staging */
        else {
            dst = st[i].tmp = malloc(total ? total : 1);
            if (!is_read) {
                size_t pos = 0;
                for (size_t k = 0; k < st[i].nm; k++) {
                    memcpy(dst + pos, (char *)buf + st[i].mseq[k].off, st[i].mseq[k].len);
                    pos += st[i].mseq[k].len;
                }
            }
        }
        size_t pos = 0;
        for (size_t k = 0; k < nf; k++) {
            batch_add(&b, is_read, offsets[i] + fs[k].off, fs[k].len, dst + pos);
            pos += fs[k].len;
            if (offsets[i] + fs[k].off + fs[k].len > end)
                end = offsets[i] + fs[k].off + fs[k].len;
        }
        free(fs);
    }
    if (batch_finish(&b) < 0)
        ret = -1;

    for (size_t i = 0; i < count; i++) {
        if (st[i].tmp && is_read && ret == 0) {
            size_t pos = 0;
            for (size_t k = 0; k < st[i].nm; k++) {
                memcpy((char *)st[i].buf + st[i].mseq[k].off, st[i].tmp + pos, st[i].mseq[k].len);
                pos += st[i].mseq[k].len;
            }
        }
        free(st[i].tmp);
        free(st[i].mseq);
    }
    free(st);
    if (ret == 0 && !is_read && end > f->eof)
        f->eof = end;
    return ret;
}

static herr_t H5FD__rados_read_selection(H5FD_t *_file, H5FD_mem_t type, hid_t dxpl, size_t count,
                                         hid_t mem_spaces[], hid_t file_spaces[], haddr_t offsets[],
                                         size_t element_sizes[], void *bufs[])
{
    (void)dxpl;
    return rados_selection((H5FD_rados_t *)_file, 1, type, count, mem_spaces, file_spaces, offsets, element_sizes,
                           bufs);
}

static herr_t H5FD__rados_write_selection(H5FD_t *_file, H5FD_mem_t type, hid_t dxpl, size_t count,
                                          hid_t mem_spaces[], hid_t file_spaces[], haddr_t offsets[],
                                          size_t element_sizes[], const void *bufs[])
{
    (void)dxpl;
    return rados_selection((H5FD_rados_t *)_file, 0, type, count, mem_spaces, file_spaces, offsets, element_sizes,
                           (void **)bufs);
}

/* Data written through librados is durable once acknowledged; only the size
 * needs persisting. */
static herr_t H5FD__rados_flush(H5FD_t *_file, hid_t dxpl, hbool_t closing)
{
    H5FD_rados_t *f = (H5FD_rados_t *)_file;
    (void)dxpl;
    (void)closing;
    int ok = wb_drain(f) == 0;
    if (f->par) { /* collective in parallel HDF5 */
        par_agree_eof(f);
        ok = par_all_ok(f, ok);
    }
    if (!ok)
        return -1;
    return f->rdwr ? persist_size(f) : 0;
}

static herr_t H5FD__rados_truncate(H5FD_t *_file, hid_t dxpl, hbool_t closing)
{
    H5FD_rados_t *f = (H5FD_rados_t *)_file;
    (void)dxpl;
    (void)closing;

    int ok = wb_drain(f) == 0;
    if (f->par) { /* collective: every rank's writes are in after this */
        par_agree_eof(f);
        ok = par_all_ok(f, ok);
    }
    if (!ok)
        return -1;
    if (!f->rdwr || f->eoa == f->eof)
        return 0;
    if (f->par) {
        /* rank 0 trims and records; the others take its word for it */
        int r0 = 0;
        if (f->rank == 0) {
            f->par = 0; /* run the serial path below on rank 0 only */
            f->rank = 0;
            r0      = H5FD__rados_truncate(_file, dxpl, closing) < 0 ? -1 : 0;
            f->par  = 1;
        }
        r0     = par_bcast_int(f, r0);
        f->eof = f->eoa;
        if (f->rank != 0)
            f->stored_size = f->eoa;
        return r0;
    }
    if (f->eoa < f->eof) {
        haddr_t  old   = f->eof > f->stored_size ? f->eof : f->stored_size;
        uint64_t keep  = nstripes(f, f->eoa);
        uint64_t tail  = f->eoa % f->su;
        if (remove_stripes(f, keep, nstripes(f, old)) < 0)
            return -1;
        if (keep > 0 && tail) {
            char *oid = malloc(f->oidlen);
            stripe_oid(f, keep - 1, oid);
            int r = rados_trunc(f->io, oid, tail);
            free(oid);
            if (r < 0 && r != -ENOENT) {
                ERR(H5E_SEEKERROR, "truncating %s: %s", f->name, strerror(-r));
                return -1;
            }
        }
        if (f->eoa == 0)
            rados_trunc(f->io, f->oid0, 0);
    }
    /* Growing needs no I/O: unwritten stripes read as zeros. */
    f->eof = f->eoa;
    return persist_size(f);
}

/* Cluster-wide advisory lock on stripe 0, the RADOS counterpart of flock():
 * one writer or many readers across every client of the cluster. */
static herr_t H5FD__rados_lock(H5FD_t *_file, hbool_t rw)
{
    H5FD_rados_t *f = (H5FD_rados_t *)_file;
    int           r;
    if (wb_drain(f) < 0)
        return -1;
    if (!f->fa.locking || f->rank != 0) /* parallel: rank 0 holds it for all */
        return 0;
    if (f->locked) /* taken exclusively by an open that created or truncated */
        return 0;
    if (rw)
        r = rados_lock_exclusive(f->io, f->oid0, LOCK_NAME, f->cookie, "hdf5 writer", NULL, 0);
    else
        r = rados_lock_shared(f->io, f->oid0, LOCK_NAME, f->cookie, "hdf5", "hdf5 reader", NULL, 0);
    if (r < 0)
        return lock_failed(f, r);
    f->locked = 1;
    return 0;
}

static herr_t H5FD__rados_unlock(H5FD_t *_file)
{
    H5FD_rados_t *f = (H5FD_rados_t *)_file;
    if (wb_drain(f) < 0)
        return -1;
    if (f->locked) {
        int r = rados_unlock(f->io, f->oid0, LOCK_NAME, f->cookie);
        if (r < 0 && r != -ENOENT) {
            ERR(H5E_CANTUNLOCKFILE, "unlocking %s: %s", f->name, strerror(-r));
            return -1;
        }
        f->locked = 0;
    }
    return 0;
}

static herr_t H5FD__rados_delete(const char *name, hid_t fapl_id)
{
    H5FD_rados_t f;
    uint64_t     size = 0;
    herr_t       ret  = 0;
    int          r;

    memset(&f, 0, sizeof f);
    if (resolve_fapl(fapl_id, &f.fa) < 0)
        return -1;
#ifdef H5_HAVE_PARALLEL
    /* parallel: H5Fdelete is called on every rank; rank 0 removes */
    MPI_Comm par_c    = MPI_COMM_NULL;
    if (f.fa.mpi) {
        int rk = 0, res = 0;
        par_c  = f.fa.has_comm ? f.fa.comm : MPI_COMM_WORLD;
        MPI_Comm_rank(par_c, &rk);
        if (rk != 0) {
            MPI_Bcast(&res, 1, MPI_INT, 0, par_c);
            return res;
        }
    }
#endif
    const char *obj = split_name(name, &f.fa);
    if (!*obj || !rindex_name_ok(obj)) {
        ERR(H5E_BADVALUE, *obj ? "file name too long: '%.40s...'" : "no object name in '%s'", *obj ? obj : name);
        ret = -1;
        goto done;
    }
    if (open_ioctx(&f.fa, &f.io) < 0) {
        ret = -1;
        goto done;
    }
    f.name   = (char *)obj;
    f.oidlen = strlen(obj) + 18;
    f.oid0   = malloc(f.oidlen);
    stripe_oid(&f, 0, f.oid0);
    if ((r = read_u64_xattr(f.io, f.oid0, XATTR_SIZE, &size)) < 0) {
        ERR(H5E_CANTDELETEFILE, "%s/%s: %s", f.fa.pool, obj, strerror(-r));
        ret = -1;
        goto out;
    }
    f.su = 0;
    read_u64_xattr(f.io, f.oid0, XATTR_SU, &f.su);
    if (!f.su)
        f.su = DEFAULT_STRIPE_UNIT;
    if (remove_stripes(&f, 1, nstripes(&f, size)) < 0)
        ret = -1;
    if ((r = rados_remove(f.io, f.oid0)) < 0 && r != -ENOENT) {
        ERR(H5E_CANTDELETEFILE, "removing %s: %s", f.oid0, strerror(-r));
        ret = -1;
    }
    if (f.fa.index && (r = rindex_del(f.io, obj)) < 0 && debug_level())
        fprintf(stderr, "vfd-rados: removing %s from %s: %s\n", obj, "h5rados index", strerror(-r));
out:
    free(f.oid0);
    rados_ioctx_destroy(f.io);
done:
#ifdef H5_HAVE_PARALLEL
    if (par_c != MPI_COMM_NULL) {
        int res = ret < 0 ? -1 : 0;
        MPI_Bcast(&res, 1, MPI_INT, 0, par_c);
    }
#endif
    return ret;
}

static herr_t H5FD__rados_ctl(H5FD_t *_file, uint64_t op, uint64_t flags, const void *in, void **out)
{
    (void)in;
#ifdef H5_HAVE_PARALLEL
    H5FD_rados_t *f = (H5FD_rados_t *)_file;
    if (f && f->par && out && *out) {
        switch (op) {
            case H5FD_CTL_GET_MPI_COMMUNICATOR_OPCODE:
                **(MPI_Comm **)out = f->hcomm;
                return 0;
            case H5FD_CTL_GET_MPI_INFO_OPCODE:
                **(MPI_Info **)out = MPI_INFO_NULL;
                return 0;
            case H5FD_CTL_GET_MPI_RANK_OPCODE:
                **(int **)out = f->rank;
                return 0;
            case H5FD_CTL_GET_MPI_SIZE_OPCODE:
                **(int **)out = f->nranks;
                return 0;
            case H5FD_CTL_GET_MPI_FILE_SYNC_OPCODE:
                **(bool **)out = false; /* acknowledged RADOS writes are visible */
                return 0;
        }
    }
#else
    (void)_file;
    (void)out;
#endif
    if (flags & H5FD_CTL_FAIL_IF_UNKNOWN_FLAG) {
        ERR(H5E_FCNTL, "unknown ctl op %" PRIu64, op);
        return -1;
    }
    return 0;
}

static const H5FD_class_t H5FD_rados_g = {
    H5FD_CLASS_VERSION,
    H5FD_RADOS_VALUE,
    H5FD_RADOS_NAME,
    RADOS_MAXADDR,
    H5F_CLOSE_WEAK,
    H5FD__rados_term,
    NULL, /* sb_size: no driver info in the superblock, so files stay portable */
    NULL,
    NULL,
    sizeof(H5FD_rados_fapl_t),
    H5FD__rados_fapl_get,
    H5FD__rados_fapl_copy,
    H5FD__rados_fapl_free,
    0,
    NULL,
    NULL,
    H5FD__rados_open,
    H5FD__rados_close,
    H5FD__rados_cmp,
    H5FD__rados_query,
    NULL, /* get_type_map */
    NULL, /* alloc */
    NULL, /* free */
    H5FD__rados_get_eoa,
    H5FD__rados_set_eoa,
    H5FD__rados_get_eof,
    H5FD__rados_get_handle,
    H5FD__rados_read,
    H5FD__rados_write,
    H5FD__rados_read_vector,
    H5FD__rados_write_vector,
    H5FD__rados_read_selection,
    H5FD__rados_write_selection,
    H5FD__rados_flush,
    H5FD__rados_truncate,
    H5FD__rados_lock,
    H5FD__rados_unlock,
    H5FD__rados_delete,
    H5FD__rados_ctl,
    H5FD_FLMAP_DICHOTOMY,
};

/* ---------------------------------------------------------- public API */

hid_t H5FD_rados_init(void)
{
    if (H5FD_RADOS_g == H5I_INVALID_HID || H5Iis_valid(H5FD_RADOS_g) <= 0) {
        htri_t reg = H5FDis_driver_registered_by_value(H5FD_RADOS_VALUE);
        if (reg > 0)
            H5FD_RADOS_g = H5FDregister(&H5FD_rados_g); /* returns the existing id */
        else
            H5FD_RADOS_g = H5FDregister(&H5FD_rados_g);
    }
    return H5FD_RADOS_g;
}

herr_t H5Pset_fapl_rados(hid_t fapl_id, const H5FD_rados_fapl_t *fa)
{
    H5FD_rados_fapl_t def;
    if (!fa) {
        memset(&def, 0, sizeof def);
        def.locking   = -1;
        def.writeback = -1;
        def.mpi       = -1;
        def.index     = -1;
        fa          = &def;
    }
    hid_t id = H5FD_rados_init();
    if (id < 0)
        return -1;
    return H5Pset_driver(fapl_id, id, fa);
}

#ifdef H5_HAVE_PARALLEL
herr_t H5Pset_fapl_rados_mpi(hid_t fapl_id, const H5FD_rados_fapl_t *fa, MPI_Comm comm)
{
    H5FD_rados_fapl_t v;
    if (fa)
        v = *fa;
    else {
        memset(&v, 0, sizeof v);
        v.locking   = -1;
        v.writeback = -1;
        v.index     = -1;
    }
    v.mpi      = 1;
    v.has_comm = 1;
    v.comm     = comm;
    return H5Pset_fapl_rados(fapl_id, &v);
}
#endif

/* Dynamic loading: HDF5_DRIVER=rados with HDF5_PLUGIN_PATH set. */
H5PL_type_t H5PLget_plugin_type(void)
{
    return H5PL_TYPE_VFD;
}

const void *H5PLget_plugin_info(void)
{
    return &H5FD_rados_g;
}
