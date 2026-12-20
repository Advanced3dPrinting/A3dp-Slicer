///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#ifndef slic3r_AiDetection_PrintStartGate_hpp_
#define slic3r_AiDetection_PrintStartGate_hpp_

#include "AiDetectionSettings.hpp"
#include "BedCheck.hpp"
#include "CameraProbe.hpp"
#include "GrayImage.hpp"

#include <functional>
#include <string>
#include <vector>

namespace Slic3r { namespace ai {

// Exact UI copy from design §2.3 (print-start ask dialog + bed verdict dialogs + status lines).
namespace copy {

constexpr const char* kAskTitle            = "AI detection";
constexpr const char* kAskText             = "Run AI checks on this print?";
constexpr const char* kAskBedCheckLabel    = "Check that the bed is clear before starting";
constexpr const char* kAskFailWatchLabel   = "Watch for print failures while printing";
constexpr const char* kAskStartPrint       = "Start print";
constexpr const char* kAskSkip             = "Skip AI checks";
constexpr const char* kAskCancel           = "Cancel";
constexpr const char* kAskFooter           = "Checks run locally on this computer. No camera images leave this machine.";

constexpr const char* kBedOccupiedTitle    = "Bed check: bed appears occupied";
constexpr const char* kBedInconclusiveTitle = "Bed check inconclusive";
constexpr const char* kBedCancelPrint      = "Cancel print";
constexpr const char* kBedPrintAnyway      = "Print anyway";
constexpr const char* kBedViewSnapshot     = "View snapshot";

constexpr const char* kBedPassedStatus     = "Bed check passed — starting print.";
constexpr const char* kBedSkippedPrefix    = "Bed check skipped: ";

} // namespace copy

// ---- Ask dialog model (design §2.3) ---------------------------------------------------------
// A checkbox is only shown when its check is available (§2.7 fallback matrix) and is
// default-checked when shown.
struct AskDialogModel {
    std::string title          = copy::kAskTitle;
    std::string text           = copy::kAskText;
    bool        show_bed_check = false;
    bool        bed_check_default = true;
    std::string bed_check_label = copy::kAskBedCheckLabel;
    bool        show_fail_watch = false;
    bool        fail_watch_default = true;
    std::string fail_watch_label = copy::kAskFailWatchLabel;
    std::string footer         = copy::kAskFooter;
    std::string start_label    = copy::kAskStartPrint;
    std::string skip_label     = copy::kAskSkip;
    std::string cancel_label   = copy::kAskCancel;
};

enum class AskChoice {
    RunChecks,  // "Start print": run the selected checks
    SkipChecks, // "Skip AI checks": proceed to print with no checks
    Cancel      // "Cancel" / dialog closed: abort before export/upload
};

struct AskDialogAnswer {
    AskChoice choice     = AskChoice::Cancel;
    bool      bed_check  = false; // checkbox state (only meaningful for RunChecks)
    bool      fail_watch = false;
};

// ---- Bed verdict dialog model (design §2.3) -------------------------------------------------
struct BedVerdictDialogModel {
    enum class Kind { Occupied, Inconclusive };
    Kind        kind = Kind::Occupied;
    std::string title;
    std::string body;
    std::string snapshot_path;            // saved on block ("" when nothing could be saved)
    std::vector<uint8_t> snapshot_jpeg;   // bytes for the "View snapshot" preview
    std::string cancel_label  = copy::kBedCancelPrint;
    std::string anyway_label  = copy::kBedPrintAnyway;
    std::string view_label    = copy::kBedViewSnapshot;
};

enum class BedVerdictChoice {
    CancelPrint, // default button / dialog closed
    PrintAnyway
};

// ---- Gate inputs / hooks / result -----------------------------------------------------------

struct PrintStartGateInputs {
    AiDetectionSettings settings;
    bool                ai_enabled             = false; // per-printer ai_detection_enabled
    ProbeState          probe                  = ProbeState::Unknown; // effective state (300 s staleness applied)
    bool                bed_ref_exists         = false;
    bool                failure_model_installed = false;
    std::string         host_key;                       // print_host (logging / pending flag)
    std::string         snapshot_dir;                   // <datadir>/ai/bed_checks
    GrayImage           bed_reference;                  // loaded reference frame (when bed_ref_exists)
    BedCheckConfig      bed_config;
};

struct PrintStartGateHooks {
    // Modal ask dialog. When empty, the gate falls back to SkipChecks semantics (fail-open).
    std::function<AskDialogAnswer(const AskDialogModel&)> ask;
    // Modal verdict dialog for Occupied/Inconclusive. When empty, CancelPrint is assumed.
    std::function<BedVerdictChoice(const BedVerdictDialogModel&)> verdict;
    // Bed check runner (GUI: worker thread + busy dialog with 15 s timeout; harness: inline).
    std::function<BedCheckResult(const BedCheckConfig&, const GrayImage&)> run_bed_check;
    // Status line sink (notification + log in the GUI).
    std::function<void(const std::string&)> status;
};

enum class PrintStartGateDecision {
    Proceed, // export/upload may go ahead
    Abort   // Cancel: leave NO upload job / export
};

struct PrintStartGateResult {
    PrintStartGateDecision decision         = PrintStartGateDecision::Proceed;
    bool                   gate_applied     = false; // toggle on + camera Ready
    bool                   ran_ask_dialog   = false;
    bool                   ran_bed_check    = false;
    bool                   print_anyway     = false;
    bool                   fail_watch_armed = false; // carry onward for the P6 monitor loop
    BedCheckResult         bed_check;
    std::string            bed_snapshot_path;
    std::vector<std::string> status_lines;
};

// Print-start gate (design §1.2/§2.5, bundle P5):
//   toggle off OR camera probe not Ready -> gate_applied=false, no dialog/hook is called (the
//     existing send-gcode flow stays untouched).
//   Ask dialog (unless prompt_on_start=false) -> Cancel aborts; Skip proceeds with no checks.
//   Bed check chosen -> 2-snapshot check: Clear -> status line + proceed; Occupied ->
//     block dialog (default Cancel print); Inconclusive -> inconclusive dialog (default Cancel
//     print); Unavailable -> status line + proceed (fail-open).
//   fail_watch_armed carries the fail-watch checkbox choice to P6; false on Abort/Skip.
PrintStartGateResult run_print_start_gate(const PrintStartGateInputs& in, const PrintStartGateHooks& hooks);

}} // namespace Slic3r::ai

#endif // slic3r_AiDetection_PrintStartGate_hpp_
