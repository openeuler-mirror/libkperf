#!/bin/bash
# Copyright (c) Huawei Technologies Co., Ltd. 2024. All rights reserved.
# libkperf licensed under the Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
#     http://license.coscl.org.cn/MulanPSL2
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR
# PURPOSE.
# See the Mulan PSL v2 for more details.
# Description: Package release binaries (output/ + tools/bin) into a tar.gz archive.

set -u

SCRIPT_DIR=$(cd "$(dirname "$0")"; pwd)
PROJECT_DIR=$(realpath "${SCRIPT_DIR}/..")

# Release artifacts built by build.sh / tools/build_tools.sh must exist.
if [ ! -d "${PROJECT_DIR}/output/lib" ]; then
    echo "ERROR: ${PROJECT_DIR}/output/lib not found, run 'bash build.sh' first." >&2
    exit 1
fi
if [ ! -d "${PROJECT_DIR}/tools/bin" ]; then
    echo "ERROR: ${PROJECT_DIR}/tools/bin not found, run 'bash tools/build_tools.sh' first." >&2
    exit 1
fi

STAMP=$(date +%Y%m%d)
# 附加 8 位 commit 短哈希便于区分不同版本产物;非 git 环境(如 CI 浅克隆)
# 或检出无提交时不带 commit 戳,仅保留日期。
COMMIT=$(git -C "${PROJECT_DIR}" rev-parse --short=8 HEAD 2>/dev/null || true)
if [ -n "${COMMIT}" ]; then
    PKG="${PROJECT_DIR}/libkperf-aarch64-${STAMP}-${COMMIT}.tar.gz"
else
    PKG="${PROJECT_DIR}/libkperf-aarch64-${STAMP}.tar.gz"
fi

# Stage under libkperf/ so unpacking lands in a single folder, while keeping
# output/ and tools/bin/ siblings so the relative RPATH ($ORIGIN) still works.
TMP=$(mktemp -d)
trap 'rm -rf "${TMP}"' EXIT
mkdir -p "${TMP}/libkperf/tools"
cp -r "${PROJECT_DIR}/output"   "${TMP}/libkperf/"
cp -r "${PROJECT_DIR}/tools/bin" "${TMP}/libkperf/tools/"

tar -czf "${PKG}" -C "${TMP}" libkperf

echo "packed: ${PKG}"
echo "extract and run:"
echo "    tar -xzf $(basename "${PKG}") && ./libkperf/tools/bin/pmu_perfdata"