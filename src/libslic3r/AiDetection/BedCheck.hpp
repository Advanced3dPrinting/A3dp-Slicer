///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#ifndef slic3r_AiDetection_BedCheck_hpp_
#define slic3r_AiDetection_BedCheck_hpp_

#include "BedDiff.hpp"
#include "GrayImage.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace Slic3r { namespace ai {

// Print-start bed-clear check (design §2.5 step 6): two snapshots ~1.5 s apart so the BedDiff
// hysteresis settles inside a single check. Snapshot acquisition is abstracted through
// SnapshotSource so the evaluation stays pure/testable offline while the GUI runner owns the
// HTTP fetch (AiDetectionService::fetch_snapshot_now) and the worker thread + busy dialog.

enum class BedCheckOutcome {
    Clear,        // bed empty -> proceed
    Occupied,     // block dialog with confidence + snapshot
    Inconclusive, // LowConfidence / Invalid -> inconclusive dialog with reason
    Unavailable   // no camera / no reference / snapshot failed / timed out -> skip fail-open
};

const char* bed_check_outcome_name(BedCheckOutcome outcome);

// Human-readable reason used in "Bed check skipped: <reason>." and in the "(reason)"
// placeholder of the inconclusive dialog (design §2.3).
std::string bed_check_reason_text(const std::string& raw_reason);

struct BedCheckResult {
    BedCheckOutcome      outcome        = BedCheckOutcome::Unavailable;
    // Machine-readable reason: no_camera | no_reference | snapshot_failed | timed_out |
    // lighting | bad_image | low_confidence | hysteresis_pending | timed_out_check
    std::string          reason         = "snapshot_failed";
    double               confidence     = 0.0; // BedDiff confidence of the deciding frame
    double               blob_frac      = 0.0;
    int                  confidence_pct = 0;   // lround(confidence * 100) for the dialog body
    int                  snapshots_ok   = 0;
    int                  snapshots_tried = 0;
    uint64_t             timestamp      = 0;   // unix seconds
    std::vector<uint8_t> snapshot_jpeg;        // last snapshot fetched (saved on block)
};

// Blocking single-snapshot fetch. Called on the bed-check worker thread (never the UI thread).
// On failure returns false and sets `error` to a machine reason ("no_camera",
// "snapshot_failed", "timed_out", ...) that is mapped by bed_check_reason_text().
class SnapshotSource
{
public:
    virtual ~SnapshotSource() = default;
    virtual bool fetch(std::vector<uint8_t>& jpeg, std::string& error) = 0;
};

struct BedCheckConfig {
    BedDiffParams diff;             // tunables (pixel thresh, area thresholds, hysteresis n, roi)
    bool          rotate_180 = false; // ai_rotate_180 (per-camera flip compensation)
    int           snapshots  = 2;     // §2.5 step 6: two snapshots per check
    int           interval_ms = 1500; // ~1.5 s apart
};

using BedSleepFn = std::function<void(int ms)>;

// Decode a JPEG snapshot into the 640x480 gray bed frame: decode -> Rec.601 gray -> bilinear
// resize when not already 640x480 -> rotate 180 when configured. Returns false on decode error
// or empty geometry.
bool decode_bed_frame(const std::vector<uint8_t>& jpeg, bool rotate_180, GrayImage& out);

// Runs the bed check: `cfg.snapshots` snapshots `cfg.interval_ms` apart, each evaluated against
// the reference with one BedDiff instance (hysteresis inside the check). Empty reference ->
// Unavailable no_reference. A failed fetch -> Unavailable (reason from the source error). An
// invalid frame -> Inconclusive with the BedDiff reason (lighting/bad_image). A settled Clear or
// Occupied verdict ends the loop early. `sleep_fn` empty -> std::this_thread::sleep_for.
BedCheckResult run_bed_check(const BedCheckConfig& cfg, const GrayImage& reference, SnapshotSource& source,
                             const BedSleepFn& sleep_fn = BedSleepFn());

// Saves one snapshot JPEG under `dir` as bed_check_<utc>.jpg (or bed_check_<utc>_<n>.jpg when
// the name is taken) and returns its path ("" on failure).
std::string save_bed_check_snapshot(const std::string& dir, const std::vector<uint8_t>& jpeg, uint64_t timestamp);

}} // namespace Slic3r::ai

#endif // slic3r_AiDetection_BedCheck_hpp_
