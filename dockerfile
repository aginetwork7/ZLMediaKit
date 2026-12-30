# syntax=docker/dockerfile:1.7
FROM ubuntu:24.04 AS build
ARG MODEL=Release

# ADD sources.list /etc/apt/sources.list

RUN --mount=type=cache,target=/var/cache/apt,sharing=locked \
         --mount=type=cache,target=/var/lib/apt/lists,sharing=locked \
         apt-get update && \
         DEBIAN_FRONTEND="noninteractive" \
         apt-get install -y --no-install-recommends \
         build-essential \
         cmake \
         ninja-build \
         ccache \
         git \
         curl \
         vim \
         wget \
         ca-certificates \
         tzdata \
         libusrsctp-dev \
         gcc \
         g++ \
         gdb && \
         apt-get autoremove -y && \
         apt-get clean -y

# OpenSSL 自己编，静态链进 MediaServer。
# 为什么不用发行版的：ubuntu:24.04 带的是 OpenSSL 3.0.13，TLS 默认组表里没有 X25519MLKEM768
# ——混合后量子密钥交换是从 3.5.0 才进默认组表的。ZLM 和 ZLToolKit 都不调用
# SSL_CTX_set1_groups_list / set1_curves_list，组表完全跟链进去的 OpenSSL 走，所以单就 TLS 拿到
# X25519MLKEM768 这一点，换库即可。但跨大版本升级不只是改版本号：换到 4.x 时要改 4.x 的 const X509_NAME
# （webrtc/DtlsTransport.cpp 和 ZLToolKit 的 SSLUtil.cpp），DTLS 1.3 的记录头要靠 webrtc/DtlsRecord.h 切包。
#
# 默认 4.1.1：设备和云端用同一个镜像（主人 12-18 定）。DTLS 1.3 只有 OpenSSL 4.1.0+ 才有，
# 云端 SFU 要靠它；设备那份虽然用不上 DTLS（config.media.ini 里 [rtc] port/tcpPort 都是 0），
# 但同一个镜像省掉一条构建线和一份安全更新。
#
# 4.1 不是 LTS，官方支持到 2027-11-23（对照 3.5 LTS 到 2030-04-08），到期前必须跟一个大版本。
# 在 2027-11-23 前替换 OpenSSL 4.1，已记入 ET-391 的跟进清单（tracked in ET-391's follow-up list）。
#
# 待办（ET-391）：4.1.1 受 OpenSSL 2026-12-22 公告的 CVE-2026-95690（DTLS 握手重组内存过大）、
# CVE-2026-120664、CVE-2026-121481 影响（都是 Low），合入前要升到 4.1.2 或更新，按 ET-391 的决定
# 在合并、发正式版时一起换。改法见下一段，CI 的 4.1 两档直接读这里的默认值。
#
# OPENSSL_VERSION 和 OPENSSL_SHA256 必须成对修改：校验和是按版本固定的，只改一个会在
# sha256sum -c 这一步直接失败。校验和取自官方 release 的 openssl-<版本>.tar.gz.sha256。
# 要退回 3.5 LTS（4.1 出问题时的退路）：
#   --build-arg OPENSSL_VERSION=3.5.10 \
#   --build-arg OPENSSL_SHA256=809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03
# 这条退路在 CI 的 build-pr 矩阵里一直编着，不会烂掉。
#
# --libdir=lib：OpenSSL 在部分 Linux 目标上会自己选 lib64，写死成 lib 才能让下面的
# --with-openssl-dir 和 OPENSSL_ROOT_DIR 都找得到。no-tests：测试程序 make install_sw 不装，编了白编。
ARG OPENSSL_VERSION=4.1.1
ARG OPENSSL_SHA256=cb6a1080edd2f71fd0cf785d57df479fe67998aa166151f407cb50e50db8fc62
ARG OPENSSL_PREFIX=/usr/local/openssl
RUN cd /tmp && \
    wget -nv "https://github.com/openssl/openssl/releases/download/openssl-${OPENSSL_VERSION}/openssl-${OPENSSL_VERSION}.tar.gz" && \
    echo "${OPENSSL_SHA256}  openssl-${OPENSSL_VERSION}.tar.gz" | sha256sum -c - && \
    tar xf "openssl-${OPENSSL_VERSION}.tar.gz" && \
    cd "openssl-${OPENSSL_VERSION}" && \
    ./config --prefix=${OPENSSL_PREFIX} --openssldir=${OPENSSL_PREFIX}/ssl --libdir=lib no-shared no-docs no-tests && \
    make -j $(nproc) && \
    make install_sw && \
    cd /tmp && rm -rf "openssl-${OPENSSL_VERSION}" "openssl-${OPENSSL_VERSION}.tar.gz" && \
    ${OPENSSL_PREFIX}/bin/openssl version

