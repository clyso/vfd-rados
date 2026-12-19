# vfd-rados: design and on-RADOS format

This document describes how vfd-rados stores files in RADOS, precisely
enough for another program to read and write the same files. The
`h5rados` tool and the driver share this format; any other implementation
should too.

## Files

A file is a byte array of length `size`, cut into stripes of `su` bytes
(the stripe unit, fixed per file; 4 MiB by default, at most 64 MiB). Stripe
`i` holds bytes `[i*su, (i+1)*su)` and is the RADOS object

    <name>.<i as 16 lowercase hex digits>

in the file's pool and namespace, for example `runs/a.h5.0000000000000000`.

- **Stripe 0 always exists.** It carries these xattrs, each an unsigned
  64-bit little-endian integer:
  - `h5.size`: the file's length in bytes;
  - `h5.su`: its stripe unit;
  - `h5.fmt`: the file format version, 1 (see "Format versions" below).
    A file without it is version 1.
  The xattrs are the truth about a file; everything else (the index below)
  is derived from them.
- **Other stripes may be missing**, and any stripe may be shorter than `su`.
  Missing bytes below `size` read as zeros (HDF5 leaves gaps; a sparse file
  costs nothing for them).
- **Bytes beyond `size`** in the last stripe are ignored and may be stale
  after a truncate.

Concatenating stripes `0..ceil(size/su)-1`, zero-filled to `su` each and cut
at `size`, gives exactly the bytes of the file: an ordinary HDF5 file that
any HDF5 tool opens with the default driver (`h5rados get` does this).

**Names.** A name is any string that does not start with `/`: leading
slashes are dropped, so `/run/a.h5` and `run/a.h5` are one file (the pool
is the root). `/` separates directories for the index; there are no
directory objects. `rados://POOL/NAME` overrides the pool.

**Writes are in place.** HDF5 rewrites metadata and chunks at arbitrary
offsets; each becomes a RADOS write to the stripes it covers. RADOS applies
each operation to one object atomically, which is why ranks of a parallel
job can write different ranges of one stripe safely.

**Size.** `h5.size` is written at create (0), at flush, at truncate and at
close. A reader must take the size from the xattr, not from the stripes.

## Locking

The driver takes an advisory RADOS lock (cls_lock) named `hdf5` on stripe 0
when HDF5 asks it to lock a file: exclusive (tag none, description
`hdf5 writer`) for read-write opens, shared (tag `hdf5`) for read-only opens.
So across the whole cluster a file has one writer or any number of readers,
as `flock()` gives on one host. In parallel mode rank 0 holds the lock for
the job.

The lock has no expiry. A client that dies holding it leaves it behind;
`rados -p POOL lock list OBJ` and `rados lock break` remove it, and
`HDF5_USE_FILE_LOCKING=FALSE` (or `locking=0`) opens without locking.
`h5rados stat` shows the holder, and `h5rados rm` refuses a locked file
unless given `-f`.

## The file index

RADOS cannot list "the files under `runs/`" without scanning the whole pool,
so the driver keeps an index, one per directory, in the same namespace as
the files. It is a convenience: losing or corrupting it loses no data, and
`h5rados reindex` rebuilds it from stripe 0 of every file.

**Objects.** Directory `D` (the part of a name before its last `/`; `""` for
the top) has fragments

    h5rados.d.<FNV-1a-64(D) as 16 hex digits>          fragment 0
    h5rados.d.<FNV-1a-64(D) as 16 hex digits>.<k as 4 hex digits>   fragment k > 0

FNV-1a-64: offset basis `0xcbf29ce484222325`, prime `0x100000001b3`, over
the bytes of the string. The top directory `""` is therefore
`h5rados.d.cbf29ce484222325`.

Every fragment has xattrs

- `nfrags`: the directory's fragment count, u64 little-endian, a power of two;
- `path`: `D` itself (for tools that walk fragments);
- `fmt`: the index format version, 1 (u64 LE; absent means 1);
- `splitting`, on fragment 0 only while a split runs: the count being
  doubled (see Splits).

**Entries.** The entry for base name `N` (the part after the last `/`) is in
fragment `FNV-1a-64(N) mod nfrags`, as an omap key `N` with a 25-byte value:

| bytes | field |
|---|---|
| 0 | type: `f` file, `d` subdirectory |
| 1-8 | size in bytes (u64 LE; 0 for a directory) |
| 9-16 | stripe unit (u64 LE; 0 for a directory) |
| 17-24 | modification time, ms since the epoch (u64 LE; 0 for a directory) |

Each directory other than the top has a `d` entry in its parent, so a
listing can walk the tree from the top without scanning.

**Updates.** Every update is a single RADOS write operation on one fragment:
`cmpxattr nfrags == n` plus the omap change, where `n` is the writer's idea
of the fragment count. If the directory was split meanwhile the comparison
fails (`ECANCELED`); the writer re-reads `nfrags` from fragment 0 and
retries. A directory's first entry creates fragment 0 exclusively, with
`nfrags = 1`. The driver updates the index on create, flush, truncate and
close (asynchronously, without waiting on the reply until the next update),
and removes the entry on `H5Fdelete` after the file's objects.

**Splits.** When a fragment holds more than 100,000 keys (the RGW default
per bucket-index shard; Ceph warns about omap objects over 200,000 keys),
the directory is split by doubling `nfrags`. The splitter

1. takes an exclusive cls_lock `h5rados.split` on fragment 0 (others skip
   the split if it is held). The lock is a 60-second lease that the
   splitter renews as it works, and gives up the split if it cannot renew,
   so a splitter that dies blocks splits of that directory for a minute,
   not for good;
