///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <catch2/catch.hpp>

#include "libslic3r/AiDetection/AiDetectionSettings.hpp"
#include "libslic3r/AiDetection/CameraProbe.hpp"
#include "libslic3r/AiDetection/Sha1.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/filesystem.hpp>

#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::ai;

namespace {

std::string temp_file(const std::string& leaf)
{
    boost::filesystem::path dir = boost::filesystem::temp_directory_path() / "ai_detection_tests";
    boost::filesystem::create_directories(dir);
    return (dir / (leaf + "_" + boost::filesystem::unique_path().string() + ".ini")).string();
}

// A body that satisfies the snapshot validation: > 4 KB and starting with the JPEG SOI marker.
std::string fake_jpeg(size_t size = 5000)
{
    std::string body(size, 'x');
    body[0] = char(0xFF);
    body[1] = char(0xD8);
    return body;
}

} // namespace

SCENARIO("SHA-1 bed reference key", "[ai][probe]")
{
    THEN("sha1_hex matches the FIPS 180-4 test vectors") {
        REQUIRE(sha1_hex("") == "da39a3ee5e6b4b0d3255bfef95601890afd80709");
        REQUIRE(sha1_hex("abc") == "a9993e364706816aba3e25717850c26c9cd0d89d");
        REQUIRE(sha1_hex("The quick brown fox jumps over the lazy dog") == "2fd4e1c67a2d28fced849ee1bb76e7391b93eb12");
    }
    THEN("bed_ref_key is the first 12 hex chars of sha1(print_host)") {
        const std::string host = "192.168.50.219";
        REQUIRE(bed_ref_key(host).size() == 12);
        REQUIRE(sha1_hex(host).substr(0, 12) == bed_ref_key(host));
        REQUIRE(bed_ref_key(host) == "e4423b6ce788"); // sha1("192.168.50.219")[:12] from `printf ... | sha1sum`
        REQUIRE(bed_ref_key("192.168.50.220") != bed_ref_key(host));
    }
}

