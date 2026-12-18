/*
 * vpic_bench: h5bench-style VPIC-IO write/read, plus a metadata phase, for
 * comparing HDF5 storage back ends under MPI.
 *
 * Copyright (c) 2026 Clyso Technologies Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 *   mpirun -n R vpic_bench MODE NAME [particles_per_rank] [meta_datasets]
 *
 * MODE
 *   vol   HDF5 RADOS VOL connector (HDFGroup/vol-rados), one shared object
 *         namespace; datasets chunked at the per-rank slice (no read-modify-
 *         write). Needs a binary built with -DWITH_VOL_RADOS.
 *   vfd   h5fd-rados VFD, one file per rank (HDF5_DRIVER_CONFIG gives pool).
 *   vfdsh h5fd-rados VFD in parallel mode (mpi=1), one shared file.
 *   mpio  HDF5 MPI-IO driver, one shared file (local path).
 *   fpp   HDF5 sec2 driver, one file per rank (local path).
 *
 * Phases (times are the slowest rank's, between barriers):
 *   write  create file, 8 datasets (VPIC: id1,id2 int32; x,y,z,px,py,pz f32),
 *          write own slice, close
 *   read   open, read own slice of all 8, verify, close
 *   meta   create meta_datasets small (16 x int32) datasets in a group,
 *          then open each again; ops/s counted across all ranks' files
 */
#include <hdf5.h>
#include <mpi.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef WITH_VOL_RADOS
#include <H5VLrados_public.h>
#endif

#define NDS 8
static const char *dsname[NDS] = {"id1", "id2", "x", "y", "z", "px", "py", "pz"};

static int rank, nranks;
static const char *mode;

