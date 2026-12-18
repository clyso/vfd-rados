#!/bin/bash
# The driver test (create, write, lock conflict, overwrite, append, read,
# delete), on both of HDF5's I/O paths: per-chunk calls and selection I/O
# (all chunks of a call as one vector).
#
# Copyright (c) 2026 Clyso Technologies Inc.
# SPDX-License-Identifier: Apache-2.0
. "$(dirname "$0")/lib.sh"
for sel in 0 1; do
    out=$(SELECTION_IO=$sel "$BUILD/h5rados_test" /unit$sel.h5 2048 2>&1)
    echo "$out" | grep -q "^PASS" && ok "h5rados_test SELECTION_IO=$sel" || { fail "h5rados_test SELECTION_IO=$sel"; echo "$out" | tail -5; }
done
# the README's C example: H5Pset_fapl_rados() with the driver linked in
expect "examples/create.c" 0 "$(rc env -u HDF5_DRIVER -u HDF5_DRIVER_CONFIG H5FD_RADOS_NAMESPACE="$NS" "$BUILD/example_create" "$POOL" ex/created.h5)"
expect "its file is in the index" "ex/created.h5" "$($T ls ex)"
finish