SCENARIO("Camera probe candidate URLs per host type", "[ai][probe]")
{
    ProbeInputs in;
    in.print_host = "192.168.50.219";

    WHEN("the printer is a Moonraker host") {
        in.host_type = htMoonraker;
        REQUIRE(is_moonraker_family(htMoonraker));
        REQUIRE_FALSE(is_octoprint_family(htMoonraker));
        const auto cands = build_probe_candidates(in);
        REQUIRE(cands.size() == 2);
        REQUIRE(cands[0].kind == ProbeCandidateKind::WebcamList);
        REQUIRE(cands[0].url == "http://192.168.50.219/server/webcams/list");
        REQUIRE(cands[0].needs_auth);
        REQUIRE(cands[1].kind == ProbeCandidateKind::Snapshot);
        REQUIRE(cands[1].url == "http://192.168.50.219/webcam/?action=snapshot");
        REQUIRE_FALSE(cands[1].needs_auth);
    }
#ifdef A3DP_HAVE_HT_SNAPMAKER
    WHEN("the printer is a Snapmaker U1 (stock Moonraker underneath)") {
        // feature/snapmaker-u1 adds htSnapmaker; configure-time detection defines
        // A3DP_HAVE_HT_SNAPMAKER so the Moonraker-family path matches the Moonraker host.
        in.host_type = htSnapmaker;
        REQUIRE(is_moonraker_family(htSnapmaker));
        REQUIRE_FALSE(is_octoprint_family(htSnapmaker));
        const auto cands = build_probe_candidates(in);
        REQUIRE(cands.size() == 2);
        REQUIRE(cands[0].kind == ProbeCandidateKind::WebcamList);
        REQUIRE(cands[0].url == "http://192.168.50.219/server/webcams/list");
        REQUIRE(cands[0].needs_auth);
        REQUIRE(cands[1].kind == ProbeCandidateKind::Snapshot);
        REQUIRE(cands[1].url == "http://192.168.50.219/webcam/?action=snapshot");
        REQUIRE_FALSE(cands[1].needs_auth);
    }
#endif
    WHEN("the printer is OctoPrint or Klipper (OctoPrint family)") {
        for (PrintHostType ht : { htOctoPrint, htKlipper }) {
            in.host_type = ht;
            REQUIRE(is_octoprint_family(ht));
            REQUIRE_FALSE(is_moonraker_family(ht));
            const auto cands = build_probe_candidates(in);
            REQUIRE(cands.size() == 2);
            REQUIRE(cands[0].kind == ProbeCandidateKind::Snapshot);
            REQUIRE(cands[0].url == "http://192.168.50.219/webcam/?action=snapshot");
            REQUIRE(cands[1].url == "http://192.168.50.219/");
        }
    }
#ifdef A3DP_HAVE_HT_BAMBU
    WHEN("the printer is a Bambu host (no HTTP camera endpoint; P7 design note)") {
        in.host_type = htBambu;
        REQUIRE_FALSE(is_moonraker_family(htBambu));
        REQUIRE_FALSE(is_octoprint_family(htBambu));
        REQUIRE(build_probe_candidates(in).empty());
    }
#endif
    WHEN("the host type has no HTTP camera endpoint (Bambu-like / other first-pass hosts)") {
        for (PrintHostType ht : { htPrusaLink, htPrusaConnect, htDuet, htFlashAir, htAstroBox, htRepetier, htMPMDv2, htMKS, htMiniDeltaLCD }) {
            in.host_type = ht;
            REQUIRE_FALSE(is_moonraker_family(ht));
            REQUIRE_FALSE(is_octoprint_family(ht));
            REQUIRE(build_probe_candidates(in).empty());
        }
    }
    WHEN("an explicit snapshot URL is configured") {
        in.host_type = htMoonraker;
        in.snapshot_url = "  http://cam.local/snap.jpg  ";
        const auto cands = build_probe_candidates(in);
        REQUIRE(cands.size() == 1); // override only: no auto-probe candidates
        REQUIRE(cands[0].url == "http://cam.local/snap.jpg");
        REQUIRE(cands[0].kind == ProbeCandidateKind::Snapshot);
    }
    WHEN("print_host already carries a scheme or trailing slashes") {
        in.host_type = htOctoPrint;
        in.print_host = "https://printer.local///";
        const auto cands = build_probe_candidates(in);
        REQUIRE(cands[0].url == "https://printer.local/webcam/?action=snapshot");
        REQUIRE(cands[1].url == "https://printer.local/");
    }
    WHEN("print_host is empty") {
        in.host_type = htMoonraker;
        in.print_host = "   ";
        REQUIRE(build_probe_candidates(in).empty());
    }
}

SCENARIO("Moonraker webcam list parsing", "[ai][probe]")
{
    THEN("snapshot_url entries come before stream_url entries") {
        const std::string json = R"({
            "result": { "webcams": [
                { "name": "dead", "snapshot_url": "http://h/dead/snapshot", "stream_url": "http://h/dead/stream" },
                { "name": "rift", "snapshot_url": "http://h/webcam/?action=snapshot", "stream_url": "http://h/webcam/?action=stream" },
                { "name": "only-stream", "snapshot_url": "", "stream_url": "http://h/only/stream" }
            ] }
        })";
        const auto urls = parse_webcam_list_urls(json);
        REQUIRE(urls.size() == 5);
        REQUIRE(urls[0] == "http://h/dead/snapshot");
        REQUIRE(urls[1] == "http://h/webcam/?action=snapshot");
        REQUIRE(urls[2] == "http://h/dead/stream");
        REQUIRE(urls[3] == "http://h/webcam/?action=stream");
        REQUIRE(urls[4] == "http://h/only/stream");
    }
    THEN("a top-level webcams array (no result wrapper) also parses") {
        const std::string json = R"({"webcams":[{"snapshot_url":"http://h/snap.jpg"}]})";
        const auto urls = parse_webcam_list_urls(json);
        REQUIRE(urls.size() == 1);
        REQUIRE(urls[0] == "http://h/snap.jpg");
    }
    THEN("garbage / HTML / empty input yields no URLs") {
        REQUIRE(parse_webcam_list_urls("").empty());
        REQUIRE(parse_webcam_list_urls("<html>login</html>").empty());
        REQUIRE(parse_webcam_list_urls("{\"result\":{\"webcams\":[]}}").empty());
        REQUIRE(parse_webcam_list_urls("{\"error\":\"unauthorized\"}").empty());
    }
}

