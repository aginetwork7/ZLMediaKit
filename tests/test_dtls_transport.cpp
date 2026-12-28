/*
 * Regression tests for RTC::DtlsTransport: per-session certificate selection (D25) and the
 * failure reasons that WebRtcTransport::OnDtlsTransportFailed logs.
 *
 * Two DtlsTransport instances talk to each other in memory. Their outgoing buffers are split into
 * datagrams with dtls_split_datagrams, as WebRtcTransport::OnDtlsTransportSendData does, because
 * OpenSSL's DTLS reader expects one datagram per read from the memory BIO.
 *
 * Everything that touches a DtlsTransport runs on its poller thread: the retransmission timer fires
 * there, and DtlsTransport is not thread-safe.
 *
 * The handshake timeout case waits for OpenSSL to give up retransmitting. With ZLM's timer callback
 * (100 ms doubling, capped at 4 s) and OpenSSL's DTLS1_TMO_ALERT_COUNT of 12 that takes about 34 s.
 *
 * Exit code is non-zero when a case fails.
 */

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <openssl/ssl.h>

#include "Poller/EventPoller.h"
#include "Util/logger.h"
#include "../webrtc/DtlsRecord.h"
#include "../webrtc/DtlsTransport.hpp"

using namespace std;
using namespace toolkit;
using RTC::DtlsTransport;

static int s_failed = 0;

static void expect(const string &name, bool ok, const string &detail = "") {
    if (!ok) {
        cerr << "FAIL " << name << (detail.empty() ? "" : ": " + detail) << endl;
        ++s_failed;
    }
}

static bool contains(const string &s, const string &part) {
    return s.find(part) != string::npos;
}

static string sha256Of(const DtlsTransport &t) {
    for (auto &fp : t.GetLocalFingerprints()) {
        if (fp.algorithm == DtlsTransport::FingerprintAlgorithm::SHA256) {
            return fp.value;
        }
    }
    return "";
}

// C++11: Fingerprint has default member initializers, so it is not an aggregate.
static DtlsTransport::Fingerprint sha256Fingerprint(const string &value) {
    DtlsTransport::Fingerprint fp;
    fp.algorithm = DtlsTransport::FingerprintAlgorithm::SHA256;
    fp.value = value;
    return fp;
}

struct Peer : public DtlsTransport::Listener {
    shared_ptr<DtlsTransport> transport;
    vector<vector<uint8_t>> outgoing;
    atomic<bool> connected { false };
    atomic<bool> failed { false };
    atomic<bool> closed { false };
    string remote_cert;

    void OnDtlsTransportConnecting(const DtlsTransport *) override {}
    void OnDtlsTransportConnected(const DtlsTransport *, RTC::SrtpSession::CryptoSuite, uint8_t *, size_t, uint8_t *, size_t,
                                  string &remoteCert) override {
        remote_cert = remoteCert;
        connected = true;
    }
    void OnDtlsTransportFailed(const DtlsTransport *) override { failed = true; }
    void OnDtlsTransportClosed(const DtlsTransport *) override { closed = true; }
    void OnDtlsTransportSendData(const DtlsTransport *, const uint8_t *data, size_t len) override {
        dtls_split_datagrams(data, len, [&](size_t offset, size_t length, bool) {
            outgoing.emplace_back(data + offset, data + offset + length);
        });
    }
    void OnDtlsTransportApplicationDataReceived(const DtlsTransport *, const uint8_t *, size_t) override {}
};

static void deliver(Peer &from, Peer &to) {
    vector<vector<uint8_t>> batch;
    batch.swap(from.outgoing);
    for (auto &datagram : batch) {
        if (to.transport) {
            to.transport->ProcessDtlsData(datagram.data(), datagram.size());
        }
    }
}

// Moves datagrams both ways until nobody has anything left to send.
static void pump(Peer &a, Peer &b) {
    for (int i = 0; i < 64 && (!a.outgoing.empty() || !b.outgoing.empty()); ++i) {
        deliver(a, b);
        deliver(b, a);
    }
}

static void connect(Peer &client, Peer &server, const string &client_fp_for_server, const string &server_fp_for_client) {
    server.transport->SetRemoteFingerprint(sha256Fingerprint(client_fp_for_server));
    client.transport->SetRemoteFingerprint(sha256Fingerprint(server_fp_for_client));
    server.transport->Run(DtlsTransport::Role::SERVER);
    client.transport->Run(DtlsTransport::Role::CLIENT);
    pump(client, server);
}

