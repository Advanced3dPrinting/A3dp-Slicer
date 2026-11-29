///|/ Copyright (c) Advanced3dPrinting LLC 2026
///|/ Experimental predictive feature-specific temperature control (Phase 1).
///|/
///|/ Pure thermal scheduling logic for feature-specific nozzle temperatures.
///|/ Deliberately free of libslic3r/G-code/boost dependencies so it can be
///|/ unit-tested standalone; the G-code integration lives in CoolingBuffer.
///|/
///|/ Thermal policy (Phase 1, first-order constant-rate model):
///|/  - A cooling transition for a feature group is inserted at
///|/      max(group_start - t_needed, prev_group_end - max_deviation/cooling_rate)
///|/    i.e. the scheduler may pre-condition the preceding feature by at most
///|/    max_deviation (°C) below its own target.
///|/  - A heating (recovery) transition is inserted at
///|/      max(group_start - t_needed, prev_group_end)
///|/    recovery never re-heats inside a colder feature; it may complete
///|/    during the following feature (documented transient, no waits added).
///|/    When the buffer leaves no lookahead room, a recovery starts at the
///|/    buffer start instead of being skipped (heating is always safe).
///|/  - A transition that cannot be placed before the feature starts is
///|/    inserted at the buffer start when the group is the first of the
///|/    buffer (no extrusion precedes the command, so nothing warmer is cut
///|/    into); a later group without room is skipped (fail closed).
///|/  - t_needed = |target - active| / rate + response_time - dispatch_lead.
///|/  - Low-temperature flow cap (fail closed): extrusion above the cap must
///|/    never run below the normal extrusion temperature. A group that
///|/    resolves below the normal temperature while over the cap is upgraded
///|/    to it, and a cooling below the normal temperature is only applied if
///|/    a recovery to the normal temperature can complete (within the
///|/    transition tolerance) before the next over-cap group begins. The
///|/    recovery into an over-cap group is mandatory: it is never skipped and
///|/    never delayed behind the last cold feature.
///|/  - Boundary fail-closed invariant (cross-buffer safety): a buffer may
///|/    never end with the modeled nozzle temperature below the normal
///|/    extrusion temperature minus the transition tolerance. The next
///|/    buffer's extrusion plan is unknown when a buffer is scheduled (its
///|/    first extrusion may be high-flow and start immediately), so a
///|/    below-tolerance end state cannot be recovered at the boundary: the
///|/    recovery must complete inside the buffer that went cold. A cooling
///|/    decision that leaves the modeled boundary temperature below the
///|/    invariant is rejected (fail closed, the affected groups run at the
///|/    normal temperature) and the schedule is recomputed. The rejection is
///|/    reported in the affected decision's reason. The only accepted
///|/    exception is a cold state carried in from outside the scheduled
///|/    scope (e.g. a first-layer temperature below the normal temperature):
///|/    the scheduler recovers as early as the buffer allows, and the
///|/    residual exposure equals the stock first-layer transition behavior.
///|/  - The modeled boundary temperature is reported in FTResult::
///|/    boundary_temp (first-order replay of the emitted transitions; the
///|/    rates are user-estimated inputs, so this is a modeled bound, not a
///|/    measurement).
///|/  - A group is skipped (keeps the active temperature) when its duration is
///|/    below the minimum useful duration, when t_needed exceeds its duration
///|/    (target unreachable within the feature), when |delta| is below the
///|/    minimum change magnitude, when the insertion point has no room in the
///|/    buffer, when transitions would be spaced closer than the minimum
///|/    interval, on tool changes, with an active dynamic overhang fan, or
///|/    when a trailing heat exceeds max_deviation of the base temperature
///|/    (a trailing cold override is covered by the unconditional tail
///|/    recovery).
#ifndef slic3r_FeatureTemperature_hpp_
#define slic3r_FeatureTemperature_hpp_

#include <cstdint>
#include <string>
#include <vector>

