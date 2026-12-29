# SPDX-License-Identifier: GPL-3.0-or-later
#
# libwindows-disks.jni.so: makes and services Windows disks for the app's root service. It is DroidVM's engine
# (common, pkg, services, store) over what this app has in place of DroidVM's daemon (host). README.md says
# which files are changed. The work on the disks is done by wintool, a program of its own.
cmake_minimum_required(VERSION 3.22)
project(windows-disks C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)

set(ZSTD_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../../../libs/zstd/upstream/lib)
file(GLOB ZSTD_SRCS ${ZSTD_DIR}/common/*.c ${ZSTD_DIR}/compress/*.c ${ZSTD_DIR}/decompress/*.c)
if(NOT ZSTD_SRCS)
	message(FATAL_ERROR "libs/zstd/upstream is empty: git submodule update --init libs/zstd/upstream")
endif()
add_library(windows_disks_zstd STATIC ${ZSTD_SRCS})
target_include_directories(windows_disks_zstd PUBLIC ${ZSTD_DIR})
target_compile_definitions(windows_disks_zstd PRIVATE ZSTD_DISABLE_ASM=1)

add_library(windows_disks_json STATIC jsoncpp/src/json_reader.cpp jsoncpp/src/json_value.cpp jsoncpp/src/json_writer.cpp)
target_include_directories(windows_disks_json PUBLIC jsoncpp/include)

# compiled once for the library and the command line
add_library(windows_disks STATIC
	common/host_path_mapper.cpp common/identity.cpp common/process.c common/wire.cpp
	pkg/vhdx.cpp pkg/windows_disk_fs.cpp pkg/windows_driver_archive.cpp pkg/windows_operation.cpp pkg/winvdisks.cpp
	services/context.cpp services/saf_export.cpp services/events.cpp services/tasks.cpp services/uup_cache.cpp
	store/disk_file_leases.cpp
	host/configuration.cpp host/disk_write_guard.cpp host/gpt.cpp host/in_use.cpp host/mounted_files.cpp host/partition_edit.cpp host/partition_image.cpp host/partitions.cpp host/paths.cpp host/service.cpp host/usb_export.cpp
	host/vhdx_summary.cpp)
# host answers for the headers of the daemon that are not here
target_include_directories(windows_disks PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/host)
target_compile_options(windows_disks PRIVATE -Wall -Wextra)
target_link_libraries(windows_disks PUBLIC windows_disks_json windows_disks_zstd log z)
set_target_properties(windows_disks windows_disks_json windows_disks_zstd PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_library(windows_disks_jni SHARED host/jni.cpp)
target_link_libraries(windows_disks_jni PRIVATE windows_disks)
set_target_properties(windows_disks_jni PROPERTIES OUTPUT_NAME windows-disks.jni)

# It ships in the APK like auxkexec-load does, see there.
add_executable(windows_disks_cli host/cli.cpp)
target_link_libraries(windows_disks_cli PRIVATE windows_disks)
set_target_properties(windows_disks_cli PROPERTIES OUTPUT_NAME windows-disks.cli PREFIX lib SUFFIX .so)
