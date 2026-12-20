///|/ Copyright (c) Advanced3dPrinting LLC 2026
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
// P7 host-coverage integration tests: the real AiDetectionService (worker thread, list HTTP,
// Utils/Http, ORT session) against the offline mock printer server (tests/ai_detection_service/
// mock_p7.py, run by run_p7_mock_tests.sh). Every test skips (WARN, no failure) when
// A3DP_AI_P7_MOCK_URL is unset, so a plain CI test run does not need the harness.
//
// No real printer is contacted: the mock listens on 127.0.0.1 and every assertion is made on its
// request log (/ctrl/log) plus the monitor callback steps.

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <catch2/catch.hpp>

#include "libslic3r/AiDetection/CameraProbe.hpp"
#include "libslic3r/AiDetection/FailMonitor.hpp"
#include "libslic3r/AiDetection/OctoPrintQuery.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "slic3r/Utils/AiDetectionService.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::ai;

namespace {

std::string mock_base()
{
    const char* env = std::getenv("A3DP_AI_P7_MOCK_URL");
    return env != nullptr ? std::string(env) : std::string();
}

std::string resources_dir() { return std::string(AI_RESOURCES_DIR); }

AiProbeRequest req_for(PrintHostType ht, const std::string& base, const std::string& apikey)
{
    AiProbeRequest req;
    req.inputs.host_type = ht;
    req.inputs.print_host = base;
    req.apikey = apikey;
    req.host_key = base + "#ht" + std::to_string(int(ht));
    return req;
}

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& tag)
    {
        const auto base  = std::filesystem::temp_directory_path();
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = base / ("ai_p7_service_" + tag + "_" + std::to_string(stamp));
        std::filesystem::create_directories(path);
    }
    ~TempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    std::string str() const { return path.string(); }
};

std::string ctrl_get(const std::string& base, const std::string& path)
{
    const AiDetectionService::HttpReply r = AiDetectionService::http_get(base + path, std::string(), std::string(), false);
    return r.status == 200 ? r.body : std::string();
}

int count_occurrences(const std::string& haystack, const std::string& needle)
{
    int    n = 0;
    size_t pos = 0;
    while ((pos = haystack.find(needle, pos)) != std::string::npos) {
        ++n;
        pos += needle.size();
    }
    return n;
}

AiDetectionService::FailMonitorArmConfig make_arm_config(const AiProbeRequest& req, const std::string& data_dir)
{
    AiDetectionService::FailMonitorArmConfig cfg;
    cfg.probe = req;
    cfg.settings = AiDetectionSettings();
    cfg.settings.cadence_s             = 1;
    cfg.settings.conf_threshold        = 0.30f;
    cfg.settings.alert_consecutive     = 3;
    cfg.settings.auto_pause            = true;
    cfg.settings.auto_pause_consecutive = 3;
    cfg.settings.realert_min_s         = 1800;
    cfg.settings.frame_retention_days  = 7;
    cfg.rotate_180  = false;
    cfg.resources_dir = resources_dir();
    cfg.data_dir      = data_dir;
    return cfg;
}

// Runs one armed monitor against the mock (state=printing, frame=flagged, bed=60), waits for the
// alert+pause step and the loop-end step, and returns every callback step in order.
struct MonitorRun {
    std::vector<MonitorStep> steps;
    bool                     saw_alert  = false;
    bool                     saw_pause  = false;
    bool                     saw_ended  = false;
    bool                     timed_out  = false;
};

MonitorRun run_monitor(const std::string& base, PrintHostType ht, const std::string& apikey,
                       const std::string& data_dir_tag, bool expect_alert_and_pause)
{
    const std::string reset = ctrl_get(base, "/ctrl/reset?state=printing&frame=flagged&bed=60");
    REQUIRE_FALSE(reset.empty());

    TempDir tmp(data_dir_tag);

    MonitorRun        run;
    std::mutex        mu;
    std::condition_variable cv;

    AiDetectionService svc;
    svc.set_monitor_callback([&](const MonitorStep& step) {
        std::lock_guard<std::mutex> lock(mu);
        run.steps.push_back(step);
        if (step.has_alert)
            run.saw_alert = true;
        if (step.has_pause)
            run.saw_pause = true;
        if (step.ended) {
            run.saw_ended = true;
            cv.notify_all();
        }
        cv.notify_all();
    });

    const AiProbeRequest req = req_for(ht, base, apikey);
    const ProbeCache     v   = svc.probe_now(req);
    CHECK(v.state == ProbeState::Ready);

    svc.arm_fail_monitor(make_arm_config(req, tmp.str()));

    {
        std::unique_lock<std::mutex> lock(mu);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(90);
        cv.wait_until(lock, deadline, [&]() {
            if (run.saw_ended)
                return true;
            // Unsupported host never arms — allow the wait to end quickly when nothing will run.
            return !expect_alert_and_pause && std::chrono::steady_clock::now() + std::chrono::seconds(3) > deadline;
        });
        if (!run.saw_ended) {
            // Give the monitor a short grace period; anything past 90 s is a real timeout.
            run.timed_out = !cv.wait_until(lock, std::chrono::steady_clock::now() + std::chrono::seconds(2),
                                           [&]() { return run.saw_ended; });
        }
    }
    return run;
}

} // namespace

