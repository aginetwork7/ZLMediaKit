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

#include <openssl/objects.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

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
    vector<vector<uint8_t>> outgoing;
    atomic<bool> connected { false };
    atomic<bool> failed { false };
    atomic<bool> closed { false };
    string remote_cert;
    // Keep last, so it is destroyed first: ~DtlsTransport() of a connected peer sends close_notify
    // through this listener, which writes to the members above.
    shared_ptr<DtlsTransport> transport;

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

// ClientHello datagrams from a bare OpenSSL DTLS client (not a DtlsTransport), so the test can choose the
// signature_algorithms the client offers. DtlsTransport keeps its SSL private and this needs no product seam.
static vector<vector<uint8_t>> clientHello(const char *sigalgs, string &error) {
    vector<vector<uint8_t>> out;
    SSL_CTX *ctx = SSL_CTX_new(DTLS_method());
    SSL *ssl = ctx ? SSL_new(ctx) : nullptr;
    if (!ssl) {
        error = "SSL_CTX_new / SSL_new failed";
    } else if (SSL_set1_sigalgs_list(ssl, sigalgs) != 1) {
        error = string("SSL_set1_sigalgs_list(") + sigalgs + ") failed";
    } else {
        BIO *wbio = BIO_new(BIO_s_mem());
        SSL_set_bio(ssl, BIO_new(BIO_s_mem()), wbio);
        // Same MTU handling as DtlsTransport: a memory BIO cannot report one.
        SSL_set_options(ssl, SSL_OP_NO_QUERY_MTU);
        SSL_set_mtu(ssl, 1350);
        DTLS_set_link_mtu(ssl, 1350);
        SSL_set_connect_state(ssl);
        SSL_do_handshake(ssl);
        char *data = nullptr;
        long len = BIO_get_mem_data(wbio, &data);
        if (len > 0) {
            auto *bytes = reinterpret_cast<const uint8_t *>(data);
            dtls_split_datagrams(bytes, (size_t)len, [&](size_t offset, size_t length, bool) {
                out.emplace_back(bytes + offset, bytes + offset + length);
            });
        } else {
            error = "the client wrote no ClientHello";
        }
    }
    SSL_free(ssl);
    SSL_CTX_free(ctx);
    return out;
}

// First entry of nid in name, "" when absent. (X509_NAME_get_text_by_NID is deprecated since OpenSSL 4.0.)
static string nameEntry(const X509_NAME *name, int nid) {
    // OpenSSL 1.1.1 (linux.yml builds against it) declares this parameter non-const; 3.0+ declares it const.
    int i = X509_NAME_get_index_by_NID(const_cast<X509_NAME *>(name), nid, -1);
    if (i < 0) {
        return "";
    }
    auto data = X509_NAME_ENTRY_get_data(X509_NAME_get_entry(name, i));
    // ASN1_STRING data is NUL-terminated; ASN1_STRING_length is deprecated since 4.1 and its successor is not in 3.5.
    return string(reinterpret_cast<const char *>(ASN1_STRING_get0_data(data)));
}

