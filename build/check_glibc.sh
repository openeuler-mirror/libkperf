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
# Description: Release gate. Aborts with non-zero exit when any release artifact requires a
#              glibc newer than the given maximum (default 2.17, the CentOS 7 / gcc 4.8.5 era),
#              so over-built binaries are never published to low-glibc environments.

set -u

SCRIPT_DIR=$(cd "$(dirname "$0")"; pwd)
PROJECT_DIR=$(realpath "${SCRIPT_DIR}/..")
LIB_DIR=${PROJECT_DIR}/output/lib
BIN_DIR=${PROJECT_DIR}/tools/bin
GLIBC_MAX=2.17

while [ $# -gt 0 ]; do
    case "$1" in
        --max)
            GLIBC_MAX="$2"; shift 2 ;;
        --max=*)
            GLIBC_MAX="${1#*=}"; shift ;;
        *)
            echo "unknown argument: $1" >&2
            echo "usage: $0 [--max <glibc-version>]" >&2
            exit 2 ;;
    esac
done

# Return 0 when $2 is not newer than $1 (i.e. cur <= limit; 0 is the OK case).
version_at_most() {
    local limit="$1" cur="$2"
    [ "$(printf '%s\n%s\n' "$limit" "$cur" | sort -V | head -n1)" = "$cur" ]
}

max_glibc_of() {
    objdump -T "$1" 2>/dev/null | grep -o 'GLIBC_[0-9][0-9.]*' | awk -F_ '{print $2}' \
        | sort -V | tail -n1
}

failed=0
checked=0
check_file() {
    local f="$1"
    file "$f" | grep -q 'ELF' || return 0
    local max deps
    max=$(max_glibc_of "$f")
    deps=$(objdump -p "$f" 2>/dev/null | awk '/NEEDED/{printf "%s ", $2}')
    if [ -z "$max" ]; then
        return 0
    fi
    checked=$((checked + 1))
    if version_at_most "$GLIBC_MAX" "$max"; then
        printf '  OK    %-10s %-52s NEEDED: %s\n' "GLIBC_$max" "${f#$PROJECT_DIR/}" "$deps"
    else
        printf '  FAIL  %-10s %-52s NEEDED: %s\n' "GLIBC_$max" "${f#$PROJECT_DIR/}" "$deps" >&2
        failed=1
    fi
}

echo "== glibc compatibility check (max GLIBC_${GLIBC_MAX}) =="
for d in "$LIB_DIR" "$BIN_DIR"; do
    if [ -d "$d" ]; then
        for f in "$d"/*; do
            [ -f "$f" ] && check_file "$f"
        done
    fi
done

echo "checked $checked dynamic artifacts"
if [ "$failed" -ne 0 ]; then
    echo "ERROR: some release artifacts require newer glibc than GLIBC_${GLIBC_MAX}." >&2
    echo "They will fail to run on low-glibc environments (e.g. CentOS 7 / gcc 4.8.5)." >&2
    echo "Rebuild the release binaries inside an old-glibc environment:" >&2
    echo "    bash build/release.sh" >&2
    exit 1
fi
echo "PASS: all release artifacts are compatible with glibc ${GLIBC_MAX}."