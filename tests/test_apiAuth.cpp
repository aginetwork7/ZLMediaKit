/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// Checks for ZLM_API_AUTH_MODE (server/ApiAuth.h). Runs every check, prints each failure, exits non-zero if any failed.
// Standalone: c++ -std=c++11 -I. tests/test_apiAuth.cpp -o test_apiAuth && ./test_apiAuth

#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include "../server/ApiAuth.h"

using namespace mediakit;

static int failures = 0;

static void expect(bool ok, const std::string &what) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL %s\n", what.c_str());
    }
}

int main() {
    expect(parseApiAuthMode(nullptr) == ApiAuthMode::On, "unset means on");
    expect(parseApiAuthMode("") == ApiAuthMode::On, "empty means on");
    expect(parseApiAuthMode("on") == ApiAuthMode::On, "on");
    expect(parseApiAuthMode("loopback") == ApiAuthMode::Loopback, "loopback");
    expect(parseApiAuthMode("off") == ApiAuthMode::Off, "off");
    for (const char *bad : {"OFF", "Off", "LOOPBACK", "Loopback", "true", "false", "0", " loopback", "loopback ", "off "}) {
        bool threw = false;
        try {
            parseApiAuthMode(bad);
        } catch (const std::invalid_argument &) {
            threw = true;
        }
        expect(threw, std::string("rejects '") + bad + "'");
    }

    for (const char *ip : {"127.0.0.1", "127.255.255.254", "::1", "::ffff:127.0.0.1"}) {
        expect(isLoopbackPeer(ip), std::string("loopback ") + ip);
    }
    for (const char *ip : {"", "10.0.0.1", "128.0.0.1", "1127.0.0.1", "192.168.2.50", "::2", "::ffff:10.0.0.1", "fe80::1"}) {
        expect(!isLoopbackPeer(ip), std::string("not loopback ") + ip);
    }

    // Exemption decision for a given address only. That check_secret passes the socket's own peer
    // address (socketPeerIp), not the forwarded_ip_header value, is NOT covered here (needs a session stub).
    for (const char *ip : {"127.0.0.1", "::1", "192.168.2.50", ""}) {
        expect(!apiSecretExempt(ApiAuthMode::On, ip), std::string("on asks ") + ip);
        expect(apiSecretExempt(ApiAuthMode::Off, ip), std::string("off skips ") + ip);
    }
    for (const char *ip : {"127.0.0.1", "::1", "::ffff:127.0.0.1"}) {
        expect(apiSecretExempt(ApiAuthMode::Loopback, ip), std::string("loopback skips ") + ip);
    }
    for (const char *ip : {"192.168.2.50", "10.0.0.1", "::ffff:10.0.0.1", ""}) {
        expect(!apiSecretExempt(ApiAuthMode::Loopback, ip), std::string("loopback asks ") + ip);
    }

    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    std::printf("test_apiAuth: all checks passed\n");
    return EXIT_SUCCESS;
}
