/*
 * Create a file in RADOS from C, with the driver linked in: the example in
 * the README.
 *
 * Copyright (c) 2026 Clyso Technologies Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 *   example_create POOL NAME
 */
#include <H5FDrados.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: example_create POOL NAME\n");
        return 2;
    }
    H5FD_rados_fapl_t fa = {0};
    snprintf(fa.pool, sizeof fa.pool, "%s", argv[1]);
    fa.locking = fa.writeback = fa.mpi = fa.index = -1; /* -1: default */
    hid_t fapl = H5Pcreate(H5P_FILE_ACCESS);
    if (H5Pset_fapl_rados(fapl, &fa) < 0)
        return 1;
    hid_t f = H5Fcreate(argv[2], H5F_ACC_TRUNC, H5P_DEFAULT, fapl);
    if (f < 0)
        return 1;
    hsize_t dims[1] = {1000};
    hid_t   sp      = H5Screate_simple(1, dims, NULL);
    hid_t   d       = H5Dcreate2(f, "x", H5T_NATIVE_INT, sp, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    int     v[1000];
    for (int i = 0; i < 1000; i++)
        v[i] = i;
    herr_t r = H5Dwrite(d, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, v);
    H5Dclose(d);
    H5Sclose(sp);
    H5Pclose(fapl);
    return (H5Fclose(f) < 0 || r < 0) ? 1 : 0;
}