namespace Slic3r {

// Roles supported by the feature-temperature overrides. Indices are used as
// the override table index; the mapping from GCodeExtrusionRole lives on the
// G-code side (CoolingBuffer).
enum class FTRole : uint8_t {
    ExternalPerimeter = 0,
    InternalPerimeter,
    SparseInfill,
    SolidInfill,
    TopSolidInfill,
    ExternalBridge,
    InternalBridge,
    Overhang,
    SupportStructure,
    SupportInterface,
    GapFill,
    // Pseudo-role for the "first extrusion layer above supports" layer
    // context override. It is a layer context, not an extrusion role: the
    // target is applied to the base-temperature object groups of the first
    // layer above a supported region (CoolingBuffer resolves the spatial
    // scope: only extrusion of the object whose XY footprint overlaps the
    // support material printed below it qualifies), and only when the buffer
    // can still recover to the normal temperature before its end (boundary
    // fail-closed invariant).
    LayerContextAboveSupports,
    Count
};

// Printer/extruder thermal response profile (spec §6), filament-independent.
struct FTProfile
{
    float heating_rate             = 2.0f;  // °C/s
    float cooling_rate             = 1.0f;  // °C/s, passive
    float response_time            = 3.0f;  // s, heater lag margin
    float transition_tolerance     = 3.0f;  // °C, scheduling tolerance
    float min_change_magnitude     = 5.0f;  // °C, smaller changes are skipped
    float min_feature_duration     = 5.0f;  // s, shorter features keep base temp
    float min_time_between_changes = 10.0f; // s between M104 insertions
    float max_deviation            = 5.0f;  // °C allowed transient deviation of adjacent normal extrusion
    float max_offset_from_normal   = 30.0f; // °C clamp vs the normal extrusion temperature
    float target_min               = 0.0f;  // °C printer floor, 0 = unset
    float target_max               = 0.0f;  // °C printer ceiling, 0 = unset
    float dispatch_lead            = 1.0f;  // s, firmware executes ahead of the file position
    float max_flow                 = 0.0f;  // mm³/s cap at reduced temperature, 0 = no cap
};

// One extrusion feature span on the buffer timeline (post-slowdown times).
struct FTSegment
{
    FTRole role        = FTRole::Count; // Count = unmapped role (no override)
    float  start_time  = 0.f;           // s, buffer-relative
    float  duration    = 0.f;           // s
    float  flow_mm3s   = 0.f;           // estimated volumetric extrusion rate
    bool   toolchange  = false;         // a tool change happens inside this segment
    bool   dynamic_fan = false;         // dynamic overhang fan override active
    // "First layer above supports" layer context target resolved by the
    // caller for THIS segment (spatial scope), 0 = none. Applied by the
    // scheduler to base-temperature groups containing this segment.
    int    context_target = 0;
};

enum class FTAction : uint8_t { Applied, Skipped, Clamped };

struct FTDecision
{
    FTRole      role = FTRole::Count;
    size_t      first_segment = 0;  // segment range covered by this group
    size_t      last_segment  = 0;  // (inclusive)
    float       start_time = 0.f;
    float       duration   = 0.f;
    int         target     = 0;   // resolved target (base when skipped)
    FTAction    action     = FTAction::Skipped;
    std::string reason;          // diagnostic for the G-code comment / log
};

struct FTTransition
{
    float time;     // s, buffer-relative insertion point of the M104
    int   target;   // °C
};

struct FTResult
{
    std::vector<FTTransition> transitions;
    std::vector<FTDecision>   decisions;   // one per final feature group
    int                       final_target = 0; // active target at buffer end
    // Modeled nozzle temperature at the end of the buffer's extrusion,
    // first-order replay of the emitted transitions (modeled bound, not a
    // measurement). Boundary fail-closed invariant: >= base_temp minus
    // transition_tolerance, unless the incoming state was already colder.
    float                     boundary_temp = 0.f;
};

// Schedule the M104 transitions for one buffer.
//
// segments        : feature spans in time order, non-overlapping. A segment
//                   may carry a context_target (first-layer-above-supports
//                   layer context resolved by the caller with spatial scope).
// profile         : printer thermal response profile.
// base_temp       : normal extrusion temperature of the tool (°C); 0 disables.
// current_target  : target active at the buffer start (persistent state).
// overrides       : table indexed by FTRole; 0 = inherit. Semantics of a
//                   non-zero value depend on relative_overrides: legacy
//                   (flag false) > 0 = absolute °C, < 0 = offset from
//                   base_temp; relative (flag true) the value is a signed
//                   offset from base_temp (+ hotter, - colder).
// relative_overrides : optional table indexed by FTRole (may be empty);
//                   non-zero selects the signed-offset interpretation for
//                   that role (config option feature_temperature_relative).
FTResult feature_temperature_schedule(
    const std::vector<FTSegment> &segments,
    const FTProfile              &profile,
    int                           base_temp,
    int                           current_target,
    const std::vector<int>       &overrides,
    const std::vector<char>      &relative_overrides = std::vector<char>());

// Resolve an override value against the base temperature and clamp it to the
// profile limits. relative = false: 0 = inherit, > 0 absolute °C, < 0 offset
// from base_temp. relative = true: the value is a signed offset from
// base_temp (0 still inherits). Returns the resolved target and sets
// clamped when the value was limited.
int ft_resolve_target(int override_value, bool relative, int base_temp, const FTProfile &profile, bool &clamped);

} // namespace Slic3r

#endif // slic3r_FeatureTemperature_hpp_