int main() {
    Logger::Instance().add(std::make_shared<ConsoleChannel>("ConsoleChannel", LWarn));
    auto poller = EventPollerPool::Instance().getPoller();

    poller->sync([&]() {
        DtlsTransport::CreateCertificates();

        // ---- Certificate selection ----
        Peer classic, mldsa;
        classic.transport = make_shared<DtlsTransport>(poller, &classic);
        mldsa.transport = make_shared<DtlsTransport>(poller, &mldsa, true);
        expect("default transport uses the classic certificate", !classic.transport->UsesMldsa87());
#if defined(DTLS1_3_VERSION)
        // ML-DSA certificates need DTLS 1.3 (OpenSSL >= 4.1.0).
        expect("mldsa87 transport uses the ML-DSA-87 certificate", mldsa.transport->UsesMldsa87());
        expect("the two certificates have different fingerprints", sha256Of(*classic.transport) != sha256Of(*mldsa.transport));
#else
        // Without DTLS 1.3 the ML-DSA environment is not created and flagged sessions fall back.
        expect("mldsa87 transport falls back to classic without DTLS 1.3", !mldsa.transport->UsesMldsa87());
        expect("fallback uses the classic fingerprint", sha256Of(*classic.transport) == sha256Of(*mldsa.transport));
#endif
    });

    // ---- Handshakes that must succeed ----
    poller->sync([&]() {
        // Unflagged session: the client (built on the same OpenSSL, so it lists ML-DSA in signature_algorithms
        // when the library has it) must still get the classic certificate (design 4.16, test E6).
        Peer client, server;
        client.transport = make_shared<DtlsTransport>(poller, &client);
        server.transport = make_shared<DtlsTransport>(poller, &server);
        string fp = sha256Of(*server.transport);
        connect(client, server, sha256Of(*client.transport), fp);
        expect("classic handshake: server connected", server.connected, server.transport->GetFailureReason());
        expect("classic handshake: client connected", client.connected, client.transport->GetFailureReason());
    });
    poller->sync([&]() {
        Peer client, server;
        client.transport = make_shared<DtlsTransport>(poller, &client);
        server.transport = make_shared<DtlsTransport>(poller, &server, true);
        connect(client, server, sha256Of(*client.transport), sha256Of(*server.transport));
        expect("mldsa87 handshake: server connected", server.connected, server.transport->GetFailureReason());
        expect("mldsa87 handshake: client connected", client.connected, client.transport->GetFailureReason());
    });

    // ---- Failure reasons ----
    poller->sync([&]() {
        Peer client, server;
        client.transport = make_shared<DtlsTransport>(poller, &client);
        server.transport = make_shared<DtlsTransport>(poller, &server);
        // Wrong client fingerprint on the server side.
        connect(client, server, string(95, 'A'), sha256Of(*server.transport));
        auto &reason = server.transport->GetFailureReason();
        expect("fingerprint mismatch: server failed", server.failed);
        expect("fingerprint mismatch: reason names the fingerprint", contains(reason, "fingerprint"), reason);
    });
    poller->sync([&]() {
        // The peer sends close_notify mid-handshake. DtlsTransport itself cannot produce this (SSL_shutdown
        // during the handshake sends nothing), so the alert is a hand-made DTLSPlaintext record:
        // content_type alert(21), DTLS 1.2, epoch 0, sequence 9, length 2, warning(1) close_notify(0).
        static const uint8_t close_notify[] = { 21, 0xfe, 0xfd, 0, 0, 0, 0, 0, 0, 0, 9, 0, 2, 1, 0 };
        Peer client, server;
        client.transport = make_shared<DtlsTransport>(poller, &client);
        server.transport = make_shared<DtlsTransport>(poller, &server);
        server.transport->SetRemoteFingerprint(sha256Fingerprint(sha256Of(*client.transport)));
        server.transport->Run(DtlsTransport::Role::SERVER);
        client.transport->Run(DtlsTransport::Role::CLIENT);
        deliver(client, server);      // ClientHello
        server.outgoing.clear();      // the server's reply is lost
        server.transport->ProcessDtlsData(close_notify, sizeof(close_notify));
        auto &reason = server.transport->GetFailureReason();
        expect("peer close during handshake: server failed", server.failed);
        expect("peer close during handshake: reason says the peer closed", contains(reason, "closed"), reason);
    });

    // ---- Client final flight lost ----
    // OnTimer() ignores the timer once handshakeDone is set, and CheckStatus() stops it then. That is only safe
    // while the client's handshake is not "done" before its final flight is acknowledged (DTLS 1.3: the server's
    // ACK). Drop the client's final flight and every later server datagram: only the client's own retransmission
    // timer can still complete the server side.
    Peer client, server;
    poller->sync([&]() {
        client.transport = make_shared<DtlsTransport>(poller, &client);
        server.transport = make_shared<DtlsTransport>(poller, &server);
        server.transport->SetRemoteFingerprint(sha256Fingerprint(sha256Of(*client.transport)));
        client.transport->SetRemoteFingerprint(sha256Fingerprint(sha256Of(*server.transport)));
        server.transport->Run(DtlsTransport::Role::SERVER);
        client.transport->Run(DtlsTransport::Role::CLIENT);
        deliver(client, server);    // ClientHello
        deliver(server, client);    // server flight; the client answers with its final flight
        client.outgoing.clear();    // which is lost
    });
    for (int i = 0; i < 100 && !server.connected; ++i) {
        this_thread::sleep_for(chrono::milliseconds(100));
        poller->sync([&]() {
            server.outgoing.clear();
            deliver(client, server);
        });
    }
    poller->sync([&]() {
        expect("lost client final flight: client retransmits it and the server connects", server.connected,
               server.transport->GetFailureReason());
        client.transport = nullptr;
        server.transport = nullptr;
    });

    // ---- Handshake timeout ----
    Peer lonely;
    poller->sync([&]() {
        lonely.transport = make_shared<DtlsTransport>(poller, &lonely);
        lonely.transport->SetRemoteFingerprint(sha256Fingerprint(string(95, 'A')));
        lonely.transport->Run(DtlsTransport::Role::CLIENT); // nobody answers
    });
    for (int i = 0; i < 450 && !lonely.failed; ++i) {
        this_thread::sleep_for(chrono::milliseconds(100));
        poller->sync([&]() { lonely.outgoing.clear(); });
    }
    poller->sync([&]() {
        auto reason = lonely.transport->GetFailureReason();
        expect("handshake timeout: transport failed after OpenSSL gave up", lonely.failed);
        expect("handshake timeout: reason says it timed out", contains(reason, "timeout") || contains(reason, "timed out"), reason);
        lonely.transport = nullptr;
    });

    if (s_failed) {
        cerr << s_failed << " case(s) failed" << endl;
        return EXIT_FAILURE;
    }
    cout << "all cases passed" << endl;
    return EXIT_SUCCESS;
}
