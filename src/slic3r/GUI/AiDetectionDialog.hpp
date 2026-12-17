///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#ifndef slic3r_GUI_AiDetectionDialog_hpp_
#define slic3r_GUI_AiDetectionDialog_hpp_

#include "libslic3r/AiDetection/PrintStartGate.hpp"

#include <string>

class wxWindow;

namespace Slic3r {

class DynamicPrintConfig;

namespace GUI {

// P5 print-start gate: ask dialog + bed-clear check + verdict dialogs (design §1.2, §2.3, §2.5).
// Plater::send_gcode calls run_ai_print_start_gate() for Upload-and-Print only.

enum class AiGateOutcome {
    NotApplicable, // toggle off / camera probe not Ready -> existing send-gcode flow untouched
    Proceed,       // start the print (export/upload may go ahead)
    Abort          // Cancel: no export, no upload job
};

struct AiGateGuiResult {
    AiGateOutcome              outcome = AiGateOutcome::NotApplicable;
    ai::PrintStartGateResult   gate;
    std::string                host_key; // print_host of the selected printer
};

// Runs the print-start AI gate for the selected physical printer config:
//   - returns NotApplicable (no dialog, no status, no service touch) unless ai_detection_enabled
//     is set AND the cached camera probe is Ready (effective state, 300 s staleness applied);
//   - ask dialog (exact §2.3 copy) -> bed check on a worker thread behind a modal busy dialog
//     (≤15 s timeout) -> Clear/status, Occupied/Inconclusive verdict dialog with snapshot saved
//     on block, Unavailable -> status line only (fail-open);
//   - Cancel anywhere returns Abort so the caller leaves no upload job queued.
AiGateGuiResult run_ai_print_start_gate(wxWindow *parent, const DynamicPrintConfig &physical_printer_cfg);

}} // namespace Slic3r::GUI

#endif // slic3r_GUI_AiDetectionDialog_hpp_