#define CHECK(x)                                                                                    \
    do {                                                                                            \
        if ((x) < 0) {                                                                              \
            fprintf(stderr, "rank %d: FAIL %s:%d: %s\n", rank, __FILE__, __LINE__, #x);             \
            MPI_Abort(MPI_COMM_WORLD, 1);                                                           \
        }                                                                                           \
    } while (0)

static int shared(void) { return !strcmp(mode, "vol") || !strcmp(mode, "mpio") || !strcmp(mode, "vfdsh"); }

static hid_t fapl(void)
{
    hid_t p = H5Pcreate(H5P_FILE_ACCESS);
    if (!strcmp(mode, "vol")) {
#ifdef WITH_VOL_RADOS
        CHECK(H5Pset_fapl_rados(p, MPI_COMM_WORLD, MPI_INFO_NULL));
#else
        fprintf(stderr, "built without WITH_VOL_RADOS\n");
        MPI_Abort(MPI_COMM_WORLD, 1);
#endif
    } else if (!strcmp(mode, "mpio")) {
        CHECK(H5Pset_fapl_mpio(p, MPI_COMM_WORLD, MPI_INFO_NULL));
        CHECK(H5Pset_all_coll_metadata_ops(p, 1));
        CHECK(H5Pset_coll_metadata_write(p, 1));
    } else if (!strcmp(mode, "vfd") || !strcmp(mode, "vfdsh")) {
        const char *cfg = getenv("HDF5_DRIVER_CONFIG");
        char        buf[1024];
        snprintf(buf, sizeof buf, "%s%s", cfg ? cfg : "", strcmp(mode, "vfdsh") ? "" : ",mpi=1");
        CHECK(H5Pset_driver_by_name(p, "rados", buf));
        /* COLLMD=1: collective metadata reads (rank 0 reads, broadcasts) and
         * writes (dirty metadata handed over as one vector) */
        if (!strcmp(mode, "vfdsh") && getenv("COLLMD") && atoi(getenv("COLLMD"))) {
            CHECK(H5Pset_all_coll_metadata_ops(p, 1));
            CHECK(H5Pset_coll_metadata_write(p, 1));
        }
    } else if (!strcmp(mode, "fpp")) {
        CHECK(H5Pset_fapl_sec2(p));
    } else {
        fprintf(stderr, "unknown mode %s\n", mode);
        MPI_Abort(MPI_COMM_WORLD, 1);
    }
    return p;
}

static hid_t dxpl(void)
{
    hid_t p = H5Pcreate(H5P_DATASET_XFER);
    if (!strcmp(mode, "mpio"))
        CHECK(H5Pset_dxpl_mpio(p, H5FD_MPIO_COLLECTIVE));
    if (!strcmp(mode, "vfd") || !strcmp(mode, "vfdsh"))
        CHECK(H5Pset_selection_io(p, H5D_SELECTION_IO_MODE_ON));
    return p;
}

static void filename(char *buf, size_t n, const char *base)
{
    if (shared())
        snprintf(buf, n, "%s", base);
    else
        snprintf(buf, n, "%s.r%04d", base, rank);
}

static int32_t ival(int d, uint64_t i) { return (int32_t)(i * 2654435761u + (uint32_t)d); }
static float   fval(int d, uint64_t i) { return (float)(i % 100003) * 0.5f + (float)d; }

static double phase_end(double t0)
{
    double t = MPI_Wtime() - t0, m;
    MPI_Allreduce(&t, &m, 1, MPI_DOUBLE, MPI_MAX, MPI_COMM_WORLD);
    return m;
}

int main(int argc, char **argv)
{
    MPI_Init(&argc, &argv);
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    MPI_Comm_size(MPI_COMM_WORLD, &nranks);
    if (argc < 3) {
        if (!rank)
            fprintf(stderr, "usage: vpic_bench vol|vfd|vfdsh|mpio|fpp NAME [particles_per_rank] [meta_datasets]\n");
        MPI_Finalize();
        return 2;
    }
    mode              = argv[1];
    const char *base  = argv[2];
    uint64_t    n     = argc > 3 ? strtoull(argv[3], NULL, 10) : (1u << 20);
    int         nmeta = argc > 4 ? atoi(argv[4]) : 0;

#ifdef WITH_VOL_RADOS
    if (!strcmp(mode, "vol"))
        CHECK(H5VLrados_init(getenv("HDF5_RADOS_ID"), getenv("HDF5_RADOS_CONF"), getenv("HDF5_RADOS_POOL")));
#endif

    char fname[512];
    filename(fname, sizeof fname, base);
    uint64_t total = shared() ? n * (uint64_t)nranks : n;
    uint64_t off   = shared() ? n * (uint64_t)rank : 0;
    hid_t    xfer  = dxpl();

    void *buf[NDS];
    for (int d = 0; d < NDS; d++) {
        buf[d] = malloc(n * 4);
        for (uint64_t i = 0; i < n; i++) {
            if (d < 2)
                ((int32_t *)buf[d])[i] = ival(d, off + i);
            else
                ((float *)buf[d])[i] = fval(d, off + i);
        }
    }

    /* write */
    MPI_Barrier(MPI_COMM_WORLD);
    double t0 = MPI_Wtime();
    hid_t  fa = fapl();
    hid_t  f  = H5Fcreate(fname, H5F_ACC_TRUNC, H5P_DEFAULT, fa);
    CHECK(f);
    hsize_t dims[1] = {total}, start[1] = {off}, count[1] = {n}, chunk[1] = {n};
    hid_t   fs = H5Screate_simple(1, dims, NULL);
    hid_t   ms = H5Screate_simple(1, count, NULL);
    hid_t   dc = H5Pcreate(H5P_DATASET_CREATE);
    if (!strcmp(mode, "vol"))
        CHECK(H5Pset_chunk(dc, 1, chunk));
    CHECK(H5Sselect_hyperslab(fs, H5S_SELECT_SET, start, NULL, count, NULL));
    for (int d = 0; d < NDS; d++) {
        hid_t ds = H5Dcreate2(f, dsname[d], d < 2 ? H5T_NATIVE_INT32 : H5T_NATIVE_FLOAT, fs, H5P_DEFAULT, dc,
                              H5P_DEFAULT);
        CHECK(ds);
        CHECK(H5Dwrite(ds, d < 2 ? H5T_NATIVE_INT32 : H5T_NATIVE_FLOAT, ms, fs, xfer, buf[d]));
        CHECK(H5Dclose(ds));
    }
    CHECK(H5Fclose(f));
    double tw = phase_end(t0);

    /* read */
    for (int d = 0; d < NDS; d++)
        memset(buf[d], 0, n * 4);
    MPI_Barrier(MPI_COMM_WORLD);
    t0 = MPI_Wtime();
    f  = H5Fopen(fname, H5F_ACC_RDONLY, fa);
    CHECK(f);
    for (int d = 0; d < NDS; d++) {
        hid_t ds = H5Dopen2(f, dsname[d], H5P_DEFAULT);
        CHECK(ds);
        CHECK(H5Dread(ds, d < 2 ? H5T_NATIVE_INT32 : H5T_NATIVE_FLOAT, ms, fs, xfer, buf[d]));
        CHECK(H5Dclose(ds));
    }
    CHECK(H5Fclose(f));
    double tr = phase_end(t0);
    long   bad = 0, allbad;
    for (int d = 0; d < NDS; d++)
        for (uint64_t i = 0; i < n; i++)
            bad += d < 2 ? ((int32_t *)buf[d])[i] != ival(d, off + i) : ((float *)buf[d])[i] != fval(d, off + i);
    MPI_Allreduce(&bad, &allbad, 1, MPI_LONG, MPI_SUM, MPI_COMM_WORLD);

    /* metadata: many small datasets */
    double tmc = 0, tmo = 0;
    if (nmeta > 0) {
        char mname[600];
        snprintf(mname, sizeof mname, "%s.meta", base);
        filename(fname, sizeof fname, mname);
        hsize_t sd[1] = {16};
        hid_t   ss    = H5Screate_simple(1, sd, NULL);
        int32_t small[16];
        for (int i = 0; i < 16; i++)
            small[i] = i;
        MPI_Barrier(MPI_COMM_WORLD);
        t0 = MPI_Wtime();
        f  = H5Fcreate(fname, H5F_ACC_TRUNC, H5P_DEFAULT, fa);
        CHECK(f);
        hid_t g = H5Gcreate2(f, "g", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
        CHECK(g);
        for (int i = 0; i < nmeta; i++) {
            char nm[32];
            snprintf(nm, sizeof nm, "d%06d", i);
            hid_t ds = H5Dcreate2(g, nm, H5T_NATIVE_INT32, ss, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
            CHECK(ds);
            /* shared file: rank 0 writes the values; fpp: each rank its own */
            if (!shared() || rank == 0)
                CHECK(H5Dwrite(ds, H5T_NATIVE_INT32, H5S_ALL, H5S_ALL,
                               strcmp(mode, "mpio") ? H5P_DEFAULT : H5P_DEFAULT, small));
            CHECK(H5Dclose(ds));
        }
        CHECK(H5Gclose(g));
        CHECK(H5Fclose(f));
        tmc = phase_end(t0);
        t0  = MPI_Wtime();
        f   = H5Fopen(fname, H5F_ACC_RDONLY, fa);
        CHECK(f);
        for (int i = 0; i < nmeta; i++) {
            char nm[40];
            snprintf(nm, sizeof nm, "g/d%06d", i);
            hid_t ds = H5Dopen2(f, nm, H5P_DEFAULT);
            CHECK(ds);
            CHECK(H5Dclose(ds));
        }
        CHECK(H5Fclose(f));
        tmo = phase_end(t0);
    }

    if (!rank) {
        double mib = (double)n * nranks * NDS * 4 / (1 << 20);
        printf("%-4s ranks=%-3d %6.0f MiB  write %6.2f s %7.0f MiB/s  read %6.2f s %7.0f MiB/s  bad=%ld", mode,
               nranks, mib, tw, mib / tw, tr, mib / tr, allbad);
        if (nmeta > 0) {
            /* shared file: nmeta datasets in total; fpp: nmeta per rank */
            double nops = shared() ? nmeta : (double)nmeta * nranks;
            printf("  meta %d%s: create %.0f/s open %.0f/s", nmeta, shared() ? "" : "/rank", nops / tmc,
                   nops / tmo);
        }
        printf("\n");
    }
    H5Pclose(fa);
    for (int d = 0; d < NDS; d++)
        free(buf[d]);
    MPI_Finalize();
    return allbad != 0;
}
