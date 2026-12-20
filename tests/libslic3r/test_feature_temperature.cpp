///|/ Copyright (c) Advanced3dPrinting LLC 2026
///|/ Experimental predictive feature-specific temperature control (Phase 1)
///|/ Unit tests for the pure thermal scheduling logic (no G-code, no printer).
///
/// Thermal policy under test (documented in the Phase 1 architecture notes):
/// - A cooling transition for a feature is inserted at
///   max(feature_start - t_needed, prev_group_end - max_deviation/cooling_rate):
///   the scheduler may pre-condition the preceding feature by at most
///   max_deviation (°C) below its own target.
/// - A heating (recovery) transition is inserted at
///   max(feature_start - t_needed, prev_group_end): recovery never re-heats
///   inside a colder feature; it may complete during the following feature.
/// - A feature whose transition cannot complete before the feature ends
///   (t_needed > duration) is skipped: too short for a useful transition.
/// - Low-temperature flow cap (fail closed): a group over the cap never runs
///   below the normal extrusion temperature. A below-normal override on an
///   over-cap group is upgraded to the normal temperature, a cooling below
///   the normal temperature is only applied when a recovery can complete
///   (within the transition tolerance) before the next over-cap group
///   begins, and that recovery is mandatory (never skipped, never delayed
///   behind the last cold feature).
/// - Boundary fail-closed invariant (cross-buffer safety): a buffer never
///   ends with the modeled temperature below the normal temperature minus
///   the transition tolerance. The next buffer's plan is unknown (its first
///   extrusion may be high-flow and immediate), so the recovery must
///   complete inside the buffer that went cold; a cooling decision that
///   violates the invariant is rejected (fail closed) and the schedule is
///   recomputed. A cold state carried in from outside the scheduled scope
///   (e.g. a first-layer temperature) is recovered as early as the buffer
///   allows and its residual exposure is documented.
/// - FTResult::boundary_temp reports the modeled temperature at the buffer
///   end (first-order replay; modeled bound, not a measurement).
/// - A recovery with no lookahead room starts at the buffer start (heating
///   is always safe) instead of being skipped.
/// - Trailing override features without a verifiable subsequent recovery are
///   skipped unless within max_deviation of the base temperature.
/// - First-layer-above-supports is a layer context with spatial scope: the
///   caller (CoolingBuffer) resolves, per segment, which base-temperature
///   extrusion of the supported object (XY footprint overlap + object
///   identity) qualifies, and carries the target in FTSegment::
///   context_target.
#include <catch2/catch.hpp>

#include "libslic3r/GCode/FeatureTemperature.hpp"
#include "libslic3r/GCode/FeatureTemperaturePolicy.hpp"

#include <string>
#include <vector>

using namespace Slic3r;

// Canonical test profile: heating 2 °C/s, passive cooling 1 °C/s, 3 s response
// margin, 3 °C tolerance, 5 °C minimum change, 5 s minimum feature duration,
// 10 s minimum time between changes, 5 °C max deviation during normal extrusion.
static FTProfile test_profile()
{
    FTProfile p;
    p.heating_rate             = 2.0f;
    p.cooling_rate             = 1.0f;
    p.response_time            = 3.0f;
    p.transition_tolerance     = 3.0f;
    p.min_change_magnitude     = 5.0f;
    p.min_feature_duration     = 5.0f;
    p.min_time_between_changes = 10.0f;
    p.max_deviation            = 5.0f;
    p.max_offset_from_normal   = 30.0f;
    p.target_min               = 0.0f;
    p.target_max               = 0.0f;
    p.dispatch_lead            = 1.0f;
    p.max_flow                 = 0.0f;
    return p;
}

static std::vector<int> no_overrides()
{
    return std::vector<int>(size_t(FTRole::Count), 0);
}

static FTSegment seg(FTRole role, float start, float duration, float flow = 5.0f)
{
    FTSegment s;
    s.role        = role;
    s.start_time  = start;
    s.duration    = duration;
    s.flow_mm3s   = flow;
    s.toolchange  = false;
    s.dynamic_fan = false;
    return s;
}

// 60 s perimeter @ base, 30 s bridge, 60 s perimeter.
static std::vector<FTSegment> bridge_sandwich()
{
    return {
        seg(FTRole::InternalPerimeter,   0.f,  60.f),
        seg(FTRole::ExternalBridge,     60.f,  30.f),
        seg(FTRole::InternalPerimeter,  90.f,  60.f),
    };
}

TEST_CASE("Bridge override pre-conditions within the deviation budget and recovers after the bridge", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::ExternalBridge)] = -15; // 270 - 15 = 255

    FTResult result = feature_temperature_schedule(bridge_sandwich(), profile,
        /*base_temp=*/270, /*current_target=*/270, overrides);

    // Bridge group: applied at 255.
    REQUIRE(result.decisions.size() == 3);
    REQUIRE(result.decisions[1].action == FTAction::Applied);
    REQUIRE(result.decisions[1].target == 255);

    REQUIRE(result.transitions.size() == 2);
    // Down-transition: t_needed = 15/1 + 3 - 1 = 17 s -> raw insert at 43 s,
    // but pre-conditioning is limited to 5 °C into the preceding perimeter
    // (5 °C at 1 °C/s = 5 s) -> insertion at 55 s. The bridge starts at 265
    // and reaches 255 ten seconds into the bridge.
    REQUIRE(result.transitions[0].target == 255);
    REQUIRE(result.transitions[0].time == 55.0f);

    // Recovery: heating may not start inside the bridge; insertion at the
    // bridge end (90 s). It completes 9.5 s into the following perimeter.
    REQUIRE(result.transitions[1].target == 270);
    REQUIRE(result.transitions[1].time == 90.0f);

    REQUIRE(result.final_target == 270);
}

