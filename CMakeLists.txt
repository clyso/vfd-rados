# Copyright (c) 2026 Clyso Technologies Inc.
cmake_minimum_required(VERSION 3.16)
project(h5fd_rados C)

set(CMAKE_C_STANDARD 11)
find_path(HDF5_INCLUDE_DIR hdf5.h HINTS ${HDF5_ROOT}/include)
find_library(HDF5_LIBRARY hdf5 HINTS ${HDF5_ROOT}/lib)
find_path(RADOS_INCLUDE_DIR rados/librados.h HINTS ${RADOS_ROOT}/include)
find_library(RADOS_LIBRARY rados HINTS ${RADOS_ROOT}/lib)

add_library(h5fd_rados SHARED src/H5FDrados.c)
target_include_directories(h5fd_rados PUBLIC src ${HDF5_INCLUDE_DIR} ${RADOS_INCLUDE_DIR})
target_link_libraries(h5fd_rados ${RADOS_LIBRARY} ${HDF5_LIBRARY} pthread)
target_compile_options(h5fd_rados PRIVATE -Wall -Wextra -Wno-unused-parameter)
# HDF5 dlclose()s plugins at exit; librados cannot be unloaded safely, so never
# unload this library (which keeps librados resident too).
target_link_options(h5fd_rados PRIVATE -Wl,-z,nodelete)

add_executable(h5rados_test tests/h5rados_test.c)
target_link_libraries(h5rados_test h5fd_rados ${HDF5_LIBRARY} m)

# h5rados: ls/stat/get/put/rm/reindex for files in a pool (librados only)
add_executable(h5rados tools/h5rados.c)
target_include_directories(h5rados PRIVATE src ${RADOS_INCLUDE_DIR})
target_link_libraries(h5rados ${RADOS_LIBRARY})
target_compile_options(h5rados PRIVATE -Wall -Wextra)
