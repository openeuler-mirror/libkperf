# Copyright (c) Huawei Technologies Co., Ltd. 2024. All rights reserved.
# libkperf licensed under the Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
#     http://license.coscl.org.cn/MulanPSL2
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND, EITHER EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR
# PURPOSE.
# See the Mulan PSL v2 for more details.
# Description: 发布二进制构建环境。基于 CentOS 7 (glibc 2.17) 构建,
# 保证链接到的 glibc 符号版本不高于 CentOS 7,产物可在 gcc 4.8.5 / glibc 2.17
# 及更高版本环境运行。子模块(elfin-parser 为 C++20、LLVM 需要 gcc>=5.1)
# 无法用 gcc 4.8.5 编译,因此使用 SCL devtoolset-10 提供的新版 gcc,
# 仅在旧 glibc 上编译+链接,二者缺一不可。
#
# 注意:CentOS 7 已于 2024-06 EOL,官方 vault.centos.org 源已被关闭/地域封锁,
# 且 SCL 的 aarch64 源不在官方 release 中。这里改用仍正常提供 aarch64 内容的
# 阿里云 centos-altarch 镜像 + EPEL 7 官方归档源。构建容器为一次性构建环境,
# 仓库 gpgcheck 关闭以规避 EOL 后的密钥/镜像问题。
#
# 注意:libkperf 发布物以鲲鹏 aarch64 为目标,且下方 yum 源为 aarch64-only,
# 因此发布构建只能在 aarch64 主机上执行。旧版 docker(如 18.09)不支持
# --platform,故这里直接按 digest 锁定 centos:7 的 aarch64 变体
# (sha256:be65f488...,该 image 已 EOL 永久不变),避免默认平台/镜像代理
# 错误解析到 amd64 镜像导致 exec format error。

FROM centos:7@sha256:be65f488b7764ad3638f236b7b515b3678369a5124c47b8d32916d6487418ea4

# 覆盖 yum 源: 阿里云 centos-altarch (os/updates/extras/sclo) + EPEL 7 归档
RUN rm -f /etc/yum.repos.d/CentOS-*.repo \
 && printf '%s\n' \
        '[base]' \
        'name=CentOS-7 - Base (aarch64 altarch)' \
        'baseurl=https://mirrors.aliyun.com/centos-altarch/7.9.2009/os/aarch64/' \
        'enabled=1' \
        'gpgcheck=0' \
        '' \
        '[updates]' \
        'name=CentOS-7 - Updates (aarch64 altarch)' \
        'baseurl=https://mirrors.aliyun.com/centos-altarch/7.9.2009/updates/aarch64/' \
        'enabled=1' \
        'gpgcheck=0' \
        '' \
        '[extras]' \
        'name=CentOS-7 - Extras (aarch64 altarch)' \
        'baseurl=https://mirrors.aliyun.com/centos-altarch/7.9.2009/extras/aarch64/' \
        'enabled=1' \
        'gpgcheck=0' \
        '' \
        '[centos-sclo-rh-aarch64]' \
        'name=CentOS-7 - SCLo (aarch64 altarch)' \
        'baseurl=https://mirrors.aliyun.com/centos-altarch/7.9.2009/sclo/aarch64/rh/' \
        'enabled=1' \
        'gpgcheck=0' \
        '' \
        '[epel]' \
        'name=EPEL 7 archive (aarch64)' \
        'baseurl=https://archives.fedoraproject.org/pub/archive/epel/7/aarch64/' \
        'enabled=1' \
        'gpgcheck=0' \
        > /etc/yum.repos.d/altarch.repo

RUN yum install -y \
        devtoolset-10 devtoolset-10-libstdc++-devel \
        scl-utils cmake3 numactl-devel zlib-devel \
        make git which file sed diffutils \
 && ln -sf /usr/bin/cmake3 /usr/bin/cmake \
 && yum clean all

# devtoolset-10 (gcc 10.2) 作为默认编译工具; libstdc++.a 随 -devel 提供
ENV PATH=/opt/rh/devtoolset-10/root/usr/bin:$PATH \
    LD_LIBRARY_PATH=/opt/rh/devtoolset-10/root/usr/lib64:/opt/rh/devtoolset-10/root/usr/lib:$LD_LIBRARY_PATH \
    CC=gcc CXX=g++

WORKDIR /work