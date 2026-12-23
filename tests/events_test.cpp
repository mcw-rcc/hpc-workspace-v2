#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <string>

#include "../src/caps.h"
#include "../src/events.h"

bool debugflag = false;
bool traceflag = false;
int debuglevel = 0;

// init caps here, when euid!=uid
Cap caps{};

static void setZone() {
    setenv("TZ", "UTC0", 1);
    tzset();
    unsetenv("SLURM_JOB_ID");
    unsetenv("WS_VIA");
}

TEST_CASE("event line, all and optional fields", "[events][mcw]") {
    setZone();
    CHECK(events::format({"create", "lab_a", "alice", "data1", "", "", 86400, 1}, "alice", "host1", 0) ==
          R"({"ts":"1970-01-01T00:00:00+0000","action":"create","fs":"lab_a","owner":"alice","by":"alice",)"
          R"("ws":"data1","expires":"1970-01-02T00:00:00+0000","ext_left":1,"host":"host1","via":"cli"})");
    CHECK(events::format({"restore", "lab_a", "alice", "data1", "alice-data1-77", "new"}, "root", "host1", 0) ==
          R"({"ts":"1970-01-01T00:00:00+0000","action":"restore","fs":"lab_a","owner":"alice","by":"root",)"
          R"("ws":"data1","id":"alice-data1-77","into":"new","host":"host1","via":"cli"})");
}

TEST_CASE("event line, values from the environment are checked", "[events][mcw]") {
    setZone();
    const events::Event event{"release", "lab_a", "alice", "data1"};
    setenv("SLURM_JOB_ID", "123456", 1);
    setenv("WS_VIA", "dashboard", 1);
    auto line = events::format(event, "alice", "host1", 0);
    CHECK(line.find(R"("job":"123456","via":"dashboard"})") != std::string::npos);

    for (const char* bad : {"", "1\"2", "12\n34", "123456789012345678901"}) {
        setenv("SLURM_JOB_ID", bad, 1);
        CHECK(events::format(event, "alice", "host1", 0).find("\"job\"") == std::string::npos);
    }
    for (const char* bad : {"", "Dash", "a b", "x\",\"by\":\"root", "abcdefghijklmnopq"}) {
        setenv("WS_VIA", bad, 1);
        CHECK(events::format(event, "alice", "host1", 0).find(R"("via":"cli"})") != std::string::npos);
    }
    setZone();
}

TEST_CASE("event line, strings are escaped to one line of ASCII", "[events][mcw]") {
    setZone();
    auto line = events::format({"create", "lab_a", "alice", "a\"b\\c\nd\xff"}, "alice", "host1", 0);
    const std::string expected = R"("ws":"a\"b\\c\u000ad\u)" "00ff\"";
    CHECK(line.find(expected) != std::string::npos);
    CHECK(line.find('\n') == std::string::npos);
}

TEST_CASE("workspace name from DB id", "[events][mcw]") {
    CHECK(events::nameFromId("alice-data1", "alice", false) == "data1");
    CHECK(events::nameFromId("alice-my-data-2", "alice", false) == "my-data-2");
    CHECK(events::nameFromId("alice-my-data-2-1700000000", "alice", true) == "my-data-2");
    CHECK(events::nameFromId("mean-user-name-data1-1700000000", "mean-user-name", true) == "data1");
    CHECK(events::nameFromId("other", "alice", false) == "other");
}
