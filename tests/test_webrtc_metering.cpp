/*
 * Checks the WebRTC traffic metering log (MeteringLogWriter, WebRtcMeteringRecord): the line format, the
 * UTC time stamp and file name, switching to a new file at UTC midnight, deleting expired files, recreating
 * a deleted file, and surviving a directory that cannot be created. The clock is injected. Exits non-zero
 * if any check fails.
 */

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>
#include "json/json.h"
#include "Util/File.h"
#include "Util/logger.h"
#include "Util/util.h"
#include "../webrtc/WebRtcMetering.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

static int s_failed = 0;

#define EXPECT(cond)                                                                                                   \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            cerr << "FAIL " << __LINE__ << ": " #cond << endl;                                                       \
            ++s_failed;                                                                                                \
        }                                                                                                              \
    } while (0)

// 2026-12-23T03:29:31.123Z
static constexpr uint64_t kNow = 1797996571123ULL;
static constexpr uint64_t kDayMS = 24 * 3600 * 1000ULL;

static vector<string> readLines(const string &path) {
    vector<string> lines;
    auto data = File::loadFile(path);
    size_t start = 0;
    while (start < data.size()) {
        auto end = data.find('\n', start);
        if (end == string::npos) {
            // A line without its '\n' must never be left behind.
            lines.emplace_back("<partial>" + data.substr(start));
            break;
        }
        lines.emplace_back(data.substr(start, end - start));
        start = end + 1;
    }
    return lines;
}

static Json::Value parse(const string &line) {
    Json::Value value;
    Json::Reader reader;
    EXPECT(reader.parse(line, value));
    return value;
}

static string makeTempDir() {
    auto dir = string("/tmp/zlm_metering_test_") + makeRandStr(8) + "/";
    File::create_path(dir, 0755);
    return dir;
}

static void testTimeFormat() {
    EXPECT(MeteringLogWriter::formatTime(0) == "1970-01-01T00:00:00.000Z");
    EXPECT(MeteringLogWriter::formatTime(kNow) == "2026-12-23T03:29:31.123Z");
    EXPECT(MeteringLogWriter::formatTime(1709251199999ULL) == "2024-02-29T23:59:59.999Z");
    EXPECT(MeteringLogWriter::formatTime(951868800000ULL) == "2000-03-01T00:00:00.000Z");
    EXPECT(MeteringLogWriter::fileName(kNow) == "metering-20261223.log");
    // The last millisecond of a year and the first of the next.
    EXPECT(MeteringLogWriter::fileName(1798761599999ULL) == "metering-20261231.log");
    EXPECT(MeteringLogWriter::fileName(1798761599999ULL + 1) == "metering-20270101.log");
}

static void testRecordJson() {
    WebRtcMeteringRecord record;
    record.conn_id = "abc+/=";
    record.create_time = 1797996000000ULL;
    record.session_type = "whep_player";
    record.app = "live";
    record.stream = "aabbccddeeff-1-0";
    record.device_id = "nvr\"1\n";
    record.source_id = "aabbccddeeff-1-0";
    record.send_bytes = 123456789012ULL;
    record.recv_bytes = 42;

    auto line = record.toJson("zlm-1", kNow);
    EXPECT(line.find('\n') == string::npos);
    EXPECT(line == "{\"ts\":\"2026-12-23T03:29:31.123Z\",\"zlm_host\":\"zlm-1\",\"conn_id\":\"abc+/=\",\"create_time\":1797996000000,"
                   "\"session_type\":\"whep_player\",\"app\":\"live\",\"stream\":\"aabbccddeeff-1-0\",\"device_id\":\"nvr\\\"1\\n\","
                   "\"source_id\":\"aabbccddeeff-1-0\",\"send_bytes\":123456789012,\"recv_bytes\":42,\"final\":false}");
    auto value = parse(line);
    EXPECT(value["device_id"].asString() == "nvr\"1\n");
    EXPECT(!value.isMember("reason"));

    record.final = true;
    record.reason = "接受rtp/rtcp/datachannel超时";
    value = parse(record.toJson("zlm-1", kNow));
    EXPECT(value["final"].asBool());
    EXPECT(value["reason"].asString() == record.reason);
    EXPECT(value["send_bytes"].asUInt64() == 123456789012ULL);
}