TEST_CASE("Short bridge below minimum useful duration is skipped", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::ExternalBridge)] = -15;

    std::vector<FTSegment> segments = {
        seg(FTRole::InternalPerimeter,  0.f, 60.f),
        seg(FTRole::ExternalBridge,    60.f,  3.f), // 3 s < 5 s minimum
        seg(FTRole::InternalPerimeter, 63.f, 60.f),
    };

    FTResult result = feature_temperature_schedule(segments, profile, 270, 270, overrides);

    // The 3 s bridge is consolidated into the surrounding base groups (spec
    // §4): no transitions, and the whole span is one base-temperature group.
    REQUIRE(result.transitions.empty());
    REQUIRE(result.decisions.size() == 1);
    REQUIRE(result.final_target == 270);
}

TEST_CASE("Feature that ends before its target is reached is skipped (too short for a useful transition)", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::ExternalBridge)] = -15;

    // 8 s bridge: t_needed (17 s) exceeds the feature duration -> the temp
    // would never get within tolerance of the target during the feature.
    std::vector<FTSegment> segments = {
        seg(FTRole::InternalPerimeter,  0.f, 60.f),
        seg(FTRole::ExternalBridge,    60.f,  8.f),
        seg(FTRole::InternalPerimeter, 68.f, 60.f),
    };

    FTResult result = feature_temperature_schedule(segments, profile, 270, 270, overrides);

    REQUIRE(result.transitions.empty());
    REQUIRE(result.decisions[1].action == FTAction::Skipped);
}

TEST_CASE("Override smaller than the minimum change magnitude is skipped", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::ExternalBridge)] = -3; // 3 °C < 5 °C minimum

    FTResult result = feature_temperature_schedule(bridge_sandwich(), profile, 270, 270, overrides);

    REQUIRE(result.transitions.empty());
    REQUIRE(result.decisions[1].action == FTAction::Skipped);
}

TEST_CASE("A cold first group ramps from the buffer start instead of being skipped", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::ExternalBridge)] = -15;

    std::vector<FTSegment> segments = {
        seg(FTRole::ExternalBridge,     0.f, 30.f),
        seg(FTRole::InternalPerimeter, 30.f, 60.f),
    };

    FTResult result = feature_temperature_schedule(segments, profile, 270, 270, overrides);

    // No extrusion precedes the buffer start, so the cooling command at the
    // buffer start cannot cut into a warmer feature: the bridge starts
    // ramping immediately and reaches 255 after t_needed = 17 s.
    REQUIRE(result.decisions[0].action == FTAction::Applied);
    REQUIRE(result.transitions[0].time == 0.0f);
    REQUIRE(result.transitions[0].target == 255);
    // Recovery into the following perimeter at the usual point.
    REQUIRE(result.transitions.size() == 2);
    REQUIRE(result.transitions[1].target == 270);
}

TEST_CASE("A cold later group without room to pre-condition is still skipped (fail closed)", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::ExternalBridge)] = -15;

    // A 4 s perimeter precedes the bridge: the deviation budget (5 s) is
    // larger than the perimeter, so the cooling insertion would land before
    // the buffer start and cut into the preceding group's extrusion.
    std::vector<FTSegment> segments = {
        seg(FTRole::InternalPerimeter,  0.f,  4.f),
        seg(FTRole::ExternalBridge,     4.f, 30.f),
    };

    FTResult result = feature_temperature_schedule(segments, profile, 270, 270, overrides);

    REQUIRE(result.decisions[1].action == FTAction::Skipped);
    REQUIRE(result.final_target == 270);
}

TEST_CASE("Pre-conditioning is limited to the max deviation budget of the preceding feature", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::ExternalBridge)] = -15;

    // Bridge starts 10 s into the buffer. Raw lead would want t=0-7 s; the
    // deviation budget allows 5 s of pre-cooling -> insertion at 5 s.
    std::vector<FTSegment> segments = {
        seg(FTRole::InternalPerimeter,  0.f, 10.f),
        seg(FTRole::ExternalBridge,    10.f, 30.f),
        seg(FTRole::InternalPerimeter, 40.f, 60.f),
    };

    FTResult result = feature_temperature_schedule(segments, profile, 270, 270, overrides);

    REQUIRE(result.transitions.size() == 2);
    REQUIRE(result.transitions[0].target == 255);
    REQUIRE(result.transitions[0].time == 5.0f);
    REQUIRE(result.decisions[1].action == FTAction::Applied);
}

TEST_CASE("Recovery fires at the end of the cold feature even with no travel gap", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::ExternalBridge)] = -15;

    // Only a 5 s gap between the bridge end (90) and the following perimeter
    // (95): recovery is inserted at the bridge end regardless and completes
    // 9.5 s into the following perimeter (documented transient).
    std::vector<FTSegment> segments = {
        seg(FTRole::InternalPerimeter,  0.f, 60.f),
        seg(FTRole::ExternalBridge,    60.f, 30.f),
        seg(FTRole::InternalPerimeter, 95.f, 60.f),
    };

    FTResult result = feature_temperature_schedule(segments, profile, 270, 270, overrides);

    REQUIRE(result.transitions.size() == 2);
    REQUIRE(result.transitions[1].target == 270);
    REQUIRE(result.transitions[1].time == 90.0f);
}

TEST_CASE("Rapidly alternating short features produce no transitions", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::ExternalBridge)] = -15;

    // 20 s external perimeter / 8 s bridge alternating: the 8 s bridges end
    // before the target is reached -> everything stays at base.
    std::vector<FTSegment> segments;
    float t = 0.f;
    for (int i = 0; i < 6; ++ i) {
        segments.push_back(seg(FTRole::ExternalPerimeter, t, 20.f)); t += 20.f;
        segments.push_back(seg(FTRole::ExternalBridge,    t,  8.f)); t +=  8.f;
    }

    FTResult result = feature_temperature_schedule(segments, profile, 270, 270, overrides);

    REQUIRE(result.transitions.empty());
    REQUIRE(result.final_target == 270);
}

