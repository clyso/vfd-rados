# Copyright (c) 2026 Clyso Technologies Inc.
# SPDX-License-Identifier: Apache-2.0
#
# Spack recipe for vfd-rados, for a local repo until it is submitted to
# spack-packages:
#   spack repo create myrepo && cp -r packaging/spack/hdf5_vfd_rados myrepo/packages/
#   spack repo add myrepo && spack install hdf5-vfd-rados
#
# Spack has no Ceph package, so librados comes from the operating system:
# install librados-dev (Debian, Ubuntu) or librados-devel (RHEL, SUSE) first.

from spack_repo.builtin.build_systems.cmake import CMakePackage

from spack.package import *


class Hdf5VfdRados(CMakePackage):
    """HDF5 virtual file driver that stores HDF5 files directly in Ceph RADOS
    objects, serial and parallel, plus h5rados, a tool to list and manage
    them."""

    homepage = "https://github.com/clyso/vfd-rados"
    git = "https://github.com/clyso/vfd-rados.git"

    license("Apache-2.0")

    version("main", branch="main")

    depends_on("c", type="build")
    depends_on("cmake@3.16:", type="build")
    depends_on("hdf5@1.14:")
    depends_on("mpi", when="^hdf5+mpi")

    def cmake_args(self):
        args = [
            self.define("HDF5_ROOT", self.spec["hdf5"].prefix),
            self.define("H5FD_RADOS_BUILD_TESTS", self.run_tests),
            self.define("H5FD_RADOS_BUILD_BENCH", False),
        ]
        if self.spec.satisfies("^hdf5+mpi"):
            args.append(self.define("CMAKE_C_COMPILER", self.spec["mpi"].mpicc))
        return args

    def setup_run_environment(self, env: EnvironmentModifications) -> None:
        env.prepend_path("HDF5_PLUGIN_PATH", self.prefix.lib)
