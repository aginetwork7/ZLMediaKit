/*
 * webrtc/DtlsRecord.h 的回归测试：发送侧按记录边界切 UDP 数据报。
 *
 * 为什么要有这个测试：原来的实现（WebRtcTransport.cpp 里写死 13 字节 DTLSPlaintext 头）
 * 在 DTLS 1.2 下正确，但读不懂 DTLS 1.3 加密记录的 unified header（RFC 9147 §4），
 * 会按垃圾长度切包，握手直接卡死。下面的 1.3 用例就是钉住这一条。
 *
 * 用例里的记录长度序列不是编的，是 2026-12-18 用 OpenSSL 4.1.1 照 ZLM 的写法（SSL_new + 两个
 * 内存 BIO、MTU 1350、不设 groups / max-version）在本机实握一次、按记录头逐条记下来的。
 * 原始抓包不在仓库里；要重抓，照这个写法起一对 OpenSSL 4.1.1 的客户端 / 服务端，打印每次排空
 * 内存 BIO 时各条记录的长度即可。载荷内容不影响解析，这里填 0。
 * The record lengths come from one real OpenSSL 4.1.1 handshake (2026-12-18) using ZLM's setup:
 * SSL_new with two memory BIOs, MTU 1350, default groups and versions. The raw capture is not in the
 * repository; to redo it, run such a client/server pair and print each record length per BIO drain.
 *
 * 退出码非 0 表示有用例失败。
 */

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "../webrtc/DtlsRecord.h"

using namespace std;

static int s_failed = 0;

static void expectEq(const string &name, size_t got, size_t want) {
    if (got != want) {
        cerr << "FAIL " << name << ": got " << got << ", want " << want << endl;
        ++s_failed;
    }
}

// 造一条 DTLSPlaintext 记录：13 字节头 + payload_len 字节载荷
static vector<uint8_t> plaintextRecord(uint8_t content_type, size_t payload_len) {
    vector<uint8_t> r(DTLS_PLAINTEXT_HEADER_LEN + payload_len, 0);
    r[0] = content_type;
    r[1] = 0xfe; r[2] = 0xfd;                       // legacy_record_version = DTLS 1.2
    r[DTLS_PLAINTEXT_LENGTH_OFFSET] = (uint8_t)(payload_len >> 8);
    r[DTLS_PLAINTEXT_LENGTH_OFFSET + 1] = (uint8_t)(payload_len & 0xff);
    return r;
}

// 造一条 DTLS 1.3 的 unified header 密文记录。first_byte 决定 C/S/L 三个标志位。
static vector<uint8_t> unifiedRecord(uint8_t first_byte, size_t payload_len) {
    size_t header_len = 1 + ((first_byte & DTLS_UNIFIED_HEADER_SEQ16) ? 2 : 1);
    bool has_length = (first_byte & DTLS_UNIFIED_HEADER_LENGTH) != 0;
    vector<uint8_t> r(header_len + (has_length ? 2 : 0) + payload_len, 0);
    r[0] = first_byte;
    if (has_length) {
        r[header_len] = (uint8_t)(payload_len >> 8);
        r[header_len + 1] = (uint8_t)(payload_len & 0xff);
    }
    return r;
}

static void append(vector<uint8_t> &dst, const vector<uint8_t> &src) {
    dst.insert(dst.end(), src.begin(), src.end());
}

// 走 WebRtcTransport::OnDtlsTransportSendData 用的同一个 dtls_split_datagrams，返回切出来的每个数据报大小
static vector<size_t> split(const vector<uint8_t> &buf) {
    vector<size_t> out;
    dtls_split_datagrams(buf.data(), buf.size(), [&](size_t, size_t length, bool) { out.push_back(length); });
    return out;
}

static void expectSplit(const string &name, const vector<uint8_t> &buf, const vector<size_t> &want) {
    vector<size_t> got = split(buf);
    bool ok = got.size() == want.size();
    for (size_t i = 0; ok && i < got.size(); ++i) {
        ok = got[i] == want[i];
    }
    if (!ok) {
        cerr << "FAIL " << name << ": 切出 [";
        for (size_t i = 0; i < got.size(); ++i) cerr << (i ? ", " : "") << got[i];
        cerr << "], 期望 [";
        for (size_t i = 0; i < want.size(); ++i) cerr << (i ? ", " : "") << want[i];
        cerr << "]" << endl;
        ++s_failed;
    }
    // 切出来的总长必须刚好等于输入，一个字节都不能多也不能少
    size_t sum = 0;
    for (size_t n : got) sum += n;
    expectEq(name + " 总长", sum, buf.size());
}