TEST_CASE("Targets are clamped to the printer limits and reported as clamped", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    profile.target_min = 250.0f;
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::ExternalBridge)] = 240; // absolute, below printer minimum

    FTResult result = feature_temperature_schedule(bridge_sandwich(), profile, 270, 270, overrides);

    REQUIRE(result.decisions[1].action == FTAction::Clamped);
    REQUIRE(result.transitions.size() == 2);
    REQUIRE(result.transitions[0].target == 250);
    REQUIRE(result.transitions[1].target == 270);
}

TEST_CASE("Offset from normal temperature is clamped to the configured maximum offset", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    profile.max_offset_from_normal = 10.0f;
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::ExternalBridge)] = -50; // would be 220, clamped to 260

    FTResult result = feature_temperature_schedule(bridge_sandwich(), profile, 270, 270, overrides);

    REQUIRE(result.decisions[1].action == FTAction::Clamped);
    REQUIRE(result.transitions[0].target == 260);
}

TEST_CASE("Roles without an override inherit the normal temperature", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::GapFill)] = -10;

    std::vector<FTSegment> segments = {
        seg(FTRole::InternalPerimeter,  0.f, 60.f),
        seg(FTRole::GapFill,           60.f, 15.f),
        seg(FTRole::InternalPerimeter, 75.f, 60.f),
    };

    FTResult result = feature_temperature_schedule(segments, profile, 270, 270, overrides);

    // Gap fill group 270->260 (t_needed 12 s <= 15 s duration): applied with
    // a recovery back to 270 afterwards.
    REQUIRE(result.transitions.size() == 2);
    REQUIRE(result.transitions[0].target == 260);
    REQUIRE(result.transitions[1].target == 270);
}

TEST_CASE("Segments spanning a tool change fail closed (no transitions)", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::ExternalBridge)] = -15;

    std::vector<FTSegment> segments = bridge_sandwich();
    segments[1].toolchange = true;

    FTResult result = feature_temperature_schedule(segments, profile, 270, 270, overrides);

    REQUIRE(result.transitions.empty());
    REQUIRE(result.decisions[1].action == FTAction::Skipped);
}

TEST_CASE("Overhang features with an active dynamic fan override are skipped", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::Overhang)] = -10;

    std::vector<FTSegment> segments = {
        seg(FTRole::InternalPerimeter,  0.f, 60.f),
        seg(FTRole::Overhang,          60.f, 30.f),
        seg(FTRole::InternalPerimeter, 90.f, 60.f),
    };
    segments[1].dynamic_fan = true;

    FTResult result = feature_temperature_schedule(segments, profile, 270, 270, overrides);

    REQUIRE(result.transitions.empty());
    REQUIRE(result.decisions[1].action == FTAction::Skipped);
}

TEST_CASE("A group over the low-temperature flow cap runs at the normal temperature (fail closed)", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    profile.max_flow = 15.0f;
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::ExternalBridge)] = -15;

    std::vector<FTSegment> segments = bridge_sandwich();
    segments[1].flow_mm3s = 20.0f; // above the cap

    FTResult result = feature_temperature_schedule(segments, profile, 270, 270, overrides);

    // The below-normal bridge override is upgraded to the normal temperature
    // instead of being skipped: the group is already at target, so no
    // transition is emitted and no high-flow extrusion runs cold.
    REQUIRE(result.transitions.empty());
    REQUIRE(result.decisions[1].action == FTAction::Applied);
    REQUIRE(result.decisions[1].target == 270);
    REQUIRE(result.decisions[1].reason.find("upgraded") != std::string::npos);
    REQUIRE(result.final_target == 270);
}

TEST_CASE("A cooling below the normal temperature is rejected when the recovery cannot complete before the next high-flow extrusion", "[FeatureTemperature]")
{
    // The compiled counterexample from the independent review: base 200, a
    // low-flow sparse-infill override -20 (60-90 s) directly followed by a
    // 30 mm3/s normal perimeter (90-150 s) with a 15 mm3/s cap. The old
    // scheduler cooled to 180 and then skipped the recovery ("flow above
    // cap"), leaving the high-flow perimeter at 180. Fail closed: the whole
    // cooling is rejected because the recovery window is zero.
    FTProfile profile = test_profile();
    profile.max_flow = 15.0f;
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::SparseInfill)] = -20; // 180

    std::vector<FTSegment> segments = {
        seg(FTRole::SparseInfill,      0.f, 60.f,  4.f),
        seg(FTRole::InternalPerimeter, 60.f, 60.f, 30.f), // above the cap
    };

    FTResult result = feature_temperature_schedule(segments, profile, 200, 200, overrides);

    REQUIRE(result.transitions.empty());
    REQUIRE(result.decisions[0].action == FTAction::Skipped);
    REQUIRE(result.decisions[0].reason.find("high-flow") != std::string::npos);
    REQUIRE(result.decisions[1].action == FTAction::Applied);
    REQUIRE(result.decisions[1].target == 200);
    REQUIRE(result.final_target == 200);
}

TEST_CASE("A cooling with a recovery window is applied and the mandatory recovery completes at the high-flow group start", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    profile.max_flow = 15.0f;
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::SparseInfill)] = -20; // 180

    // 30 s travel gap between the cold infill (ends at 90 s) and the
    // high-flow perimeter (starts at 105 s): the recovery needs
    // 20/2 + 3 - 1 = 12 s and completes exactly at the group start.
    std::vector<FTSegment> segments = {
        seg(FTRole::SparseInfill,      30.f, 60.f,  4.f),
        seg(FTRole::InternalPerimeter, 105.f, 60.f, 30.f), // above the cap
    };

    FTResult result = feature_temperature_schedule(segments, profile, 200, 200, overrides);

    REQUIRE(result.decisions[0].action == FTAction::Applied);
    REQUIRE(result.decisions[0].target == 180);
    REQUIRE(result.decisions[1].action == FTAction::Applied);
    REQUIRE(result.decisions[1].target == 200);
    REQUIRE(result.transitions.size() == 2);
    REQUIRE(result.transitions[0].target == 180);
    // Cooling lead: t_needed = 20/1 + 3 - 1 = 22 s, insert at 30 - 22 = 8 s.
    REQUIRE(result.transitions[0].time == 8.0f);
    REQUIRE(result.transitions[1].target == 200);
    // Mandatory recovery: max(105 - 12, last cold end 90) = 93 s -> complete
    // at 105 s, in tolerance before the high-flow extrusion begins.
    REQUIRE(result.transitions[1].time == 93.0f);
    REQUIRE(result.final_target == 200);
}

