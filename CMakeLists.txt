# Copyright (c) 2026 Clyso Technologies Inc.
# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.16)
project(vfd_rados VERSION 0.1.0 LANGUAGES C)

include(GNUInstallDirs)
set(CMAKE_C_STANDARD 11)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

option(H5FD_RADOS_BUILD_TESTS "Build the test programs" ON)
option(H5FD_RADOS_BUILD_BENCH "Build the MPI benchmarks (with a parallel HDF5)" ON)

# ---------------------------------------------------------------- HDF5
# HDF5_ROOT: an HDF5 install (1.14 or later; 2.x works).
find_path(HDF5_INCLUDE_DIR hdf5.h HINTS ${HDF5_ROOT} ENV HDF5_ROOT PATH_SUFFIXES include)
find_library(HDF5_LIBRARY hdf5 HINTS ${HDF5_ROOT} ENV HDF5_ROOT PATH_SUFFIXES lib lib64)
if(NOT HDF5_INCLUDE_DIR OR NOT HDF5_LIBRARY)
  message(FATAL_ERROR "HDF5 not found: set HDF5_ROOT to an HDF5 1.14+ install")
endif()
file(STRINGS ${HDF5_INCLUDE_DIR}/H5public.h _h5v REGEX "^#define H5_VERS_(MAJOR|MINOR|RELEASE)[ \t]")
string(REGEX REPLACE ".*H5_VERS_MAJOR[ \t]+([0-9]+).*" "\\1" H5_MAJOR "${_h5v}")
string(REGEX REPLACE ".*H5_VERS_MINOR[ \t]+([0-9]+).*" "\\1" H5_MINOR "${_h5v}")
string(REGEX REPLACE ".*H5_VERS_RELEASE[ \t]+([0-9]+).*" "\\1" H5_RELEASE "${_h5v}")
set(HDF5_VERSION "${H5_MAJOR}.${H5_MINOR}.${H5_RELEASE}")
if(HDF5_VERSION VERSION_LESS 1.14.0)
  message(FATAL_ERROR "HDF5 ${HDF5_VERSION} at ${HDF5_INCLUDE_DIR} is too old: 1.14.0 or later is needed")
endif()
file(STRINGS ${HDF5_INCLUDE_DIR}/H5pubconf.h _h5par REGEX "^#define H5_HAVE_PARALLEL 1")
if(_h5par)
  set(HDF5_IS_PARALLEL ON)
  find_package(MPI REQUIRED COMPONENTS C)
  message(STATUS "HDF5 ${HDF5_VERSION} (parallel): ${HDF5_LIBRARY}")
else()
  message(STATUS "HDF5 ${HDF5_VERSION}: ${HDF5_LIBRARY}")
endif()

# ------------------------------------------------------------- librados
# RADOS_ROOT: an install prefix, or a Ceph build directory (headers are then
# found in the source tree next to it).
find_path(RADOS_INCLUDE_DIR rados/librados.h
          HINTS ${RADOS_ROOT}/include ${RADOS_ROOT}/../src/include ENV RADOS_ROOT)
find_library(RADOS_LIBRARY rados HINTS ${RADOS_ROOT} ENV RADOS_ROOT PATH_SUFFIXES lib lib64)
if(NOT RADOS_INCLUDE_DIR OR NOT RADOS_LIBRARY)
  message(FATAL_ERROR "librados not found: install librados-dev (librados-devel), or set RADOS_ROOT")
endif()
message(STATUS "librados: ${RADOS_LIBRARY}")

set(CMAKE_INSTALL_RPATH_USE_LINK_PATH ON)

# --------------------------------------------------------------- driver
add_library(hdf5_vfd_rados SHARED src/H5FDrados.c)
target_include_directories(hdf5_vfd_rados PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src> ${HDF5_INCLUDE_DIR} ${RADOS_INCLUDE_DIR})
target_link_libraries(hdf5_vfd_rados PUBLIC ${HDF5_LIBRARY} PRIVATE ${RADOS_LIBRARY} pthread)
if(HDF5_IS_PARALLEL)
  target_link_libraries(hdf5_vfd_rados PUBLIC MPI::MPI_C)
endif()
target_compile_options(hdf5_vfd_rados PRIVATE -Wall -Wextra -Wno-unused-parameter)
# HDF5 dlclose()s plugins at exit; librados cannot be unloaded safely, so never
# unload this library (which keeps librados resident too).
target_link_options(hdf5_vfd_rados PRIVATE -Wl,-z,nodelete)
set_target_properties(hdf5_vfd_rados PROPERTIES PUBLIC_HEADER src/H5FDrados.h)

# h5rados: ls/stat/get/put/rm/... for files in a pool (librados only)
add_executable(h5rados tools/h5rados.c)
target_include_directories(h5rados PRIVATE src ${RADOS_INCLUDE_DIR})
target_link_libraries(h5rados ${RADOS_LIBRARY} pthread)
target_compile_definitions(h5rados PRIVATE H5FD_RADOS_VERSION="${PROJECT_VERSION}")
target_compile_options(h5rados PRIVATE -Wall -Wextra)

install(TARGETS hdf5_vfd_rados h5rados
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

# ---------------------------------------------------------------- tests
if(H5FD_RADOS_BUILD_TESTS)
  add_executable(h5rados_test tests/h5rados_test.c)
  target_link_libraries(h5rados_test hdf5_vfd_rados m)
  add_executable(example_create examples/create.c)
  target_link_libraries(example_create hdf5_vfd_rados)
  add_executable(h5file tests/h5file.c)
  target_include_directories(h5file PRIVATE ${HDF5_INCLUDE_DIR})
  target_link_libraries(h5file ${HDF5_LIBRARY})
  if(HDF5_IS_PARALLEL)
    target_link_libraries(h5file MPI::MPI_C)
  endif()
endif()

# ------------------------------------------------------------ benchmarks
if(H5FD_RADOS_BUILD_BENCH AND HDF5_IS_PARALLEL)
  foreach(b storm vpic_bench)
    add_executable(${b} bench/${b}.c)
    target_include_directories(${b} PRIVATE ${HDF5_INCLUDE_DIR})
    target_link_libraries(${b} ${HDF5_LIBRARY} MPI::MPI_C m)
  endforeach()
endif()
