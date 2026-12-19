# vfd-rados

Store HDF5 and netCDF-4 files directly in Ceph RADOS: no filesystem, no
gateway, no changes to the application.

vfd-rados is an HDF5 virtual file driver (VFD). It turns every byte HDF5
reads or writes into RADOS object I/O, so an HDF5 file lives in a RADOS pool
as a set of objects, and any HDF5 1.14+ application uses it unmodified:

```sh
export HDF5_PLUGIN_PATH=/path/to/vfd-rados/lib HDF5_DRIVER=rados HDF5_DRIVER_CONFIG="pool=hdf5"
h5dump runs/2026-12-17/step1.h5          # HDF5's own tools
python3 -c 'import h5py; print(list(h5py.File("runs/2026-12-17/step1.h5")))'
python3 -c 'import xarray as xr; print(xr.open_dataset("/climate/t2m.nc", engine="h5netcdf"))'
```

It also does parallel HDF5: the ranks of an MPI job open one shared file
collectively, and every rank reads and writes the objects directly.

> **Status: experimental (v0.1).** The format and the tool may still change,
> and it has not been tested against cluster failures yet. Use it for data
> you can regenerate, and tell us how it goes.

## Why

HDF5 assumes a POSIX file. On Ceph that has meant CephFS, or copying files
in and out of object storage. The RADOS objects underneath support what
HDF5 actually needs, in-place writes at any offset and atomic per-object
operations, which S3 objects do not. vfd-rados maps HDF5's file straight
onto them:

- **No metadata server in the data path.** Opening a file is a few object
  operations; reads and writes go from each client to the OSDs.
- **Parallel I/O without a parallel filesystem.** MPI ranks write different
  parts of one file to different OSDs at once.
- **The same bytes as a normal HDF5 file.** `h5rados get` gives you a file
  any HDF5 tool reads, and `h5rados put` brings one in.
- **Cluster-wide locking.** One writer or many readers per file, across
  every client of the cluster.

## Building

Needs:

- HDF5 1.14.0 or later (tested with 1.14.6 and 2.3.0), serial or parallel;
- librados and its headers (`librados-dev` on Debian and Ubuntu,
  `librados-devel` on RHEL and SUSE), from any supported Ceph release;
- CMake 3.16+ and a C11 compiler; for a parallel HDF5, MPI.

```sh
cmake -S . -B build -DHDF5_ROOT=/opt/hdf5     # CC=mpicc for a parallel HDF5
cmake --build build
cmake --install build --prefix /opt/vfd-rados
```

`RADOS_ROOT` may point at a librados installed elsewhere, or at a Ceph build
directory. With a parallel HDF5 the MPI benchmarks are built too. Linux only
for now.

**h5py and xarray.** The plugin must be loaded by the same `libhdf5` it was
built against. h5py's wheels carry their own copy, so build h5py from source
against your HDF5:

```sh
HDF5_DIR=/opt/hdf5 pip install --no-binary=h5py h5py
```

## Using it

Create a pool and a client that may use it (the `x` is for RADOS's lock
and object-class calls):

```sh
ceph osd pool create hdf5
ceph auth get-or-create client.hdf5 mon 'allow r' osd 'allow rwx pool=hdf5' > /etc/ceph/ceph.client.hdf5.keyring
```

Then select the driver, either from the environment (any HDF5 application,
no code change) or in code:

```sh
export HDF5_PLUGIN_PATH=/opt/vfd-rados/lib
export HDF5_DRIVER=rados
export HDF5_DRIVER_CONFIG="pool=hdf5,id=hdf5"
```

```c
#include <H5FDrados.h>             /* link with -lhdf5_vfd_rados */
H5FD_rados_fapl_t fa = {0};
strcpy(fa.pool, "hdf5");
fa.locking = fa.writeback = fa.mpi = fa.index = -1;   /* -1: default */
hid_t fapl = H5Pcreate(H5P_FILE_ACCESS);
H5Pset_fapl_rados(fapl, &fa);
hid_t f = H5Fcreate("runs/a.h5", H5F_ACC_TRUNC, H5P_DEFAULT, fapl);
```

(`H5Pset_driver_by_name(fapl, "rados", "pool=hdf5")` works too, without
linking the driver; [examples/create.c](examples/create.c) is the whole
program.)

File names are object names in the pool: `runs/a.h5` and `/runs/a.h5` are
the same file, and `rados://otherpool/runs/a.h5` names a file in another
pool.

### Configuration

`HDF5_DRIVER_CONFIG` is a list of `key=value`, separated by `,` or `;`.
Values set in code win over the config string, which wins over the
environment.

| key | environment | default | meaning |
|---|---|---|---|
| `pool` | `H5FD_RADOS_POOL` | `hdf5` | RADOS pool |
| `namespace` (`ns`) | `H5FD_RADOS_NAMESPACE` | none | RADOS namespace in the pool |
| `id` (`user`) | `H5FD_RADOS_ID` | `admin` | Ceph client id, without `client.` |
| `conf` | `CEPH_CONF` | Ceph's default search | ceph.conf path |
| `su` (`stripe_unit`) | `H5FD_RADOS_STRIPE_UNIT` | `4M` | object size for new files (`k`, `M`, `G`; at most 64M) |
| `writeback` | `H5FD_RADOS_WRITEBACK` | on | write raw data asynchronously, drained at flush and close |
| `locking` | `HDF5_USE_FILE_LOCKING` | on | cluster-wide one-writer/many-readers lock |
| `index` | | on | keep the file index that `h5rados ls` reads |
| `mpi` | `H5FD_RADOS_MPI` | off | parallel mode: all ranks open one file collectively |

