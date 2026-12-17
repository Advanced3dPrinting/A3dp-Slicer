///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#include "BedCheck.hpp"

#include "ImageIo.hpp"

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <thread>

#include <boost/filesystem.hpp>

namespace Slic3r { namespace ai {

const char* bed_check_outcome_name(BedCheckOutcome outcome)
{
    switch (outcome) {
    case BedCheckOutcome::Clear:        return "clear";
    case BedCheckOutcome::Occupied:     return "occupied";
    case BedCheckOutcome::Inconclusive: return "inconclusive";
    case BedCheckOutcome::Unavailable:  return "unavailable";
    }
    return "unavailable";
}

std::string bed_check_reason_text(const std::string& raw_reason)
{
    if (raw_reason == "no_camera")         return "no camera";
    if (raw_reason == "no_reference")      return "no bed reference";
    if (raw_reason == "snapshot_failed")   return "snapshot failed";
    if (raw_reason == "timed_out")         return "timed out";
    if (raw_reason == "lighting")          return "lighting";
    if (raw_reason == "bad_image")         return "invalid image";
    if (raw_reason == "low_confidence")    return "low confidence";
    if (raw_reason == "hysteresis_pending") return "could not settle on a verdict";
    if (raw_reason.empty())                return "unknown";
    return raw_reason;
}

bool decode_bed_frame(const std::vector<uint8_t>& jpeg, bool rotate_180, GrayImage& out)
{
    out = GrayImage();
    if (jpeg.empty())
        return false;

    RGBImage rgb;
    if (!decode_jpeg(jpeg, rgb) || rgb.empty())
        return false;

    GrayImage gray = rgb_to_gray(rgb);
    if (gray.empty())
        return false;
    if (gray.width != kBedFrameWidth || gray.height != kBedFrameHeight)
        gray = resize_bilinear_gray(gray, kBedFrameWidth, kBedFrameHeight);
    if (gray.empty())
        return false;
    if (rotate_180)
        gray = rotate180(gray);
    out = std::move(gray);
    return !out.empty();
}

BedCheckResult run_bed_check(const BedCheckConfig& cfg, const GrayImage& reference, SnapshotSource& source,
                             const BedSleepFn& sleep_fn)
{
    BedCheckResult r;
    r.timestamp = uint64_t(std::time(nullptr));

    if (reference.empty()) {
        r.outcome = BedCheckOutcome::Unavailable;
        r.reason  = "no_reference";
        return r;
    }

    BedDiff diff(cfg.diff);
    const int n = std::max(1, cfg.snapshots);
    BedDiffResult last;
    bool          have_last = false;

    for (int i = 0; i < n; ++i) {
        if (i > 0) {
            if (sleep_fn)
                sleep_fn(cfg.interval_ms);
            else
                std::this_thread::sleep_for(std::chrono::milliseconds(cfg.interval_ms));
        }

        std::vector<uint8_t> jpeg;
        std::string          error;
        ++r.snapshots_tried;
        if (!source.fetch(jpeg, error)) {
            r.outcome = BedCheckOutcome::Unavailable;
            r.reason  = error.empty() ? "snapshot_failed" : error;
            return r;
        }
        ++r.snapshots_ok;
        r.snapshot_jpeg = jpeg;
        r.timestamp     = uint64_t(std::time(nullptr));

        GrayImage frame;
        if (!decode_bed_frame(jpeg, cfg.rotate_180, frame)) {
            // The frame is unusable but the bytes are kept so the operator can view the snapshot.
            r.outcome = BedCheckOutcome::Inconclusive;
            r.reason  = "bad_image";
            r.confidence_pct = 0;
            return r;
        }

        BedDiffResult res = diff.evaluate(frame, reference);
        last      = res;
        have_last = true;
        r.confidence = res.confidence;
        r.blob_frac  = res.blob_frac;
        r.confidence_pct = int(std::lround(std::max(0.0, std::min(1.0, res.confidence)) * 100.0));

        BOOST_LOG_TRIVIAL(info) << "AI detection: bed check frame " << (i + 1) << "/" << n
                                << " state=" << bed_state_name(res.state) << " reason=" << res.reason
                                << " frac=" << res.blob_frac << " conf=" << res.confidence
                                << " blob_px=" << res.blob_px << " roi_px=" << res.roi_px
                                << " occ_streak=" << res.occ_streak << " clear_streak=" << res.clear_streak;

        if (res.state == BedState::Invalid) {
            r.outcome = BedCheckOutcome::Inconclusive;
            r.reason  = res.reason.empty() ? "bad_image" : res.reason;
            return r;
        }
        if (res.state == BedState::Clear || res.state == BedState::Occupied)
            break; // settled inside this check (hysteresis fulfilled or a streak was broken)
    }

    if (!have_last) {
        r.outcome = BedCheckOutcome::Inconclusive;
        r.reason  = "bad_image";
        return r;
    }

    if (last.state == BedState::Clear) {
        r.outcome = BedCheckOutcome::Clear;
        r.reason  = "ok";
    } else if (last.state == BedState::Occupied) {
        r.outcome = BedCheckOutcome::Occupied;
        r.reason  = "ok";
    } else {
        // LowConfidence / Unknown: the check ran out of snapshots without a settled verdict.
        r.outcome = BedCheckOutcome::Inconclusive;
        if (last.reason == "hysteresis_pending" || last.state == BedState::LowConfidence)
            r.reason = (last.reason == "low_confidence") ? "low_confidence" : "hysteresis_pending";
        else
            r.reason = last.reason.empty() ? "low_confidence" : last.reason;
    }
    return r;
}

std::string save_bed_check_snapshot(const std::string& dir, const std::vector<uint8_t>& jpeg, uint64_t timestamp)
{
    if (dir.empty() || jpeg.empty())
        return std::string();

    boost::system::error_code ec;
    boost::filesystem::create_directories(dir, ec);

    const std::string stem = (boost::filesystem::path(dir) / ("bed_check_" + std::to_string(timestamp))).string();
    std::string path = stem + ".jpg";
    for (int n = 1; boost::filesystem::exists(path, ec) && n < 1000; ++n)
        path = stem + "_" + std::to_string(n) + ".jpg";

    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f)
        return std::string();
    f.write(reinterpret_cast<const char*>(jpeg.data()), std::streamsize(jpeg.size()));
    f.close();
    if (!f)
        return std::string();
    return path;
}

}} // namespace Slic3r::ai
