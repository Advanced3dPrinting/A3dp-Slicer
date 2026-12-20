///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#include "PrintStartGate.hpp"

#include <cstdarg>
#include <cstdio>

namespace Slic3r { namespace ai {

namespace {

std::string format_str(const char* fmt, ...)
{
    char    buf[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    return std::string(buf);
}

void push_status(PrintStartGateResult& out, const PrintStartGateHooks& hooks, const std::string& line)
{
    out.status_lines.push_back(line);
    if (hooks.status)
        hooks.status(line);
}

} // namespace

PrintStartGateResult run_print_start_gate(const PrintStartGateInputs& in, const PrintStartGateHooks& hooks)
{
    PrintStartGateResult out;

    // Flag-off / camera-not-Ready: preserve the existing send-gcode flow entirely.
    if (!in.ai_enabled || in.probe != ProbeState::Ready)
        return out;

    out.gate_applied = true;

    const bool bed_available  = in.settings.bed_check && in.bed_ref_exists;
    const bool fail_available = in.settings.fail_detection && in.failure_model_installed;

    // §2.7 fallback matrix: nothing usable -> no dialog, no checks, print proceeds.
    if (!bed_available && !fail_available) {
        out.decision = PrintStartGateDecision::Proceed;
        return out;
    }

    bool want_bed  = false;
    bool want_fail = false;

    if (in.settings.prompt_on_start) {
        AskDialogModel model;
        model.show_bed_check      = bed_available;
        model.bed_check_default   = bed_available;
        model.show_fail_watch     = fail_available;
        model.fail_watch_default  = fail_available;

        out.ran_ask_dialog = true;
        AskDialogAnswer answer;
        answer.choice = AskChoice::Cancel;
        if (hooks.ask)
            answer = hooks.ask(model);
        else
            answer.choice = AskChoice::SkipChecks; // no presenter -> fail open, touch nothing

        if (answer.choice == AskChoice::Cancel) {
            out.decision         = PrintStartGateDecision::Abort;
            out.fail_watch_armed = false;
            return out;
        }
        if (answer.choice == AskChoice::SkipChecks) {
            out.decision         = PrintStartGateDecision::Proceed;
            out.fail_watch_armed = false;
            return out;
        }
        want_bed  = model.show_bed_check && answer.bed_check;
        want_fail = model.show_fail_watch && answer.fail_watch;
    } else {
        // prompt_on_start=0: run the available checks with their defaults, no dialog.
        want_bed  = bed_available;
        want_fail = fail_available;
    }

    if (want_bed) {
        out.ran_bed_check = true;
        BedCheckResult r;
        if (hooks.run_bed_check)
            r = hooks.run_bed_check(in.bed_config, in.bed_reference);
        else {
            r.outcome = BedCheckOutcome::Unavailable;
            r.reason  = "snapshot_failed";
        }
        out.bed_check = r;

        switch (r.outcome) {
        case BedCheckOutcome::Clear:
            push_status(out, hooks, copy::kBedPassedStatus);
            break;

        case BedCheckOutcome::Occupied:
        case BedCheckOutcome::Inconclusive: {
            BedVerdictDialogModel m;
            if (r.outcome == BedCheckOutcome::Occupied) {
                m.kind  = BedVerdictDialogModel::Kind::Occupied;
                m.title = copy::kBedOccupiedTitle;
                m.body  = format_str("The camera shows something on the bed (confidence %d%%). Clear the bed, then start the print again.",
                                     r.confidence_pct);
            } else {
                m.kind  = BedVerdictDialogModel::Kind::Inconclusive;
                m.title = copy::kBedInconclusiveTitle;
                m.body  = format_str("The bed check could not get a reliable answer (%s). You can view the snapshot or start the print anyway.",
                                     bed_check_reason_text(r.reason).c_str());
            }
            m.snapshot_jpeg = r.snapshot_jpeg;
            // Snapshot saved on block (design §2.5 step 6 / bundle P5).
            if (!r.snapshot_jpeg.empty() && !in.snapshot_dir.empty()) {
                m.snapshot_path       = save_bed_check_snapshot(in.snapshot_dir, r.snapshot_jpeg, r.timestamp);
                out.bed_snapshot_path = m.snapshot_path;
            }

            BedVerdictChoice choice = hooks.verdict ? hooks.verdict(m) : BedVerdictChoice::CancelPrint;
            if (choice == BedVerdictChoice::CancelPrint) {
                out.decision         = PrintStartGateDecision::Abort;
                out.fail_watch_armed = false;
                return out;
            }
            out.print_anyway = true;
            break;
        }

        case BedCheckOutcome::Unavailable:
            push_status(out, hooks, std::string(copy::kBedSkippedPrefix) + bed_check_reason_text(r.reason) + ".");
            break;
        }
    }

    out.decision         = PrintStartGateDecision::Proceed;
    out.fail_watch_armed = want_fail;
    return out;
}

}} // namespace Slic3r::ai
