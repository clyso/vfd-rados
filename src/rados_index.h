/*
 * The file index shared by the h5fd-rados driver and the h5rados tool.
 *
 * Copyright (c) 2026 Clyso Technologies Inc.
 *
 * Each pool namespace holds one object, "h5rados.index". Its omap has a key
 * per file (the file's name, without the ".<stripe>" suffix) and a 24-byte
 * value: size, stripe unit, mtime in ms since the epoch, each u64 little
 * endian. omap keys come back sorted, so listing a "directory" is a prefix
 * query.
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

#define RADOS_INDEX_OID     "h5rados.index"
#define RADOS_INDEX_VAL_LEN 24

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
    int r = rados_write_op_operate(op, io, RADOS_INDEX_OID, NULL, 0);
    rados_release_write_op(op);
    return r;
}

/* Drop a file's entry. Returns 0 or -errno (a missing index is not an error). */
static inline int rindex_del(rados_ioctx_t io, const char *name)
{
    const char      *keys[1] = {name};
    rados_write_op_t op      = rados_create_write_op();
    rados_write_op_omap_rm_keys(op, keys, 1);
    int r = rados_write_op_operate(op, io, RADOS_INDEX_OID, NULL, 0);
    rados_release_write_op(op);
    return r == -ENOENT ? 0 : r;
}

#endif
