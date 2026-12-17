#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <catch2/catch.hpp>

#include "libslic3r/AiDetection/BedDiff.hpp"
#include "libslic3r/AiDetection/GrayImage.hpp"

#include <cmath>

using namespace Slic3r::ai;

namespace {

// Uniform 640x480 bed reference at gray level 120.
GrayImage make_ref(uint8_t level = 120)
{
    return GrayImage(kBedFrameWidth, kBedFrameHeight, level);
}

// Paint a filled rectangle of `level` into img.
void paint(GrayImage& img, int x, int y, int w, int h, uint8_t level)
{
    for (int yy = y; yy < y + h; ++yy)
        for (int xx = x; xx < x + w; ++xx)
            img.at(xx, yy) = level;
}

} // namespace

TEST_CASE("BedDiff: identical frame is Clear after hysteresis", "[ai][beddiff]")
{
    const GrayImage ref = make_ref();
    BedDiff diff;
    const GrayImage frame = ref;
    BedDiffResult r = diff.evaluate(frame, ref);
    REQUIRE(r.evaluated);
    REQUIRE(r.blob_px == 0);
    REQUIRE(r.roi_px == kBedFrameWidth * kBedFrameHeight);
    REQUIRE(r.blob_frac == Approx(0.0));
    REQUIRE(r.confidence == Approx(0.0));
    // First frame: streak incomplete, no prior settled state -> LowConfidence (no verdict).
    REQUIRE(r.state == BedState::LowConfidence);
    REQUIRE(r.reason == "hysteresis_pending");
    REQUIRE(r.clear_streak == 1);

    r = diff.evaluate(frame, ref);
    REQUIRE(r.state == BedState::Clear);
    REQUIRE(r.reason == "ok");
    REQUIRE(r.clear_streak == 2);
}

TEST_CASE("BedDiff: per-pixel threshold is strict > 18", "[ai][beddiff]")
{
    const GrayImage ref = make_ref(120);
    // diff == 18 for the whole lower half: must NOT count.
    {
        GrayImage frame = ref;
        paint(frame, 0, 240, kBedFrameWidth, 240, 138);
        BedDiff diff;
        BedDiffResult r = diff.evaluate(frame, ref);
        REQUIRE(r.blob_px == 0);
        REQUIRE(r.blob_frac == Approx(0.0));
        REQUIRE(diff.evaluate(frame, ref).state == BedState::Clear);
    }
    // diff == 19 counts.
    {
        GrayImage frame = ref;
        paint(frame, 0, 240, kBedFrameWidth, 240, 139);
        BedDiff diff;
        BedDiffResult r = diff.evaluate(frame, ref);
        REQUIRE(r.blob_px == kBedFrameWidth * 240);
        REQUIRE(r.blob_frac == Approx(0.5));
        REQUIRE(r.confidence == Approx(1.0)); // clamped at 1.0
    }
}

TEST_CASE("BedDiff: occupied blob needs 0.3% of ROI and 2 consecutive frames", "[ai][beddiff]")
{
    const GrayImage ref = make_ref(120);
    // 40x30 = 1200 px = 0.39% of 307200 > 0.3% (921.6 px).
    GrayImage frame = ref;
    paint(frame, 200, 150, 40, 30, 200);
    const double expected_frac = 1200.0 / (kBedFrameWidth * kBedFrameHeight);

    BedDiff diff;
    BedDiffResult r = diff.evaluate(frame, ref);
    REQUIRE(r.blob_px == 1200);
    REQUIRE(r.blob_frac == Approx(expected_frac));
    REQUIRE(r.confidence == Approx(1.0)); // frac / 0.003 > 1 -> clamped
    REQUIRE(r.state == BedState::LowConfidence); // 1 frame only: streak incomplete
    REQUIRE(r.reason == "hysteresis_pending");
    REQUIRE(r.occ_streak == 1);

    r = diff.evaluate(frame, ref);
    REQUIRE(r.state == BedState::Occupied);
    REQUIRE(r.reason == "ok");
    REQUIRE(r.occ_streak == 2);
}

