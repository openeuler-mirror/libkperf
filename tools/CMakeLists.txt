cmake_minimum_required (VERSION 3.12.0)
set(CMAKE_CXX_STANDARD 14)

# 发布要求:使用相对 RPATH($ORIGIN) 查找 output/lib 下的 libkperf.so/libsym.so,
# 不写死构建机绝对路径。发布时 output/ 与 tools/ 保持同级相对布局;
# tools/bin 下工具用 $ORIGIN/../../output/lib, tools/bin/case 下用 $ORIGIN/../../../output/lib
set(CMAKE_INSTALL_RPATH "\$ORIGIN/../../output/lib")
set(CMAKE_BUILD_WITH_INSTALL_RPATH TRUE)

project(libkperf_tools)

# 静态链接 libstdc++/libgcc,不依赖目标机 gcc 运行时库版本;仅在静态库可用时生效
execute_process(COMMAND ${CMAKE_CXX_COMPILER} -print-file-name=libstdc++.a
    OUTPUT_VARIABLE _LIBCXX_STATIC_A OUTPUT_STRIP_TRAILING_WHITESPACE)
if (EXISTS "${_LIBCXX_STATIC_A}" AND IS_ABSOLUTE "${_LIBCXX_STATIC_A}")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -static-libgcc -static-libstdc++")
endif ()

set(TOOLS_BIN_DIR "${CMAKE_CURRENT_LIST_DIR}/bin")
file(MAKE_DIRECTORY "${TOOLS_BIN_DIR}")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${TOOLS_BIN_DIR}")

add_library(tools_deps INTERFACE)
target_include_directories(tools_deps INTERFACE ${CMAKE_CURRENT_LIST_DIR}/../output/include)

set(LIB_DIR "${CMAKE_CURRENT_LIST_DIR}/../output/lib")
find_library(SYM_LIB   NAMES sym   PATHS "${LIB_DIR}" NO_DEFAULT_PATH)
find_library(KPERF_LIB NAMES kperf PATHS "${LIB_DIR}" NO_DEFAULT_PATH)
target_link_libraries(tools_deps INTERFACE "${SYM_LIB}" "${KPERF_LIB}")

find_library(KPERF_MAP_LIB NAMES kperfmap PATHS "${LIB_DIR}" NO_DEFAULT_PATH)
if (KPERF_MAP_LIB)
    target_link_libraries(tools_deps INTERFACE "${KPERF_MAP_LIB}")
elseif (TARGET kperfmap)
    target_link_libraries(tools_deps INTERFACE kperfmap)
elseif (JAVA_AGENT)
    message(WARNING "JAVA_AGENT is enabled, but libkperfmap.so was not found in ${LIB_DIR}")
endif()

set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)
target_link_libraries(tools_deps INTERFACE Threads::Threads)

set(LIBKPERF_BUILD_PMU_DATASRC_BIN ON CACHE BOOL "" FORCE)
add_subdirectory(cache_collect)
add_subdirectory(case)
add_subdirectory(false_sharing)
add_subdirectory(ddr_bandwidth)

add_executable(pmu_hotspot "${CMAKE_CURRENT_LIST_DIR}/pmu_hotspot/pmu_hotspot.cpp")
target_link_libraries(pmu_hotspot PRIVATE tools_deps)
add_executable(pmu_perfdata "${CMAKE_CURRENT_LIST_DIR}/pmu_perfdata.cpp")
target_link_libraries(pmu_perfdata PRIVATE tools_deps)