# 3rdpart init
RUN mkdir -p /opt/media/ZLMediaKit/3rdpart
WORKDIR /opt/media/ZLMediaKit/3rdpart
# --with-openssl-dir 指向上面自编的那份：libsrtp 必须和 MediaServer 链同一个 OpenSSL，
# 两份不同版本的 libcrypto 同时进一个进程是自找麻烦
RUN wget https://github.com/cisco/libsrtp/archive/v2.3.0.tar.gz -O libsrtp-2.3.0.tar.gz && \
    tar xfv libsrtp-2.3.0.tar.gz && \
    mv libsrtp-2.3.0 libsrtp && \
    cd libsrtp && CFLAGS="-fcommon" ./configure --enable-openssl --with-openssl-dir=${OPENSSL_PREFIX} && make -j $(nproc) && make install
#RUN git submodule update --init --recursive && \

COPY . /opt/media/ZLMediaKit
WORKDIR /opt/media/ZLMediaKit

RUN mkdir -p build release/linux/${MODEL}/

WORKDIR /opt/media/ZLMediaKit/build
# 只有 Release 且开启 objcopy 时才会生成 MediaServer.debug，其他构建类型放一个空文件，保证后面的 COPY 不失败
# MediaServer.debug is only produced for Release with objcopy; create an empty one otherwise so the COPY steps below work
#
# cmake 之后那条 grep 是守卫：CMakeLists.txt:441 的 find_package(OpenSSL) 没有版本下限，
# 认错了也不报错，会静默编出一个还链着发行版 3.0.13、没有 X25519MLKEM768 的镜像。
# 确认它认到的是 ${OPENSSL_PREFIX} 下那份，认不到就让构建失败。
RUN --mount=type=cache,target=/root/.cache/ccache \
        ccache -M 2G && \
        cmake -G Ninja \
            -DOPENSSL_ROOT_DIR=${OPENSSL_PREFIX} \
            -DOPENSSL_USE_STATIC_LIBS=TRUE \
            -DENABLE_PYTHON=false \
            -DCMAKE_BUILD_TYPE=${MODEL} \
            -DENABLE_WEBRTC=true \
            -DENABLE_FFMPEG=true \
            -DENABLE_TESTS=false \
            -DENABLE_API=false \
            -DCMAKE_C_COMPILER_LAUNCHER=ccache \
            -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
            .. && \
        if ! grep -q "^OPENSSL_SSL_LIBRARY:FILEPATH=${OPENSSL_PREFIX}/" CMakeCache.txt; then \
            echo "find_package(OpenSSL) 没有认到 ${OPENSSL_PREFIX}，实际认到的是:" >&2; \
            grep "^OPENSSL_" CMakeCache.txt >&2; \
            exit 1; \
        fi && \
        cmake --build . --parallel $(nproc) && \
        touch -a /opt/media/ZLMediaKit/release/linux/${MODEL}/MediaServer.debug

# 导出与镜像同一次编译产出的调试符号：docker build --target symbols --output type=local,dest=./symbols .
# Export debug symbols from the same build as the image
FROM scratch AS symbols
ARG MODEL=Release
COPY --from=build /opt/media/ZLMediaKit/release/linux/${MODEL}/MediaServer.debug /

