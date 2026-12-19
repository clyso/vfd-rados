# Proposal: renames, through a layer of indirection

Status: **draft, for discussion.** Nothing here is implemented. The format
version markers (see [design.md](../design.md), "Format versions") exist so
that a change like this can be made safely later; nothing below needs to be
decided before then.

## The problem

A file's objects are named after its path (`runs/a.h5.0000000000000000`),
and RADOS cannot rename an object. So today:

- renaming a file means copying all its bytes and deleting the original:
  slow for large files, and not atomic (a reader can see both, or neither);
- renaming a directory means doing that for every file below it;
- "write to a temporary name, then rename" (the usual way to publish a
  file atomically) is unavailable.

Who this affects:

| user | needs rename? |
|---|---|
| HDF5 through vfd-rados | HDF5 itself never renames. Workflows sometimes do (publish a finished file), outside HDF5. |
| GDAL through gdal-vsirados | `VSIRename()` fails; `CPLMoveFile()` and drivers' `Rename()` copy. Rarely on a hot path. |
| a FUSE mount of the same layout | yes, constantly: `mv`, editors and `rsync` save through a temporary name and rename. Without it a mount is read-only in practice. |

So the drivers can live without rename; a writable mount cannot.

## The idea

Name objects after a stable ID instead of the path, and let the index map
names to IDs. Renaming then changes index entries only, whatever the size
of the file.

There are two ways to do it, depending on whether directories get IDs too.

### Option B: file IDs only

- A file gets a random 128-bit ID when it is created. Its stripes are
  `f.<id as 32 hex digits>.<stripe as 16 hex digits>`.
- The directory entry (today 25 bytes: type, size, su, mtime) gains the
  ID. The index stops being a cache: it is the only map from names to
  data.
- Stripe 0 gets a back link, xattr `h5.path`, the file's current name, so
  `h5rados reindex` can still rebuild the index from a scan.
- Directories stay as they are: index fragments named by the hash of the
  directory path.

Costs:

- **Open by name: one more read.** Read the entry (in the fragment
  `hash(base) mod nfrags`, with nfrags cached), then stripe 0. About
  0.3-1 ms on a real cluster: negligible for an HDF5 file read for
  seconds, noticeable for many tiny files.
- **Renames within one directory** are atomic when both names land in the
  same fragment (one omap operation removes the old key and sets the new).
  Otherwise, and across directories, it takes two writes on two objects:
  set the new entry, then remove the old one. A crash between them leaves
  the file under both names. The back link says which name is current, and
  `check` can repair it.
- **Directory renames are still O(files below it)**, because fragment
  names and back links contain the path.
- **The index becomes essential.** Today losing it loses nothing (the data
  carries its own names); with IDs, the back links are the only way back.

### Option C: file and directory IDs

- Directories get IDs too. Fragments are `h5rados.d.<dir id>[.k]`, a
  directory's entry in its parent carries its ID, and the top directory
  has a fixed ID.
- Any rename, of a file or a whole tree, is one or two index writes.

Costs, on top of B's:

- **Resolving a path walks it:** one read per component (`a/b/c/d.h5` is 4
  reads before stripe 0), unless clients cache directory IDs. A cache can go
  stale when a directory is renamed, so a lookup must be able to detect a
  stale ID (the fragment says what it is) and walk again.
- **Cross-directory renames** need the two-object protocol and repair of
  B, for directories too, where a half-done move can leave a subtree with
  two parents or none. Doing this properly needs either an intent log
  (write the rename's intent, apply it, clear it; a recovery pass replays
  unfinished intents) or a single place that serializes renames.
- **This is most of a file system's metadata layer.** CephFS has it,
  served by an MDS, which also solves caching and coherence for many
  clients. Option C without an MDS is a client-side version of the same
  thing.

## What radosfs did

[radosfs](https://github.com/joaquimrocha/radosfs) (CERN, 2014-2015, LGPL)
was a client-side file system library on librados, close to option C for
files and between B and C for directories. From its source and
architecture notes:

- **Directories had two objects:** a *path object* named by the absolute
  path (so a stat is one read, with no walk) pointing at an *inode object*
  named by a UUID. The inode object held the directory's entries.
- **Entries were an append-only log** (`+name=...`, `-name=...`) in the
  inode object's data, so a client could re-read only the tail. Logs were
  compacted when live entries fell below 20% of the lines.
- **Files had no path object.** Their entry in the parent's omap pointed at
  a UUID inode, chunked as `<uuid>#<n as 8 hex digits>` with 128 MB chunks.
  Inodes were created lazily on first write. Small files lived inline in
  the parent's omap (4 KB by default). Each inode carried a back link, the
  file's path, as an xattr.
- **File rename** moved the omap entry between parents: the new parent
  (log append plus omap set) and the old parent were written separately,
  and the inode's back link was updated after. Within one directory the
  update was guarded by an omap comparison.
- **Directory rename** indexed the new name, de-indexed the old one, then
  recreated the path object of every directory below it and removed the
  old ones: O(subtree), with no transaction.
- **Locks:** files were locked with 120-second timed locks, renewed while
  writing and released by a background thread after 200 ms idle.
- **Repairs:** it shipped `libradosfs-fsck`, whose fixable problems were
  "broken links (to inodes, in the logical path objects) and broken back
  links (in inodes, to their logical path objects)". That is exactly the
  residue of the multi-object updates above.
- **Staleness:** directory contents were cached per client and refreshed
  explicitly (`Dir::refresh`). Listings could be stale until then.

So radosfs paid all of option C's costs:

- path objects to avoid the walk;
- an inode per file;
- non-atomic renames;
- an fsck to repair them;
- client caches with explicit refresh.

Directory renames stayed O(subtree) anyway, because of the path objects.

## Recommendation

1. **Keep format 1 (no IDs) for the drivers.** It is what makes them simple
   and robust: one read to open, an index that is only a cache, no repair
   tool needed for correctness. Neither HDF5 nor GDAL needs rename on a hot
   path. Document the limitation; done.
2. **If a writable mount is wanted, consider option B** as file format 2:
   - atomic renames within a fragment;
   - cheap renames across directories, with a crash window that the back
     links make repairable;
   - directory renames still copy index entries, but not data.

   It is a contained change: stripe naming, the entry value, back links,
   and a `check` that repairs duplicate names. Old readers fail cleanly on
   format-2 files (the stripe names they look for do not exist), and the
   index format marker stops them misreading the longer entries.
3. **Do not build option C.** A mount that needs POSIX renames of
   directory trees, many clients and coherent caches should be CephFS
   (with these files copied in, or written there to begin with). Option C
   would be a second, MDS-less CephFS, which is roughly where radosfs ended
   up.

## Open questions

- What made radosfs stop (2015), beyond what its code shows? Were the
  renames or the fsck a factor, or was it overtaken by CephFS or EOS
  decisions?
- Is a writable mount actually wanted, or is a read-only mount (browse,
  copy out, open with any tool) enough? A read-only mount needs none of
  this.
- For option B: are 128-bit random IDs enough, or should IDs encode
  something (pool, creation time) for operations work?