2. records the old count in the xattr `splitting` on fragment 0 (if it is
   already there, an earlier splitter stopped partway, and this one redoes
   that split from the recorded count: every step below can be repeated);
3. creates fragments `n..2n-1` with `nfrags = 2n`;
4. sets `nfrags = 2n` on fragments `0..n-1`, fragment 0 first, so writers
   learn the new count at their next update. Steps 3 and 4 run in one go,
   64 operations in flight: a writer that has read `2n` from fragment 0
   and meets an old fragment still saying `n` retries until it says `2n`.
   Then the xattr `split_pos` on fragment 0 records where the moves stand
   (a fragment number and the last key moved);
5. moves every entry whose hash now selects fragment `k+n` from fragment
   `k`: copy, then remove. The copy is conditional per key, in the same
   operation, on the key being absent in the destination (`omap_cmp` with
   an empty value: the OSD compares a missing key as empty), so an entry a
   writer has meanwhile written there is never overwritten. After copying,
   a copied file whose stripe 0 is gone (deleted during the move; deletes
   remove the objects before the entry) is removed again from the
   destination, guarded on its value being still the copied one. After
   each page (1,000 entries) `split_pos` is updated, so the moves can stop
   after any page and resume there;
6. removes `split_pos` and `splitting`, and unlocks.

**Splits in slices.** A driver never does a whole split inside an
application's call. Its sampled check (1 update in 4,096) starts a split
with steps 1-4 and the first slice of step 5 (2 pages), then unlocks.
While the split is unfinished, the process moves the next slice every 64
updates, and so does any other process that meets the split. A slice
costs about 0.1 s; a whole split of a large directory takes minutes, and
before this ran in one call. `h5rados reshard` does whole splits.
`h5rados check` reports a split in progress (not as an error) and counts
an entry in transit once.

A listing during a split may see an entry in two fragments and must show it
once; it never misses one. The driver checks a sample of its updates (1 in
4,096) against the threshold; `h5rados reshard` checks every directory, and
`h5rados mkdir -f N` creates a directory with `N` fragments up front, for a
directory many writers will fill at once (one fragment serializes their
updates on one OSD).

**Listing.** Two ways, both reading `nfrags` from fragment 0 first:

- *Unordered* (GDAL's directory listing, `h5rados ls -U`): the fragments
  one after another, a page (1,000 keys) at a time, the next fragment's
  first page read ahead. Outside a split no entry is in two fragments, so
  nothing needs merging. While a split is under way (`splitting` set) it
  falls back to the sorted merge.
- *Sorted* (`h5rados ls`): a heap merge of all fragments in key order,
  dropping duplicates; the first page of every fragment is read in
  parallel, and pages shrink as fragments grow in number, to keep about
  64k entries in memory.

Both re-read `nfrags` at the end: if a split started meanwhile, entries may
have moved to fragments the listing did not read, so it reports `EAGAIN`
and the caller lists again (GDAL does; `h5rados ls` says so). `-R`
descends through `d` entries.

For a directory of 1,000,000 entries on a single-host lab cluster:

| fragments | sorted, before | sorted | unordered |
|---|---|---|---|
| 64 | 2.1 s | 1.3 s | 0.9 s |
| 1,024 | 36.9 s | 7.4 s | 0.65 s |
| 4,096 | 158.7 s | 13.1 s | 1.2 s |

**Name length.** File names (paths in the pool) are limited to 2,000
bytes, so that stripe objects (17 bytes longer) stay within RADOS' default
`osd_max_object_name_len` of 2,048. The driver and `h5rados` refuse longer
names (`ENAMETOOLONG`); `h5rados reindex` skips and reports any such
objects it finds.

## Format versions

Two formats are versioned separately: a file's (stripe naming, stripe-0
xattrs) by `h5.fmt` on stripe 0, the index's (object names, hash, values)
by `fmt` on every fragment. Writers record the current version when they
create the object; objects written before the markers existed have none and
are version 1, the format described here. A reader that finds a version
newer than it knows refuses the object (`EPROTONOSUPPORT`, reported as
"written in a newer format") instead of misreading it, and does not
overwrite or delete such a file either, since its stripes may be named
differently.

A change that old readers would misread gets a new version; additions they
can ignore (a new xattr) do not. The index can always be rebuilt from the
files (`h5rados reindex`), so an index format change needs no migration
of data.

## Parallel mode

With `mpi=1` (or `H5Pset_fapl_rados_mpi()`), every rank of a communicator
opens one file collectively. Rank 0 creates, truncates, locks, records
`h5.size` and updates the index; the others learn the result by broadcast.
Every rank reads and writes the stripes directly. Metadata writes are
synchronous, so that what one rank wrote is visible to another after
HDF5's barriers; raw data may be written behind and is drained at flush,
truncate and close (MPI-IO applications already call `H5Fflush` plus a
barrier where they need visibility). Truncate, flush and close are
collective and agree on the end of file by `MPI_MAX`.

## Write-behind

By default (`writeback=1`) raw-data writes are issued asynchronously, up to
64 in flight per file, and small vector and selection writes (up to 64 KiB
each) are copied and sent without waiting. Reads, flush, truncate, lock and
close drain them first; any error is reported there. With `writeback=0`
every write waits for its reply.

## Durability

A write the driver reports complete (after a drain) is as durable as the
pool makes it: RADOS acknowledges a write once every replica (or the
erasure-code write quorum) has it. A process that dies before closing a
file loses writes still in flight and may leave `h5.size` short of data
written after the last flush; the HDF5 file is then in the state HDF5
itself leaves any unclosed file in. The driver closes open files at
process exit (`atexit`), so a normal exit, even without an explicit close,
loses nothing.