SCENARIO("Snapshot response validation", "[ai][probe]")
{
    THEN("HTTP 200 + JPEG body + > 4 KB is a camera") {
        REQUIRE(is_valid_snapshot_response(200, fake_jpeg(5000)));
    }
    THEN("a 200 HTML page is not a camera") {
        std::string html(5000, ' ');
        html.replace(0, 15, "<html><body>hi<");
        REQUIRE_FALSE(is_valid_snapshot_response(200, html));
    }
    THEN("a 200 JPEG of 4 KB or less is rejected (must be strictly greater than 4 KB)") {
        REQUIRE(is_valid_snapshot_response(200, fake_jpeg(4097)));
        REQUIRE_FALSE(is_valid_snapshot_response(200, fake_jpeg(4096)));
        REQUIRE_FALSE(is_valid_snapshot_response(200, fake_jpeg(100)));
    }
    THEN("non-200 statuses are rejected even with a JPEG body") {
        REQUIRE_FALSE(is_valid_snapshot_response(404, fake_jpeg(5000)));
        REQUIRE_FALSE(is_valid_snapshot_response(401, fake_jpeg(5000)));
        REQUIRE_FALSE(is_valid_snapshot_response(500, fake_jpeg(5000)));
        REQUIRE_FALSE(is_valid_snapshot_response(0, fake_jpeg(5000)));
    }
    THEN("a 200 body without the FF D8 SOI marker is rejected") {
        std::string body(5000, 'x');
        body[0] = char(0x89); // PNG signature, not JPEG
        body[1] = char(0x50);
        REQUIRE_FALSE(is_valid_snapshot_response(200, body));
    }
}

SCENARIO("Probe verdict cache + 300 s staleness", "[ai][probe]")
{
    ProbeCache c;
    REQUIRE(c.state == ProbeState::Unknown);
    REQUIRE(c.effective_state(1000) == ProbeState::Unknown);
    REQUIRE_FALSE(c.is_stale(1000));

    c.state = ProbeState::Ready;
    c.url = "http://h/webcam/?action=snapshot";
    c.checked_at = 1000;
    REQUIRE(c.effective_state(1000) == ProbeState::Ready);
    REQUIRE(c.effective_state(1300) == ProbeState::Ready); // exactly 300 s old: still fresh
    REQUIRE(c.is_stale(1301));
    REQUIRE(c.effective_state(1301) == ProbeState::Unavailable); // stale > 300 s -> unavailable

    ProbeCache u;
    u.state = ProbeState::Unavailable;
    u.checked_at = 10;
    REQUIRE_FALSE(u.is_stale(999999));
    REQUIRE(u.effective_state(999999) == ProbeState::Unavailable);

    ProbeCache p;
    p.state = ProbeState::Probing;
    REQUIRE(p.effective_state(999999) == ProbeState::Probing);
}