`H5FD_RADOS_DEBUG=1` prints what the driver does to stderr.

### Parallel HDF5

Build against a parallel HDF5 and add `mpi=1`, or call
`H5Pset_fapl_rados_mpi(fapl, &fa, comm)`. Every rank of the communicator
then opens the file collectively; rank 0 creates, locks and records the
size, and all ranks read and write the objects directly. For many small
metadata writes, HDF5's collective metadata
(`H5Pset_all_coll_metadata_ops`, `H5Pset_coll_metadata_write`) helps.
Without `mpi=1` each rank opens its own file (file per process).

## Listing and managing files: h5rados

RADOS can't list "the files in `runs/`" without scanning the whole pool, so
the driver keeps a small per-directory index, and `h5rados` reads it:

```
$ h5rados -p hdf5 ls -l runs/2026-12-17
     32.0M  2026-12-17 07:53  su=4.0M  runs/2026-12-17/parallel4.h5
      9.8K  2026-12-17 07:53  su=4.0M  runs/2026-12-17/step1.h5
2 file(s), 0 dir(s)
```

| command | |
|---|---|
| `ls [-l] [-R] [-U] [DIR]` | list a directory (or, with `-R`, a tree); `-U` unsorted, which reads one index fragment at a time (faster for very large directories) |
| `stat NAME...` | size, stripe unit, objects, lock holders, index entry |
| `get NAME LOCALFILE` | copy out as a normal HDF5 file |
| `put [-s SU] [-f] LOCALFILE NAME` | copy a local file in |
| `rm [-f] NAME...` | remove (a file open for writing only with `-f`) |
| `mkdir -f N DIR` | create a directory with `N` index fragments, for many concurrent writers |
| `reindex` | rebuild the index from the files (scans the pool) |
| `reshard [-t KEYS]` | split directories whose index fragments are over `KEYS` entries |
| `check` | compare the index with the files |

Global options: `-c ceph.conf`, `-i id`, `-p pool`, `-N namespace`; the
same environment variables as the driver.

The index splits a directory into fragments as it grows past 100,000 entries
(the limit RGW uses for bucket-index shards), so a big directory still lists
quickly with little memory (200,000 files: 0.4 s, 30 MB). Losing it loses no data:
`h5rados reindex` rebuilds it. When many writers will fill one directory at
once, create it with `h5rados mkdir -f 16 DIR` first, so their updates
spread over 16 objects from the start.

## How files are stored

A file is cut into stripes of 4 MiB (by default), one RADOS object each,
named `<name>.<stripe number in hex>`; the first carries the file's size,
stripe unit and format version as xattrs. The bytes are those of an ordinary HDF5 file.
[docs/design.md](docs/design.md) describes the format, the index, locking
and parallel mode in full.

## Performance

These numbers are from one host running a 3-OSD test cluster on memory
(`vstart` with memstore, one replica), 16 MPI ranks on the same host, HDF5 1.14.6, 128 MiB
per rank, VPIC-style (`bench/`). They show the driver's overhead and how the
modes compare, **not** what a real cluster does; numbers from a multi-node
NVMe cluster will follow.

| | write MiB/s | read MiB/s |
|---|---|---|
| vfd-rados, file per rank | 6,663 | 9,008 |
| vfd-rados, one shared file (collective metadata) | 4,965 | 7,589 |
| HDF5 MPI-IO on `/dev/shm` (same host, for reference) | 1,712 | 5,139 |

Creating small files (16 ranks, one dataset each, a directory per rank):
2,000-2,200 files/s with the index, 2,300-2,400 without.

## Limitations

- Linux only. Tested with HDF5 1.14.6 and 2.3.0, OpenMPI 5.
- Not yet tested against OSD failures or client crashes mid-write.
- A lock left by a crashed client stays until broken (`rados lock break`,
  shown by `h5rados stat`).
- File names (paths in the pool) are limited to 2,000 bytes.
- No rename (and no `h5rados mv`): a file's objects are named after its
  path, and RADOS cannot rename objects. Moving a file means copying it.
- `h5rados reindex` and `check` run in one process; a pool of hundreds of
  millions of files needs a parallel version.
- The driver ID is provisional until registered with The HDF Group; files
  do not record it, so nothing on disk changes when it does.

## Related work

- [vol-rados](https://github.com/HDFGroup/vol-rados) from The HDF Group maps
  HDF5 objects (groups, datasets) to RADOS objects through HDF5's VOL layer.
  vfd-rados works one level lower: it keeps the HDF5 file format and stores
  the file, so every HDF5 feature and tool works, files move in and out
  unchanged, and applications need no code change.
- HDF5's ROS3 driver reads HDF5 files from S3, read-only.

## Testing

The tests need a Ceph cluster; each run works in its own RADOS namespace and
removes it afterwards:

```sh
CEPH_CONF=/etc/ceph/ceph.conf H5RADOS_TEST_POOL=h5rados-test tests/run_tests.sh
```

CI runs them against a single-node cluster in a container
([ceph-test](https://github.com/clyso/ceph-test)), with HDF5 1.14 and 2.x,
serial and parallel.

## Contributing

Issues and pull requests are welcome: see [CONTRIBUTING.md](CONTRIBUTING.md).
Report security problems as described in [SECURITY.md](SECURITY.md).

## Licence

Apache License 2.0; see [LICENSE](LICENSE) and [NOTICE](NOTICE).
Copyright (c) 2026 Clyso Technologies Inc.

HDF5 is a trademark of The HDF Group. vfd-rados is an independent project,
not endorsed by The HDF Group or the Ceph project.