TEST_CASE("The mandatory recovery into a high-flow group bypasses the dynamic overhang fan guard", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    profile.max_flow = 15.0f;
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::SparseInfill)] = -20;

    std::vector<FTSegment> segments = {
        seg(FTRole::SparseInfill,      30.f, 60.f,  4.f),
        seg(FTRole::InternalPerimeter, 105.f, 60.f, 30.f),
    };
    segments[1].dynamic_fan = true;

    FTResult result = feature_temperature_schedule(segments, profile, 200, 200, overrides);

    // Safety dominates: the fan guard may not strand a high-flow feature
    // below the normal temperature.
    REQUIRE(result.decisions[1].action == FTAction::Applied);
    REQUIRE(result.decisions[1].target == 200);
    REQUIRE(result.transitions.back().target == 200);
}

TEST_CASE("A below-normal override on an over-cap group between base groups is upgraded, not applied", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    profile.max_flow = 15.0f;
    std::vector<int> overrides = no_overrides();

    std::vector<FTSegment> segments = {
        seg(FTRole::SparseInfill,       0.f, 40.f,  4.f),
        seg(FTRole::InternalPerimeter, 40.f, 40.f, 30.f), // over cap: upgraded to 200
        seg(FTRole::TopSolidInfill,    80.f, 60.f,  4.f),
    };
    overrides[size_t(FTRole::InternalPerimeter)] = -20; // 180 < base 200

    FTResult result = feature_temperature_schedule(segments, profile, 200, 200, overrides);

    REQUIRE(result.transitions.empty());
    REQUIRE(result.decisions[1].action == FTAction::Applied);
    REQUIRE(result.decisions[1].target == 200);
    REQUIRE(result.decisions[1].reason.find("upgraded") != std::string::npos);
    REQUIRE(result.final_target == 200);
}

TEST_CASE("Current target persists between buffers: no redundant transition when already at target", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    std::vector<int> overrides = no_overrides();

    std::vector<FTSegment> segments = {
        seg(FTRole::InternalPerimeter, 0.f, 60.f),
        seg(FTRole::SolidInfill,      60.f, 40.f),
    };

    // A previous buffer already recovered to 270.
    FTResult result = feature_temperature_schedule(segments, profile, 270, 270, overrides);
    REQUIRE(result.transitions.empty());
    REQUIRE(result.final_target == 270);

    // No transition when the buffer starts already at the override target
    // that its groups also want - but the boundary invariant still applies:
    // a buffer left 15 C below the normal temperature cannot hand that
    // state to the next buffer (whose plan is unknown), so the override is
    // rejected and the buffer recovers to the normal temperature.
    std::vector<int> ov2 = no_overrides();
    ov2[size_t(FTRole::SupportInterface)] = -15;
    std::vector<FTSegment> segments2 = {
        seg(FTRole::SupportInterface,  0.f, 40.f),
        seg(FTRole::SupportInterface, 40.f, 40.f),
    };
    FTResult result2 = feature_temperature_schedule(segments2, profile, 270, 255, ov2);
    // The vetoed override resolves to the normal temperature; the model
    // heats from the incoming 255 C and ends at 270 C.
    REQUIRE(result2.transitions.size() == 1);
    REQUIRE(result2.transitions[0].target == 270);
    REQUIRE(result2.transitions[0].time == 0.f);
    REQUIRE(result2.final_target == 270);
    REQUIRE(result2.boundary_temp == 270.f);
}

TEST_CASE("Layer context: a spatially qualified first-layer-above-supports target applies to base groups and recovers inside the buffer", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    std::vector<int> overrides = no_overrides();

    // The caller (CoolingBuffer) resolved the spatial scope: the first two
    // segments belong to the supported object's first layer above supports
    // (context 255), the last segment is base-temperature extrusion of
    // another object / a later group at the normal temperature.
    std::vector<FTSegment> segments = {
        seg(FTRole::InternalPerimeter,  0.f, 60.f),
        seg(FTRole::SparseInfill,      60.f, 40.f),
        seg(FTRole::InternalPerimeter, 100.f, 60.f),
    };
    segments[0].context_target = 255;
    segments[1].context_target = 255;

    FTResult result = feature_temperature_schedule(segments, profile, 270, 270, overrides);

    // The context group (0..100 s) cools to 255; the recovery (t_needed
    // 9.5 s) fits into the following base group, so the buffer ends at the
    // normal temperature and the context is applied. The context group is
    // the first group of the buffer: the cooling ramps from the buffer start.
    REQUIRE(result.transitions.size() == 2);
    REQUIRE(result.transitions[0].target == 255);
    REQUIRE(result.transitions[0].time == 0.f);
    REQUIRE(result.transitions[1].target == 270);
    REQUIRE(result.final_target == 270);
    REQUIRE(result.boundary_temp == 270.f);
    bool context_reason = false;
    for (const FTDecision &d : result.decisions)
        if (d.reason.find("first-layer-above-supports context") != std::string::npos)
            context_reason = true;
    REQUIRE(context_reason);
}

