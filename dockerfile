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
         libssl-dev \
         libusrsctp-dev \
         gcc \
         g++ \
         gdb && \
         apt-get autoremove -y && \
         apt-get clean -y

# 3rdpart init
RUN mkdir -p /opt/media/ZLMediaKit/3rdpart
WORKDIR /opt/media/ZLMediaKit/3rdpart
RUN wget https://github.com/cisco/libsrtp/archive/v2.3.0.tar.gz -O libsrtp-2.3.0.tar.gz && \
    tar xfv libsrtp-2.3.0.tar.gz && \
    mv libsrtp-2.3.0 libsrtp && \
    cd libsrtp && CFLAGS="-fcommon" ./configure --enable-openssl && make -j $(nproc) && make install
#RUN git submodule update --init --recursive && \

COPY . /opt/media/ZLMediaKit
WORKDIR /opt/media/ZLMediaKit

# 管理页（上游子模块 www/webassist）打补丁：地址里没有 secret 时先问 ZLM 是否需要，
# ZLM_API_AUTH_MODE 放行时照常加载（经 HTTP 网关打开不用再带 ?secret=）。补丁对不上就构建失败。
# Patch the management page (upstream submodule www/webassist): without ?secret= it asks
# ZLM whether one is needed and loads when ZLM_API_AUTH_MODE lets the caller in (the HTTP
# gateway no longer adds ?secret=). The build fails when the patch no longer applies.
RUN git apply --directory=www/webassist docker/webassist-optional-secret.patch

RUN mkdir -p build release/linux/${MODEL}/

WORKDIR /opt/media/ZLMediaKit/build
# 只有 Release 且开启 objcopy 时才会生成 MediaServer.debug，其他构建类型放一个空文件，保证后面的 COPY 不失败
# MediaServer.debug is only produced for Release with objcopy; create an empty one otherwise so the COPY steps below work
RUN --mount=type=cache,target=/root/.cache/ccache \
        ccache -M 2G && \
        cmake -G Ninja \
            -DENABLE_PYTHON=false \
            -DCMAKE_BUILD_TYPE=${MODEL} \
            -DENABLE_WEBRTC=true \
            -DENABLE_FFMPEG=true \
            -DENABLE_TESTS=false \
            -DENABLE_API=false \
            -DCMAKE_C_COMPILER_LAUNCHER=ccache \
            -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
            .. && \
        cmake --build . --parallel $(nproc) && \
        touch -a /opt/media/ZLMediaKit/release/linux/${MODEL}/MediaServer.debug

# 导出与镜像同一次编译产出的调试符号：docker build --target symbols --output type=local,dest=./symbols .
# Export debug symbols from the same build as the image
FROM scratch AS symbols
ARG MODEL=Release
COPY --from=build /opt/media/ZLMediaKit/release/linux/${MODEL}/MediaServer.debug /

FROM ubuntu:24.04 AS runtime
ARG MODEL=Release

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
RUN ln -snf /usr/share/zoneinfo/$TZ /etc/localtime \
        && echo $TZ > /etc/timezone && \
    mkdir -p /opt/media/bin/www /opt/media/conf /opt/media/bin/log

WORKDIR /opt/media/bin/
COPY --from=build /opt/media/ZLMediaKit/release/linux/${MODEL}/MediaServer /opt/media/ZLMediaKit/default.pem /opt/media/bin/
# 调试符号随镜像发布，与二进制同目录，gdb 通过 debuglink 自动加载，Build ID 必然匹配
# Ship debug symbols next to the binary; gdb loads them through the debuglink, Build ID always matches
COPY --from=build /opt/media/ZLMediaKit/release/linux/${MODEL}/MediaServer.debug /opt/media/bin/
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