SCENARIO("Device-page gate semantics (design §2.4)", "[ai][probe]")
{
    DeviceGateInputs in;
    in.bed_ref_exists          = true;
    in.failure_model_installed = true;
    in.bed_check               = true;
    in.fail_detection          = true;
    in.stored_enabled          = false;

    WHEN("the probe is Unknown or Probing") {
        for (ProbeState st : { ProbeState::Unknown, ProbeState::Probing }) {
            in.probe = st;
            const auto r = evaluate_device_gate(in);
            REQUIRE(r.status == DeviceBarStatus::CheckingCamera);
            REQUIRE_FALSE(r.checkbox_enabled);
            REQUIRE_FALSE(r.capture_enabled);
            REQUIRE_FALSE(r.effective_enabled);
        }
    }
    WHEN("the camera is Unavailable") {
        in.probe = ProbeState::Unavailable;
        in.stored_enabled = true; // stored ON from when the camera worked
        const auto r = evaluate_device_gate(in);
        REQUIRE(r.status == DeviceBarStatus::NoCamera);
        REQUIRE_FALSE(r.checkbox_enabled);
        REQUIRE_FALSE(r.capture_enabled);
        REQUIRE(r.checkbox_checked);       // stored value untouched
        REQUIRE_FALSE(r.effective_enabled); // ...but inactive
        CHECK(probe_state_name(ProbeState::Unavailable) == std::string("unavailable"));
    }
    WHEN("the camera is Ready with a bed reference and the failure model") {
        in.probe = ProbeState::Ready;
        const auto r = evaluate_device_gate(in);
        REQUIRE(r.status == DeviceBarStatus::Ready);
        REQUIRE(r.checkbox_enabled);
        REQUIRE(r.capture_enabled);
        REQUIRE_FALSE(r.checkbox_checked);  // default OFF for every printer
        in.stored_enabled = true;
        const auto r2 = evaluate_device_gate(in);
        REQUIRE(r2.checkbox_checked);
        REQUIRE(r2.effective_enabled);
    }
    WHEN("the camera is Ready but the failure model is not installed") {
        in.probe = ProbeState::Ready;
        in.failure_model_installed = false;
        in.bed_ref_exists = true;
        const auto r = evaluate_device_gate(in);
        REQUIRE(r.status == DeviceBarStatus::ReadyBedOnly);
        REQUIRE(r.checkbox_enabled); // bed check alone can run
    }
    WHEN("the camera is Ready but the bed reference is missing") {
        in.probe = ProbeState::Ready;
        in.bed_ref_exists = false;
        in.failure_model_installed = true;
        const auto r = evaluate_device_gate(in);
        REQUIRE(r.status == DeviceBarStatus::ReadyNeedBedRef);
        REQUIRE(r.checkbox_enabled); // failure detection alone can run
        REQUIRE(r.capture_enabled); // and the bar invites capturing a reference
    }
    WHEN("the camera is Ready but neither detector is usable") {
        in.probe = ProbeState::Ready;
        in.bed_ref_exists = false;
        in.failure_model_installed = false;
        const auto r = evaluate_device_gate(in);
        REQUIRE_FALSE(r.checkbox_enabled); // (bed ref OR model) fails
        REQUIRE(r.capture_enabled);        // capture is the fix
    }
    WHEN("the global tunables disable both bed_check and fail_detection") {
        in.probe = ProbeState::Ready;
        in.bed_ref_exists = true;
        in.failure_model_installed = true;
        in.bed_check = false;
        in.fail_detection = false;
        const auto r = evaluate_device_gate(in);
        REQUIRE_FALSE(r.checkbox_enabled); // bed_check || fail_detection fails
        in.stored_enabled = true;
        const auto r2 = evaluate_device_gate(in);
        REQUIRE(r2.checkbox_checked);      // stored value untouched
        REQUIRE_FALSE(r2.effective_enabled);
    }
    WHEN("only one of bed_check / fail_detection is enabled") {
        in.probe = ProbeState::Ready;
        in.bed_check = true;
        in.fail_detection = false;
        REQUIRE(evaluate_device_gate(in).checkbox_enabled);
        in.bed_check = false;
        in.fail_detection = true;
        REQUIRE(evaluate_device_gate(in).checkbox_enabled);
    }
}