// ---- probe path: host families over the mock HTTP server ------------------------------------

TEST_CASE("P7 mock probe: Moonraker-family candidate walk covers Moonraker and (when built) U1 Snapmaker", "[ai][service][mock][probe]")
{
    const std::string base = mock_base();
    if (base.empty()) {
        WARN("A3DP_AI_P7_MOCK_URL not set — skipping mock-HTTP probe test (run run_p7_mock_tests.sh)");
        return;
    }

    AiDetectionService svc;

    // Moonraker: /server/webcams/list (X-Api-Key) -> snapshot URL from the list.
    {
        const ProbeCache v = svc.probe_now(req_for(htMoonraker, base, "mrkey"));
        CHECK(v.state == ProbeState::Ready);
        CHECK(v.url == base + "/snap.jpg");
        CHECK(v.checked_at > 0);
        const std::string log = ctrl_get(base, "/ctrl/log");
        CHECK(log.find("GET /server/webcams/list key=mrkey") != std::string::npos);
    }

#ifdef A3DP_HAVE_HT_SNAPMAKER
    // Snapmaker U1: stock Moonraker underneath -> the identical Moonraker-family probe path.
    {
        const ProbeCache v = svc.probe_now(req_for(htSnapmaker, base, "u1key"));
        CHECK(v.state == ProbeState::Ready);
        CHECK(v.url == base + "/snap.jpg");
        const std::string log = ctrl_get(base, "/ctrl/log");
        CHECK(log.find("GET /server/webcams/list key=u1key") != std::string::npos);
    }
#endif

    // Moonraker-family fallback: webcam list 404 -> /webcam/?action=snapshot.
    {
        const ProbeCache v = svc.probe_now(req_for(htMoonraker, base + "/nolist", "mrkey"));
        CHECK(v.state == ProbeState::Ready);
        CHECK(v.url == base + "/nolist/webcam/?action=snapshot");
    }
}

TEST_CASE("P7 mock probe: OctoPrint-family /webcam snapshot, host-root fallback, HTML=no camera", "[ai][service][mock][probe]")
{
    const std::string base = mock_base();
    if (base.empty()) {
        WARN("A3DP_AI_P7_MOCK_URL not set — skipping mock-HTTP probe test (run run_p7_mock_tests.sh)");
        return;
    }

    AiDetectionService svc;

    for (PrintHostType ht : { htOctoPrint, htKlipper }) {
        const ProbeCache v = svc.probe_now(req_for(ht, base, "opkey"));
        CHECK(v.state == ProbeState::Ready);
        CHECK(v.url == base + "/webcam/?action=snapshot");
        const std::string log = ctrl_get(base, "/ctrl/log");
        CHECK(log.find("GET /webcam/?action=snapshot key=opkey") == std::string::npos); // snapshot gets no key
    }

    // OctoPrint: /webcam route 404 -> falls back to the host root, which serves a JPEG.
    {
        const ProbeCache v = svc.probe_now(req_for(htOctoPrint, base + "/norootcam", "opkey"));
        CHECK(v.state == ProbeState::Ready);
        CHECK(v.url == base + "/norootcam/");
    }

    // A 200 HTML login/wrong-route page is never a camera: both OctoPrint candidates fail the
    // JPEG SOI/length check -> Unavailable (Device bar greys the toggle).
    {
        const ProbeCache v = svc.probe_now(req_for(htOctoPrint, base + "/html", "opkey"));
        CHECK(v.state == ProbeState::Unavailable);
        CHECK(v.url.empty());
    }
}

// ---- monitor + pause path over the mock HTTP server -----------------------------------------

