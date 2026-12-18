/*
 * End-to-end test of H5FDrados: create, chunked write, in-place overwrite,
 * append (extend), read back and verify, a lock conflict from a second
 * process, delete.
 *
 * Copyright (c) 2026 Clyso Technologies Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * usage: h5rados_test [name] [rows]   (pool etc. from HDF5_DRIVER_CONFIG/env)
 */
#include "H5FDrados.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define COLS     4096
#define CHUNK_R  256
#define CHUNK_C  1024 /* 256 x 1024 x 4 B = 1 MiB chunks */

#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if ((x) < 0) {                                                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                                    \
            H5Eprint2(H5E_DEFAULT, stderr);                                                                  \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int32_t val(hsize_t r, hsize_t c)
{
    return (int32_t)(r * 7919u + c);
}

/* SELECTION_IO=1: let HDF5 hand all chunks of a call to the driver as one vector */
static hid_t dxpl(void)
{
    static hid_t p = H5I_INVALID_HID;
    if (p == H5I_INVALID_HID) {
        p = H5Pcreate(H5P_DATASET_XFER);
        if (getenv("SELECTION_IO") && atoi(getenv("SELECTION_IO")))
            CHECK(H5Pset_selection_io(p, H5D_SELECTION_IO_MODE_ON));
    }
    return p;
}

static hid_t fapl(void)
{
    hid_t p = H5Pcreate(H5P_FILE_ACCESS);
    /* TEST_SEC2=1: HDF5's POSIX driver on a local path, as a baseline */
    if (getenv("TEST_SEC2") && atoi(getenv("TEST_SEC2")))
        CHECK(H5Pset_fapl_sec2(p));
    else
        CHECK(H5Pset_fapl_rados(p, NULL));
    /* chunks that fit the chunk cache bypass selection I/O: switch it off */
    if (getenv("SELECTION_IO") && atoi(getenv("SELECTION_IO")))
        CHECK(H5Pset_cache(p, 0, 0, 0, 1.0));
    return p;
}

