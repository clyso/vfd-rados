/*
 * H5FDrados: an HDF5 virtual file driver that stores an HDF5 file in RADOS.
 *
 * Copyright (c) 2026 Clyso Technologies Inc.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef H5FDRADOS_H
#define H5FDRADOS_H

#include <hdf5.h>
#include <stdint.h>

#define H5FD_RADOS_NAME  "rados"
#define H5FD_RADOS_VALUE ((H5FD_class_value_t)(777)) /* unregistered: prototype */

#define H5FD_RADOS_STR_MAX 256

/* File access properties. Any empty string falls back to the config string
 * given with HDF5_DRIVER_CONFIG, then to the environment, then to defaults. */
typedef struct H5FD_rados_fapl_t {
    char     conf[H5FD_RADOS_STR_MAX];      /* ceph.conf path ($CEPH_CONF) */
    char     id[H5FD_RADOS_STR_MAX];        /* client id without "client." */
    char     pool[H5FD_RADOS_STR_MAX];      /* pool name */
    char     nspace[H5FD_RADOS_STR_MAX];    /* RADOS namespace */
    uint64_t stripe_unit;                   /* bytes per object, new files */
    int      locking;                       /* -1 default, 0 off, 1 on */
    int      writeback;                     /* -1 default, 0 off, 1 on */
    int      mpi;                           /* -1 default, 0 off, 1 on (parallel builds) */
    int      index;                         /* -1 default (on), 0 off: keep the file index */
#ifdef H5_HAVE_PARALLEL
    int      has_comm;                      /* comm below set by H5Pset_fapl_rados_mpi() */
    MPI_Comm comm;                          /* otherwise MPI_COMM_WORLD when mpi=1 */
#endif
} H5FD_rados_fapl_t;

#ifdef __cplusplus
extern "C" {
#endif

hid_t  H5FD_rados_init(void);
herr_t H5Pset_fapl_rados(hid_t fapl_id, const H5FD_rados_fapl_t *fa);
#ifdef H5_HAVE_PARALLEL
/* Parallel mode: every rank of comm opens the same file collectively. The
 * communicator must stay valid until the file is open. */
herr_t H5Pset_fapl_rados_mpi(hid_t fapl_id, const H5FD_rados_fapl_t *fa, MPI_Comm comm);
#endif

#ifdef __cplusplus
}
#endif

#endif
