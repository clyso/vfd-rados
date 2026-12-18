#!/bin/bash
# h5py (and xarray, if installed) through the driver: see tests/py_test.py.
#
# Copyright (c) 2026 Clyso Technologies Inc.
# SPDX-License-Identifier: Apache-2.0
. "$(dirname "$0")/lib.sh"
python3 "$ROOT/tests/py_test.py" || fails=$((fails + 1))
finish