TEST_CASE("Layer context that would end the buffer below the invariant is rejected (fail closed)", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    std::vector<int> overrides = no_overrides();

    // The whole buffer is context-cooled: it would end at 255 C with no
    // in-buffer recovery, and the next buffer's plan is unknown -> the
    // context is rejected and the buffer stays at the normal temperature.
    std::vector<FTSegment> segments = {
        seg(FTRole::InternalPerimeter, 0.f, 60.f),
        seg(FTRole::SparseInfill,     60.f, 40.f),
    };
    segments[0].context_target = 255;
    segments[1].context_target = 255;

    FTResult result = feature_temperature_schedule(segments, profile, 270, 270, overrides);

    REQUIRE(result.transitions.empty());
    REQUIRE(result.final_target == 270);
    REQUIRE(result.boundary_temp == 270.f);
    bool rejected_reason = false;
    for (const FTDecision &d : result.decisions)
        if (d.reason.find("fail closed") != std::string::npos)
            rejected_reason = true;
    REQUIRE(rejected_reason);
}

TEST_CASE("Layer context with no headroom in the buffer is skipped and the base target persists", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    std::vector<int> overrides = no_overrides();

    // This buffer is too short to fit the transition (17 s needed) -> no
    // transition, target stays base.
    std::vector<FTSegment> segments = {
        seg(FTRole::InternalPerimeter, 0.f, 8.f),
    };
    segments[0].context_target = 255;

    FTResult result = feature_temperature_schedule(segments, profile, 270, 270, overrides);

    REQUIRE(result.transitions.empty());
    REQUIRE(result.final_target == 270);
}

TEST_CASE("A heating transition with no lookahead room starts at the buffer start instead of being skipped", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();

    // The model starts below the normal temperature (e.g. the feature ran
    // cold in a preceding buffer): heating is always safe, so the transition
    // starts immediately.
    std::vector<FTSegment> segments = {
        seg(FTRole::InternalPerimeter, 0.f, 60.f),
    };

    FTResult result = feature_temperature_schedule(segments, profile, 270, 255, no_overrides());

    // 15 °C heating: t_needed = 15/2 + 3 - 1 = 9.5 s > 0, clamped to the
    // buffer start instead of being skipped (the model cannot end below the
    // normal temperature).
    REQUIRE(result.transitions.size() == 1);
    REQUIRE(result.transitions[0].time == 0.0f);
    REQUIRE(result.transitions[0].target == 270);
    REQUIRE(result.final_target == 270);
}

TEST_CASE("A buffer may never end below the normal temperature minus the transition tolerance (boundary fail-closed invariant)", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::ExternalBridge)] = -15;

    std::vector<FTSegment> segments = {
        seg(FTRole::InternalPerimeter,  0.f, 30.f),
        seg(FTRole::ExternalBridge,    30.f, 30.f), // applied at 255
        seg(FTRole::InternalPerimeter, 60.f,  3.f), // too short -> skipped
        seg(FTRole::Overhang,          63.f,  3.f), // too short -> skipped
    };

    FTResult result = feature_temperature_schedule(segments, profile, 270, 270, overrides);

    // The applied cold bridge would leave the modeled boundary temperature at
    // 255 C, 15 C below the normal temperature. The next buffer's plan is
    // unknown (its first extrusion may be high-flow and immediate), so the
    // recovery could not be guaranteed at the boundary: the whole cold
    // override is rejected (fail closed) and the buffer stays at the normal
    // temperature.
    REQUIRE(result.transitions.empty());
    REQUIRE(result.final_target == 270);
    REQUIRE(result.boundary_temp == 270.f);
    bool rejected_reason = false;
    for (const FTDecision &d : result.decisions)
        if (d.reason.find("fail closed") != std::string::npos)
            rejected_reason = true;
    REQUIRE(rejected_reason);
}

TEST_CASE("A cold feature followed by enough base-temperature extrusion recovers inside the buffer", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::ExternalBridge)] = -15;

    // The recovery (t_needed = 9.5 s) fits into the 20 s base-temperature
    // group after the bridge: the modeled temperature is back at the normal
    // temperature before the buffer ends, so the override is applied.
    std::vector<FTSegment> segments = {
        seg(FTRole::InternalPerimeter,  0.f, 30.f),
        seg(FTRole::ExternalBridge,    30.f, 30.f), // applied at 255
        seg(FTRole::InternalPerimeter, 60.f, 20.f),
    };

    FTResult result = feature_temperature_schedule(segments, profile, 270, 270, overrides);

    REQUIRE(result.transitions.size() == 2);
    REQUIRE(result.transitions[0].target == 255);
    REQUIRE(result.transitions[1].target == 270);
    // Recovery inserted at max(group start 60 - 9.5, prev group end 60) =
    // 60 s: heating never starts inside the colder bridge. The modeled
    // temperature is back at 270 C before the buffer ends at 80 s.
    REQUIRE(result.transitions[1].time == 60.f);
    REQUIRE(result.final_target == 270);
    REQUIRE(result.boundary_temp == 270.f);
}

TEST_CASE("Compiled cross-buffer counterexample: a whole-buffer cold override is rejected instead of handed to the next buffer", "[FeatureTemperature]")
{
    // Exact scenario from the independent re-review (review-evidence-t540/
    // buffer_repro.cpp): a low-flow cold solid infill buffer ends at 180 C
    // and the next high-flow buffer would emit S200 at its first line while
    // needing 10.5 s to be within the 3 C tolerance. Fail closed across
    // buffers even when the next buffer is unknown: the cold override is
    // rejected and the next buffer starts at the normal temperature.
    FTProfile profile = test_profile();
    profile.heating_rate = 2.f;
    profile.max_flow = 5.f;
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::SolidInfill)] = -20;

    const std::vector<FTSegment> cold{ seg(FTRole::SolidInfill, 0.f, 40.f, 4.f) };
    FTResult a = feature_temperature_schedule(cold, profile, 200, 200, overrides);
    REQUIRE(a.transitions.empty());
    REQUIRE(a.final_target == 200);
    REQUIRE(a.boundary_temp == 200.f);
    bool rejected_reason = false;
    for (const FTDecision &d : a.decisions)
        if (d.reason.find("recovery before the next buffer's extrusion cannot be guaranteed") != std::string::npos)
            rejected_reason = true;
    REQUIRE(rejected_reason);

    // The next high-flow buffer starts at the normal temperature: no
    // transition, no below-normal high-flow extrusion.
    const std::vector<FTSegment> high{ seg(FTRole::InternalPerimeter, 0.f, 60.f, 12.f) };
    FTResult b = feature_temperature_schedule(high, profile, 200, a.final_target, overrides);
    REQUIRE(b.transitions.empty());
    REQUIRE(b.final_target == 200);
    REQUIRE(b.boundary_temp == 200.f);
}