static void write_rows(hid_t ds, hsize_t r0, hsize_t nrows, int negate)
{
    int32_t *buf = malloc(nrows * COLS * sizeof *buf);
    for (hsize_t r = 0; r < nrows; r++)
        for (hsize_t c = 0; c < COLS; c++)
            buf[r * COLS + c] = negate ? -val(r0 + r, c) : val(r0 + r, c);
    hsize_t start[2] = {r0, 0}, count[2] = {nrows, COLS};
    hid_t   fs = H5Dget_space(ds);
    CHECK(H5Sselect_hyperslab(fs, H5S_SELECT_SET, start, NULL, count, NULL));
    hid_t ms = H5Screate_simple(2, count, NULL);
    CHECK(H5Dwrite(ds, H5T_NATIVE_INT32, ms, fs, dxpl(), buf));
    if (getenv("SELECTION_IO")) {
        uint32_t cause = 0, mode = 0;
        H5Pget_no_selection_io_cause(dxpl(), &cause);
        H5Pget_actual_selection_io_mode(dxpl(), &mode);
        static int once;
        if (!once++)
            fprintf(stderr, "selection io: actual mode %u, no-selection cause 0x%x\n", mode, cause);
    }
    H5Sclose(ms);
    H5Sclose(fs);
    free(buf);
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "--try-open")) {
        H5Eset_auto2(H5E_DEFAULT, NULL, NULL);
        hid_t f2 = H5Fopen(argv[2], H5F_ACC_RDWR, fapl());
        return f2 < 0 ? 0 : 1;
    }
    const char *name  = argc > 1 ? argv[1] : "h5rados_test.h5";
    hsize_t     rows  = argc > 2 ? strtoull(argv[2], NULL, 10) : 16384;
    hsize_t     extra = 1024;
    hsize_t     ow0 = rows / 3, own = 300; /* overwrite rows [ow0, ow0+own) */
    double      t;

    hid_t fa = fapl();

    /* 1. create + write */
    t           = now();
    hid_t   f   = H5Fcreate(name, H5F_ACC_TRUNC, H5P_DEFAULT, fa);
    CHECK(f);
    hsize_t dims[2] = {rows, COLS}, maxd[2] = {H5S_UNLIMITED, COLS}, chunk[2] = {CHUNK_R, CHUNK_C};
    hid_t   sp = H5Screate_simple(2, dims, maxd);
    hid_t   dc = H5Pcreate(H5P_DATASET_CREATE);
    CHECK(H5Pset_chunk(dc, 2, chunk));
    hid_t ds = H5Dcreate2(f, "grid", H5T_NATIVE_INT32, sp, H5P_DEFAULT, dc, H5P_DEFAULT);
    CHECK(ds);
    for (hsize_t r = 0; r < rows; r += 2048)
        write_rows(ds, r, rows - r < 2048 ? rows - r : 2048, 0);
    H5Dclose(ds);
    H5Pclose(dc);
    H5Sclose(sp);
    CHECK(H5Fclose(f));
    double mb = rows * COLS * 4.0 / (1 << 20);
    printf("create+write  %8.1f MiB  %6.2f s  %8.1f MiB/s\n", mb, now() - t, mb / (now() - t));

    /* 2. a second process must not get a write lock while we hold one */
    f = H5Fopen(name, H5F_ACC_RDWR, fa);
    CHECK(f);
    /* librados threads do not survive fork(): exec a fresh process */
    pid_t pid = fork();
    if (pid == 0) {
        execl("/proc/self/exe", argv[0], "--try-open", name, (char *)NULL);
        _exit(2);
    }
    int status;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "FAIL: second writer was not refused by the RADOS lock\n");
        return 1;
    }
    printf("lock          second writer refused: ok\n");

    /* 3. in-place overwrite of a band in the middle, then append rows */
    t  = now();
    ds = H5Dopen2(f, "grid", H5P_DEFAULT);
    write_rows(ds, ow0, own, 1);
    hsize_t nd[2] = {rows + extra, COLS};
    CHECK(H5Dset_extent(ds, nd));
    write_rows(ds, rows, extra, 0);
    int   gen = 2;
    hid_t as  = H5Screate(H5S_SCALAR);
    hid_t at  = H5Acreate2(ds, "generation", H5T_NATIVE_INT, as, H5P_DEFAULT, H5P_DEFAULT);
    CHECK(H5Awrite(at, H5T_NATIVE_INT, &gen));
    H5Aclose(at);
    H5Sclose(as);
    H5Dclose(ds);
    CHECK(H5Fclose(f));
    printf("overwrite+append %5llu + %llu rows %6.2f s\n", (unsigned long long)own,
           (unsigned long long)extra, now() - t);

    /* 4. read back everything from a fresh open and verify */
    t = now();
    f = H5Fopen(name, H5F_ACC_RDONLY, fa);
    CHECK(f);
    ds         = H5Dopen2(f, "grid", H5P_DEFAULT);
    hid_t fs   = H5Dget_space(ds);
    hsize_t got[2];
    H5Sget_simple_extent_dims(fs, got, NULL);
    if (got[0] != rows + extra) {
        fprintf(stderr, "FAIL: extent %llu, want %llu\n", (unsigned long long)got[0],
                (unsigned long long)(rows + extra));
        return 1;
    }
    size_t   n   = (size_t)got[0] * COLS;
    int32_t *buf = malloc(n * sizeof *buf);
    CHECK(H5Dread(ds, H5T_NATIVE_INT32, H5S_ALL, H5S_ALL, dxpl(), buf));
    double tr = now() - t;
    size_t bad = 0;
    for (hsize_t r = 0; r < got[0]; r++)
        for (hsize_t c = 0; c < COLS; c++) {
            int32_t want = (r >= ow0 && r < ow0 + own) ? -val(r, c) : val(r, c);
            if (buf[r * COLS + c] != want && bad++ < 5)
                fprintf(stderr, "mismatch at (%llu,%llu): %d != %d\n", (unsigned long long)r,
                        (unsigned long long)c, buf[r * COLS + c], want);
        }
    free(buf);
    at = H5Aopen(ds, "generation", H5P_DEFAULT);
    CHECK(H5Aread(at, H5T_NATIVE_INT, &gen));
    H5Aclose(at);
    H5Sclose(fs);
    H5Dclose(ds);
    CHECK(H5Fclose(f));
    mb = n * 4.0 / (1 << 20);
    printf("read+verify   %8.1f MiB  %6.2f s  %8.1f MiB/s  mismatches=%zu gen=%d\n", mb, tr, mb / tr, bad,
           gen);
    if (bad || gen != 2)
        return 1;

    /* 5. delete */
    if (getenv("KEEP") == NULL) {
        CHECK(H5Fdelete(name, fa));
        H5Eset_auto2(H5E_DEFAULT, NULL, NULL);
        if (H5Fopen(name, H5F_ACC_RDONLY, fa) >= 0) {
            fprintf(stderr, "FAIL: file still opens after H5Fdelete\n");
            return 1;
        }
        printf("delete        ok\n");
    }
    H5Pclose(fa);
    printf("PASS\n");
    return 0;
}
