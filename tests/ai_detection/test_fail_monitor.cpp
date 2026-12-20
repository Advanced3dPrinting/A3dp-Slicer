///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <catch2/catch.hpp>

#include "libslic3r/AiDetection/FailMonitor.hpp"
#include "libslic3r/AiDetection/GrayImage.hpp"
#include "libslic3r/AiDetection/ImageIo.hpp"
#include "libslic3r/AiDetection/MoonrakerQuery.hpp"
#include "libslic3r/AiDetection/OctoPrintQuery.hpp"
#include "libslic3r/AiDetection/Sha256.hpp"
#include "libslic3r/AiDetection/YoloSession.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace Slic3r::ai;

namespace {

std::string model_dir() { return std::string(AI_MODEL_DIR); }
std::string model_path() { return model_dir() + "/failure-yolo11n.onnx"; }
std::string manifest_path() { return model_dir() + "/MANIFEST.json"; }
std::string data_path(const std::string& name) { return std::string(TEST_DATA_DIR) + "/ai/" + name; }

bool model_available()
{
    std::ifstream m(model_path(), std::ios::binary);
    std::ifstream j(manifest_path());
    if (m.good() && j.good())
        return true;
    WARN("failure model not bundled at " << model_dir() << " — skipping ONNX Runtime monitor detector test");
    return false;
}

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& tag)
    {
        const auto base = std::filesystem::temp_directory_path();
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = base / ("ai_fail_monitor_" + tag + "_" + std::to_string(stamp));
        std::filesystem::create_directories(path);
    }
    ~TempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    std::string str() const { return path.string(); }
};

struct FakeHost : MonitorHost {
    std::vector<HostPoll> polls;
    size_t                poll_idx = 0;
    HostPoll              default_poll{HostPrintState::Printing, "printing", ""};
    bool                  supported         = true;
    double                bed_target        = 60.0;
    bool                  bed_target_ok     = true;
    bool                  pause_send_ok     = true;
    bool                  pause_verify_ok   = true;
    int                   send_pause_calls  = 0;
    int                   verify_calls      = 0;
    int                   last_verify_timeout = 0;
    int                   send_gcode_calls  = 0;
    int                   bed_queries       = 0;
    std::vector<std::string> gcode_scripts;

    bool pause_supported() const override { return supported; }
    HostPoll query_print_state() override
    {
        if (poll_idx < polls.size())
            return polls[poll_idx++];
        return default_poll;
    }
    bool query_bed_target(double& target_c) override
    {
        ++bed_queries;
        if (!bed_target_ok)
            return false;
        target_c = bed_target;
        return true;
    }
    bool send_pause() override
    {
        ++send_pause_calls;
        return pause_send_ok;
    }
    bool verify_paused(int timeout_s) override
    {
        ++verify_calls;
        last_verify_timeout = timeout_s;
        return pause_verify_ok;
    }
    bool send_gcode(const std::string& script) override
    {
        ++send_gcode_calls;
        gcode_scripts.push_back(script);
        return true;
    }
    // Every mutating POST (PAUSE or gcode script).
    int post_count() const { return send_pause_calls + send_gcode_calls; }
};

struct FakeCamera : MonitorCamera {
    std::vector<bool>    fail_seq;
    size_t               idx          = 0;
    bool                 default_fail = false;
    std::vector<uint8_t> jpeg{0xFF, 0xD8, 0xFF, 0xE0, 1, 2, 3, 4};

    bool fetch(std::vector<uint8_t>& out, std::string& error) override
    {
        const bool fail = idx < fail_seq.size() ? fail_seq[idx] : default_fail;
        ++idx;
        if (fail) {
            error = "snapshot_failed";
            return false;
        }
        out = jpeg;
        return true;
    }
};

struct FakeDetector : MonitorDetector {
    std::vector<FrameVerdict> seq;
    size_t                    idx = 0;
    FrameVerdict              dflt;

    FrameVerdict evaluate(const std::vector<uint8_t>&) override
    {
        if (idx < seq.size())
            return seq[idx++];
        return dflt;
    }
};

FrameVerdict flagged(int cls = 0, float conf = 0.94f)
{
    FrameVerdict v;
    v.kind   = FrameKind::Flagged;
    v.cls    = cls;
    v.conf   = conf;
    v.reason = "detection";
    return v;
}

FrameVerdict clean()
{
    FrameVerdict v;
    v.kind   = FrameKind::Clean;
    v.reason = "clean";
    return v;
}

FrameVerdict unavailable(const std::string& reason = "detector_dead")
{
    FrameVerdict v;
    v.kind   = FrameKind::Unavailable;
    v.reason = reason;
    return v;
}

uint64_t utc_20261217_123456()
{
    std::tm tm{};
    tm.tm_year = 2026 - 1900;
    tm.tm_mon  = 11;
    tm.tm_mday = 17;
    tm.tm_hour = 12;
    tm.tm_min  = 34;
    tm.tm_sec  = 56;
#if defined(_WIN32)
    return uint64_t(_mkgmtime(&tm));
#else
    return uint64_t(timegm(&tm));
#endif
}

FailMonitorConfig make_cfg(const std::string& frames_root)
{
    FailMonitorConfig mc;
    mc.settings         = AiDetectionSettings();
    mc.settings.alert_consecutive = 3;
    mc.settings.realert_min_s     = 1800;
    mc.settings.auto_pause        = false;
    mc.settings.auto_pause_consecutive = 3;
    mc.settings.conf_threshold    = 0.30;
    mc.settings.frame_retention_days = 7;
    mc.alarm_classes = alarm_class_ids(mc.settings.alarm_classes);
    mc.host_key      = "127.0.0.1:7125";
    mc.frames_root   = frames_root;
    // Fixed wall clock for archive naming/pruning (verdict timing uses the monotonic now_s).
    mc.wall_now = []() { return utc_20261217_123456(); };
    return mc;
}