// The self-signed profile both certificates get from DtlsEnvironment::BuildSelfSignedCertificate, read back from
// the PEM the peer received: v3, nonzero serial, a subject of exactly O then CN, both <prefix><digits>,
// issuer == subject, valid 10 years either side of creation, no extensions, signed by its own key with the given
// algorithm. The same assertions held on the two hand-written copies the helper replaced, so a change to the
// shared helper (or a generator that stops using it) that alters any of these fields fails here.
static void expectSelfSignedProfile(const string &name, const string &pem, const string &cn_prefix, int sig_nid) {
    BIO *bio = BIO_new_mem_buf(pem.data(), (int)pem.size());
    X509 *cert = bio ? PEM_read_bio_X509(bio, nullptr, nullptr, nullptr) : nullptr;
    BIO_free(bio);
    expect(name + ": the peer certificate parses", cert != nullptr);
    if (!cert) {
        return;
    }
    expect(name + ": version 3", X509_get_version(cert) == 2);
    expect(name + ": nonzero serial", ASN1_INTEGER_get(X509_get0_serialNumber(cert)) > 0);
    string cn_str = nameEntry(X509_get_subject_name(cert), NID_commonName);
    string o = nameEntry(X509_get_subject_name(cert), NID_organizationName);
    string suffix = cn_str.size() > cn_prefix.size() ? cn_str.substr(cn_prefix.size()) : "";
    expect(name + ": CN is the prefix and a number", cn_str.compare(0, cn_prefix.size(), cn_prefix) == 0 && !suffix.empty()
           && suffix.find_first_not_of("0123456789") == string::npos, cn_str);
    expect(name + ": O equals CN", cn_str == o, o);
    const X509_NAME *subject = X509_get_subject_name(cert);
    int entries = X509_NAME_entry_count(subject);
    expect(name + ": subject is exactly O then CN", entries == 2
           && OBJ_obj2nid(X509_NAME_ENTRY_get_object(X509_NAME_get_entry(subject, 0))) == NID_organizationName
           && OBJ_obj2nid(X509_NAME_ENTRY_get_object(X509_NAME_get_entry(subject, 1))) == NID_commonName,
           to_string(entries) + " entries");
    expect(name + ": self-issued", X509_NAME_cmp(X509_get_subject_name(cert), X509_get_issuer_name(cert)) == 0);
    int days = 0, secs = 0;
    ASN1_TIME_diff(&days, &secs, X509_get0_notBefore(cert), X509_get0_notAfter(cert));
    expect(name + ": valid for 20 years", days == 7300, to_string(days) + " days");
    expect(name + ": no extensions", X509_get_ext_count(cert) == 0, to_string(X509_get_ext_count(cert)) + " extensions");
    EVP_PKEY *key = X509_get0_pubkey(cert);
    expect(name + ": signed by its own key", key && X509_verify(cert, key) == 1);
    int nid = X509_get_signature_nid(cert);
    expect(name + ": signature algorithm", nid == sig_nid, OBJ_nid2sn(nid));
    X509_free(cert);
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
        expectSelfSignedProfile("classic certificate", client.remote_cert, "mediasoup", NID_ecdsa_with_SHA1);
    });
    poller->sync([&]() {
        Peer client, server;
        client.transport = make_shared<DtlsTransport>(poller, &client);
        server.transport = make_shared<DtlsTransport>(poller, &server, true);
        connect(client, server, sha256Of(*client.transport), sha256Of(*server.transport));
        expect("mldsa87 handshake: server connected", server.connected, server.transport->GetFailureReason());
        expect("mldsa87 handshake: client connected", client.connected, client.transport->GetFailureReason());
#if defined(DTLS1_3_VERSION)
        expectSelfSignedProfile("ML-DSA-87 certificate", client.remote_cert, "mediasoup-mldsa87-", NID_ML_DSA_87);
#else
        expectSelfSignedProfile("fallback certificate", client.remote_cert, "mediasoup", NID_ecdsa_with_SHA1);
#endif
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

    // ---- dtls_cert=mldsa87 with a peer that cannot use ML-DSA-87 ----
    // The server must fail the handshake and the reason must say why, because WebRtcTransport logs it as the hint
    // to retry without dtls_cert=mldsa87. The same bare client with ML-DSA-87 in its list is the control: it must
    // not fail, so the assertion is about the signature algorithms and not about the bare client.
    poller->sync([&]() {
        Peer probe;
        probe.transport = make_shared<DtlsTransport>(poller, &probe, true);
        bool mldsa = probe.transport->UsesMldsa87();
        probe.transport = nullptr;
        if (!mldsa) {
            cout << "skip: no ML-DSA-87 certificate in this build (needs OpenSSL >= 4.1.0 for DTLS 1.3), "
                    "so a peer without ML-DSA is not rejected" << endl;
            return;
        }
        struct Case {
            const char *name;
            const char *sigalgs;
            bool must_fail;
        };
        const Case cases[] = {
            { "client without ML-DSA-87", "ecdsa_secp256r1_sha256:rsa_pss_rsae_sha256:ed25519", true },
            { "client with ML-DSA-87 (control)", "mldsa87:ecdsa_secp256r1_sha256:rsa_pss_rsae_sha256:ed25519", false },
        };
        for (auto &c : cases) {
            string name = string("mldsa87 server, ") + c.name;
            string error;
            auto hello = clientHello(c.sigalgs, error);
            expect(name + ": bare client built its ClientHello", error.empty() && !hello.empty(), error);
            Peer server;
            server.transport = make_shared<DtlsTransport>(poller, &server, true);
            server.transport->SetRemoteFingerprint(sha256Fingerprint(string(95, 'A')));
            server.transport->Run(DtlsTransport::Role::SERVER);
            for (auto &datagram : hello) {
                server.transport->ProcessDtlsData(datagram.data(), datagram.size());
            }
            auto &reason = server.transport->GetFailureReason();
            if (c.must_fail) {
                expect(name + ": server failed", server.failed);
                expect(name + ": reason names the signature algorithm", contains(reason, "no suitable signature algorithm"), reason);
            } else {
                expect(name + ": server did not fail", !server.failed, reason);
                expect(name + ": server answered with its flight", !server.outgoing.empty());
            }
        }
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
