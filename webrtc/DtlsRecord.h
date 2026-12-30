/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_WEBRTC_DTLSRECORD_H
#define ZLMEDIAKIT_WEBRTC_DTLSRECORD_H

#include <stddef.h>
#include <stdint.h>

/*
 * 解析一条 DTLS 记录的总长度（记录头 + 载荷）。发送侧用：OpenSSL 把一程里的多条记录
 * 连着写进内存 BIO，我们要按记录边界把它切回成一个个 UDP 数据报。
 *
 * RFC 9147 定义了两种记录头，发送路径上两种都会出现：
 *
 *  - DTLSPlaintext（§4）：DTLS 1.2 的全部记录，以及 DTLS 1.3 里 epoch 0 的握手记录
 *    （ClientHello / ServerHello / HelloRetryRequest）和明文的 alert / ACK。固定 13 字节：
 *      content_type(1) legacy_record_version(2) epoch(2) sequence_number(6) length(2)
 *    这里认的 content_type：change_cipher_spec(20) alert(21) handshake(22) application_data(23)
 *    heartbeat(24) ack(26，RFC 9147 §7)。明文 ACK 是会出现的：OpenSSL 4.1.1 的服务端在 epoch 0
 *    接受客户端发来的明文 ACK（ssl/record/methods/dtls_meth.c 的 dtls13_plaintext_allows_type），
 *    ZLM 做 DTLS 客户端（WebRtcProxyPlayer / Pusher）时发送路径上就可能有它。
 *    25 是 tls12_cid（RFC 9146），长度字段前面还有 connection_id，13 字节头对它不成立，返回 0。
 *    Plaintext content types accepted here: 20..24 and ack(26, RFC 9147 §7). 25 is tls12_cid
 *    (RFC 9146): a connection_id sits before the length, so it returns 0 like a unified header with C=1.
 *
 *  - DTLSCiphertext 的 unified header（§4）：DTLS 1.3 加密之后的记录。首字节是
 *      0 0 1 C S L E E
 *    C=1 时后面跟一个长度由协商决定的 connection_id；S 决定序号是 2 字节还是 1 字节；
 *    L=1 时跟一个 2 字节长度，L=0 表示这条记录一直到数据报结尾。
 *
 * 两种首字节不会撞车：明文落在 0x14..0x1A，unified header 落在 0x20..0x3F。
 *
 * 【实测 2026-12-18，OpenSSL 4.1.1】这条路径上发出来的 unified header 一律是
 * C=0 S=1 L=1（首字节 0x2E / 0x2F），也就是 5 字节头 + 显式长度。S / L 的其它组合
 * 这里一并处理，属于防御性代码，不是实测到的形态。
 *
 * connection_id 的长度只能从握手协商里拿，这个头文件拿不到，所以 C=1 时返回 0，
 * 由调用方兜底。ZLM 不协商 connection_id（webrtc/ 下没有任何 SSL_set1_... 的调用）。
 *
 * 返回 0 表示「定不出边界」：输入为空、记录头被截断、带 connection_id、或首字节根本不是记录头。
 * 否则返回记录头里声明的总长度，不保证 data 里真有这么多字节：载荷被截断时返回值大于 len。
 * 调用方必须同时检查「返回 0」和「返回值 > len」，否则会越界读；dtls_split_datagrams 两样都查了。
 * Returns 0 when no boundary can be determined. Otherwise returns the length the header declares,
 * which exceeds len when the payload is truncated: callers must check both cases.
 */

#define DTLS_PLAINTEXT_HEADER_LEN       13
#define DTLS_PLAINTEXT_LENGTH_OFFSET    11
/* DTLSPlaintext 的 ContentType：change_cipher_spec(20)..ack(26)，其中 tls12_cid(25) 不认（见上） */
#define DTLS_CONTENT_TYPE_MIN           20
#define DTLS_CONTENT_TYPE_TLS12_CID     25
#define DTLS_CONTENT_TYPE_MAX           26
/* RFC 9147 §4：unified header 首字节的固定前缀 001xxxxx 及各个标志位 */
#define DTLS_UNIFIED_HEADER_MASK        0xE0
#define DTLS_UNIFIED_HEADER_PREFIX      0x20
#define DTLS_UNIFIED_HEADER_CID         0x10
#define DTLS_UNIFIED_HEADER_SEQ16       0x08
#define DTLS_UNIFIED_HEADER_LENGTH      0x04

static inline size_t dtls_record_length(const uint8_t *data, size_t len) {
    uint8_t first;
    size_t header_len;

    if (!data || !len) {
        return 0;
    }
    first = data[0];

    if (first >= DTLS_CONTENT_TYPE_MIN && first <= DTLS_CONTENT_TYPE_MAX) {
        if (first == DTLS_CONTENT_TYPE_TLS12_CID || len < DTLS_PLAINTEXT_HEADER_LEN) {
            return 0;
        }
        return DTLS_PLAINTEXT_HEADER_LEN
            + (((size_t)data[DTLS_PLAINTEXT_LENGTH_OFFSET] << 8) | data[DTLS_PLAINTEXT_LENGTH_OFFSET + 1]);
    }

    if ((first & DTLS_UNIFIED_HEADER_MASK) != DTLS_UNIFIED_HEADER_PREFIX) {
        return 0;
    }
    if (first & DTLS_UNIFIED_HEADER_CID) {
        return 0;
    }
    header_len = 1 + ((first & DTLS_UNIFIED_HEADER_SEQ16) ? 2 : 1);
    if (first & DTLS_UNIFIED_HEADER_LENGTH) {
        if (len < header_len + 2) {
            return 0;
        }
        return header_len + 2 + (((size_t)data[header_len] << 8) | data[header_len + 1]);
    }
    /* 没有长度字段：按 RFC 9147 §4，这条记录一直到数据报结尾 */
    return len;
}

#ifdef __cplusplus
/*
 * 把 OpenSSL 一次写进内存 BIO 的数据按记录切成数据报，每个数据报回调一次 send(offset, length, fallback)。
 * 定不出边界（dtls_record_length 返回 0 或超过剩余长度）时，剩下的整段作为一个数据报，fallback=true：
 * 按错误长度切会让对端收到残包，丢掉则会让握手卡死。WebRtcTransport::OnDtlsTransportSendData 和
 * tests/test_dtls_record.cpp 用的是同一份，测试钉住的就是线上这段循环。
 * Splits one BIO drain into datagrams, one record each; when a boundary cannot be determined the rest
 * goes out as one datagram with fallback=true. Shared by OnDtlsTransportSendData and the unit test.
 */
template <typename Send>
static inline void dtls_split_datagrams(const uint8_t *data, size_t len, Send &&send) {
    size_t offset = 0;
    while (offset < len) {
        size_t remain = len - offset;
        size_t length = dtls_record_length(data + offset, remain);
        bool fallback = length == 0 || length > remain;
        if (fallback) {
            length = remain;
        }
        send(offset, length, fallback);
        offset += length;
    }
}
#endif

#endif // ZLMEDIAKIT_WEBRTC_DTLSRECORD_H
