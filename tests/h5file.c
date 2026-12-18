/*
 * h5file: make, check, hold open and delete small HDF5 files through
 * whatever driver HDF5_DRIVER / HDF5_DRIVER_CONFIG select, for the tests.
 *
 * Copyright (c) 2026 Clyso Technologies Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 *   h5file write NAME N    create NAME: dataset "x" = 0..N-1 (int64), attribute "n"
 *   h5file verify NAME N   open NAME read-only and check what write made
 *   h5file hold NAME       open NAME read-write, print "held", close at EOF on stdin
 *   h5file delete NAME     H5Fdelete(NAME)
 * Exits 0 on success, 1 on failure.
 */
#include <hdf5.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int do_write(const char *name, long n)
{
    hid_t f = H5Fcreate(name, H5F_ACC_TRUNC, H5P_DEFAULT, H5P_DEFAULT);
    if (f < 0)
        return 1;
    hsize_t  dims[1] = {(hsize_t)(n > 0 ? n : 1)};
    hid_t    sp      = H5Screate_simple(1, dims, NULL);
    int64_t *v       = malloc(dims[0] * sizeof *v);
    for (hsize_t i = 0; i < dims[0]; i++)
        v[i] = (int64_t)i;
    hid_t d  = H5Dcreate2(f, "x", H5T_NATIVE_INT64, sp, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    int   ok = d >= 0 && H5Dwrite(d, H5T_NATIVE_INT64, H5S_ALL, H5S_ALL, H5P_DEFAULT, v) >= 0;
    hid_t as = H5Screate(H5S_SCALAR);
    hid_t a  = H5Acreate2(f, "n", H5T_NATIVE_LONG, as, H5P_DEFAULT, H5P_DEFAULT);
    ok       = ok && a >= 0 && H5Awrite(a, H5T_NATIVE_LONG, &n) >= 0;
    H5Aclose(a);
    H5Sclose(as);
    H5Dclose(d);
    H5Sclose(sp);
    free(v);
    ok = H5Fclose(f) >= 0 && ok;
    return ok ? 0 : 1;
}

static int do_verify(const char *name, long n)
{
    hid_t f = H5Fopen(name, H5F_ACC_RDONLY, H5P_DEFAULT);
    if (f < 0)
        return 1;
    long  got = -1;
    hid_t a   = H5Aopen(f, "n", H5P_DEFAULT);
    if (a < 0 || H5Aread(a, H5T_NATIVE_LONG, &got) < 0 || got != n) {
        fprintf(stderr, "h5file: %s: attribute n is %ld, want %ld\n", name, got, n);
        return 1;
    }
    H5Aclose(a);
    hid_t    d   = H5Dopen2(f, "x", H5P_DEFAULT);
    size_t   cnt = (size_t)(n > 0 ? n : 1);
    int64_t *v   = calloc(cnt, sizeof *v);
    if (d < 0 || H5Dread(d, H5T_NATIVE_INT64, H5S_ALL, H5S_ALL, H5P_DEFAULT, v) < 0)
        return 1;
    for (size_t i = 0; i < cnt; i++)
        if (v[i] != (int64_t)i) {
            fprintf(stderr, "h5file: %s: x[%zu] is %lld\n", name, i, (long long)v[i]);
            return 1;
        }
    free(v);
    H5Dclose(d);
    return H5Fclose(f) < 0;
}

static int do_hold(const char *name)
{
    hid_t f = H5Fopen(name, H5F_ACC_RDWR, H5P_DEFAULT);
    if (f < 0)
        return 1;
    printf("held\n");
    fflush(stdout);
    while (getchar() != EOF)
        ;
    return H5Fclose(f) < 0;
}

int main(int argc, char **argv)
{
    if (argc >= 4 && !strcmp(argv[1], "write"))
        return do_write(argv[2], atol(argv[3]));
    if (argc >= 4 && !strcmp(argv[1], "verify"))
        return do_verify(argv[2], atol(argv[3]));
    if (argc >= 3 && !strcmp(argv[1], "hold"))
        return do_hold(argv[2]);
    if (argc >= 3 && !strcmp(argv[1], "delete"))
        return H5Fdelete(argv[2], H5P_DEFAULT) < 0;
    fprintf(stderr, "usage: h5file write|verify NAME N | hold NAME | delete NAME\n");
    return 2;
}
