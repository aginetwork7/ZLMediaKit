/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// Checks for ZLM_RTSP_AUTH_MODE (src/Rtsp/RtspAuthMode.h). Runs every check, prints each failure, exits non-zero if any failed.
// Standalone: c++ -std=c++11 tests/test_rtspAuthMode.cpp -o test_rtspAuthMode && ./test_rtspAuthMode

#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include "../src/Rtsp/RtspAuthMode.h"

using namespace mediakit;

static int failures = 0;

static void expect(bool ok, const std::string &what) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL %s\n", what.c_str());
    }
}

int main() {
    // RtspSession starts from kDefaultRtspAuthMode until loadRtspAuthMode() runs.
    expect(kDefaultRtspAuthMode == RtspAuthMode::On, "default is on");
    expect(parseRtspAuthMode(nullptr) == kDefaultRtspAuthMode, "unset means the default");
    expect(parseRtspAuthMode(nullptr) == RtspAuthMode::On, "unset means on");
    expect(rtspDescribeAsksAccount(RtspAuthMode::On), "on asks DESCRIBE for the account");
    expect(!rtspDescribeAsksAccount(RtspAuthMode::Off), "off skips the account");
    expect(parseRtspAuthMode("") == RtspAuthMode::On, "empty means on");
    expect(parseRtspAuthMode("on") == RtspAuthMode::On, "on");
    expect(parseRtspAuthMode("off") == RtspAuthMode::Off, "off");
    // External devices' streams play masked only when no account can carry that limit.
    expect(rtspRefusesUnmasked(RtspAuthMode::Off, "ext", false), "off refuses unmasked ext");
    expect(!rtspRefusesUnmasked(RtspAuthMode::Off, "ext", true), "off plays masked ext");
    expect(!rtspRefusesUnmasked(RtspAuthMode::Off, "live", false), "off plays unmasked live");
    expect(!rtspRefusesUnmasked(RtspAuthMode::Off, "replay", false), "off plays unmasked replay");
    expect(!rtspRefusesUnmasked(RtspAuthMode::On, "ext", false), "on leaves ext to the account");
    // loopback is an API mode only: RTSP has no such mode, so it must not pass silently.
    for (const char *bad : {"OFF", "Off", "ON", "loopback", "true", "false", "0", "1", " off", "off ", "on "}) {
        bool threw = false;
        try {
            parseRtspAuthMode(bad);
        } catch (const std::invalid_argument &) {
            threw = true;
        }
        expect(threw, std::string("rejects '") + bad + "'");
    }

    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    std::printf("test_rtspAuthMode: all checks passed\n");
    return EXIT_SUCCESS;
}
