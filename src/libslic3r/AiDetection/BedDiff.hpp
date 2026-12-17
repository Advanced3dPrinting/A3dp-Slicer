///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#ifndef slic3r_AiDetection_BedDiff_hpp_
#define slic3r_AiDetection_BedDiff_hpp_

#include "GrayImage.hpp"

#include <string>

namespace Slic3r { namespace ai {

// Bed-clear check: fixed-camera reference-diff (port of printer-hardware/configs/bed-gate/
// a3dp-bedgate-detect.py + DETECTION-SPEC.md, design §2.5). Not a learned model by design.

enum class BedState {
    Unknown,        // no settled verdict yet
    Clear,          // bed empty
    Occupied,       // something on the bed (conf >= min_confidence)
    LowConfidence,  // no verdict — caller must fail open / ask the operator
    Invalid         // frame unusable (lighting / bad geometry), do not evaluate
};

const char* bed_state_name(BedState state);

struct BedDiffParams {
    int      pixel_thresh   = 18;     // DETECTION-SPEC initial: per-pixel gray threshold /255
    double   area_occ       = 0.003;  // 0.3 % of ROI pixels = occupied threshold
    double   area_clear     = 0.001;  // 0.1 % of ROI pixels = clear threshold
    int      consec_occ     = 2;      // hysteresis: consecutive occupied frames
    int      consec_clear   = 2;      // hysteresis: consecutive clear frames
    double   min_confidence = 0.5;    // below this an Occupied verdict is downgraded (GATE-CONTRACT)
    int      min_mean_luma  = 8;      // all-black frame guard (mean luma < 8 -> Invalid lighting)
    int      max_mean_luma  = 240;    // over-exposed frame guard (mean luma > 240 -> Invalid lighting)
    Roi      roi{0, 0, kBedFrameWidth, kBedFrameHeight};
};

struct BedDiffResult {
    BedState    state        = BedState::Unknown;
    std::string reason       = "ok";     // ok | lighting | low_confidence | hysteresis_pending | bad_image
    bool        evaluated    = false;
    double      blob_frac    = 0.0;      // blob pixels / ROI pixels
    double      mean_diff    = 0.0;      // mean |frame - ref| over ROI (gray levels)
    double      confidence   = 0.0;      // clamp(blob_frac / area_occ, 0, 1)
    int         blob_px      = 0;
    int         roi_px       = 0;
    int         occ_streak   = 0;
    int         clear_streak = 0;
};

class BedDiff {
public:
    explicit BedDiff(const BedDiffParams& params = BedDiffParams()) : m_params(params) {}

    void           reset();
    BedDiffResult  evaluate(const GrayImage& frame, const GrayImage& ref);

    const BedDiffParams& params() const { return m_params; }

private:
    BedDiffParams m_params;
    int           m_occ_streak   = 0;
    int           m_clear_streak = 0;
    BedState      m_settled      = BedState::Unknown; // last settled verdict (Clear / Occupied)
};

}} // namespace Slic3r::ai

#endif // slic3r_AiDetection_BedDiff_hpp_