TEST_CASE("Positive override values are absolute temperatures, negative values are offsets", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    // 40 s bridge: the 30 °C change needs t_needed = 30/1 + 3 - 1 = 32 s.
    std::vector<FTSegment> segments = {
        seg(FTRole::InternalPerimeter,  0.f, 60.f),
        seg(FTRole::ExternalBridge,    60.f, 40.f),
        seg(FTRole::InternalPerimeter, 100.f, 60.f),
    };

    // +240 is an absolute target (not 270 + 240).
    std::vector<int> absolute = no_overrides();
    absolute[size_t(FTRole::ExternalBridge)] = 240;
    FTResult by_absolute = feature_temperature_schedule(segments, profile, 270, 270, absolute);
    REQUIRE(by_absolute.transitions.size() == 2);
    REQUIRE(by_absolute.transitions[0].target == 240);

    // -30 is an offset from the normal temperature: 270 - 30 = 240.
    std::vector<int> by_offset = no_overrides();
    by_offset[size_t(FTRole::ExternalBridge)] = -30;
    FTResult by_offset_result = feature_temperature_schedule(segments, profile, 270, 270, by_offset);
    REQUIRE(by_offset_result.transitions.size() == by_absolute.transitions.size());
    for (size_t i = 0; i < by_absolute.transitions.size(); ++ i) {
        REQUIRE(by_offset_result.transitions[i].target == by_absolute.transitions[i].target);
        REQUIRE(by_offset_result.transitions[i].time == by_absolute.transitions[i].time);
    }
}

TEST_CASE("Adjacent base group after an applied override recovers from the earliest legal point", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::ExternalBridge)] = -15;

    // Bridge ends at 90, next base group starts at 100: recovery is inserted
    // at max(100 - 9.5, 90) = 90.5 s.
    std::vector<FTSegment> segments = {
        seg(FTRole::InternalPerimeter,   0.f, 60.f),
        seg(FTRole::ExternalBridge,     60.f, 30.f),
        seg(FTRole::InternalPerimeter, 100.f, 60.f),
    };

    FTResult result = feature_temperature_schedule(segments, profile, 270, 270, overrides);

    REQUIRE(result.transitions.size() == 2);
    REQUIRE(result.transitions[1].target == 270);
    REQUIRE(result.transitions[1].time == 90.5f);
}

TEST_CASE("A trailing cold override is rejected: the buffer may not end below the invariant", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::ExternalBridge)] = -15;

    // The bridge is the last group of the buffer. A boundary tail command
    // cannot recover before the next buffer's (unknown) extrusion begins,
    // so the cold override is rejected (fail closed) and the buffer stays
    // at the normal temperature.
    std::vector<FTSegment> segments = {
        seg(FTRole::InternalPerimeter,  0.f, 60.f),
        seg(FTRole::ExternalBridge,    60.f, 30.f),
    };

    FTResult result = feature_temperature_schedule(segments, profile, 270, 270, overrides);

    // After the rejection the bridge merges with the surrounding base-
    // temperature groups into one group at the normal temperature.
    REQUIRE(result.transitions.empty());
    REQUIRE(result.final_target == 270);
    REQUIRE(result.boundary_temp == 270.f);
    bool rejected_reason = false;
    for (const FTDecision &d : result.decisions)
        if (d.reason.find("fail closed") != std::string::npos)
            rejected_reason = true;
    REQUIRE(rejected_reason);
}

TEST_CASE("A trailing heat above the deviation budget is skipped (no guaranteed recovery)", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::ExternalBridge)] = 30; // 300, absolute: +30 over base

    std::vector<FTSegment> segments = {
        seg(FTRole::InternalPerimeter,  0.f, 60.f),
        seg(FTRole::ExternalBridge,    60.f, 30.f),
    };

    FTResult result = feature_temperature_schedule(segments, profile, 270, 270, overrides);

    // The model would end 30 C above the normal temperature with no
    // guaranteed return -> fail closed.
    REQUIRE(result.decisions[1].action == FTAction::Skipped);
    REQUIRE(result.transitions.empty());
    REQUIRE(result.final_target == 270);
}

TEST_CASE("A trailing override within the max deviation of base is still rejected by the boundary invariant", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    std::vector<int> overrides = no_overrides();

    // -4 °C is below the 5 °C minimum change magnitude -> skipped for that
    // reason; -5 °C is exactly at the magnitude limit and within the 5 °C
    // deviation budget -> applied as a single transition.
    overrides[size_t(FTRole::ExternalBridge)] = -4;
    std::vector<FTSegment> segments = {
        seg(FTRole::InternalPerimeter,  0.f, 60.f),
        seg(FTRole::ExternalBridge,    60.f, 30.f),
    };
    FTResult result = feature_temperature_schedule(segments, profile, 270, 270, overrides);
    REQUIRE(result.transitions.empty());

    // -5 °C is exactly at the magnitude limit, but the buffer would end at
    // 265 C: 5 C below the normal temperature, outside the 3 C transition
    // tolerance -> the boundary fail-closed invariant rejects the override.
    overrides[size_t(FTRole::ExternalBridge)] = -5;
    FTResult result2 = feature_temperature_schedule(segments, profile, 270, 270, overrides);
    REQUIRE(result2.transitions.empty());
    REQUIRE(result2.final_target == 270);
    REQUIRE(result2.boundary_temp == 270.f);
}

TEST_CASE("Zero base temperature disables scheduling entirely", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::ExternalBridge)] = -15;

    FTResult result = feature_temperature_schedule(bridge_sandwich(), profile, 0, 0, overrides);
    REQUIRE(result.transitions.empty());
    REQUIRE(result.decisions.empty());
}