SCENARIO("AppConfig [ai_detection] global tunables", "[ai][settings]")
{
    // AppConfig::load() ends in init_ui_layout(), which needs a data dir and resources_dir()
    // (the binary otherwise runs without either). Point them at the temp dir and the source tree.
    struct ScopedDirs {
        ScopedDirs() {
            const boost::filesystem::path dd = boost::filesystem::temp_directory_path() / "ai_detection_tests" / "datadir";
            boost::filesystem::create_directories(dd);
            Slic3r::set_data_dir(dd.string());
            const boost::filesystem::path res = boost::filesystem::path(AI_MODEL_DIR).parent_path().parent_path();
            Slic3r::set_resources_dir(res.string());
        }
    };
    static ScopedDirs dirs;
    (void)dirs;

    WHEN("the section is absent") {
        const std::string path = temp_file("ai_settings_empty");
        {
            std::ofstream f(path);
            f << "[presets]\nprint = foo\n";
        }
        AppConfig cfg(AppConfig::EAppMode::Editor);
        cfg.load(path);
        const AiDetectionSettings s = AiDetectionSettings::load(cfg);
        REQUIRE(s.prompt_on_start);
        REQUIRE(s.bed_check);
        REQUIRE(s.fail_detection);
        REQUIRE(s.cadence_s == 10);
        REQUIRE(s.conf_threshold == Approx(0.30));
        REQUIRE(s.alarm_classes == std::vector<std::string>{ "spaghetti", "stringing", "zits" });
        REQUIRE(s.alert_consecutive == 3);
        REQUIRE(s.realert_min_s == 1800);
        REQUIRE_FALSE(s.auto_pause);
        REQUIRE(s.auto_pause_consecutive == 3);
        REQUIRE(s.frame_retention_days == 7);
        REQUIRE(s.camera_probe_interval_s == 60);
        REQUIRE(s.bed_pixel_thresh == 18);
        REQUIRE(s.bed_area_occ == Approx(0.003));
        REQUIRE(s.bed_area_clear == Approx(0.001));
        REQUIRE(s.bed_hysteresis_n == 2);
    }
    WHEN("the section is populated") {
        const std::string path = temp_file("ai_settings_full");
        {
            std::ofstream f(path);
            f << "[ai_detection]\n"
                 "prompt_on_start = 0\n"
                 "bed_check = 0\n"
                 "fail_detection = 1\n"
                 "cadence_s = 90\n"
                 "conf_threshold = 0.55\n"
                 "alarm_classes = spaghetti, zits\n"
                 "alert_consecutive = 5\n"
                 "realert_min_s = 60\n"
                 "auto_pause = 1\n"
                 "auto_pause_consecutive = 4\n"
                 "frame_retention_days = 14\n"
                 "camera_probe_interval_s = 15\n"
                 "bed_pixel_thresh = 25\n"
                 "bed_area_occ = 0.5\n"
                 "bed_area_clear = 0.2\n"
                 "bed_hysteresis_n = 3\n"
                 "unknown_future_key = whatever\n";
        }
        AppConfig cfg(AppConfig::EAppMode::Editor);
        cfg.load(path);
        const AiDetectionSettings s = AiDetectionSettings::load(cfg);
        REQUIRE_FALSE(s.prompt_on_start);
        REQUIRE_FALSE(s.bed_check);
        REQUIRE(s.fail_detection);
        REQUIRE(s.cadence_s == 60); // clamped to 5..60
        REQUIRE(s.conf_threshold == Approx(0.55));
        REQUIRE(s.alarm_classes == std::vector<std::string>{ "spaghetti", "zits" });
        REQUIRE(s.alert_consecutive == 5);
        REQUIRE(s.realert_min_s == 60);
        REQUIRE(s.auto_pause);
        REQUIRE(s.auto_pause_consecutive == 4);
        REQUIRE(s.frame_retention_days == 14);
        REQUIRE(s.camera_probe_interval_s == 15);
        REQUIRE(s.bed_pixel_thresh == 25);
        REQUIRE(s.bed_area_occ == Approx(0.5));
        REQUIRE(s.bed_area_clear == Approx(0.2));
        REQUIRE(s.bed_hysteresis_n == 3);
    }
    WHEN("values are malformed") {
        const std::string path = temp_file("ai_settings_bad");
        {
            std::ofstream f(path);
            f << "[ai_detection]\n"
                 "cadence_s = fast\n"
                 "conf_threshold = high\n"
                 "bed_check = maybe\n"
                 "camera_probe_interval_s = 1\n"
                 "bed_pixel_thresh = 300\n";
        }
        AppConfig cfg(AppConfig::EAppMode::Editor);
        cfg.load(path);
        const AiDetectionSettings s = AiDetectionSettings::load(cfg);
        REQUIRE(s.cadence_s == 10);              // malformed -> default
        REQUIRE(s.conf_threshold == Approx(0.30));
        REQUIRE(s.bed_check);                    // malformed -> default
        REQUIRE(s.camera_probe_interval_s == 5); // clamped low
        REQUIRE(s.bed_pixel_thresh == 255);      // clamped high
    }
}
