///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///
// Phase 5 offline harness: print-start ask dialog + bed-clear gate (design §1.2, §2.3, §2.5,
// §2.9). Scenarios: bed_clear_start, bed_occupied_start, no_model / no_reference, camera_drops,
// Cancel-abort (gate returns Abort -> Plater queues no upload job), low confidence / invalid.

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <catch2/catch.hpp>

#include "libslic3r/AiDetection/BedCheck.hpp"
#include "libslic3r/AiDetection/GrayImage.hpp"
#include "libslic3r/AiDetection/ImageIo.hpp"
#include "libslic3r/AiDetection/PrintStartGate.hpp"

#include <boost/filesystem.hpp>

#include <cstdint>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace Slic3r::ai;

namespace {

// Synthetic bed scene: smooth gradient RGB -> JPEG (clear), a dark block painted in the middle
// (occupied), and an all-black frame (invalid lighting).
struct SyntheticBed {
    std::vector<uint8_t> clear_jpeg;
    std::vector<uint8_t> occupied_jpeg;
    std::vector<uint8_t> dark_jpeg;
    GrayImage            ref; // decoded gray of clear_jpeg (what P4's capture would store)

    SyntheticBed()
    {
        RGBImage base(160, 120);
        for (int y = 0; y < base.height; ++y)
            for (int x = 0; x < base.width; ++x) {
                uint8_t *p = base.pixel(x, y);
                p[0] = uint8_t(100 + (x * 40) / base.width);
                p[1] = uint8_t(110 + (y * 30) / base.height);
                p[2] = uint8_t(120);
            }
        REQUIRE(encode_jpeg(base, clear_jpeg, 95));
        REQUIRE(is_jpeg(clear_jpeg.data(), clear_jpeg.size()));

        RGBImage occ = base;
        for (int y = 40; y < 80; ++y)
            for (int x = 45; x < 115; ++x) {
                uint8_t *p = occ.pixel(x, y);
                p[0] = p[1] = p[2] = 25;
            }
        REQUIRE(encode_jpeg(occ, occupied_jpeg, 95));

        RGBImage dark(160, 120, 2);
        REQUIRE(encode_jpeg(dark, dark_jpeg, 95));

        GrayImage frame;
        REQUIRE(decode_bed_frame(clear_jpeg, false, frame));
        ref = frame;
    }
};

const SyntheticBed &bed()
{
    static const SyntheticBed b;
    return b;
}

std::string unique_dir(const std::string &leaf)
{
    boost::filesystem::path dir = boost::filesystem::temp_directory_path() / "ai_detection_tests" /
                                  ("gate_" + leaf + "_" + boost::filesystem::unique_path().string());
    boost::filesystem::create_directories(dir);
    return dir.string();
}

bool file_exists(const std::string &path)
{
    boost::system::error_code ec;
    return !path.empty() && boost::filesystem::exists(path, ec);
}

std::vector<uint8_t> read_bytes(const std::string &path)
{
    std::ifstream f(path, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

// Stub camera: serves scripted snapshots/errors in order.
struct ScriptedSource : SnapshotSource {
    std::vector<std::vector<uint8_t>> frames;
    std::vector<std::string>          errors; // same length as frames; empty = success
    size_t                            index = 0;

    bool fetch(std::vector<uint8_t> &jpeg, std::string &error) override
    {
        if (index >= frames.size()) {
            error = "snapshot_failed";
            return false;
        }
        const size_t i = index++;
        if (i < errors.size() && !errors[i].empty()) {
            error = errors[i];
            return false;
        }
        jpeg = frames[i];
        return true;
    }
};

// Scripted presenter: records every dialog model the gate would show and answers as configured.
struct ScriptedPresenter {
    std::vector<AskDialogModel>        asks;
    std::vector<BedVerdictDialogModel> verdicts;
    std::vector<std::string>           statuses;
    int                                run_bed_calls = 0;

    AskChoice         ask_choice      = AskChoice::RunChecks;
    bool              ask_bed_check   = true;
    bool              ask_fail_watch  = true;
    BedVerdictChoice  verdict_choice  = BedVerdictChoice::CancelPrint;
    bool              override_bed_result = false;
    BedCheckResult    bed_result_override;

    ScriptedSource   *source   = nullptr;
    std::vector<int> *sleeps   = nullptr;

    PrintStartGateHooks hooks()
    {
        PrintStartGateHooks h;
        h.ask = [this](const AskDialogModel &m) {
            asks.push_back(m);
            AskDialogAnswer a;
            a.choice     = ask_choice;
            a.bed_check  = ask_bed_check;
            a.fail_watch = ask_fail_watch;
            return a;
        };
        h.verdict = [this](const BedVerdictDialogModel &m) {
            verdicts.push_back(m);
            return verdict_choice;
        };
        h.status = [this](const std::string &line) { statuses.push_back(line); };
        h.run_bed_check = [this](const BedCheckConfig &cfg, const GrayImage &ref) {
            ++run_bed_calls;
            if (override_bed_result)
                return bed_result_override;
            REQUIRE(source != nullptr);
            return run_bed_check(cfg, ref, *source, [this](int ms) {
                if (sleeps)
                    sleeps->push_back(ms);
            });
        };
        return h;
    }
};

PrintStartGateInputs make_inputs(const std::string &snapshot_dir, bool ref_exists = true, bool model_installed = true)
{
    PrintStartGateInputs in;
    in.settings                = AiDetectionSettings();
    in.ai_enabled              = true;
    in.probe                   = ProbeState::Ready;
    in.bed_ref_exists          = ref_exists;
    in.failure_model_installed = model_installed;
    in.host_key                = "127.0.0.1:7801";
    in.snapshot_dir            = snapshot_dir;
    in.bed_reference           = ref_exists ? bed().ref : GrayImage();
    in.bed_config.snapshots    = 2;
    in.bed_config.interval_ms  = 1500;
    return in;
}

} // namespace

TEST_CASE("print-start copy matches design §2.3 verbatim", "[ai][gate]")
{
    REQUIRE(std::string(copy::kAskTitle) == "AI detection");
    REQUIRE(std::string(copy::kAskText) == "Run AI checks on this print?");
    REQUIRE(std::string(copy::kAskBedCheckLabel) == "Check that the bed is clear before starting");
    REQUIRE(std::string(copy::kAskFailWatchLabel) == "Watch for print failures while printing");
    REQUIRE(std::string(copy::kAskStartPrint) == "Start print");
    REQUIRE(std::string(copy::kAskSkip) == "Skip AI checks");
    REQUIRE(std::string(copy::kAskCancel) == "Cancel");
    REQUIRE(std::string(copy::kAskFooter) == "Checks run locally on this computer. No camera images leave this machine.");
    REQUIRE(std::string(copy::kBedOccupiedTitle) == "Bed check: bed appears occupied");
    REQUIRE(std::string(copy::kBedInconclusiveTitle) == "Bed check inconclusive");
    REQUIRE(std::string(copy::kBedCancelPrint) == "Cancel print");
    REQUIRE(std::string(copy::kBedPrintAnyway) == "Print anyway");
    REQUIRE(std::string(copy::kBedViewSnapshot) == "View snapshot");
    REQUIRE(std::string(copy::kBedPassedStatus) == "Bed check passed — starting print.");
    REQUIRE(std::string(copy::kBedSkippedPrefix) == "Bed check skipped: ");
}

TEST_CASE("print-start harness: bed_clear_start", "[ai][gate]")
{
    const std::string dir = unique_dir("clear");
    ScriptedSource    source;
    source.frames = {bed().clear_jpeg, bed().clear_jpeg};
    source.errors = {"", ""};
    std::vector<int> sleeps;

    ScriptedPresenter presenter;
    presenter.source = &source;
    presenter.sleeps = &sleeps;

    const PrintStartGateResult r = run_print_start_gate(make_inputs(dir), presenter.hooks());

    REQUIRE(r.gate_applied);
    REQUIRE(r.decision == PrintStartGateDecision::Proceed);
    REQUIRE(r.ran_ask_dialog);
    REQUIRE(r.ran_bed_check);
    REQUIRE(r.fail_watch_armed);
    REQUIRE(!r.print_anyway);

    // Ask dialog: exact §2.3 model, both checkboxes shown and default-checked.
    REQUIRE(presenter.asks.size() == 1);
    const AskDialogModel &ask = presenter.asks.front();
    REQUIRE(ask.title == "AI detection");
    REQUIRE(ask.text == "Run AI checks on this print?");
    REQUIRE(ask.show_bed_check);
    REQUIRE(ask.show_fail_watch);
    REQUIRE(ask.bed_check_default);
    REQUIRE(ask.fail_watch_default);
    REQUIRE(ask.bed_check_label == "Check that the bed is clear before starting");
    REQUIRE(ask.fail_watch_label == "Watch for print failures while printing");
    REQUIRE(ask.footer == "Checks run locally on this computer. No camera images leave this machine.");
    REQUIRE(ask.start_label == "Start print");
    REQUIRE(ask.skip_label == "Skip AI checks");
    REQUIRE(ask.cancel_label == "Cancel");

    // Two snapshots 1.5 s apart; hysteresis settles Clear inside the single check.
    REQUIRE(r.bed_check.outcome == BedCheckOutcome::Clear);
    REQUIRE(r.bed_check.snapshots_ok == 2);
    REQUIRE(r.bed_check.blob_frac == Approx(0.0).margin(1e-6));
    REQUIRE(sleeps == std::vector<int>{1500});

    // Clear -> no verdict dialog, one exact status line.
    REQUIRE(presenter.verdicts.empty());
    REQUIRE(presenter.statuses == std::vector<std::string>{"Bed check passed — starting print."});
    REQUIRE(r.status_lines == presenter.statuses);
    REQUIRE(r.bed_snapshot_path.empty()); // nothing saved on a clear bed
}

TEST_CASE("print-start harness: bed_occupied_start blocks with snapshot saved", "[ai][gate]")
{
    const std::string dir = unique_dir("occupied");
    ScriptedSource    source;
    source.frames = {bed().occupied_jpeg, bed().occupied_jpeg};
    source.errors = {"", ""};
    std::vector<int> sleeps;

    ScriptedPresenter presenter;
    presenter.source = &source;
    presenter.sleeps = &sleeps;
    presenter.verdict_choice = BedVerdictChoice::CancelPrint; // default button

    const PrintStartGateResult r = run_print_start_gate(make_inputs(dir), presenter.hooks());

    REQUIRE(r.gate_applied);
    REQUIRE(r.decision == PrintStartGateDecision::Abort); // Cancel print -> no export, no upload job
    REQUIRE(r.fail_watch_armed == false);
    REQUIRE(r.bed_check.outcome == BedCheckOutcome::Occupied);
    REQUIRE(r.bed_check.confidence_pct == 100);
    REQUIRE(r.bed_check.snapshots_ok == 2);
    REQUIRE(sleeps == std::vector<int>{1500});

    REQUIRE(presenter.verdicts.size() == 1);
    const BedVerdictDialogModel &v = presenter.verdicts.front();
    REQUIRE(v.kind == BedVerdictDialogModel::Kind::Occupied);
    REQUIRE(v.title == "Bed check: bed appears occupied");
    REQUIRE(v.body == "The camera shows something on the bed (confidence 100%). Clear the bed, then start the print again.");
    REQUIRE(v.cancel_label == "Cancel print");
    REQUIRE(v.anyway_label == "Print anyway");
    REQUIRE(v.view_label == "View snapshot");
    REQUIRE(!v.snapshot_jpeg.empty());
    REQUIRE(!v.snapshot_path.empty());
    REQUIRE(file_exists(v.snapshot_path));
    REQUIRE(read_bytes(v.snapshot_path) == bed().occupied_jpeg); // snapshot saved on block
    REQUIRE(r.bed_snapshot_path == v.snapshot_path);
    REQUIRE(presenter.statuses.empty()); // no status line for a block dialog
}

TEST_CASE("print-start harness: bed_occupied_start Print anyway proceeds", "[ai][gate]")
{
    const std::string dir = unique_dir("anyway");
    ScriptedSource    source;
    source.frames = {bed().occupied_jpeg, bed().occupied_jpeg};
    source.errors = {"", ""};

    ScriptedPresenter presenter;
    presenter.source = &source;
    presenter.verdict_choice = BedVerdictChoice::PrintAnyway;

    const PrintStartGateResult r = run_print_start_gate(make_inputs(dir), presenter.hooks());

    REQUIRE(r.decision == PrintStartGateDecision::Proceed);
    REQUIRE(r.print_anyway);
    REQUIRE(r.fail_watch_armed); // checkbox choice carried onward for P6
    REQUIRE(presenter.verdicts.size() == 1);
    REQUIRE(file_exists(presenter.verdicts.front().snapshot_path));
}

TEST_CASE("print-start harness: inconclusive verdicts (lighting and hysteresis)", "[ai][gate]")
{
    SECTION("invalid lighting frame -> Bed check inconclusive") {
        const std::string dir = unique_dir("lighting");
        ScriptedSource    source;
        source.frames = {bed().dark_jpeg, bed().dark_jpeg};
        source.errors = {"", ""};

        ScriptedPresenter presenter;
        presenter.source = &source;

        const PrintStartGateResult r = run_print_start_gate(make_inputs(dir), presenter.hooks());

        REQUIRE(r.bed_check.outcome == BedCheckOutcome::Inconclusive);
        REQUIRE(r.bed_check.reason == "lighting");
        REQUIRE(r.decision == PrintStartGateDecision::Abort); // Cancel print default
        REQUIRE(presenter.verdicts.size() == 1);
        const BedVerdictDialogModel &v = presenter.verdicts.front();
        REQUIRE(v.kind == BedVerdictDialogModel::Kind::Inconclusive);
        REQUIRE(v.title == "Bed check inconclusive");
        REQUIRE(v.body == "The bed check could not get a reliable answer (lighting). You can view the snapshot or start the print anyway.");
        REQUIRE(file_exists(v.snapshot_path)); // offending frame kept for "View snapshot"
    }

    SECTION("one occupied frame then a clear frame -> hysteresis never settles inside the check") {
        const std::string dir = unique_dir("hyst");
        ScriptedSource    source;
        source.frames = {bed().occupied_jpeg, bed().clear_jpeg};
        source.errors = {"", ""};

        ScriptedPresenter presenter;
        presenter.source = &source;
        presenter.verdict_choice = BedVerdictChoice::PrintAnyway;

        const PrintStartGateResult r = run_print_start_gate(make_inputs(dir), presenter.hooks());

        REQUIRE(r.bed_check.outcome == BedCheckOutcome::Inconclusive);
        REQUIRE(r.bed_check.reason == "hysteresis_pending");
        REQUIRE(r.decision == PrintStartGateDecision::Proceed);
        REQUIRE(r.print_anyway);
        REQUIRE(presenter.verdicts.size() == 1);
        REQUIRE(presenter.verdicts.front().body ==
                "The bed check could not get a reliable answer (could not settle on a verdict). You can view the snapshot or start the print anyway.");
    }
}

TEST_CASE("print-start harness: no_model hides the fail-watch checkbox", "[ai][gate]")
{
    const std::string dir = unique_dir("nomodel");
    ScriptedSource    source;
    source.frames = {bed().clear_jpeg, bed().clear_jpeg};
    source.errors = {"", ""};

    ScriptedPresenter presenter;
    presenter.source = &source;
    presenter.ask_fail_watch = true; // ignored: checkbox hidden

    const PrintStartGateResult r = run_print_start_gate(make_inputs(dir, true, false), presenter.hooks());

    REQUIRE(presenter.asks.size() == 1);
    REQUIRE(presenter.asks.front().show_bed_check);
    REQUIRE(!presenter.asks.front().show_fail_watch);
    REQUIRE(presenter.asks.front().bed_check_default);
    REQUIRE(!presenter.asks.front().fail_watch_default);

    REQUIRE(r.decision == PrintStartGateDecision::Proceed);
    REQUIRE(r.fail_watch_armed == false);
    REQUIRE(r.bed_check.outcome == BedCheckOutcome::Clear);
    REQUIRE(presenter.statuses == std::vector<std::string>{"Bed check passed — starting print."});
}

TEST_CASE("print-start harness: no_reference runs only the fail-watch option", "[ai][gate]")
{
    const std::string dir = unique_dir("noref");
    ScriptedPresenter presenter;
    presenter.ask_fail_watch = true;

    const PrintStartGateResult r = run_print_start_gate(make_inputs(dir, false, true), presenter.hooks());

    REQUIRE(presenter.asks.size() == 1);
    REQUIRE(!presenter.asks.front().show_bed_check);
    REQUIRE(presenter.asks.front().show_fail_watch);
    REQUIRE(presenter.asks.front().fail_watch_default);
    REQUIRE(presenter.run_bed_calls == 0);
    REQUIRE(r.ran_bed_check == false);
    REQUIRE(r.decision == PrintStartGateDecision::Proceed);
    REQUIRE(r.fail_watch_armed);
    REQUIRE(presenter.statuses.empty());
}

TEST_CASE("print-start harness: neither bed check nor model -> no dialog", "[ai][gate]")
{
    const std::string dir = unique_dir("neither");
    ScriptedPresenter presenter;

    const PrintStartGateResult r = run_print_start_gate(make_inputs(dir, false, false), presenter.hooks());

    REQUIRE(r.gate_applied);
    REQUIRE(r.ran_ask_dialog == false);
    REQUIRE(r.decision == PrintStartGateDecision::Proceed);
    REQUIRE(r.fail_watch_armed == false);
    REQUIRE(presenter.asks.empty());
    REQUIRE(presenter.verdicts.empty());
    REQUIRE(presenter.statuses.empty());
}

TEST_CASE("print-start harness: camera_drops mid-check skips fail-open", "[ai][gate]")
{
    SECTION("camera gone on the second snapshot -> Bed check skipped: no camera.") {
        const std::string dir = unique_dir("drops");
        ScriptedSource    source;
        source.frames = {bed().clear_jpeg, std::vector<uint8_t>()};
        source.errors = {"", "no_camera"};

        ScriptedPresenter presenter;
        presenter.source = &source;

        const PrintStartGateResult r = run_print_start_gate(make_inputs(dir), presenter.hooks());

        REQUIRE(r.decision == PrintStartGateDecision::Proceed); // fail-open
        REQUIRE(r.bed_check.outcome == BedCheckOutcome::Unavailable);
        REQUIRE(r.bed_check.reason == "no_camera");
        REQUIRE(r.bed_check.snapshots_ok == 1);
        REQUIRE(r.bed_check.snapshots_tried == 2);
        REQUIRE(presenter.verdicts.empty());
        REQUIRE(presenter.statuses == std::vector<std::string>{"Bed check skipped: no camera."});
        REQUIRE(r.fail_watch_armed);
    }

    SECTION("snapshot fetch error -> Bed check skipped: snapshot failed.") {
        const std::string dir = unique_dir("snapfail");
        ScriptedSource    source;
        source.frames = {std::vector<uint8_t>(), std::vector<uint8_t>()};
        source.errors = {"snapshot_failed", "snapshot_failed"};

        ScriptedPresenter presenter;
        presenter.source = &source;

        const PrintStartGateResult r = run_print_start_gate(make_inputs(dir), presenter.hooks());

        REQUIRE(r.decision == PrintStartGateDecision::Proceed);
        REQUIRE(r.bed_check.outcome == BedCheckOutcome::Unavailable);
        REQUIRE(presenter.verdicts.empty());
        REQUIRE(presenter.statuses == std::vector<std::string>{"Bed check skipped: snapshot failed."});
    }

    SECTION("busy-dialog timeout -> Bed check skipped: timed out.") {
        const std::string dir = unique_dir("timeout");
        ScriptedPresenter presenter;
        presenter.override_bed_result = true;
        presenter.bed_result_override.outcome = BedCheckOutcome::Unavailable;
        presenter.bed_result_override.reason  = "timed_out";

        const PrintStartGateResult r = run_print_start_gate(make_inputs(dir), presenter.hooks());

        REQUIRE(r.decision == PrintStartGateDecision::Proceed);
        REQUIRE(presenter.verdicts.empty());
        REQUIRE(presenter.statuses == std::vector<std::string>{"Bed check skipped: timed out."});
    }
}

TEST_CASE("print-start harness: ask dialog Cancel / Skip paths", "[ai][gate]")
{
    SECTION("Cancel aborts before any export/upload") {
        ScriptedPresenter presenter;
        presenter.ask_choice = AskChoice::Cancel;

        const PrintStartGateResult r = run_print_start_gate(make_inputs(unique_dir("cancel")), presenter.hooks());

        REQUIRE(r.decision == PrintStartGateDecision::Abort);
        REQUIRE(r.fail_watch_armed == false);
        REQUIRE(r.ran_ask_dialog);
        REQUIRE(r.ran_bed_check == false);
        REQUIRE(presenter.run_bed_calls == 0);
        REQUIRE(presenter.verdicts.empty());
        REQUIRE(presenter.statuses.empty());
    }

    SECTION("Skip AI checks proceeds with no checks and fail-watch off") {
        ScriptedPresenter presenter;
        presenter.ask_choice = AskChoice::SkipChecks;

        const PrintStartGateResult r = run_print_start_gate(make_inputs(unique_dir("skip")), presenter.hooks());

        REQUIRE(r.decision == PrintStartGateDecision::Proceed);
        REQUIRE(r.ran_ask_dialog);
        REQUIRE(r.ran_bed_check == false);
        REQUIRE(r.fail_watch_armed == false);
        REQUIRE(presenter.run_bed_calls == 0);
        REQUIRE(presenter.statuses.empty());
    }

    SECTION("unchecking the bed checkbox runs only the fail watch") {
        ScriptedPresenter presenter;
        presenter.ask_choice     = AskChoice::RunChecks;
        presenter.ask_bed_check  = false;
        presenter.ask_fail_watch = true;

        const PrintStartGateResult r = run_print_start_gate(make_inputs(unique_dir("nobed")), presenter.hooks());

        REQUIRE(r.decision == PrintStartGateDecision::Proceed);
        REQUIRE(r.ran_ask_dialog);
        REQUIRE(r.ran_bed_check == false);
        REQUIRE(r.fail_watch_armed);
        REQUIRE(presenter.run_bed_calls == 0);
    }
}

TEST_CASE("print-start gate is untouched when toggle off or camera not Ready", "[ai][gate]")
{
    SECTION("ai_detection_enabled off -> no dialog, no hooks") {
        ScriptedPresenter presenter;
        PrintStartGateInputs in = make_inputs(unique_dir("off"));
        in.ai_enabled = false;

        const PrintStartGateResult r = run_print_start_gate(in, presenter.hooks());

        REQUIRE(!r.gate_applied);
        REQUIRE(r.decision == PrintStartGateDecision::Proceed);
        REQUIRE(r.fail_watch_armed == false);
        REQUIRE(presenter.asks.empty());
        REQUIRE(presenter.statuses.empty());
    }

    SECTION("probe Unknown / Unavailable -> no dialog") {
        for (ProbeState p : {ProbeState::Unknown, ProbeState::Probing, ProbeState::Unavailable}) {
            ScriptedPresenter presenter;
            PrintStartGateInputs in = make_inputs(unique_dir("probe"));
            in.probe = p;

            const PrintStartGateResult r = run_print_start_gate(in, presenter.hooks());

            REQUIRE(!r.gate_applied);
            REQUIRE(r.decision == PrintStartGateDecision::Proceed);
            REQUIRE(presenter.asks.empty());
            REQUIRE(presenter.statuses.empty());
        }
    }

    SECTION("prompt_on_start=0 runs available checks without asking") {
        ScriptedSource source;
        source.frames = {bed().clear_jpeg, bed().clear_jpeg};
        source.errors = {"", ""};
        ScriptedPresenter presenter;
        presenter.source = &source;

        PrintStartGateInputs in = make_inputs(unique_dir("noprompt"));
        in.settings.prompt_on_start = false;

        const PrintStartGateResult r = run_print_start_gate(in, presenter.hooks());

        REQUIRE(r.gate_applied);
        REQUIRE(r.ran_ask_dialog == false);
        REQUIRE(presenter.asks.empty());
        REQUIRE(r.ran_bed_check);
        REQUIRE(r.decision == PrintStartGateDecision::Proceed);
        REQUIRE(r.fail_watch_armed);
        REQUIRE(presenter.statuses == std::vector<std::string>{"Bed check passed — starting print."});
    }

    SECTION("bed_check setting off -> ask dialog only offers the fail watch") {
        ScriptedPresenter presenter;
        PrintStartGateInputs in = make_inputs(unique_dir("bedoff"));
        in.settings.bed_check = false;

        const PrintStartGateResult r = run_print_start_gate(in, presenter.hooks());

        REQUIRE(presenter.asks.size() == 1);
        REQUIRE(!presenter.asks.front().show_bed_check);
        REQUIRE(presenter.asks.front().show_fail_watch);
        REQUIRE(r.decision == PrintStartGateDecision::Proceed);
        REQUIRE(r.fail_watch_armed);
        REQUIRE(presenter.run_bed_calls == 0);
    }
}

TEST_CASE("bed check: rotate_180 compensation and frame normalization", "[ai][gate]")
{
    SECTION("rotate_180 rotates the frame before comparing with the stored reference") {
        GrayImage rotated_ref = rotate180(bed().ref);

        ScriptedSource source;
        source.frames = {bed().clear_jpeg, bed().clear_jpeg};
        source.errors = {"", ""};

        BedCheckConfig cfg;
        cfg.rotate_180 = true;
        cfg.snapshots  = 2;
        cfg.interval_ms = 1500;

        std::vector<int> sleeps;
        const BedCheckResult r = run_bed_check(cfg, rotated_ref, source, [&sleeps](int ms) { sleeps.push_back(ms); });
        REQUIRE(r.outcome == BedCheckOutcome::Clear);
        REQUIRE(r.snapshots_ok == 2);
        REQUIRE(sleeps == std::vector<int>{1500});

        // Without rotate_180 the same frame no longer matches the rotated reference.
        ScriptedSource source2;
        source2.frames = {bed().clear_jpeg, bed().clear_jpeg};
        source2.errors = {"", ""};
        BedCheckConfig cfg2 = cfg;
        cfg2.rotate_180 = false;
        const BedCheckResult r2 = run_bed_check(cfg2, rotated_ref, source2, [](int) {});
        REQUIRE(r2.outcome != BedCheckOutcome::Clear);
    }

    SECTION("empty reference -> Unavailable no_reference without touching the camera") {
        ScriptedSource source;
        const BedCheckResult r = run_bed_check(BedCheckConfig(), GrayImage(), source, [](int) {});
        REQUIRE(r.outcome == BedCheckOutcome::Unavailable);
        REQUIRE(r.reason == "no_reference");
        REQUIRE(r.snapshots_tried == 0);
    }

    SECTION("decode_bed_frame normalizes non-640x480 snapshots to 640x480 gray") {
        RGBImage small(320, 240, 90);
        std::vector<uint8_t> jpeg;
        REQUIRE(encode_jpeg(small, jpeg, 90));
        GrayImage frame;
        REQUIRE(decode_bed_frame(jpeg, false, frame));
        REQUIRE(frame.width == kBedFrameWidth);
        REQUIRE(frame.height == kBedFrameHeight);
        REQUIRE(!frame.empty());
    }

    SECTION("save_bed_check_snapshot avoids name collisions in the same second") {
        const std::string dir = unique_dir("save");
        const std::string p1 = save_bed_check_snapshot(dir, bed().occupied_jpeg, 1797533000);
        const std::string p2 = save_bed_check_snapshot(dir, bed().occupied_jpeg, 1797533000);
        REQUIRE(!p1.empty());
        REQUIRE(!p2.empty());
        REQUIRE(p1 != p2);
        REQUIRE(read_bytes(p1) == bed().occupied_jpeg);
        REQUIRE(read_bytes(p2) == bed().occupied_jpeg);
    }
}
