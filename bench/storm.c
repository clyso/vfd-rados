/*
 * storm: every MPI rank creates and closes K small HDF5 files through
 * h5fd-rados (one tiny dataset each), as a file-per-process checkpoint
 * does. Reports files/s across all ranks.
 *
 * Copyright (c) 2026 Clyso Technologies Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 *   mpirun -n R storm PREFIX K
 * Driver config from HDF5_DRIVER_CONFIG (e.g. "pool=h5,index=0").
 * STORM_FLAT=1: every rank in one directory (PREFIX/); STORM_DEL=1: after
 * each odd-numbered file, delete the one before it (H5Fdelete), so half the
 * files remain and deletes race with index splits.
 */
#include <hdf5.h>
#include <mpi.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    int rank, nranks;
    MPI_Init(&argc, &argv);
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    MPI_Comm_size(MPI_COMM_WORLD, &nranks);
    if (argc < 3) {
        MPI_Finalize();
        return 2;
    }
    int         k   = atoi(argv[2]);
    const char *cfg = getenv("HDF5_DRIVER_CONFIG");
    hid_t       fa  = H5Pcreate(H5P_FILE_ACCESS);
    if (H5Pset_driver_by_name(fa, "rados", cfg ? cfg : "") < 0)
        MPI_Abort(MPI_COMM_WORLD, 1);
    hsize_t dims[1] = {16};
    hid_t   sp      = H5Screate_simple(1, dims, NULL);
    int     v[16]   = {0};

    MPI_Barrier(MPI_COMM_WORLD);
    double t0 = MPI_Wtime();
    int flat = getenv("STORM_FLAT") && atoi(getenv("STORM_FLAT"));
    int del  = getenv("STORM_DEL") && atoi(getenv("STORM_DEL"));
    for (int i = 0; i < k; i++) {
        char name[512], prev[512];
        if (flat) {
            snprintf(name, sizeof name, "%s/r%04d_f%05d.h5", argv[1], rank, i);
            snprintf(prev, sizeof prev, "%s/r%04d_f%05d.h5", argv[1], rank, i - 1);
        }
        else {
            snprintf(name, sizeof name, "%s/r%04d/f%05d.h5", argv[1], rank, i);
            snprintf(prev, sizeof prev, "%s/r%04d/f%05d.h5", argv[1], rank, i - 1);
        }
        hid_t f = H5Fcreate(name, H5F_ACC_TRUNC, H5P_DEFAULT, fa);
        if (f < 0)
            MPI_Abort(MPI_COMM_WORLD, 1);
        hid_t d = H5Dcreate2(f, "x", H5T_NATIVE_INT, sp, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
        H5Dwrite(d, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, v);
        H5Dclose(d);
        H5Fclose(f);
        if (del && i % 2 == 1 && H5Fdelete(prev, fa) < 0)
            MPI_Abort(MPI_COMM_WORLD, 1);
    }
    double t = MPI_Wtime() - t0, tmax;
    MPI_Reduce(&t, &tmax, 1, MPI_DOUBLE, MPI_MAX, 0, MPI_COMM_WORLD);
    if (!rank)
        printf("storm ranks=%-3d files=%-6d %6.2f s  %7.0f files/s  (%s)\n", nranks, k * nranks, tmax,
               k * nranks / tmax, cfg ? cfg : "");
    MPI_Finalize();
    return 0;
}