int main() {
    // ---- 单条记录的长度解析 ----
    {
        auto r = plaintextRecord(22, 100);                       // handshake
        expectEq("明文 handshake", dtls_record_length(r.data(), r.size()), 113);
    }
    {
        auto r = plaintextRecord(DTLS_CONTENT_TYPE_MIN, 1);      // change_cipher_spec
        expectEq("明文 content_type 下边界", dtls_record_length(r.data(), r.size()), 14);
    }
    {
        auto r = plaintextRecord(24, 8);                         // heartbeat
        expectEq("明文 heartbeat(24)", dtls_record_length(r.data(), r.size()), 21);
    }
    {
        auto r = plaintextRecord(DTLS_CONTENT_TYPE_MAX, 8);      // ack(26)，RFC 9147 §7
        expectEq("明文 ack(26)", dtls_record_length(r.data(), r.size()), 21);
    }
    {
        // tls12_cid(25)：长度字段前有 connection_id，13 字节头对它不成立，定不出边界
        auto r = plaintextRecord(DTLS_CONTENT_TYPE_TLS12_CID, 8);
        expectEq("tls12_cid(25) 不认", dtls_record_length(r.data(), r.size()), 0);
    }
    {
        // 19 和 27 都在 DTLSPlaintext 的 ContentType 范围外，也不是 unified header 前缀
        auto r = plaintextRecord(19, 8);
        expectEq("content_type 19 不认", dtls_record_length(r.data(), r.size()), 0);
        r = plaintextRecord(27, 8);
        expectEq("content_type 27 不认", dtls_record_length(r.data(), r.size()), 0);
    }
    {
        // 头完整、载荷被截断：返回声明长度，比 len 大，调用方要自己兜
        auto r = plaintextRecord(22, 100);
        r.resize(50);
        expectEq("明文载荷被截断 返回声明长度", dtls_record_length(r.data(), r.size()), 113);
    }
    {
        auto r = plaintextRecord(22, 100);
        r.resize(DTLS_PLAINTEXT_HEADER_LEN - 1);                 // 头都没收全
        expectEq("明文头被截断", dtls_record_length(r.data(), r.size()), 0);
    }
    {
        // 0x2E = 001 0 1 1 10：C=0 S=1 L=1，5 字节头。这是 OpenSSL 4.1.1 实际发的那一种。
        auto r = unifiedRecord(0x2e, 67);
        expectEq("unified C=0 S=1 L=1", dtls_record_length(r.data(), r.size()), 72);
    }
    {
        // 0x24 = 001 0 0 1 00：C=0 S=0 L=1，序号 1 字节，头共 2+2 字节
        auto r = unifiedRecord(0x24, 67);
        expectEq("unified C=0 S=0 L=1", dtls_record_length(r.data(), r.size()), 71);
    }
    {
        // L=0：没有长度字段，这条记录一直到数据报结尾
        auto r = unifiedRecord(0x2a, 67);
        expectEq("unified L=0 吃到结尾", dtls_record_length(r.data(), r.size()), r.size());
    }
    {
        // C=1：connection_id 的长度要靠握手协商，这个头文件定不出来
        auto r = unifiedRecord(0x3e, 67);
        r[0] = 0x3e;
        expectEq("unified 带 connection_id 返回 0", dtls_record_length(r.data(), r.size()), 0);
    }
    {
        auto r = unifiedRecord(0x2e, 67);
        r.resize(4);                                             // 3 字节头 + 长度字段只收到一半
        expectEq("unified 长度字段被截断", dtls_record_length(r.data(), r.size()), 0);
    }
    {
        uint8_t b = 0x40;                                        // 既不是明文也不是 unified
        expectEq("首字节 0x40 不认", dtls_record_length(&b, 1), 0);
        expectEq("空输入", dtls_record_length(&b, 0), 0);
        expectEq("空指针", dtls_record_length(nullptr, 16), 0);
    }

    // ---- 整程切包：DTLS 1.2 ----
    // 一程里多条明文记录连在一起，这是改动前后都必须一样的行为。
    {
        vector<uint8_t> flight;
        append(flight, plaintextRecord(22, 363));   // 376
        append(flight, plaintextRecord(22, 362));   // 375
        append(flight, plaintextRecord(20, 1));     // 14  change_cipher_spec
        append(flight, plaintextRecord(22, 40));    // 53
        expectSplit("DTLS 1.2 一程四条记录", flight, { 376, 375, 14, 53 });
    }

    // ---- 整程切包：DTLS 1.3 ----
    // 实测的服务端第一程：1 条明文 ServerHello + 6 条 unified header 密文记录，共 1964 字节。
    // 老实现在第 2 条（offset=1199）就会把 0x2E 当成明文 content_type，切出垃圾长度。
    {
        vector<uint8_t> flight;
        append(flight, plaintextRecord(22, 1186));              // 1199
        for (size_t payload : { 40, 101, 32, 382, 103, 77 }) {
            append(flight, unifiedRecord(0x2e, payload));       // 5 + payload
        }
        expectSplit("DTLS 1.3 服务端第一程", flight, { 1199, 45, 106, 37, 387, 108, 82 });
        expectEq("DTLS 1.3 服务端第一程 字节数", flight.size(), 1964);
    }
    // 实测的客户端第一轮回应：3 条全密文记录，共 577 字节，一条明文都没有。
    {
        vector<uint8_t> flight;
        for (size_t payload : { 381, 104, 77 }) {
            append(flight, unifiedRecord(0x2e, payload));
        }
        expectSplit("DTLS 1.3 客户端一程全密文", flight, { 386, 109, 82 });
        expectEq("DTLS 1.3 客户端一程 字节数", flight.size(), 577);
    }
    // 1.3 的 epoch 变更：实测服务端第二程是单独一条 0x2F 记录，72 字节。
    {
        vector<uint8_t> flight;
        append(flight, unifiedRecord(0x2f, 67));
        expectSplit("DTLS 1.3 服务端第二程", flight, { 72 });
    }
    // 明文和密文混在同一程里时，边界要能正确跨过去（上面 1964 那一条已经覆盖，这里再钉一次顺序反过来的情况）
    {
        vector<uint8_t> flight;
        append(flight, unifiedRecord(0x2e, 20));
        append(flight, plaintextRecord(21, 2));                 // alert
        append(flight, unifiedRecord(0x24, 30));
        expectSplit("明文密文交替", flight, { 25, 15, 34 });
    }
    // 明文 ACK 后面还跟着记录时要能切开（见 DtlsRecord.h：DTLS 1.3 客户端可能在 epoch 0 发明文 ACK）
    {
        vector<uint8_t> flight;
        append(flight, plaintextRecord(26, 10));                // 23
        append(flight, unifiedRecord(0x2e, 40));                // 45
        expectSplit("明文 ACK 后跟密文", flight, { 23, 45 });
    }

    // ---- 整程切包：定不出边界时，剩下的整段作为一个数据报 ----
    {
        vector<uint8_t> flight;
        append(flight, plaintextRecord(22, 40));                // 53
        append(flight, unifiedRecord(0x2e, 67));                // 72
        flight.resize(flight.size() - 10);                      // 头完整、载荷被截断：声明长度 > 剩余
        expectSplit("载荷被截断", flight, { 53, 62 });
    }
    {
        vector<uint8_t> flight;
        append(flight, plaintextRecord(22, 40));                // 53
        append(flight, unifiedRecord(0x3e, 67));                // 72，带 connection_id
        append(flight, plaintextRecord(22, 40));                // 定不出边界之后不再往下切
        expectSplit("后续记录带 connection_id", flight, { 53, 72 + 53 });
    }
    {
        vector<uint8_t> flight;
        append(flight, plaintextRecord(22, 40));                // 53
        append(flight, vector<uint8_t>(3, 0x40));               // 首字节不是记录头
        expectSplit("后续字节不是记录头", flight, { 53, 3 });
    }
    {
        vector<size_t> offsets;
        vector<bool> fallbacks;
        vector<uint8_t> flight;
        append(flight, plaintextRecord(22, 40));                // 53
        append(flight, vector<uint8_t>(3, 0x40));
        dtls_split_datagrams(flight.data(), flight.size(), [&](size_t offset, size_t, bool fallback) {
            offsets.push_back(offset);
            fallbacks.push_back(fallback);
        });
        expectEq("兜底 回调次数", offsets.size(), 2);
        expectEq("兜底 第二个数据报的 offset", offsets.size() == 2 ? offsets[1] : 0, 53);
        expectEq("兜底 只有第二个数据报标 fallback", fallbacks.size() == 2 && !fallbacks[0] && fallbacks[1], 1);
    }

    if (s_failed) {
        cerr << s_failed << " 个用例失败" << endl;
        return EXIT_FAILURE;
    }
    cout << "全部用例通过" << endl;
    return EXIT_SUCCESS;
}
