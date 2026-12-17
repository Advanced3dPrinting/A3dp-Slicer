///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#include "BedDiff.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace Slic3r { namespace ai {

const char* bed_state_name(BedState state)
{
    switch (state) {
    case BedState::Unknown:       return "unknown";
    case BedState::Clear:         return "clear";
    case BedState::Occupied:      return "occupied";
    case BedState::LowConfidence: return "low_confidence";
    case BedState::Invalid:       return "invalid";
    }
    return "unknown";
}

void BedDiff::reset()
{
    m_occ_streak   = 0;
    m_clear_streak = 0;
    m_settled      = BedState::Unknown;
}

BedDiffResult BedDiff::evaluate(const GrayImage& frame, const GrayImage& ref)
{
    BedDiffResult r;
    r.occ_streak   = m_occ_streak;
    r.clear_streak = m_clear_streak;

    const Roi& roi = m_params.roi;
    if (frame.empty() || ref.empty() || frame.width != ref.width || frame.height != ref.height ||
        roi.x < 0 || roi.y < 0 || roi.w <= 0 || roi.h <= 0 ||
        roi.x + roi.w > frame.width || roi.y + roi.h > frame.height) {
        r.state     = BedState::Invalid;
        r.reason    = "bad_image";
        r.evaluated = false;
        return r;
    }

    // Invalid-frame guard (design §2.5 step 8): all-black / over-exposed frames are not evaluated.
    uint64_t sum = 0;
    for (uint8_t v : frame.data)
        sum += v;
    const double mean_luma = double(sum) / double(frame.data.size());
    if (mean_luma < double(m_params.min_mean_luma) || mean_luma > double(m_params.max_mean_luma)) {
        r.state     = BedState::Invalid;
        r.reason    = "lighting";
        r.evaluated = false;
        return r;
    }

    const int pixel_thresh = m_params.pixel_thresh;
    int    blob  = 0;
    int    roi_px = 0;
    double diff_sum = 0.0;
    for (int y = roi.y; y < roi.y + roi.h; ++y) {
        const uint8_t* frow = &frame.data[size_t(y) * size_t(frame.width) + size_t(roi.x)];
        const uint8_t* rrow = &ref.data[size_t(y) * size_t(ref.width) + size_t(roi.x)];
        for (int x = 0; x < roi.w; ++x) {
            const int d = std::abs(int(frow[x]) - int(rrow[x]));
            if (d > pixel_thresh)
                ++blob;
            diff_sum += d;
        }
        roi_px += roi.w;
    }

    const double frac = roi_px > 0 ? double(blob) / double(roi_px) : 0.0;
    const double conf = m_params.area_occ > 0.0 ? std::min(1.0, frac / m_params.area_occ) : 0.0;

    // Hysteresis (a3dp-bedgate-detect.py): occupied streak / clear streak, dead band resets both.
    if (frac >= m_params.area_occ) {
        ++m_occ_streak;
        m_clear_streak = 0;
    } else if (frac <= m_params.area_clear) {
        ++m_clear_streak;
        m_occ_streak = 0;
    } else {
        m_occ_streak   = 0;
        m_clear_streak = 0;
    }

    r.evaluated    = true;
    r.blob_px      = blob;
    r.roi_px       = roi_px;
    r.blob_frac    = frac;
    r.mean_diff    = roi_px > 0 ? diff_sum / double(roi_px) : 0.0;
    r.confidence   = conf;
    r.occ_streak   = m_occ_streak;
    r.clear_streak = m_clear_streak;

    if (m_occ_streak >= std::max(1, m_params.consec_occ)) {
        // GATE-CONTRACT: an Occupied verdict needs conf >= 0.5. (With conf = frac / area_occ and
        // frac >= area_occ this is >= 1 by construction; the check stays as an explicit gate in
        // case thresholds are retuned.)
        if (conf >= m_params.min_confidence) {
            r.state = BedState::Occupied;
            r.reason = "ok";
            m_settled = BedState::Occupied;
        } else {
            r.state = BedState::LowConfidence;
            r.reason = "low_confidence";
        }
    } else if (m_clear_streak >= std::max(1, m_params.consec_clear)) {
        r.state = BedState::Clear;
        r.reason = "ok";
        m_settled = BedState::Clear;
    } else if (m_settled != BedState::Unknown) {
        // Hysteresis: keep the previous settled state until the opposite streak completes.
        r.state  = m_settled;
        r.reason = "hysteresis_pending";
    } else {
        r.state  = BedState::LowConfidence;
        // Dead-band frame (not clear-eligible) whose confidence is below the gate -> low_confidence;
        // otherwise the streak simply has not completed yet.
        if (frac > m_params.area_clear && conf < m_params.min_confidence)
            r.reason = "low_confidence";
        else
            r.reason = "hysteresis_pending";
    }
    return r;
}

}} // namespace Slic3r::ai
