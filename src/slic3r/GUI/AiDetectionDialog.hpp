///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#ifndef slic3r_GUI_AiDetectionDialog_hpp_
#define slic3r_GUI_AiDetectionDialog_hpp_

#include "libslic3r/AiDetection/FailMonitor.hpp"
#include "libslic3r/AiDetection/PrintStartGate.hpp"

#include <wx/event.h>

#include <string>

class wxWindow;

// P6 monitor events arrive on the AiDetectionService worker thread; the callback queues a
// wxThreadEvent carrying the ai::MonitorStep to the Plater window (same marshal pattern as P4's
// probe result event).
wxDECLARE_EVENT(EVT_AI_MONITOR_EVENT, wxThreadEvent);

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

// P6 print-fail alert UX (design §2.3): binds EVT_AI_MONITOR_EVENT on the Plater window and routes
// AiDetectionService monitor steps (alert dialog + toast, status lines, pause-confirmed dialogs)
// onto the UI thread. Plater ctor installs, Plater::priv dtor uninstalls.
void install_ai_monitor_events(wxWindow *plater_window);
void uninstall_ai_monitor_events();
// Exposed for the harness / tests: renders one monitor step on the UI thread.
void handle_ai_monitor_step(wxWindow *parent, const ai::MonitorStep &step);

}} // namespace Slic3r::GUI

#endif // slic3r_GUI_AiDetectionDialog_hpp_
