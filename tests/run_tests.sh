#!/bin/bash
# Run every test that the build and the machine allow.
#
# Copyright (c) 2026 Clyso Technologies Inc.
# SPDX-License-Identifier: Apache-2.0
#
#   CEPH_CONF=/etc/ceph/ceph.conf H5RADOS_TEST_POOL=h5rados-test tests/run_tests.sh
#
# Always: the driver test (both I/O paths) and the index/tool test. With h5py
# importable: the Python test. With a parallel build and mpirun: the parallel
# test. See tests/lib.sh for the settings.
set -u
DIR=$(cd "$(dirname "$0")" && pwd)
BUILD=$(cd "${BUILD:-$DIR/../build}" && pwd)
export BUILD
failed=()
run() {
    echo "=== $*"
    "$@" || failed+=("$*")
}

run "$DIR/unit_test.sh"
run "$DIR/tool_test.sh"
if python3 -c "import h5py" 2>/dev/null; then
    run "$DIR/python_test.sh"
else
    echo "=== skip python test (h5py not importable)"
fi
if [ -x "$BUILD/vpic_bench" ] && command -v mpirun >/dev/null; then
    run "$DIR/parallel_test.sh"
else
    echo "=== skip parallel test (needs a parallel build and mpirun)"
fi

echo
if [ ${#failed[@]} -eq 0 ]; then
    echo "ALL PASSED"
else
    printf 'FAILED: %s\n' "${failed[@]}"
    exit 1
fi
