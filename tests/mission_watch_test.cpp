// Regression test: every MISSION_ACK must be reported, including two in a row
// with the same result. Needs the generated MAVLink headers from a normal build:
//
//   g++ -std=c++17 -I. -Ibuild/mavlink-install/include \
//       tests/mission_watch_test.cpp backend/mission/watch.cpp -o /tmp/t && /tmp/t

#include "backend/mission/watch.hpp"

#include <cstdio>

using Status = VehicleState::UploadStatus;
using Upload = MissionWatch::Actions::Upload;

static int failures = 0;

int main()
{
    const auto   now = MissionWatch::Clock::now();
    MissionWatch watch(now);
    MissionWatch::Progress p;

    auto expect = [&](const char* what, Upload want) {
        const bool ok = watch.tick(p, now).upload == want;
        std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
        failures += !ok;
    };
    auto ack = [&](Status s) { p.upload = s; ++p.upload_acks; };

    expect("idle",                       Upload::None);
    ack(Status::Failed);   expect("first rejection",            Upload::Failed);
    expect("no new ACK, nothing to do",  Upload::None);
    ack(Status::Failed);   expect("second rejection in a row",  Upload::Failed);
    ack(Status::Failed);   expect("third rejection in a row",   Upload::Failed);
    p.upload = Status::InProgress;
    expect("upload in progress",         Upload::None);
    ack(Status::Accepted); expect("accepted",                   Upload::Accepted);
    ack(Status::Accepted); expect("accepted again",             Upload::Accepted);
    expect("no new ACK after that",      Upload::None);

    return failures ? 1 : 0;
}
