#!/bin/bash
# The file index and the h5rados tool, end to end: listing, stat, get/put,
# locks, delete through the driver, losing and rebuilding the index,
# presized directories, check and reshard, a split that dies midway,
# long names.
#
# Copyright (c) 2026 Clyso Technologies Inc.
# SPDX-License-Identifier: Apache-2.0
#
# See tests/lib.sh for what it needs. h5dump (from the same HDF5) on PATH is
# used if present.
. "$(dirname "$0")/lib.sh"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

echo "## files through the driver"
expect "write three files" "0 0 0" "$(rc $F write a/b/one.h5 1000) $(rc $F write a/two.h5 2000) $(rc $F write /top.h5 10)"
expect "read one back" 0 "$(rc $F verify a/two.h5 2000)"

echo "## ls"
expect "ls" "$(printf 'a/\ntop.h5')" "$($T ls)"
expect "ls a" "$(printf 'a/b/\na/two.h5')" "$($T ls a)"
expect "ls a/ (trailing slash)" "$(printf 'a/b/\na/two.h5')" "$($T ls a/)"
expect "ls -R" "$(printf 'a/\na/b/\na/b/one.h5\na/two.h5\ntop.h5')" "$($T ls -R)"
expect "ls -l -R summary" "3 file(s), 2 dir(s)" "$($T ls -l -R 2>&1 >/dev/null)"
expect "ls of a missing directory fails" 1 "$(rc $T ls nosuch)"

echo "## stat"
st=$($T stat a/two.h5)
echo "$st" | grep -q "index: size" && ! echo "$st" | grep -q STALE && ok "stat: index entry current" || fail "stat: $st"
echo "$st" | grep -q "not locked" && ok "stat: not locked" || fail "stat: lock state"

echo "## get, put"
expect "get" 0 "$(rc $T get a/two.h5 "$TMP/two.h5")"
if command -v h5dump >/dev/null; then
    expect "h5dump through the driver == h5dump of the local copy" \
        "$(h5dump -d /x a/two.h5 | tail -n +2)" "$(env -u HDF5_DRIVER h5dump -d /x "$TMP/two.h5" | tail -n +2)"
fi
expect "put" 0 "$(rc $T put -s 1M "$TMP/two.h5" imported/two.h5)"
expect "the put file reads through the driver" 0 "$(rc $F verify imported/two.h5 2000)"
expect "put over an existing file without -f is refused" 1 "$(rc $T put "$TMP/two.h5" imported/two.h5)"
expect "put -f replaces it" 0 "$(rc $T put -f "$TMP/two.h5" imported/two.h5)"

echo "## locks"
coproc HOLD { $F hold top.h5; }
read -r -t 60 held <&"${HOLD[0]}"
expect "a file held open for writing" "held" "${held:-}"
$T stat top.h5 | grep -q "locked (exclusive: a writer)" && ok "stat shows the lock" || fail "stat shows the lock"
expect "rm of an open file is refused" 1 "$(rc $T rm top.h5)"
expect "a second writer is refused" 1 "$(rc $F hold top.h5 </dev/null)"
before=$($T stat top.h5 | grep -o 'size [0-9]*' | head -1)
expect "H5Fcreate (truncate) of a file held open is refused" 1 "$(rc $F write top.h5 5)"
expect "and did not empty it first" "$before" "$($T stat top.h5 | grep -o 'size [0-9]*' | head -1)"
eval "exec ${HOLD[1]}>&-"
wait "$HOLD_PID"
expect "rm after close" 0 "$(rc $T rm top.h5)"
expect "ls after rm" "$(printf 'a/\nimported/')" "$($T ls)"

echo "## H5Fdelete through the driver"
expect "H5Fdelete" 0 "$(rc $F delete a/b/one.h5)"
expect "its entry is gone" "" "$($T ls a/b)"
expect "its objects are gone" "" "$($RADOS ls | grep '^a/b/one\.h5\.' || true)"

echo "## lose the index, rebuild it"
files=$($T ls -R | grep -v '/$')
$RADOS ls | grep '^h5rados\.d\.' | xargs -r $RADOS rm
expect "ls without an index fails" 1 "$(rc $T ls)"
expect "reindex" 0 "$(rc $T reindex)"
expect "reindex restores every file" "$files" "$($T ls -R | grep -v '/$')"
expect "check after reindex" 0 "$(rc $T check)"

echo "## presized directory, reshard"
expect "mkdir -f 8" "many/: 8 fragments" "$($T mkdir -f 8 many)"
for i in $(seq 1 40); do $F write "many/f$i.h5" 1 || fail "write many/f$i.h5"; done
expect "40 files listed" 40 "$($T ls many | wc -l | tr -d ' ')"
expect "listing sorted" 0 "$(rc sort -c <($T ls many))"
expect "check" 0 "$(rc $T check)"
expect "reshard -t 2" 0 "$(rc $T reshard -t 2)"
expect "still 40 files" 40 "$($T ls many | wc -l | tr -d ' ')"
expect "check after reshard" 0 "$(rc $T check)"
expect "stat after reshard finds the entry" 1 "$($T stat many/f7.h5 | grep -v STALE | grep -c 'index: size')"

echo "## a splitter that dies: its lock expires, the split resumes"
for i in $(seq 1 60); do $F write "crash/f$i.h5" 1 || fail "write crash/f$i.h5"; done
expect "split dies midway" 99 "$(H5RADOS_SPLIT_LEASE=3 H5RADOS_TEST_SPLIT_CRASH=1 rc $T reshard -t 10)"
expect "check reports the unfinished split" 1 \
    "$($T check 2>&1 >/dev/null | grep -c '^unfinished split: crash/')"
expect "all 60 files still listed mid-split" 60 "$($T ls crash | wc -l | tr -d ' ')"
expect "lookup mid-split" 1 "$($T stat crash/f33.h5 | grep -v STALE | grep -c 'index: size')"
sleep 4
expect "reshard after the lease ran out" 0 "$(rc $T reshard -t 10)"
expect "check after the resumed split" 0 "$(rc $T check)"
expect "still 60 files" 60 "$($T ls crash | wc -l | tr -d ' ')"

echo "## long names"
long=$(printf 'n%.0s' $(seq 1 1500))
expect "a 1500-byte name works" 0 "$(rc $F write "dl/$long.h5" 1)"
expect "and is listed" "dl/$long.h5" "$($T ls dl)"
toolong=$(printf 'n%.0s' $(seq 1 2001))
expect "a name over 2000 bytes is refused" 1 "$(rc $F write "dl/$toolong.h5" 1)"
expect "by h5rados too" 2 "$(rc $T stat "dl/$toolong.h5")"
longdir=$(printf 'd%.0s' $(seq 1 1100))
expect "a 1100-byte directory path works" 0 "$(rc $F write "$longdir/x.h5" 1)"
expect "and its file is listed under it" "$longdir/x.h5" "$($T ls "$longdir")"
expect "check with long names" 0 "$(rc $T check)"
finish