TEST_CASE("BedDiff: hysteresis keeps previous settled state", "[ai][beddiff]")
{
    const GrayImage ref = make_ref(120);
    GrayImage empty = ref;
    GrayImage occ = ref;
    paint(occ, 200, 150, 40, 30, 200);

    BedDiff diff;
    REQUIRE(diff.evaluate(empty, ref).state == BedState::LowConfidence);
    REQUIRE(diff.evaluate(empty, ref).state == BedState::Clear);

    // One occupied frame: previous settled state (Clear) is kept.
    BedDiffResult r = diff.evaluate(occ, ref);
    REQUIRE(r.state == BedState::Clear);
    REQUIRE(r.reason == "hysteresis_pending");
    REQUIRE(r.occ_streak == 1);

    // A dead-band frame (0.15% blob: between 0.1% and 0.3%) resets both streaks...
    GrayImage band = ref;
    // 0.0015 * 307200 = 460.8 px -> 20x23 = 460 px gives frac 0.001497 (dead band).
    paint(band, 10, 10, 20, 23, 200);
    r = diff.evaluate(band, ref);
    REQUIRE(r.blob_px == 460);
    REQUIRE(r.blob_frac < 0.003);
    REQUIRE(r.blob_frac > 0.001);
    REQUIRE(r.occ_streak == 0);
    REQUIRE(r.clear_streak == 0);
    REQUIRE(r.state == BedState::Clear); // previous settled state kept
    REQUIRE(r.reason == "hysteresis_pending");

    // ...so one more occupied frame does not produce Occupied.
    r = diff.evaluate(occ, ref);
    REQUIRE(r.state == BedState::Clear);
    REQUIRE(r.occ_streak == 1);

    // Two in a row does.
    r = diff.evaluate(occ, ref);
    REQUIRE(r.state == BedState::Occupied);
    REQUIRE(r.occ_streak == 2);

    // One clear frame keeps Occupied; second settles Clear.
    r = diff.evaluate(empty, ref);
    REQUIRE(r.state == BedState::Occupied);
    REQUIRE(r.reason == "hysteresis_pending");
    REQUIRE(r.clear_streak == 1);
    r = diff.evaluate(empty, ref);
    REQUIRE(r.state == BedState::Clear);
    REQUIRE(r.reason == "ok");
}

TEST_CASE("BedDiff: dead band with no settled state reports LowConfidence", "[ai][beddiff]")
{
    const GrayImage ref = make_ref(120);
    // 0.15% blob -> frac 0.001497, conf = frac / 0.003 = 0.499 < 0.5.
    GrayImage band = ref;
    paint(band, 10, 10, 20, 23, 200);
    BedDiff diff;
    BedDiffResult r = diff.evaluate(band, ref);
    REQUIRE(r.evaluated);
    REQUIRE(r.confidence < 0.5);
    REQUIRE(r.state == BedState::LowConfidence);
    REQUIRE(r.reason == "low_confidence");
}

TEST_CASE("BedDiff: ROI crop decides whether the blob counts", "[ai][beddiff]")
{
    const GrayImage ref = make_ref(120);
    GrayImage frame = ref;
    // Blob at (300, 200) 40x30 = 1200 px.
    paint(frame, 300, 200, 40, 30, 200);

    // ROI that excludes the blob -> frac 0 -> Clear.
    {
        BedDiffParams p;
        p.roi = Roi{0, 0, 200, 150};
        BedDiff diff(p);
        diff.evaluate(frame, ref);
        BedDiffResult r = diff.evaluate(frame, ref);
        REQUIRE(r.blob_px == 0);
        REQUIRE(r.roi_px == 200 * 150);
        REQUIRE(r.state == BedState::Clear);
    }
    // ROI that contains the blob: 200x150 ROI = 30000 px, area_occ 0.3% = 90 px; 1200 px -> occupied.
    {
        BedDiffParams p;
        p.roi = Roi{200, 100, 200, 150};
        BedDiff diff(p);
        BedDiffResult r = diff.evaluate(frame, ref);
        REQUIRE(r.blob_px == 1200);
        REQUIRE(r.roi_px == 30000);
        REQUIRE(r.blob_frac == Approx(1200.0 / 30000.0));
        REQUIRE(r.state == BedState::LowConfidence);
        r = diff.evaluate(frame, ref);
        REQUIRE(r.state == BedState::Occupied);
    }
}

TEST_CASE("BedDiff: rotate-180 equivalence moves a blob corner-to-corner", "[ai][beddiff]")
{
    const GrayImage ref = make_ref(120);
    GrayImage frame = ref;
    // Blob near the top-left corner, 40x30.
    paint(frame, 20, 15, 40, 30, 200);

    const GrayImage rot = rotate180(frame);
    // In the rotated frame the blob sits at the mirrored position.
    REQUIRE(rot.at(kBedFrameWidth - 1 - 20, kBedFrameHeight - 1 - 15) == 200);
    REQUIRE(rot.at(kBedFrameWidth - 1 - 59, kBedFrameHeight - 1 - 44) == 200);

    // Diff metrics are identical against the rotated reference.
    BedDiff a, b;
    const BedDiffResult ra = a.evaluate(frame, ref);
    const BedDiffResult rb = b.evaluate(rot, rotate180(ref));
    REQUIRE(ra.blob_px == rb.blob_px);
    REQUIRE(ra.blob_frac == Approx(rb.blob_frac));
    REQUIRE(ra.mean_diff == Approx(rb.mean_diff));

    // A reference that is rotated but a frame that is not shows a blob far from the original spot.
    BedDiff c;
    const BedDiffResult rc = c.evaluate(frame, rotate180(ref));
    REQUIRE(rc.blob_px > 0);
    // Whole frame differs outside the blob (uniform ref rotated is still uniform) -> blob is the
    // same size, so this is the same count; the geometry check is the corner assertion above.
    REQUIRE(rc.blob_px == ra.blob_px);
}

