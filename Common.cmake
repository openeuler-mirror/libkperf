# Copyright (c) Huawei Technologies Co., Ltd. 2024. All rights reserved.
# libkperf licensed under the Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
#     http://license.coscl.org.cn/MulanPSL2
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR
# PURPOSE.
# See the Mulan PSL v2 for more details.
# Author: Mr.Dai
# Create: 2024-04-03
# Description: Set general configuration information.


set(CMAKE_CXX_FLAGS_DEBUG " -O0 -g -Wall -pg -fno-gnu-unique -DDEBUG")
set(CMAKE_CXX_FLAGS_RELEASE " -O3 -DNDEBUG -fstack-protector-all -Wl,-z,relro,-z,now -Wall -fPIE -s")
if (CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    string(APPEND CMAKE_CXX_FLAGS_DEBUG   " -fno-gnu-unique")
    string(APPEND CMAKE_CXX_FLAGS_RELEASE " -fno-gnu-unique")
endif()
set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "-O3 -g")
set(CMAKE_CXX_FLAGS_MINSIZEREL "-Os -DNDEBUG")
set(CMAKE_C_FLAGS_DEBUG " -O0 -g -Wall -pg -DDEBUG")
set(CMAKE_C_FLAGS_RELEASE " -O3 -DNDEBUG -fstack-protector-all -Wl,-z,relro,-z,now -Wall -fPIE -s")
set(CMAKE_C_FLAGS_RELWITHDEBINFO "-O3 -g")
set(CMAKE_C_FLAGS_MINSIZEREL "-Os -DNDEBUG")

set(CMAKE_EXE_LINKER_FLAGS_RELEASE " -Wl,-z,relro,-z,now,-z,noexecstack -pie -s")
set(THIRD_PARTY ${PROJECT_TOP_DIR}/third_party)
add_compile_options(-w) # 调试阶段先去除告警

# 发布要求:静态链接 libstdc++/libgcc,产物不依赖目标机 gcc 版本的运行时库,
# 避免低版本(如 gcc 4.8.5/glibc 2.17)环境因 libstdc++.so.6 版本过低无法加载。
# 默认 OFF,保持普通开发/测试构建与以前一致的动态链接行为;
# 发布构建由 build.sh 在 release=true 时显式传 -DLIBKPERF_STATIC_RUNTIME=ON 开启。
# 仅在编译器提供静态库(libstdc++.a)时生效,否则告警并保持动态链接。
option(LIBKPERF_STATIC_RUNTIME "Statically link libstdc++ and libgcc into libkperf/libsym" OFF)
if (LIBKPERF_STATIC_RUNTIME)
    execute_process(COMMAND ${CMAKE_CXX_COMPILER} -print-file-name=libstdc++.a
        OUTPUT_VARIABLE _LIBCXX_STATIC_A OUTPUT_STRIP_TRAILING_WHITESPACE)
    if (EXISTS "${_LIBCXX_STATIC_A}" AND IS_ABSOLUTE "${_LIBCXX_STATIC_A}")
        set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -static-libgcc -static-libstdc++")
        set(CMAKE_EXE_LINKER_FLAGS    "${CMAKE_EXE_LINKER_FLAGS}    -static-libgcc -static-libstdc++")
    else ()
        message(WARNING "static libstdc++ (libstdc++.a) not found, "
            "artifacts keep a dynamic libstdc++ dependency; install libstdc++-static for release builds")
    endif ()
endif ()

add_library(elf_static STATIC IMPORTED)
set_property(TARGET elf_static PROPERTY IMPORTED_LOCATION ${THIRD_PARTY}/local/elfin-parser/libelf++.a)
include_directories(${THIRD_PARTY}/elfin-parser/elf)

if (ELF_LLVM)
    add_definitions(-DELF_LLVM)    
endif()

include_directories(${PROJECT_TOP_DIR}/llvm-symbolizer/build/include)
include_directories(${PROJECT_TOP_DIR}/llvm-symbolizer/include)

include_directories(${THIRD_PARTY}/local/googletest/include)
add_library(gtest_main STATIC IMPORTED)
set_property(TARGET gtest_main PROPERTY IMPORTED_LOCATION ${THIRD_PARTY}/local/googletest/lib64/libgtest_main.a)
add_library(gtest STATIC IMPORTED)
set_property(TARGET gtest PROPERTY IMPORTED_LOCATION ${THIRD_PARTY}/local/googletest/lib64/libgtest.a)
add_library(gmock_main STATIC IMPORTED)
set_property(TARGET gmock_main PROPERTY IMPORTED_LOCATION ${THIRD_PARTY}/local/googletest/lib64/libgmock_main.a)
add_library(gmock STATIC IMPORTED)
set_property(TARGET gmock PROPERTY IMPORTED_LOCATION ${THIRD_PARTY}/local/googletest/lib64/libgmock.a)
find_library(gtest_main_path libgtest_main.a /usr/local/lib64 /usr/local/lib)