TEST_CASE("P7 mock monitor: Moonraker-family host polls print_stats, auto-pauses and verifies", "[ai][service][mock][monitor]")
{
    const std::string base = mock_base();
    if (base.empty()) {
        WARN("A3DP_AI_P7_MOCK_URL not set — skipping mock-HTTP monitor test (run run_p7_mock_tests.sh)");
        return;
    }

    const MonitorRun run = run_monitor(base, htMoonraker, "mrkey", "moonraker", true);
    REQUIRE_FALSE(run.timed_out);
    REQUIRE(run.saw_alert);
    REQUIRE(run.saw_pause);
    REQUIRE(run.saw_ended);

    bool found_pause = false;
    for (const MonitorStep& s : run.steps) {
        if (s.has_alert) {
            CHECK(s.alert.cls_name == "spaghetti");
            CHECK(s.alert.consecutive == 3);
            CHECK(s.alert.body.find("in 3 consecutive frames") != std::string::npos);
        }
        if (s.has_pause) {
            found_pause = true;
            CHECK(s.pause.confirmed);
            CHECK(s.pause.auto_pause);
            CHECK(s.pause.bed_target_known);
            CHECK(s.pause.bed_target_c == Approx(60.0));
            CHECK(s.pause.bed_reasserted);
            CHECK(s.pause.log_line.find("pause_source: slicer_yolo") != std::string::npos);
        }
    }
    CHECK(found_pause);

    const std::string log = ctrl_get(base, "/ctrl/log");
    // Single-object queries only; pause sequence: heater_bed -> PAUSE -> pause_resume + print_stats
    // verify -> M140 re-assert, exactly once.
    CHECK(log.find("GET /printer/objects/query?print_stats key=mrkey") != std::string::npos);
    CHECK(log.find("GET /printer/objects/query?heater_bed key=mrkey") != std::string::npos);
    CHECK(count_occurrences(log, "POST /printer/gcode/script key=mrkey body={\"script\":\"PAUSE\"}") == 1);
    CHECK(count_occurrences(log, "POST /printer/gcode/script key=mrkey body={\"script\":\"M140 S60\"}") == 1);
    CHECK(log.find("GET /printer/objects/query?pause_resume key=mrkey") != std::string::npos);
    CHECK(log.find(',') == std::string::npos); // no comma-combined object query anywhere
    // The loop ended because the mock reports paused for 2 polls (no extra snapshots after pause).
    CHECK(log.find("GET /snap.jpg") != std::string::npos);
}

#ifdef A3DP_HAVE_HT_SNAPMAKER
TEST_CASE("P7 mock monitor: Snapmaker U1 (htSnapmaker) uses the Moonraker monitor + pause path", "[ai][service][mock][monitor][u1]")
{
    const std::string base = mock_base();
    if (base.empty()) {
        WARN("A3DP_AI_P7_MOCK_URL not set — skipping mock-HTTP monitor test (run run_p7_mock_tests.sh)");
        return;
    }

    const MonitorRun run = run_monitor(base, htSnapmaker, "u1key", "u1", true);
    REQUIRE_FALSE(run.timed_out);
    REQUIRE(run.saw_alert);
    REQUIRE(run.saw_pause);
    REQUIRE(run.saw_ended);
    for (const MonitorStep& s : run.steps) {
        if (s.has_pause) {
            CHECK(s.pause.confirmed);
            CHECK(s.pause.log_line.find("pause_source: slicer_yolo") != std::string::npos);
        }
    }
    const std::string log = ctrl_get(base, "/ctrl/log");
    CHECK(log.find("GET /printer/objects/query?print_stats key=u1key") != std::string::npos);
    CHECK(count_occurrences(log, "POST /printer/gcode/script key=u1key body={\"script\":\"PAUSE\"}") == 1);
}
#endif

TEST_CASE("P7 mock monitor: OctoPrint host state poll + auto-pause + M140 re-assert via REST API", "[ai][service][mock][monitor][octoprint]")
{
    const std::string base = mock_base();
    if (base.empty()) {
        WARN("A3DP_AI_P7_MOCK_URL not set — skipping mock-HTTP monitor test (run run_p7_mock_tests.sh)");
        return;
    }

    const MonitorRun run = run_monitor(base, htOctoPrint, "opkey", "octoprint", true);
    REQUIRE_FALSE(run.timed_out);
    REQUIRE(run.saw_alert);
    REQUIRE(run.saw_pause);
    REQUIRE(run.saw_ended);

    bool found_pause = false;
    for (const MonitorStep& s : run.steps) {
        if (s.has_alert) {
            CHECK(s.alert.cls_name == "spaghetti");
            CHECK(s.alert.consecutive == 3);
        }
        if (s.has_pause) {
            found_pause = true;
            CHECK(s.pause.confirmed);
            CHECK(s.pause.auto_pause);
            CHECK(s.pause.bed_target_known);
            CHECK(s.pause.bed_target_c == Approx(60.0));
            CHECK(s.pause.bed_reasserted);
            CHECK(s.pause.log_line.find("pause_source: slicer_yolo") != std::string::npos);
        }
        if (s.ended) {
            CHECK(s.end_reason == LoopEndReason::HostNotPrinting);
            CHECK_FALSE(s.has_alert);
        }
    }
    CHECK(found_pause);

    const std::string log = ctrl_get(base, "/ctrl/log");
    CHECK(log.find("GET /api/job key=opkey") != std::string::npos);
    CHECK(log.find("GET /api/printer key=opkey") != std::string::npos);
    CHECK(count_occurrences(log, "POST /api/job key=opkey body={\"action\":\"pause\",\"command\":\"pause\"}") == 1);
    CHECK(count_occurrences(log, "POST /api/printer/command key=opkey body={\"commands\":[\"M140 S60\"]}") == 1);
    // No Moonraker endpoints were touched for the OctoPrint monitor.
    CHECK(log.find("/printer/objects/query") == std::string::npos);
    CHECK(log.find("/printer/gcode/script") == std::string::npos);
}