std::vector<uint8_t> read_file_bytes(const std::string& path)
{
    std::ifstream f(path, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

} // namespace

// ---- Copy + formatting (design §2.3 exact strings) ------------------------------------------

TEST_CASE("Fail monitor: §2.3 alert/pause/status copy is verbatim", "[ai][monitor][copy]")
{
    CHECK(std::string(copy::kFailAlertTitle) == "Possible print failure detected");
    CHECK(std::string(copy::kFailAlertView) == "View snapshot");
    CHECK(std::string(copy::kFailAlertPause) == "Pause print");
    CHECK(std::string(copy::kFailAlertDismiss) == "Dismiss");
    CHECK(std::string(copy::kPauseConfirmed) ==
          "Print paused by AI detection. Check the print, then resume from the printer screen or Mainsail.");
    CHECK(std::string(copy::kCameraOfflineStatus) == "AI detection paused: camera offline");

    CHECK(fail_alert_body("spaghetti", 3, 0.94f) ==
          "The detector saw \xE2\x80\x9Cspaghetti\xE2\x80\x9D in 3 consecutive frames (confidence 94%). "
          "Suggested: check the camera / Mainsail.");
    CHECK(fail_alert_toast("stringing", 0.83f) == "Possible print failure: stringing (83%) \xE2\x80\x94 click to view");
    CHECK(auto_paused_message(3, "spaghetti", 0.94f) ==
          "Auto-paused after 3 consecutive failure frames (spaghetti, 94%). Resume from the printer screen once you "
          "have checked the print.");

    CHECK(std::string(yolo_class_name(0)) == "spaghetti");
    CHECK(std::string(yolo_class_name(1)) == "stringing");
    CHECK(std::string(yolo_class_name(2)) == "zits");
    CHECK(format_conf_percent(0.9396f) == 94);
    CHECK(format_gcode_temperature(60.0) == "60");
    CHECK(format_gcode_temperature(60.5) == "60.5");

    // alarm_classes names -> ids
    CHECK(alarm_class_ids({"spaghetti", "stringing", "zits"}) == std::vector<int>{0, 1, 2});
    CHECK(alarm_class_ids({"stringing"}) == std::vector<int>{1});
    CHECK(alarm_class_ids({}).empty());           // any class
    CHECK(alarm_class_ids({"bogus"}) == std::vector<int>{0, 1, 2}); // fail toward detecting
}

TEST_CASE("MoonrakerQuery: single-object URLs and response parsing", "[ai][monitor][moonraker]")
{
    CHECK(moonraker_base_url("192.168.50.219:7125") == "http://192.168.50.219:7125");
    CHECK(moonraker_base_url("  http://printer.local/  ") == "http://printer.local");
    CHECK(moonraker_base_url("https://printer.local/") == "https://printer.local");
    CHECK(moonraker_base_url("").empty());

    const std::string url = moonraker_single_object_query_url("127.0.0.1:7125", "print_stats");
    CHECK(url == "http://127.0.0.1:7125/printer/objects/query?print_stats");
    CHECK(url.find(',') == std::string::npos); // single-object only; comma-combined queries return empty
    CHECK(moonraker_single_object_query_url("h", "pause_resume") == "http://h/printer/objects/query?pause_resume");
    CHECK(moonraker_single_object_query_url("h", "heater_bed") == "http://h/printer/objects/query?heater_bed");
    CHECK(moonraker_gcode_script_url("127.0.0.1:7125") == "http://127.0.0.1:7125/printer/gcode/script");
    CHECK(moonraker_pause_body() == "{\"script\":\"PAUSE\"}");
    CHECK(moonraker_gcode_script_body("M140 S60") == "{\"script\":\"M140 S60\"}");

    const std::string printing =
        "{\"result\":{\"eventtime\":1234.5,\"status\":{\"print_stats\":{\"filename\":\"cube.gcode\","
        "\"state\":\"printing\",\"print_duration\":12.0}}}}";
    {
        const PrintStatsQuery q = parse_print_stats_query(printing);
        CHECK(q.ok);
        CHECK(q.state == "printing");
        CHECK(classify_print_state(q.state) == HostPrintState::Printing);
    }
    CHECK(classify_print_state("paused") == HostPrintState::Paused);
    CHECK(classify_print_state("complete") == HostPrintState::Other);
    CHECK(classify_print_state("standby") == HostPrintState::Other);
    {
        const PrintStatsQuery q = parse_print_stats_query(
            "{\"result\":{\"status\":{\"print_stats\":{\"state\":\"paused\"}}}}");
        CHECK(q.ok);
        CHECK(q.state == "paused");
    }
    // error object, empty status (comma-combined query response), garbage
    {
        const PrintStatsQuery q = parse_print_stats_query("{\"error\":{\"code\":400,\"message\":\"bad\"}}");
        CHECK_FALSE(q.ok);
        CHECK(q.error.find("moonraker error") != std::string::npos);
    }
    CHECK_FALSE(parse_print_stats_query("{\"result\":{\"status\":{}}}").ok);
    CHECK_FALSE(parse_print_stats_query("not json").ok);
    bool is_paused = false;
    CHECK_FALSE(parse_pause_resume_query("{\"result\":{\"status\":{\"print_stats\":{\"state\":\"x\"}}}}", is_paused));
    CHECK_FALSE(is_paused);
    CHECK(parse_pause_resume_query("{\"result\":{\"status\":{\"pause_resume\":{\"is_paused\":true}}}}", is_paused));
    CHECK(is_paused);
    CHECK(parse_pause_resume_query("{\"result\":{\"status\":{\"pause_resume\":{\"is_paused\":false}}}}", is_paused));
    CHECK_FALSE(is_paused);

    double target = 0.0;
    CHECK(parse_heater_bed_target("{\"result\":{\"status\":{\"heater_bed\":{\"temperature\":58.5,\"target\":60.0}}}}", target));
    CHECK(target == Approx(60.0));
    CHECK_FALSE(parse_heater_bed_target("{\"result\":{\"status\":{\"heater_bed\":{\"target\":\"hot\"}}}}", target));
}

// ---- P7 host coverage: OctoPrint query helpers + monitor harness ---------------------------

TEST_CASE("OctoPrintQuery: REST URLs, request bodies, /api/job + /api/printer parsing", "[ai][monitor][octoprint]")
{
    CHECK(octoprint_base_url("192.168.50.150") == "http://192.168.50.150");
    CHECK(octoprint_base_url("  http://printer.local/  ") == "http://printer.local");
    CHECK(octoprint_base_url("https://printer.local///") == "https://printer.local");
    CHECK(octoprint_base_url("").empty());

    CHECK(octoprint_job_url("127.0.0.1:5000") == "http://127.0.0.1:5000/api/job");
    CHECK(octoprint_printer_url("127.0.0.1:5000") == "http://127.0.0.1:5000/api/printer");
    CHECK(octoprint_command_url("127.0.0.1:5000") == "http://127.0.0.1:5000/api/printer/command");
    CHECK(octoprint_job_url("").empty());

    CHECK(octoprint_pause_body() == "{\"action\":\"pause\",\"command\":\"pause\"}");
    CHECK(octoprint_resume_body() == "{\"action\":\"resume\",\"command\":\"pause\"}");
    CHECK(octoprint_gcode_body("M140 S60") == "{\"commands\":[\"M140 S60\"]}");
    CHECK(octoprint_bed_target_body(60.0) == "{\"command\":\"target\",\"target\":60}");
    CHECK(octoprint_bed_target_body(60.5) == "{\"command\":\"target\",\"target\":60.5}");

    // OctoPrint GET /api/job
    {
        const OctoPrintJobQuery q = parse_octoprint_job(
            "{\"job\":{\"file\":{\"name\":\"cube.gcode\"}},\"progress\":{\"completion\":12.5},\"state\":\"Printing\"}");
        CHECK(q.ok);
        CHECK(q.state == "Printing");
        CHECK(classify_octoprint_state(q.state) == HostPrintState::Printing);
        CHECK(classify_octoprint_state("Printing") == HostPrintState::Printing);
        CHECK(classify_octoprint_state("printing") == HostPrintState::Printing);
        CHECK(classify_octoprint_state("Resuming") == HostPrintState::Printing);
        CHECK(classify_octoprint_state("Paused") == HostPrintState::Paused);
        CHECK(classify_octoprint_state("pausing") == HostPrintState::Paused);
        for (const char* other : { "Operational", "Finishing", "Cancelling", "Error", "Offline", "Starting", "" })
            CHECK(classify_octoprint_state(other) == HostPrintState::Other);
    }
    CHECK_FALSE(parse_octoprint_job("{\"progress\":{}}").ok); // state missing
    CHECK_FALSE(parse_octoprint_job("[1,2]").ok);
    CHECK_FALSE(parse_octoprint_job("not json").ok);
    {
        const OctoPrintJobQuery q = parse_octoprint_job("{\"state\":\"\"}");
        CHECK_FALSE(q.ok);
        CHECK(q.error.find("state missing") != std::string::npos);
    }

    // OctoPrint GET /api/printer -> temperature.bed.target
    double target = 0.0;
    CHECK(parse_octoprint_printer_bed_target(
        "{\"temperature\":{\"bed\":{\"actual\":59.8,\"offset\":0,\"target\":60.0},\"tool0\":{\"actual\":210.0,\"target\":210.0}}}", target));
    CHECK(target == Approx(60.0));
    // key without temperature permission / bed heater off (null target) / garbage -> unknown target
    CHECK_FALSE(parse_octoprint_printer_bed_target("{\"temperature\":{}}", target));
    CHECK_FALSE(parse_octoprint_printer_bed_target("{\"temperature\":{\"bed\":{\"target\":null}}}", target));
    CHECK_FALSE(parse_octoprint_printer_bed_target("{\"temperature\":{\"bed\":{\"target\":\"60\"}}}", target));
    CHECK_FALSE(parse_octoprint_printer_bed_target("not json", target));
}

TEST_CASE("OctoPrint host: /api/job state gate + opt-in pause through the monitor harness", "[ai][monitor][octoprint]")
{
    TempDir tmp("octoprint_pause");
    FailMonitorConfig mc = make_cfg(tmp.str());
    mc.settings.auto_pause = true;
    mc.settings.auto_pause_consecutive = 3;
    mc.host_label = "octoprint";
    FailMonitor mon(mc);

    FakeHost host;
    host.default_poll = HostPoll{HostPrintState::Printing, "Printing", ""};
    FakeCamera cam;
    FakeDetector det;
    det.dflt = flagged(0, 0.94f);

    const MonitorStep s1 = mon.step(host, cam, det, 100.0);
    const MonitorStep s2 = mon.step(host, cam, det, 110.0);
    CHECK_FALSE(s1.has_alert);
    CHECK_FALSE(s2.has_alert);
    CHECK(host.post_count() == 0); // never pauses from a single frame

    const MonitorStep s3 = mon.step(host, cam, det, 120.0);
    CHECK(s3.has_alert);
    CHECK(s3.has_pause);
    CHECK(s3.pause.confirmed);
    CHECK(s3.pause.auto_pause);
    CHECK(s3.pause.bed_target_known);
    CHECK(s3.pause.bed_target_c == Approx(60.0));
    CHECK(s3.pause.bed_reasserted);
    CHECK(s3.pause.log_line.find("pause_source: slicer_yolo") != std::string::npos);
    CHECK(s3.alert.offer_pause == false); // already auto-pausing
    CHECK(host.send_pause_calls == 1);
    CHECK(host.verify_calls == 1);
    CHECK(host.last_verify_timeout == 10);
    REQUIRE(host.gcode_scripts.size() == 1);
    CHECK(host.gcode_scripts[0] == "M140 S60");

    // OctoPrint reports "Paused" after the pause (not Printing): 2 polls end the loop silently.
    host.default_poll = HostPoll{HostPrintState::Paused, "Paused", ""};
    const MonitorStep s4 = mon.step(host, cam, det, 130.0);
    CHECK_FALSE(s4.ended);
    const MonitorStep s5 = mon.step(host, cam, det, 140.0);
    CHECK(s5.ended);
    CHECK(s5.end_reason == LoopEndReason::HostNotPrinting);
    CHECK_FALSE(s5.has_alert);
    CHECK(host.post_count() == 2); // the one PAUSE + the one M140 re-assert, nothing else

    // "Operational" (finished) also ends the loop after 2 polls, no user output.
    TempDir tmp2("octoprint_done");
    FailMonitor mon2(make_cfg(tmp2.str()));
    FakeHost  host2;
    host2.default_poll = HostPoll{HostPrintState::Other, "Operational", ""};
    CHECK_FALSE(mon2.step(host2, cam, det, 100.0).ended);
    const MonitorStep done = mon2.step(host2, cam, det, 110.0);
    CHECK(done.ended);
    CHECK(done.end_reason == LoopEndReason::HostNotPrinting);
    CHECK(done.status_lines.empty());
    CHECK(host2.post_count() == 0);
}

// ---- fail_after_30s: three flagged frames -> exactly one alert ------------------------------

TEST_CASE("fail_after_30s: 3 consecutive flagged frames -> exactly 1 alert + archived frame", "[ai][monitor][fail_after_30s]")
{
    TempDir tmp("fail30");
    FailMonitor mon(make_cfg(tmp.str()));
    FakeHost host;
    FakeCamera cam;
    FakeDetector det;
    det.dflt = flagged(0, 0.94f);

    // cadence_s = 10 -> polls at 10/20/30 s. The first two flagged frames must stay silent.
    MonitorStep s10 = mon.step(host, cam, det, 10.0);
    CHECK_FALSE(s10.ended);
    CHECK_FALSE(s10.has_alert);
    CHECK(mon.consecutive_flagged() == 1);
    MonitorStep s20 = mon.step(host, cam, det, 20.0);
    CHECK_FALSE(s20.has_alert);
    CHECK(mon.consecutive_flagged() == 2);

    MonitorStep s30 = mon.step(host, cam, det, 30.0);
    REQUIRE(s30.has_alert);
    CHECK(std::string(s30.alert.title) == "Possible print failure detected");
    CHECK(s30.alert.cls_name == "spaghetti");
    CHECK(s30.alert.consecutive == 3);
    CHECK(s30.alert.conf == Approx(0.94f));
    CHECK(s30.alert.body == fail_alert_body("spaghetti", 3, 0.94f));
    CHECK(s30.alert.toast == fail_alert_toast("spaghetti", 0.94f));
    CHECK_FALSE(s30.alert.re_alert);
    CHECK_FALSE(s30.alert.offer_pause); // auto_pause off -> no Pause print button
    CHECK_FALSE(s30.has_pause);
    CHECK(mon.alerts_emitted() == 1);

    // Frame archived at <frames>/<YYYY-MM-DD>/<HHMMSS>.jpg (wall-clock UTC, not monotonic now_s)
    // with the snapshot bytes.
    REQUIRE(!s30.alert.snapshot_path.empty());
    CHECK(s30.alert.snapshot_path == frame_archive_path(tmp.str(), utc_20261217_123456()));
    CHECK(std::filesystem::exists(s30.alert.snapshot_path));
    CHECK(read_file_bytes(s30.alert.snapshot_path) == cam.jpeg);
    const std::string rel = std::filesystem::relative(s30.alert.snapshot_path, tmp.path).generic_string();
    CHECK(rel == "2026-12-17/123456.jpg");

    // Incident stays open: flagged frames inside the 1800 s cooldown do not re-alert.
    for (double t : {40.0, 50.0, 60.0})
        CHECK_FALSE(mon.step(host, cam, det, t).has_alert);
    CHECK(mon.alerts_emitted() == 1);

    // Incident closes after 3 consecutive clean frames; a fresh incident alerts again.
    det.dflt = clean();
    for (double t : {70.0, 80.0})
        CHECK_FALSE(mon.step(host, cam, det, t).has_alert);
    CHECK(mon.consecutive_flagged() == 0);
    // 2 clean frames are not enough to close the incident: flagged frames stay silent.
    det.dflt = flagged(0, 0.91f);
    CHECK_FALSE(mon.step(host, cam, det, 90.0).has_alert);
    CHECK_FALSE(mon.step(host, cam, det, 100.0).has_alert);
    CHECK_FALSE(mon.step(host, cam, det, 110.0).has_alert); // incident still open -> no alert
    // 3 clean frames close it; the next 3 flagged frames alert once as a fresh incident.
    det.dflt = clean();
    for (double t : {120.0, 130.0, 140.0})
        CHECK_FALSE(mon.step(host, cam, det, t).has_alert);
    det.dflt = flagged(0, 0.91f);
    CHECK_FALSE(mon.step(host, cam, det, 150.0).has_alert);
    CHECK_FALSE(mon.step(host, cam, det, 160.0).has_alert);
    MonitorStep again = mon.step(host, cam, det, 170.0);
    REQUIRE(again.has_alert);
    CHECK_FALSE(again.alert.re_alert); // fresh incident, not a cooldown re-alert
    CHECK(mon.alerts_emitted() == 2);
    CHECK(again.alert.consecutive == 3);
    CHECK(std::string(loop_end_reason_name(LoopEndReason::HostNotPrinting)) == "host_not_printing");
}

TEST_CASE("Fail monitor: re-alert only after realert_min_s inside one incident", "[ai][monitor][realert]")
{
    TempDir tmp("realert");
    FailMonitor mon(make_cfg(tmp.str()));
    FakeHost host;
    FakeCamera cam;
    FakeDetector det;
    det.dflt = flagged(0, 0.94f);

    CHECK_FALSE(mon.step(host, cam, det, 10.0).has_alert);
    CHECK_FALSE(mon.step(host, cam, det, 20.0).has_alert);
    CHECK(mon.step(host, cam, det, 30.0).has_alert); // alert at t=30
    CHECK_FALSE(mon.step(host, cam, det, 31.0).has_alert);
    CHECK_FALSE(mon.step(host, cam, det, 1829.0).has_alert); // inside 1800 s cooldown
    const MonitorStep re = mon.step(host, cam, det, 1831.0);
    REQUIRE(re.has_alert);
    CHECK(re.alert.re_alert);
    CHECK(mon.alerts_emitted() == 2);
}

// ---- pause_optin: opt-in auto pause POST + verify + M140 re-assert --------------------------

TEST_CASE("pause_optin: auto_pause=1 sends PAUSE, verifies, re-asserts M140 (Moonraker)", "[ai][monitor][pause_optin]")
{
    TempDir tmp("pause_optin");
    FailMonitorConfig cfg = make_cfg(tmp.str());
    cfg.settings.auto_pause             = true;
    cfg.settings.auto_pause_consecutive = 3;
    FailMonitor mon(cfg);
    FakeHost host;
    host.supported       = true;
    host.bed_target      = 60.0;
    host.pause_verify_ok = true;
    FakeCamera cam;
    FakeDetector det;
    det.dflt = flagged(0, 0.94f);

    CHECK_FALSE(mon.step(host, cam, det, 10.0).has_pause);
    CHECK_FALSE(mon.step(host, cam, det, 20.0).has_pause);
    CHECK(host.post_count() == 0); // never pause from a single frame / before the threshold

    MonitorStep s30 = mon.step(host, cam, det, 30.0);
    REQUIRE(s30.has_alert);
    REQUIRE(s30.has_pause);
    CHECK(s30.pause.confirmed);
    CHECK(s30.pause.auto_pause);
    CHECK(s30.pause.cls_name == "spaghetti");
    CHECK(s30.pause.consecutive == 3);
    CHECK(s30.pause.conf == Approx(0.94f));
    CHECK(s30.pause.message == auto_paused_message(3, "spaghetti", 0.94f));
    CHECK(s30.pause.log_line.find("pause_source: slicer_yolo") != std::string::npos);
    CHECK(s30.pause.log_line.find("pause_source: slicer_yolo_manual") == std::string::npos);
    CHECK(s30.pause.bed_target_known);
    CHECK(s30.pause.bed_target_c == Approx(60.0));
    CHECK(s30.pause.bed_reasserted);
    CHECK_FALSE(s30.alert.offer_pause); // auto-paused -> no manual Pause print button
    CHECK(host.send_pause_calls == 1);
    CHECK(host.verify_calls == 1);
    CHECK(host.last_verify_timeout == kFailMonitorPauseVerifyTimeoutS);
    CHECK(host.bed_queries == 1); // pre-pause target queried before PAUSE
    REQUIRE(host.send_gcode_calls == 1);
    CHECK(host.gcode_scripts[0] == "M140 S60");
    CHECK(mon.auto_paused());
    CHECK(mon.alerts_emitted() == 1);
    // The pause log line is also carried in the step log lines.
    const auto &logs = s30.log_lines;
    CHECK(std::any_of(logs.begin(), logs.end(), [](const std::string &l) { return l.find("PAUSE") != std::string::npos || l.find("ALERT") != std::string::npos; }));
    CHECK(std::any_of(logs.begin(), logs.end(), [](const std::string &l) { return l.find("pause_source: slicer_yolo") != std::string::npos; }));

    // Host is now paused: 2 non-printing polls end the loop.
    host.polls = {{HostPrintState::Paused, "paused", ""}, {HostPrintState::Paused, "paused", ""}};
    host.poll_idx = 0;
    const MonitorStep p40 = mon.step(host, cam, det, 40.0);
    CHECK_FALSE(p40.ended);
    const MonitorStep p50 = mon.step(host, cam, det, 50.0);
    CHECK(p50.ended);
    CHECK(p50.end_reason == LoopEndReason::HostNotPrinting);
    CHECK_FALSE(p50.has_alert);
    CHECK(mon.ended());
    // PAUSE is sent exactly once for the incident.
    CHECK(host.send_pause_calls == 1);
}

TEST_CASE("pause_optin: unverified pause is logged, not re-asserted, no crash", "[ai][monitor][pause_optin]")
{
    TempDir tmp("pause_fail");
    FailMonitorConfig cfg = make_cfg(tmp.str());
    cfg.settings.auto_pause = true;
    FailMonitor mon(cfg);
    FakeHost host;
    host.pause_verify_ok = false;
    FakeCamera cam;
    FakeDetector det;
    det.dflt = flagged(0, 0.9f);

    mon.step(host, cam, det, 10.0);
    mon.step(host, cam, det, 20.0);
    const MonitorStep s30 = mon.step(host, cam, det, 30.0);
    REQUIRE(s30.has_pause);
    CHECK_FALSE(s30.pause.confirmed);
    CHECK(s30.pause.log_line.find("pause_failed") != std::string::npos);
    CHECK(host.send_pause_calls == 1);
    CHECK(host.verify_calls == 1);
    CHECK(host.send_gcode_calls == 0); // no M140 re-assert on an unconfirmed pause
    CHECK_FALSE(mon.auto_paused());
    // No retry storm: later flagged frames do not POST again.
    mon.step(host, cam, det, 40.0);
    mon.step(host, cam, det, 50.0);
    CHECK(host.send_pause_calls == 1);
}

TEST_CASE("auto_pause=0 emits ZERO POSTs (asserted)", "[ai][monitor][auto_pause_zero_posts]")
{
    TempDir tmp("zero_posts");
    FailMonitorConfig cfg = make_cfg(tmp.str());
    CHECK_FALSE(cfg.settings.auto_pause); // shipped default OFF
    FailMonitor mon(cfg);
    FakeHost host;
    host.supported = true; // Moonraker host, pause supported — only the opt-in flag gates POSTs
    FakeCamera cam;
    FakeDetector det;
    det.dflt = flagged(0, 0.94f);

    MonitorStep first;
    for (int i = 1; i <= 10; ++i) {
        const MonitorStep s = mon.step(host, cam, det, 10.0 * i);
        if (i == 3)
            first = s;
        CHECK_FALSE(s.has_pause);
        CHECK_FALSE(s.pause.confirmed);
    }
    CHECK(first.has_alert);
    CHECK_FALSE(first.alert.offer_pause); // house Pause button only when auto_pause enabled
    CHECK(mon.alerts_emitted() == 1);     // exactly one alert in the 1800 s cooldown window
    CHECK(host.send_pause_calls == 0);
    CHECK(host.send_gcode_calls == 0);
    CHECK(host.post_count() == 0);
    CHECK(host.verify_calls == 0);
    CHECK(host.bed_queries == 0);
}

TEST_CASE("auto_pause=1 on a non-Moonraker host: zero POSTs and no Pause button", "[ai][monitor][auto_pause_zero_posts]")
{
    TempDir tmp("non_moonraker");
    FailMonitorConfig cfg = make_cfg(tmp.str());
    cfg.settings.auto_pause = true;
    FailMonitor mon(cfg);
    FakeHost host;
    host.supported = false; // OctoPrint/Bambu/other -> P7 host coverage
    FakeCamera cam;
    FakeDetector det;
    det.dflt = flagged(0, 0.94f);
    for (int i = 1; i <= 5; ++i) {
        const MonitorStep s = mon.step(host, cam, det, 10.0 * i);
        CHECK_FALSE(s.has_pause);
        CHECK_FALSE(s.alert.offer_pause);
    }
    CHECK(mon.alerts_emitted() == 1);
    CHECK(host.post_count() == 0);
}

TEST_CASE("auto_pause never fires from a single frame (misconfigured consecutive clamps to 2)", "[ai][monitor][auto_pause_zero_posts]")
{
    TempDir tmp("single_frame");
    FailMonitorConfig cfg = make_cfg(tmp.str());
    cfg.settings.auto_pause             = true;
    cfg.settings.auto_pause_consecutive = 1; // must be clamped to kFailMonitorMinPauseConsecutive (2)
    cfg.settings.alert_consecutive      = 5; // alert later than the pause threshold
    FailMonitor mon(cfg);
    FakeHost host;
    FakeCamera cam;
    FakeDetector det;
    det.dflt = flagged(0, 0.9f);

    const MonitorStep s1 = mon.step(host, cam, det, 10.0);
    CHECK_FALSE(s1.has_pause);
    CHECK(host.send_pause_calls == 0);
    const MonitorStep s2 = mon.step(host, cam, det, 20.0);
    REQUIRE(s2.has_pause);
    CHECK(s2.pause.confirmed);
    CHECK(s2.pause.consecutive == 2);
    CHECK_FALSE(s2.has_alert);
    CHECK(host.send_pause_calls == 1);
}

TEST_CASE("auto_pause=1: alert before the pause threshold offers the manual Pause print button", "[ai][monitor][pause_optin]")
{
    TempDir tmp("offer_pause");
    FailMonitorConfig cfg = make_cfg(tmp.str());
    cfg.settings.auto_pause             = true;
    cfg.settings.alert_consecutive      = 3;
    cfg.settings.auto_pause_consecutive = 5;
    FailMonitor mon(cfg);
    FakeHost host;
    host.supported = true;
    FakeCamera cam;
    FakeDetector det;
    det.dflt = flagged(0, 0.94f);

    CHECK_FALSE(mon.step(host, cam, det, 10.0).has_alert);
    CHECK_FALSE(mon.step(host, cam, det, 20.0).has_alert);
    const MonitorStep s30 = mon.step(host, cam, det, 30.0);
    REQUIRE(s30.has_alert);
    CHECK(s30.alert.offer_pause); // auto_pause on + Moonraker + not already auto-pausing
    CHECK_FALSE(s30.has_pause);
    CHECK(host.post_count() == 0);
    CHECK_FALSE(mon.step(host, cam, det, 40.0).has_pause);
    CHECK(host.post_count() == 0);
    const MonitorStep s50 = mon.step(host, cam, det, 50.0);
    REQUIRE(s50.has_pause);
    CHECK(s50.pause.confirmed);
    CHECK(s50.pause.auto_pause);
    CHECK(s50.pause.consecutive == 5);
    CHECK(host.send_pause_calls == 1);
    CHECK(mon.alerts_emitted() == 1); // no second alert for the same incident
}

// ---- camera_drops: suspend after 2 snapshot failures ---------------------------------------

TEST_CASE("camera_drops: two snapshot failures suspend the monitor with the status line", "[ai][monitor][camera_drops]")
{
    TempDir tmp("camera_drops");
    FailMonitor mon(make_cfg(tmp.str()));
    FakeHost host;
    FakeCamera cam;
    cam.fail_seq = {true, true, true};
    FakeDetector det;
    det.dflt = flagged(0, 0.94f);

    const MonitorStep s10 = mon.step(host, cam, det, 10.0); // first failure: fail-open, silent
    CHECK_FALSE(s10.ended);
    CHECK(s10.status_lines.empty());
    CHECK_FALSE(s10.has_alert);

    const MonitorStep s20 = mon.step(host, cam, det, 20.0); // second failure: suspend
    CHECK(s20.ended);
    CHECK(s20.end_reason == LoopEndReason::CameraOffline);
    REQUIRE(s20.status_lines.size() == 1);
    CHECK(s20.status_lines[0] == "AI detection paused: camera offline");
    CHECK(s20.status_lines[0] == copy::kCameraOfflineStatus);
    CHECK_FALSE(s20.has_alert);
    CHECK(mon.ended());
    CHECK(mon.alerts_emitted() == 0);
    // No detector call happened for failed snapshots (fail-open, no verdict).
    CHECK(det.idx == 0);
    // Loop stays ended.
    CHECK(mon.step(host, cam, det, 30.0).ended);
}

TEST_CASE("Fail monitor: one snapshot failure resets the flag streak (fail-open), no false alert", "[ai][monitor][camera_drops]")
{
    TempDir tmp("camera_blip");
    FailMonitor mon(make_cfg(tmp.str()));
    FakeHost host;
    FakeCamera cam;
    cam.fail_seq = {false, true, false, false, false};
    FakeDetector det;
    det.dflt = flagged(0, 0.9f);

    CHECK_FALSE(mon.step(host, cam, det, 10.0).has_alert); // flagged #1
    CHECK(mon.consecutive_flagged() == 1);
    CHECK_FALSE(mon.step(host, cam, det, 20.0).has_alert); // snapshot failed -> resets
    CHECK(mon.consecutive_flagged() == 0);
    CHECK_FALSE(mon.step(host, cam, det, 30.0).has_alert); // flagged #1 again
    CHECK_FALSE(mon.step(host, cam, det, 40.0).has_alert); // flagged #2
    const MonitorStep s50 = mon.step(host, cam, det, 50.0);
    REQUIRE(s50.has_alert); // flagged #3 -> alert only after 3 consecutive flagged frames
    CHECK(mon.alerts_emitted() == 1);
}

// ---- detector Unavailable -> fail-open ------------------------------------------------------

TEST_CASE("Fail monitor: Unavailable detector fails open (no alert, no pause, loop continues)", "[ai][monitor][fail_open]")
{
    TempDir tmp("detector_dead");
    FailMonitorConfig cfg = make_cfg(tmp.str());
    cfg.settings.auto_pause = true;
    FailMonitor mon(cfg);
    FakeHost host;
    FakeCamera cam;
    FakeDetector det;
    det.seq = {unavailable("decode_failed"), unavailable("decode_failed"), unavailable("inference_failed"),
               flagged(0, 0.9f), flagged(0, 0.9f), flagged(0, 0.9f)};

    for (double t : {10.0, 20.0, 30.0}) {
        const MonitorStep s = mon.step(host, cam, det, t);
        CHECK_FALSE(s.ended);
        CHECK_FALSE(s.has_alert);
        CHECK_FALSE(s.has_pause);
        CHECK(s.status_lines.empty());
    }
    CHECK(host.post_count() == 0);
    CHECK(mon.alerts_emitted() == 0);
    // The loop is still alive; three real flagged frames then alert once.
    CHECK_FALSE(mon.step(host, cam, det, 40.0).has_alert);
    CHECK_FALSE(mon.step(host, cam, det, 50.0).has_alert);
    const MonitorStep s60 = mon.step(host, cam, det, 60.0);
    REQUIRE(s60.has_alert);
    CHECK(mon.alerts_emitted() == 1);
    CHECK(host.send_pause_calls == 1); // auto_pause still works after recovery
}

// ---- loop ends ------------------------------------------------------------------------------

TEST_CASE("Fail monitor: finished print with no alerts ends silently after 2 non-printing polls", "[ai][monitor][loop_end]")
{
    TempDir tmp("finished");
    FailMonitor mon(make_cfg(tmp.str()));
    FakeHost host;
    host.polls = {{HostPrintState::Printing, "printing", ""}, {HostPrintState::Printing, "printing", ""},
                  {HostPrintState::Other, "complete", ""}, {HostPrintState::Other, "complete", ""}};
    FakeCamera cam;
    FakeDetector det;
    det.dflt = clean();

    for (int i = 1; i <= 4; ++i) {
        const MonitorStep s = mon.step(host, cam, det, 10.0 * i);
        CHECK_FALSE(s.has_alert);
        CHECK_FALSE(s.has_pause);
        CHECK(s.status_lines.empty());
        if (i < 4)
            CHECK_FALSE(s.ended);
        else {
            CHECK(s.ended);
            CHECK(s.end_reason == LoopEndReason::HostNotPrinting);
        }
    }
    CHECK(mon.alerts_emitted() == 0);
    // Nothing archived for a clean print.
    CHECK_FALSE(std::filesystem::exists(tmp.path / "2026-12-17"));
}

TEST_CASE("Fail monitor: unreachable host for 2 polls ends fail-open with no alert", "[ai][monitor][loop_end]")
{
    TempDir tmp("unreachable");
    FailMonitor mon(make_cfg(tmp.str()));
    FakeHost host;
    host.default_poll = {HostPrintState::Unreachable, "", "connection refused"};
    FakeCamera cam;
    FakeDetector det;
    det.dflt = flagged(0, 0.94f);
    CHECK_FALSE(mon.step(host, cam, det, 10.0).ended);
    const MonitorStep s = mon.step(host, cam, det, 20.0);
    CHECK(s.ended);
    CHECK(s.end_reason == LoopEndReason::HostNotPrinting);
    CHECK_FALSE(s.has_alert);
    CHECK(s.status_lines.empty());
    CHECK(mon.alerts_emitted() == 0);
}

TEST_CASE("Fail monitor: printer changed / stopped ends the loop", "[ai][monitor][loop_end]")
{
    TempDir tmp("stop");
    FailMonitor mon(make_cfg(tmp.str()));
    FakeHost host;
    FakeCamera cam;
    FakeDetector det;
    det.dflt = flagged(0, 0.9f);

    mon.step(host, cam, det, 10.0);
    mon.stop(LoopEndReason::PrinterChanged);
    const MonitorStep s = mon.step(host, cam, det, 20.0);
    CHECK(s.ended);
    CHECK(s.end_reason == LoopEndReason::PrinterChanged);
    CHECK_FALSE(s.has_alert);
    CHECK(mon.step(host, cam, det, 30.0).ended); // stays ended
}

// ---- frame archive + retention --------------------------------------------------------------

TEST_CASE("Frame archive: <frames>/<YYYY-MM-DD>/<HHMMSS>.jpg + prune by age", "[ai][monitor][archive]")
{
    TempDir tmp("archive");
    const std::vector<uint8_t> jpeg{0xFF, 0xD8, 0x11, 0x22, 0xFF, 0xD9};

    // 2026-12-17 12:34:56 UTC
    std::tm tm{};
    tm.tm_year = 2026 - 1900;
    tm.tm_mon  = 11;
    tm.tm_mday = 17;
    tm.tm_hour = 12;
    tm.tm_min  = 34;
    tm.tm_sec  = 56;
#if defined(_WIN32)
    const uint64_t t_new = uint64_t(_mkgmtime(&tm));
#else
    const uint64_t t_new = uint64_t(timegm(&tm));
#endif
    std::string saved, err;
    REQUIRE(archive_frame_jpeg(tmp.str(), jpeg, t_new, &saved, &err));
    const std::string rel = std::filesystem::relative(saved, tmp.path).generic_string();
    CHECK(rel == "2026-12-17/123456.jpg");
    CHECK(read_file_bytes(saved) == jpeg);
    CHECK(frame_archive_path(tmp.str(), t_new) == saved);
    CHECK(frame_archive_path("", t_new).empty());

    // Old frame: 8 days before t_new (UTC date 2026-12-09).
    const uint64_t t_old = t_new - 8 * 86400;
    std::string    old_path;
    REQUIRE(archive_frame_jpeg(tmp.str(), jpeg, t_old, &old_path, &err));
    CHECK(std::filesystem::exists(old_path));

    // Backdate the old file's mtime to its timestamp; the new one gets t_new.
    namespace fs = std::filesystem;
    {
        const auto old_sys = std::chrono::system_clock::from_time_t(std::time_t(t_old));
        const auto new_sys = std::chrono::system_clock::from_time_t(std::time_t(t_new));
        fs::last_write_time(old_path, fs::file_time_type::clock::now() + (old_sys - std::chrono::system_clock::now()));
        fs::last_write_time(saved, fs::file_time_type::clock::now() + (new_sys - std::chrono::system_clock::now()));
    }

    // retention 7 days at t_new: the 8-day-old frame goes, today's stays, the emptied date dir goes.
    CHECK(prune_frame_archive(tmp.str(), 7, t_new) == 1);
    CHECK_FALSE(fs::exists(old_path));
    CHECK(fs::exists(saved));
    CHECK_FALSE(fs::exists(tmp.path / "2026-12-09"));
    CHECK(fs::exists(tmp.path / "2026-12-17"));
    CHECK(prune_frame_archive(tmp.str(), 7, t_new) == 0); // idempotent
    CHECK(prune_frame_archive(tmp.str(), 0, t_new) == 0); // 0 disables pruning
}

// ---- model resolution (§2.7) ----------------------------------------------------------------

namespace {

// Creates <root>/ai/models/MANIFEST.json + failure-yolo11n.onnx with a >1 MB fake payload.
void make_model_dir(const std::string& root, uint64_t payload_bytes, const std::string& salt, std::string& out_sha)
{
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(root) / "ai" / "models";
    fs::create_directories(dir);
    const fs::path model = dir / "failure-yolo11n.onnx";
    {
        std::ofstream f(model, std::ios::binary | std::ios::trunc);
        std::string   block(4096, '\0');
        for (size_t i = 0; i < block.size(); ++i)
            block[i] = char((i * 31 + salt.size()) & 0xFF);
        uint64_t written = 0;
        while (written < payload_bytes) {
            const size_t n = size_t(std::min<uint64_t>(block.size(), payload_bytes - written));
            f.write(block.data(), std::streamsize(n));
            written += n;
        }
    }
    REQUIRE(sha256_file_hex(model.string(), out_sha));
    std::ofstream m(dir / "MANIFEST.json", std::ios::trunc);
    m << "{\"model\":\"failure-yolo11n\",\"sha256\":\"" << out_sha
      << "\",\"bytes\":" << payload_bytes
      << ",\"imgsz\":640,\"classes\":[\"spaghetti\",\"stringing\",\"zits\"],\"conf_threshold\":0.30}";
}

} // namespace

TEST_CASE("Model resolution: bundled used; override verified first; hash-changed rejected -> bundled", "[ai][monitor][no_model]")
{
    namespace fs = std::filesystem;
    TempDir res("res");
    TempDir dat("dat");
    const uint64_t payload = 1100000; // > 1 MB
    std::string    sha;
    make_model_dir(res.str(), payload, "r", sha);

    // 1. No override -> bundled model.
    {
        const ResolvedFailureModel rm = resolve_failure_model(res.str(), dat.str());
        REQUIRE(rm.ok);
        CHECK_FALSE(rm.used_override);
        CHECK(rm.path == (res.path / "ai" / "models" / "failure-yolo11n.onnx").string());
        CHECK(rm.rejection.empty());
        CHECK(rm.error.empty());
    }

    // 2. Matching user override -> override used.
    fs::create_directories(dat.path / "ai" / "models");
    const fs::path override_path = dat.path / "ai" / "models" / "failure-yolo11n.onnx";
    fs::copy_file(res.path / "ai" / "models" / "failure-yolo11n.onnx", override_path);
    {
        const ResolvedFailureModel rm = resolve_failure_model(res.str(), dat.str());
        REQUIRE(rm.ok);
        CHECK(rm.used_override);
        CHECK(rm.path == override_path.string());
        CHECK(rm.rejection.empty());
    }

    // 3. Hash-changed override (same size, flipped byte) -> rejected + fall back to bundled.
    {
        std::fstream f(override_path, std::ios::binary | std::ios::in | std::ios::out);
        f.seekp(100);
        const char flipped = 0x58;
        f.write(&flipped, 1);
    }
    {
        const ResolvedFailureModel rm = resolve_failure_model(res.str(), dat.str());
        REQUIRE(rm.ok);
        CHECK_FALSE(rm.used_override);
        CHECK(rm.path == (res.path / "ai" / "models" / "failure-yolo11n.onnx").string());
        CHECK(rm.rejection.find("sha256 mismatch") != std::string::npos);
    }

    // 4. Missing/broken bundled model + rejected override -> ok=false with an error (degrade).
    fs::remove(res.path / "ai" / "models" / "failure-yolo11n.onnx");
    {
        const ResolvedFailureModel rm = resolve_failure_model(res.str(), dat.str());
        CHECK_FALSE(rm.ok);
        CHECK(rm.path.empty());
        CHECK(!rm.rejection.empty());
        CHECK(!rm.error.empty());
    }

    // 5. Missing manifest -> ok=false (never load an unverified model).
    TempDir empty_res("empty_res");
    {
        const ResolvedFailureModel rm = resolve_failure_model(empty_res.str(), dat.str());
        CHECK_FALSE(rm.ok);
        CHECK(rm.error.find("manifest") != std::string::npos);
    }
}

// ---- real YOLO detector adapter (skip if the 10.6 MB model is not in the tree) -------------

TEST_CASE("YoloMonitorDetector: parity fixtures classify through the real ORT session", "[ai][monitor][yolo_session]")
{
    if (!model_available())
        return;
    YoloModelManifest manifest;
    std::string       err;
    REQUIRE(parse_yolo_manifest_file(manifest_path(), manifest, err));
    REQUIRE(verify_yolo_model_file(model_path(), manifest, err));
    auto session = std::make_unique<YoloSession>(model_path(), 1, 1);
    REQUIRE(session->self_test(err));

    YoloMonitorDetector det(std::move(session), 0.30f, alarm_class_ids({"spaghetti", "stringing", "zits"}), false);

    // img_32: spaghetti ~0.94 (design §2.9 parity numbers).
    const std::vector<uint8_t> jpeg32 = read_file_bytes(data_path("parity_img_32.jpg"));
    REQUIRE(!jpeg32.empty());
    const FrameVerdict v32 = det.evaluate(jpeg32);
    REQUIRE(v32.kind == FrameKind::Flagged);
    CHECK(v32.cls == 0);
    CHECK(v32.conf == Approx(0.9396f).margin(0.02f));

    // img_57: stringing ~0.826.
    const std::vector<uint8_t> jpeg57 = read_file_bytes(data_path("parity_img_57.jpg"));
    REQUIRE(!jpeg57.empty());
    const FrameVerdict v57 = det.evaluate(jpeg57);
    REQUIRE(v57.kind == FrameKind::Flagged);
    CHECK(v57.cls == 1);
    CHECK(v57.conf == Approx(0.825f).margin(0.02f));

    // img_00: healthy -> no detections above 0.30 -> Clean.
    const std::vector<uint8_t> jpeg00 = read_file_bytes(data_path("parity_img_00.jpg"));
    REQUIRE(!jpeg00.empty());
    const FrameVerdict v00 = det.evaluate(jpeg00);
    CHECK(v00.kind == FrameKind::Clean);

    // Corrupt frame -> Unavailable (fail-open, never throws).
    const FrameVerdict bad = det.evaluate(std::vector<uint8_t>{0x00, 0x01, 0x02, 0x03});
    CHECK(bad.kind == FrameKind::Unavailable);
    CHECK_FALSE(det.last_error().empty());

    // Alarm filter: spaghetti-only alarm classes ignore the stringing frame (Clean, not Flagged).
    auto                session2 = std::make_unique<YoloSession>(model_path(), 1, 1);
    YoloMonitorDetector spaghetti_only(std::move(session2), 0.30f, alarm_class_ids({"spaghetti"}), false);
    const FrameVerdict  v57b = spaghetti_only.evaluate(jpeg57);
    CHECK(v57b.kind == FrameKind::Clean);

    // 180-degree rotation flips the frame before inference (rotate_180_rgb unit check below too).
    auto                session3 = std::make_unique<YoloSession>(model_path(), 1, 1);
    YoloMonitorDetector rotated(std::move(session3), 0.30f, alarm_class_ids({"spaghetti", "stringing", "zits"}), true);
    const FrameVerdict  v32r = rotated.evaluate(jpeg32); // still evaluates without crashing
    CHECK((v32r.kind == FrameKind::Flagged || v32r.kind == FrameKind::Clean));
}

TEST_CASE("rotate180_rgb: dst(x, y) == src(w-1-x, h-1-y)", "[ai][monitor][imageops]")
{
    RGBImage img(2, 2);
    const uint8_t px[2][2][3] = {{{1, 2, 3}, {4, 5, 6}}, {{7, 8, 9}, {10, 11, 12}}};
    for (int y = 0; y < 2; ++y)
        for (int x = 0; x < 2; ++x)
            for (int c = 0; c < 3; ++c)
                img.pixel(x, y)[c] = px[y][x][c];
    const RGBImage rot = rotate180_rgb(img);
    REQUIRE(!rot.empty());
    for (int y = 0; y < 2; ++y)
        for (int x = 0; x < 2; ++x)
            for (int c = 0; c < 3; ++c)
                CHECK(rot.pixel(x, y)[c] == px[1 - y][1 - x][c]);
    CHECK(rotate180_rgb(RGBImage()).empty());
}