TEST_CASE("BedDiff: bad exposure is Invalid and does not evaluate", "[ai][beddiff]")
{
    const GrayImage ref = make_ref(120);
    BedDiff diff;

    // All-black frame.
    GrayImage dark(kBedFrameWidth, kBedFrameHeight, 5);
    BedDiffResult r = diff.evaluate(dark, ref);
    REQUIRE_FALSE(r.evaluated);
    REQUIRE(r.state == BedState::Invalid);
    REQUIRE(r.reason == "lighting");
    REQUIRE(r.occ_streak == 0);

    // Over-exposed frame.
    GrayImage bright(kBedFrameWidth, kBedFrameHeight, 250);
    r = diff.evaluate(bright, ref);
    REQUIRE_FALSE(r.evaluated);
    REQUIRE(r.state == BedState::Invalid);
    REQUIRE(r.reason == "lighting");

    // Boundary: mean luma 8 is accepted, 7 is not; 240 accepted, 241 not.
    GrayImage low_ok(kBedFrameWidth, kBedFrameHeight, 8);
    GrayImage low_bad(kBedFrameWidth, kBedFrameHeight, 7);
    GrayImage high_ok(kBedFrameWidth, kBedFrameHeight, 240);
    GrayImage high_bad(kBedFrameWidth, kBedFrameHeight, 241);
    REQUIRE(diff.evaluate(low_ok, ref).evaluated);
    REQUIRE_FALSE(diff.evaluate(low_bad, ref).evaluated);
    REQUIRE(diff.evaluate(high_ok, ref).evaluated);
    REQUIRE_FALSE(diff.evaluate(high_bad, ref).evaluated);

    // Invalid frame does not disturb streaks: feed two empties around one invalid.
    BedDiff d2;
    const GrayImage empty = make_ref(120);
    REQUIRE(d2.evaluate(empty, empty).state == BedState::LowConfidence);
    REQUIRE(d2.evaluate(low_bad, empty).state == BedState::Invalid);
    BedDiffResult r2 = d2.evaluate(empty, empty);
    REQUIRE(r2.state == BedState::Clear);
    REQUIRE(r2.clear_streak == 2);
}

TEST_CASE("BedDiff: mismatched sizes / missing frames fail cleanly", "[ai][beddiff]")
{
    BedDiff diff;
    const GrayImage ref = make_ref(120);
    GrayImage small(10, 10, 120);
    BedDiffResult r = diff.evaluate(small, ref);
    REQUIRE_FALSE(r.evaluated);
    REQUIRE(r.state == BedState::Invalid);
    REQUIRE(r.reason == "bad_image");

    r = diff.evaluate(GrayImage(), ref);
    REQUIRE(r.state == BedState::Invalid);
    REQUIRE_FALSE(r.evaluated);
}

TEST_CASE("BedDiff: reset clears hysteresis + settled state", "[ai][beddiff]")
{
    const GrayImage ref = make_ref(120);
    GrayImage occ = ref;
    paint(occ, 200, 150, 40, 30, 200);
    BedDiff diff;
    diff.evaluate(occ, ref);
    REQUIRE(diff.evaluate(occ, ref).state == BedState::Occupied);
    diff.reset();
    BedDiffResult r = diff.evaluate(ref, ref);
    REQUIRE(r.state == BedState::LowConfidence);
    REQUIRE(r.occ_streak == 0);
    REQUIRE(r.clear_streak == 1);
}

TEST_CASE("BedDiff: tunable params change the occupied threshold", "[ai][beddiff]")
{
    const GrayImage ref = make_ref(120);
    GrayImage frame = ref;
    // 100x100 = 10000 px blob = 3.25% of ROI.
    paint(frame, 100, 100, 100, 100, 200);

    // Defaults: occupied immediately (frac > 0.3%).
    BedDiff def;
    def.evaluate(frame, ref);
    REQUIRE(def.evaluate(frame, ref).state == BedState::Occupied);

    // Raise area_occ to 10% -> 3.25% is below occupancy and above clear(0.1%) -> dead band;
    // conf = 0.3255/0.10 = 0.3255 < 0.5 -> LowConfidence.
    BedDiffParams p;
    p.area_occ = 0.10;
    BedDiff strict(p);
    strict.evaluate(frame, ref);
    BedDiffResult r = strict.evaluate(frame, ref);
    REQUIRE(r.blob_frac == Approx(10000.0 / 307200.0));
    REQUIRE(r.confidence < 0.5);
    REQUIRE(r.state == BedState::LowConfidence);
    REQUIRE(r.reason == "low_confidence");
}

TEST_CASE("BedDiff: bed_state_name is stable", "[ai][beddiff]")
{
    REQUIRE(std::string(bed_state_name(BedState::Clear)) == "clear");
    REQUIRE(std::string(bed_state_name(BedState::Occupied)) == "occupied");
    REQUIRE(std::string(bed_state_name(BedState::LowConfidence)) == "low_confidence");
    REQUIRE(std::string(bed_state_name(BedState::Invalid)) == "invalid");
    REQUIRE(std::string(bed_state_name(BedState::Unknown)) == "unknown");
}