TEST_CASE("P7 mock monitor: auto_pause=0 on OctoPrint emits zero POSTs", "[ai][service][mock][monitor][octoprint]")
{
    const std::string base = mock_base();
    if (base.empty()) {
        WARN("A3DP_AI_P7_MOCK_URL not set — skipping mock-HTTP monitor test (run run_p7_mock_tests.sh)");
        return;
    }
    REQUIRE_FALSE(ctrl_get(base, "/ctrl/reset?state=printing&frame=flagged&bed=60").empty());

    TempDir tmp("octo_nopause");
    AiDetectionService svc;
    std::mutex mu;
    std::condition_variable cv;
    std::vector<MonitorStep> steps;
    svc.set_monitor_callback([&](const MonitorStep& step) {
        std::lock_guard<std::mutex> lock(mu);
        steps.push_back(step);
        if (step.has_alert)
            cv.notify_all();
    });

    const AiProbeRequest req = req_for(htOctoPrint, base, "opkey");
    REQUIRE(svc.probe_now(req).state == ProbeState::Ready);
    auto cfg = make_arm_config(req, tmp.str());
    cfg.settings.auto_pause = false;
    svc.arm_fail_monitor(cfg);

    {
        std::unique_lock<std::mutex> lock(mu);
        cv.wait_for(lock, std::chrono::seconds(45), [&]() {
            for (const MonitorStep& s : steps)
                if (s.has_alert)
                    return true;
            return false;
        });
    }
    svc.stop_fail_monitor();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    const std::string log = ctrl_get(base, "/ctrl/log");
    CHECK(log.find("POST /api/job") == std::string::npos);              // ZERO pause POSTs
    CHECK(log.find("POST /api/printer/command") == std::string::npos);  // ZERO gcode POSTs
    bool alerted = false;
    for (const MonitorStep& s : steps)
        if (s.has_alert) {
            alerted = true;
            CHECK_FALSE(s.has_pause);
        }
    CHECK(alerted);
}

TEST_CASE("P7 mock monitor: unsupported host type (PrusaLink / Bambu) arms no monitor, never crashes", "[ai][service][mock][unsupported]")
{
    const std::string base = mock_base();
    if (base.empty()) {
        WARN("A3DP_AI_P7_MOCK_URL not set — skipping mock-HTTP monitor test (run run_p7_mock_tests.sh)");
        return;
    }
    REQUIRE_FALSE(ctrl_get(base, "/ctrl/reset?state=printing&frame=flagged&bed=60").empty());

    TempDir tmp("unsupported");
    AiDetectionService svc;
    int callback_steps = 0;
    svc.set_monitor_callback([&](const MonitorStep&) { ++callback_steps; });

    std::vector<PrintHostType> unsupported = { htPrusaLink, htPrusaConnect, htDuet, htFlashAir, htAstroBox, htRepetier, htMPMDv2, htMKS, htMiniDeltaLCD };
#ifdef A3DP_HAVE_HT_BAMBU
    unsupported.push_back(htBambu);
#endif

    for (PrintHostType ht : unsupported) {
        CHECK_FALSE(is_moonraker_family(ht));
        CHECK_FALSE(is_octoprint_family(ht));
        const AiProbeRequest req = req_for(ht, base, "badkey");
        svc.arm_fail_monitor(make_arm_config(req, tmp.str()));
        // Worker processes the arm job and rejects it immediately (fail-closed, no monitor).
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        CHECK_FALSE(svc.fail_monitor_armed());
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    CHECK(callback_steps == 0);
    const std::string log = ctrl_get(base, "/ctrl/log");
    // An un-armed host never polls or POSTs anything at the mock.
    CHECK(log.find("GET /api/job") == std::string::npos);
    CHECK(log.find("GET /printer/objects/query") == std::string::npos);
    CHECK(log.find("POST ") == std::string::npos);

    // Manual pause is also refused for an unsupported host (no stale adapter, no crash).
    svc.request_manual_pause();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(callback_steps == 0);
}
