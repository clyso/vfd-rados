# Contributing to h5fd-rados

Thanks for helping. Bug reports, test results from real clusters and pull
requests are all welcome.

## Reporting a problem

Open an issue with:

- the HDF5, Ceph (client and cluster) and MPI versions, and the OS;
- what you ran (the application, or a small program that shows it), and
  the driver config (`HDF5_DRIVER_CONFIG`, relevant environment);
- what happened, with the output of a run with `H5FD_RADOS_DEBUG=1` if it
  is short enough;
- for a wrong listing, the output of `h5rados check`.

Security problems: see [SECURITY.md](SECURITY.md), not the issue tracker.

## Changes

1. Discuss anything larger than a fix in an issue first, especially changes
   to the on-RADOS format ([docs/design.md](docs/design.md)): files written
   by one version must stay readable by the next.
2. Keep commits focused, with a message that says what changed and why.
3. Build with no new warnings, and run the tests against a cluster:
   ```sh
   CEPH_CONF=... H5RADOS_TEST_POOL=h5rados-test tests/run_tests.sh
   ```
   with a parallel HDF5 too if you touched parallel mode. Add a test for
   what you fixed or added.
4. Update docs/design.md with any format change, and README.md with any
   change users see.
5. Code style: C11, 4-space indents, the style of the surrounding code.

## Sign your work

Every commit must carry a `Signed-off-by:` line (the `-s` option of
`git commit`), certifying the
[Developer Certificate of Origin](https://developercertificate.org/): that
you wrote the change or otherwise have the right to submit it under the
project's licence (Apache-2.0).