TEST_CASE("Consecutive groups with the same target behave as one feature group", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::ExternalBridge)] = -15;

    // Two bridge groups separated by a 2 s base group (below the minimum
    // feature duration, so it keeps running at the current temp): the bridges
    // behave as one 30 s cold feature with one down- and one recovery
    // transition.
    std::vector<FTSegment> segments = {
        seg(FTRole::InternalPerimeter,   0.f, 60.f),
        seg(FTRole::ExternalBridge,     60.f, 15.f),
        seg(FTRole::InternalPerimeter,  75.f,  2.f),
        seg(FTRole::ExternalBridge,     77.f, 15.f),
        seg(FTRole::InternalPerimeter,  92.f, 60.f),
    };

    FTResult result = feature_temperature_schedule(segments, profile, 270, 270, overrides);

    // First bridge: t_needed 17 <= 15 s duration? No - each bridge group is
    // only 15 s, but the merged cold span (60..92 minus the 2 s base group)
    // is 30 s. The transition serves the merged group.
    REQUIRE(result.transitions.size() == 2);
    REQUIRE(result.transitions[0].target == 255);
    REQUIRE(result.transitions[1].target == 270);
}

// ---------------------------------------------------------------------------
// Phase 1 custom G-code eligibility policy (FeatureTemperaturePolicy.hpp):
// fail closed, deny by default, one shared check for every emission path.
// ---------------------------------------------------------------------------

TEST_CASE("Custom G-code policy: comments, blank and whitelisted lines are safe", "[FeatureTemperaturePolicy]")
{
    using namespace Slic3r::FeatureTemperaturePolicy;
    REQUIRE(first_unsafe_custom_gcode_line("").empty());
    REQUIRE(first_unsafe_custom_gcode_line("\n\n   \n\t\r\n").empty());
    REQUIRE(first_unsafe_custom_gcode_line("; a plain comment\n  ; indented comment").empty());
    // Whitelisted commands with no heater side effects.
    REQUIRE(first_unsafe_custom_gcode_line("M106 S255\nM107\nM117 hello\nM400\nG4 P500\nM84").empty());
    // Case-insensitive command word.
    REQUIRE(first_unsafe_custom_gcode_line("m106 s255").empty());
    // Lowercase M104 is still an unaccounted heater command.
    REQUIRE(first_unsafe_custom_gcode_line("m104 s170") == "m104 s170");
}

TEST_CASE("Custom G-code policy: every executable unknown line is denied", "[FeatureTemperaturePolicy]")
{
    using namespace Slic3r::FeatureTemperaturePolicy;
    // The red repro class: opaque firmware macros in any hook.
    REQUIRE(first_unsafe_custom_gcode_line("MY_HEAT") == "MY_HEAT");
    REQUIRE(first_unsafe_custom_gcode_line("  \tMY_HEAT T0\t  ") == "MY_HEAT T0");
    // Literal heater commands are user instructions the model cannot own.
    REQUIRE(first_unsafe_custom_gcode_line("M104 S180") == "M104 S180");
    REQUIRE(first_unsafe_custom_gcode_line("M109 S200") == "M109 S200");
    //SET_HEATER_TEMPERATURE (Klipper), M141 (chamber), M155 override.
    REQUIRE(first_unsafe_custom_gcode_line("SET_HEATER_TEMPERATURE HEATER=extruder TARGET=180") == "SET_HEATER_TEMPERATURE HEATER=extruder TARGET=180");
    REQUIRE(first_unsafe_custom_gcode_line("M141 S30") == "M141 S30");
    // Indented / trailing-whitespace variants still denied.
    REQUIRE(first_unsafe_custom_gcode_line("   M104 S180   ") == "M104 S180");
    // Comment-after-command does not rescue the line: the command word is
    // what reaches the firmware.
    REQUIRE(first_unsafe_custom_gcode_line("MY_HEAT ; documented as harmless") == "MY_HEAT ; documented as harmless");
}

TEST_CASE("Custom G-code policy: first offender wins and lines are scanned individually", "[FeatureTemperaturePolicy]")
{
    using namespace Slic3r::FeatureTemperaturePolicy;
    std::string offender;
    REQUIRE(custom_gcode_line_is_safe("; comment", &offender));
    REQUIRE(offender.empty());
    REQUIRE(! custom_gcode_line_is_safe("MY_HEAT", &offender));
    REQUIRE(offender == "MY_HEAT");
    // Mixed text: safe lines before and after, offender in the middle.
    REQUIRE(first_unsafe_custom_gcode_line("M400\nMY_HEAT\nM400") == "MY_HEAT");
}

TEST_CASE("Signed relative overrides resolve + and - offsets from two normal temperatures", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    bool clamped = false;

    // Relative mode: + and - offsets resolve from the normal temperature.
    REQUIRE(ft_resolve_target( 15, true, 270, profile, clamped) == 285);
    REQUIRE(ft_resolve_target(-15, true, 270, profile, clamped) == 255);
    REQUIRE(ft_resolve_target( 15, true, 250, profile, clamped) == 265);
    REQUIRE(ft_resolve_target(-15, true, 250, profile, clamped) == 235);
    REQUIRE(! clamped);
    // 0 inherits in both modes.
    REQUIRE(ft_resolve_target(  0, true, 270, profile, clamped) == 270);
    // Relative values are still clamped to the printer limits.
    REQUIRE(ft_resolve_target( 50, true, 270, profile, clamped) == 300);
    REQUIRE(clamped);

    // Legacy semantics are unchanged when the flag is false: positive is an
    // absolute temperature, negative an offset. (A nonsense absolute like 15
    // is still pulled into the printer clamp range, 250 - 30 = 220.)
    REQUIRE(ft_resolve_target(255, false, 270, profile, clamped) == 255);
    REQUIRE(ft_resolve_target(-15, false, 270, profile, clamped) == 255);
    REQUIRE(ft_resolve_target( 15, false, 250, profile, clamped) == 220);
}