static void testWriteAndRollover() {
    auto dir = makeTempDir();
    uint64_t now = kDayMS * (kNow / kDayMS + 1) - 2;
    MeteringLogWriter writer(dir + "metering", [&now]() { return now; });
    EXPECT(writer.dir() == dir + "metering/");

    // 2026-12-23T23:59:59.998Z: the directory is created by the first write.
    EXPECT(writer.write("{\"n\":1}", now));
    now += 1;
    EXPECT(writer.write("{\"n\":2}", now));
    // Midnight UTC: the next line goes to the next day's file.
    now += 1;
    EXPECT(writer.write("{\"n\":3}", now));

    auto day1 = readLines(dir + "metering/metering-20261223.log");
    auto day2 = readLines(dir + "metering/metering-20261224.log");
    EXPECT(day1.size() == 2 && day1[0] == "{\"n\":1}" && day1[1] == "{\"n\":2}");
    EXPECT(day2.size() == 1 && day2[0] == "{\"n\":3}");

    // A file deleted from outside is created again on the next write.
    File::delete_file(dir + "metering/metering-20261224.log");
    writer.checkFile();
    EXPECT(writer.write("{\"n\":4}", now));
    day2 = readLines(dir + "metering/metering-20261224.log");
    EXPECT(day2.size() == 1 && day2[0] == "{\"n\":4}");

    // A partial line left by a crash is ended before the next line, which stays whole.
    {
        auto path = dir + "metering/metering-20261225.log";
        File::saveFile("{\"n\":", path);
        EXPECT(writer.write("{\"n\":5}", now + kDayMS));
        auto lines = readLines(path);
        EXPECT(lines.size() == 2 && lines[0] == "{\"n\":" && lines[1] == "{\"n\":5}");
    }
    File::delete_file(dir, true);
}

static void testRemoveExpired() {
    auto dir = makeTempDir();
    // Today is 2026-12-23; with 7 days kept, 2026-12-16 is the oldest file left.
    vector<string> kept = { "metering-20261223.log", "metering-20261222.log", "metering-20261216.log", "metering-20261224.log",
                            // Not metering files: never deleted.
                            "metering-2026121.log", "metering-20261301.log", "metering-20260231.log", "other.log",
                            "metering-20261201.log.bak" };
    vector<string> expired = { "metering-20261215.log", "metering-20261101.log", "metering-19991231.log" };
    for (auto &name : kept) {
        File::saveFile("x\n", dir + name);
    }
    for (auto &name : expired) {
        File::saveFile("x\n", dir + name);
    }
    MeteringLogWriter writer(dir);
    writer.removeExpired(kNow, 7);
    for (auto &name : kept) {
        EXPECT(File::fileExist(dir + name));
    }
    for (auto &name : expired) {
        EXPECT(!File::fileExist(dir + name));
    }
    // 0 keeps every file.
    writer.removeExpired(kNow + 100 * kDayMS, 0);
    EXPECT(File::fileExist(dir + "metering-20261216.log"));
    File::delete_file(dir, true);
}

static void testWriteError() {
    auto dir = makeTempDir();
    // The metering directory cannot be created where a regular file is.
    File::saveFile("x", dir + "blocked");
    MeteringLogWriter writer(dir + "blocked/metering/");
    EXPECT(!writer.write("{\"n\":1}", kNow));
    // Not tried again within a second, even though it would work now.
    File::delete_file(dir + "blocked");
    EXPECT(!writer.write("{\"n\":2}", kNow + 999));
    EXPECT(writer.write("{\"n\":3}", kNow + 1000));
    File::delete_file(dir, true);
}

int main() {
    Logger::Instance().add(std::make_shared<ConsoleChannel>("stderr", LError));
    testTimeFormat();
    testRecordJson();
    testWriteAndRollover();
    testRemoveExpired();
    testWriteError();
    if (s_failed) {
        cerr << s_failed << " check(s) failed" << endl;
        return EXIT_FAILURE;
    }
    cout << "all checks passed" << endl;
    return EXIT_SUCCESS;
}
