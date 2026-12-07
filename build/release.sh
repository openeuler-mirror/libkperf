#!/bin/bash
# Copyright (c) Huawei Technologies Co., Ltd. 2024. All rights reserved.
# libkperf licensed under the Mulan PSL v2.
# Description: 在旧 glibc 环境(CentOS 7 容器, glibc 2.17)中构建发布二进制,
# 使链接到的 glibc 符号版本不高于 CentOS 7,产物可在 gcc 4.8.5 / glibc 2.17
# 及更高版本环境运行。
# 用法: bash build/release.sh [-- 其他build.sh参数...]

set -e

PROJECT_DIR=$(cd "$(dirname "$0")/.."; pwd)
IMAGE=libkperf-release-builder:centos7
BUILD_ARGS=()

while [ $# -gt 0 ]; do
    case "$1" in
        --)
            shift; BUILD_ARGS=("$@"); break ;;
        *)
            echo "unknown argument: $1" >&2
            echo "usage: $0 [-- 其他build.sh参数]" >&2
            exit 2 ;;
    esac
done

if ! command -v docker >/dev/null 2>&1; then
    echo "ERROR: docker is required to build release binaries in a low-glibc container." >&2
    exit 1
fi

# libkperf 发布物以鲲鹏 aarch64 为目标,且 release/Dockerfile 中的 yum 源
# (阿里云 centos-altarch)为 aarch64-only,故发布构建只能在 aarch64 主机上执行,
# 提前拦截避免在 amd64/其它架构上出现 exec format error 或镜像拉取错误。
HOST_ARCH=$(uname -m)
case "$HOST_ARCH" in
    aarch64|arm64) ;;
    *)
        echo "ERROR: release build requires an aarch64 (Kunpeng) host, current host is ${HOST_ARCH}." >&2
        echo "The aliyun centos-altarch repositories and devtoolset are aarch64-only." >&2
        exit 1 ;;
esac

# reactor 镜像按 digest 锁定 aarch64 变体(见 Dockerfile FROM),不依赖 --platform
if ! docker image inspect "${IMAGE}" >/dev/null 2>&1; then
    echo "building release build image ${IMAGE} ..."
    docker build -t "${IMAGE}" "$(dirname "$0")/release"
fi

USER_ARGS=()
if [ "$(id -u)" -ne 0 ]; then
    USER_ARGS=(--user "$(id -u):$(id -g)")
fi

echo "== building libkperf & tools inside CentOS 7 (glibc 2.17) container =="
docker run --rm "${USER_ARGS[@]}" \
    -v "${PROJECT_DIR}:/work" \
    -w /work \
    -e HOME=/work \
    "${IMAGE}" \
    bash -c "bash build.sh ${BUILD_ARGS[*]}"

echo "== building tools =="
docker run --rm "${USER_ARGS[@]}" \
    -v "${PROJECT_DIR}:/work" \
    -w /work/tools \
    -e HOME=/work \
    "${IMAGE}" \
    bash -c "rm -rf build bin && bash build_tools.sh"

echo "== packaging release archive =="
bash "${PROJECT_DIR}/build/package.sh"