FROM ubuntu:24.04 AS runtime
ARG MODEL=Release
# 跨阶段 COPY 要用到，ARG 不跨阶段继承，这里重新声明（默认值必须和 build 阶段一致）
ARG OPENSSL_PREFIX=/usr/local/openssl

# ADD sources.list /etc/apt/sources.list

RUN --mount=type=cache,target=/var/cache/apt,sharing=locked \
        --mount=type=cache,target=/var/lib/apt/lists,sharing=locked \
        apt-get update && \
        DEBIAN_FRONTEND="noninteractive" \
        apt-get install -y --no-install-recommends \
         ca-certificates \
         tzdata \
         ffmpeg \
        openssl && \
         apt-get autoremove -y && \
        apt-get clean -y

ENV TZ=Asia/Shanghai
# MediaServer 静态链的 OpenSSL 是 --openssldir=${OPENSSL_PREFIX}/ssl 编的，默认 CA 路径在 runtime 镜像里不存在。
# 指到 ca-certificates 装的系统信任库，出站 HTTPS（hook、拉流）和 /usr/local/bin/openssl 才能校验公网证书。
# 发行版的 OpenSSL（ffmpeg 等）默认用的就是这两个路径，设了也不变。
# The static OpenSSL's default CA paths live under ${OPENSSL_PREFIX}/ssl, which the runtime image lacks.
ENV SSL_CERT_FILE=/etc/ssl/certs/ca-certificates.crt \
    SSL_CERT_DIR=/etc/ssl/certs
RUN ln -snf /usr/share/zoneinfo/$TZ /etc/localtime \
        && echo $TZ > /etc/timezone && \
    mkdir -p /opt/media/bin/www /opt/media/conf /opt/media/bin/log

WORKDIR /opt/media/bin/
COPY --from=build /opt/media/ZLMediaKit/release/linux/${MODEL}/MediaServer /opt/media/ZLMediaKit/default.pem /opt/media/bin/
# 调试符号随镜像发布，与二进制同目录，gdb 通过 debuglink 自动加载，Build ID 必然匹配
# Ship debug symbols next to the binary; gdb loads them through the debuglink, Build ID always matches
COPY --from=build /opt/media/ZLMediaKit/release/linux/${MODEL}/MediaServer.debug /opt/media/bin/
# 自编的 openssl 命令行（静态，无额外依赖）。放 /usr/local/bin，在默认 PATH 里排在发行版的
# /usr/bin/openssl 前面，这样进容器跑 openssl version 看到的就是 MediaServer 实际链的那个版本。
COPY --from=build ${OPENSSL_PREFIX}/bin/openssl /usr/local/bin/openssl
COPY --from=build /usr/local/lib/libsrtp2.so.* /usr/local/lib/
COPY --from=build /usr/lib/*/libusrsctp.so.* /usr/local/lib/
COPY --from=build /opt/media/ZLMediaKit/conf/config.media.ini /opt/media/conf/config.media.ini
COPY --from=build /opt/media/ZLMediaKit/conf/config.sfu.ini /opt/media/conf/config.sfu.ini
# 仅保留 webassist，避免 swagger/webrtc 等目录随 http 服务对外暴露
COPY --from=build /opt/media/ZLMediaKit/www/webassist/ /opt/media/bin/www/webassist/
# 两份配置的 api.defaultSnap=./www/logo.png：截图还未生成时返回的默认图片
# Both configs use api.defaultSnap=./www/logo.png, returned while a snapshot is not ready yet
COPY --from=build /opt/media/ZLMediaKit/www/logo.png /opt/media/bin/www/logo.png
COPY --from=build /opt/media/ZLMediaKit/tools/record_zlm_resources.sh /opt/media/bin/
COPY docker-entrypoint.sh /opt/media/bin/docker-entrypoint.sh
RUN ldconfig && \
    chmod +x /opt/media/bin/record_zlm_resources.sh /opt/media/bin/docker-entrypoint.sh

ENV PATH=/opt/media/bin:$PATH
ENTRYPOINT ["/opt/media/bin/docker-entrypoint.sh"]
