/*
 * The file index shared by the h5fd-rados driver and the h5rados tool.
 *
 * Copyright (c) 2026 Clyso Technologies Inc.
 *
 * Each pool namespace holds RADOS_INDEX_SHARDS objects, "h5rados.index.NN".
 * A file's entry lives in the shard its name hashes to (FNV-1a): one object
 * applies its updates one at a time on one OSD, which capped a 16-rank
 * create storm with a single index object. The omap key is the file's name
 * (without the ".<stripe>" suffix); the value is 24 bytes: size, stripe unit,
 * mtime in ms since the epoch, each u64 little endian. omap keys come back
 * sorted, so listing a "directory" is a prefix query on every shard, merged.
 *
 * The index is a convenience, not the truth: stripe 0's xattrs are. A failed
 * index update never fails file I/O, and "h5rados reindex" rebuilds the index
 * from a scan of the namespace.
 */
#ifndef RADOS_INDEX_H
#define RADOS_INDEX_H

#include <errno.h>
#include <rados/librados.h>
#include <stdint.h>
#include <string.h>
#include <sys/time.h>

#define RADOS_INDEX_PREFIX  "h5rados.index."
#define RADOS_INDEX_SHARDS  16
#define RADOS_INDEX_VAL_LEN 24
#define RADOS_INDEX_OIDLEN  32

static inline void rindex_shard_oid(unsigned shard, char *buf)
{
    static const char hex[] = "0123456789abcdef";
    size_t            n     = strlen(RADOS_INDEX_PREFIX);
    memcpy(buf, RADOS_INDEX_PREFIX, n);
    buf[n]     = hex[(shard >> 4) & 15];
    buf[n + 1] = hex[shard & 15];
    buf[n + 2] = '\0';
}

/* The shard object holding name's entry. */
static inline void rindex_oid(const char *name, char *buf)
{
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        h = (h ^ *p) * 16777619u;
    rindex_shard_oid(h % RADOS_INDEX_SHARDS, buf);
}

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

/* Record (or update) a file's entry. Returns 0 or -errno. */
static inline int rindex_put(rados_ioctx_t io, const char *name, uint64_t size, uint64_t su, uint64_t mtime_ms)
{
    unsigned char val[RADOS_INDEX_VAL_LEN];
    rindex_le64(val, size);
    rindex_le64(val + 8, su);
    rindex_le64(val + 16, mtime_ms);
    const char      *keys[1] = {name};
    const char      *vals[1] = {(const char *)val};
    size_t           lens[1] = {sizeof val};
    rados_write_op_t op      = rados_create_write_op();
    rados_write_op_create(op, LIBRADOS_CREATE_IDEMPOTENT, NULL);
    rados_write_op_omap_set(op, keys, vals, lens, 1);
    char oid[RADOS_INDEX_OIDLEN];
    rindex_oid(name, oid);
    int r = rados_write_op_operate(op, io, oid, NULL, 0);
    rados_release_write_op(op);
    return r;
}

/* As rindex_put, asynchronously: the caller waits on *c (and then releases
 * *c and *op) whenever it likes. Returns 0 or -errno from submission. */
static inline int rindex_put_aio(rados_ioctx_t io, const char *name, uint64_t size, uint64_t su,
                                 uint64_t mtime_ms, rados_write_op_t *op, rados_completion_t *c)
{
    unsigned char val[RADOS_INDEX_VAL_LEN];
    rindex_le64(val, size);
    rindex_le64(val + 8, su);
    rindex_le64(val + 16, mtime_ms);
    const char *keys[1] = {name};
    const char *vals[1] = {(const char *)val};
    size_t      lens[1] = {sizeof val};
    *op                 = rados_create_write_op();
    rados_write_op_create(*op, LIBRADOS_CREATE_IDEMPOTENT, NULL);
    rados_write_op_omap_set(*op, keys, vals, lens, 1); /* copies the buffers */
    rados_aio_create_completion2(NULL, NULL, c);
    char oid[RADOS_INDEX_OIDLEN];
    rindex_oid(name, oid);
    int r = rados_aio_write_op_operate(*op, io, *c, oid, NULL, 0);
    if (r < 0) {
        rados_aio_release(*c);
        rados_release_write_op(*op);
    }
    return r;
}

/* Drop a file's entry. Returns 0 or -errno (a missing index is not an error). */
static inline int rindex_del(rados_ioctx_t io, const char *name)
{
    const char      *keys[1] = {name};
    rados_write_op_t op      = rados_create_write_op();
    rados_write_op_omap_rm_keys(op, keys, 1);
    char oid[RADOS_INDEX_OIDLEN];
    rindex_oid(name, oid);
    int r = rados_write_op_operate(op, io, oid, NULL, 0);
    rados_release_write_op(op);
    return r == -ENOENT ? 0 : r;
}

#endif