TEST_CASE("Relative overrides schedule end-to-end from two normal temperatures", "[FeatureTemperature]")
{
    FTProfile profile = test_profile();
    std::vector<int> overrides = no_overrides();
    overrides[size_t(FTRole::ExternalBridge)] = 15;
    // All roles interpreted as signed relative offsets.
    std::vector<char> relative(size_t(FTRole::Count), 1);

    // Same 40 s bridge sandwich as the absolute/offset contract test: the
    // 15 °C change needs t_needed = 15/1 + 3 - 1 = 17 s < 30 s duration.
    std::vector<FTSegment> segments = bridge_sandwich();

    // 270 °C normal temperature: +15 offset resolves to 285 °C.
    FTResult hot = feature_temperature_schedule(segments, profile, 270, 270, overrides, relative);
    REQUIRE(hot.transitions.size() == 2);
    REQUIRE(hot.transitions[0].target == 285);
    REQUIRE(hot.transitions[1].target == 270);

    // 250 °C normal temperature: the same +15 offset resolves to 265 °C.
    FTResult warm = feature_temperature_schedule(segments, profile, 250, 250, overrides, relative);
    REQUIRE(warm.transitions.size() == 2);
    REQUIRE(warm.transitions[0].target == 265);
    REQUIRE(warm.transitions[1].target == 250);

    // A negative relative offset matches the legacy offset result exactly.
    overrides[size_t(FTRole::ExternalBridge)] = -15;
    FTResult cold_rel  = feature_temperature_schedule(segments, profile, 270, 270, overrides, relative);
    std::vector<char> no_rel;
    FTResult cold_leg  = feature_temperature_schedule(segments, profile, 270, 270, overrides, no_rel);
    REQUIRE(cold_rel.transitions.size() == cold_leg.transitions.size());
    for (size_t i = 0; i < cold_leg.transitions.size(); ++ i) {
        REQUIRE(cold_rel.transitions[i].target == cold_leg.transitions[i].target);
        REQUIRE(cold_rel.transitions[i].time == cold_leg.transitions[i].time);
    }
}

TEST_CASE("Start-script policy: inert commands and an exact final heater state are safe", "[FeatureTemperaturePolicy]")
{
    using namespace Slic3r::FeatureTemperaturePolicy;
    // The controlled experiment profile: motion/setup + heater commands that
    // establish exactly the assumed first-layer state (200 °C, bed 0).
    REQUIRE(first_unsafe_start_gcode_line("G28\nG90\nM83\nM104 S200\nM109 S200\nG92 E0", 200, 0).empty());
    // Assumed state taken from the normal temperature (first layer 0).
    REQUIRE(first_unsafe_start_gcode_line("M104 S200\nM109 S200", 200, 0).empty());
    // Deferred heater ramp that ends at the assumed state is eligible.
    REQUIRE(first_unsafe_start_gcode_line("M104 S150\nG28\nM109 S200", 200, 0).empty());
    // M109 R (set-and-wait) parameter is honoured.
    REQUIRE(first_unsafe_start_gcode_line("M109 R200", 200, 0).empty());
    // Matching bed commands are eligible.
    REQUIRE(first_unsafe_start_gcode_line("M140 S60\nM190 R60\nM104 S200\nM109 S200", 200, 60).empty());
    // Comments and blank lines never offend.
    REQUIRE(first_unsafe_start_gcode_line("; soak comment\n\nM104 S200 ; trailing comment", 200, 0).empty());
}

TEST_CASE("Start-script policy: persistent effects that the model cannot own deny the script", "[FeatureTemperaturePolicy]")
{
    using namespace Slic3r::FeatureTemperaturePolicy;
    // Resetting the temperature alone is insufficient: a persistent fan,
    // speed or flow override denies even with a matching final M109.
    REQUIRE(first_unsafe_start_gcode_line("M106 S255\nM104 S200\nM109 S200", 200, 0) == "M106 S255");
    REQUIRE(first_unsafe_start_gcode_line("M107\nM109 S200", 200, 0) == "M107");
    REQUIRE(first_unsafe_start_gcode_line("G28\nM220 S80\nM109 S200", 200, 0) == "M220 S80");
    REQUIRE(first_unsafe_start_gcode_line("G28\nM221 S120\nM109 S200", 200, 0) == "M221 S120");
    // Opaque macro: deferred heater effects cannot be ruled out.
    REQUIRE(first_unsafe_start_gcode_line("MY_HEATUP\nM104 S200\nM109 S200", 200, 0) == "MY_HEATUP");
    // Final heater state mismatch: an M104 that resets to an arbitrary value.
    REQUIRE(first_unsafe_start_gcode_line("M104 S180\nM109 S180", 200, 0) == "M109 S180");
    // M104 S0 (heater off) leaves the model's assumed state unestablished.
    REQUIRE(first_unsafe_start_gcode_line("M104 S0\nG28", 200, 0) == "M104 S0");
    // Bed mismatch and bed command with no configured bed temperature.
    REQUIRE(first_unsafe_start_gcode_line("M140 S60\nM190 R80\nM109 S200", 200, 60) == "M190 R80");
    REQUIRE(first_unsafe_start_gcode_line("M140 S60\nM109 S200", 200, 0) == "M140 S60");
    // Unverifiable (non-literal or absent) heater parameter.
    REQUIRE(first_unsafe_start_gcode_line("M104 S[first_layer_temperature]", 200, 0) == "M104 S[first_layer_temperature]");
    REQUIRE(first_unsafe_start_gcode_line("M104", 200, 0) == "M104");
    // Tool selects and other unwhitelisted commands deny.
    REQUIRE(first_unsafe_start_gcode_line("T0\nM109 S200", 200, 0) == "T0");
    REQUIRE(first_unsafe_start_gcode_line("M900 K0.05\nM109 S200", 200, 0) == "M900 K0.05");
}
