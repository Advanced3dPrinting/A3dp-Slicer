///|/ Copyright (c) Advanced3dPrinting LLC 2026
///|/ Experimental predictive feature-specific temperature control (Phase 1).
///|/ See FeatureTemperature.hpp for the thermal policy documentation.
#include "FeatureTemperature.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace Slic3r {

int ft_resolve_target(int override_value, bool relative, int base_temp, const FTProfile &profile, bool &clamped)
{
    clamped = false;
    int target = base_temp;
    if (override_value > 0) {
        // Relative mode: a positive value is a signed offset above the normal
        // temperature (the Phase 1 sign contract). Legacy mode: a positive
        // value is an absolute target.
        target = relative ? base_temp + override_value : override_value;
    } else if (override_value < 0)
        target = base_temp + override_value;

    const int raw = target;

    // Clamp to the configured maximum offset from the normal extrusion
    // temperature (blast-radius guard for unconfigured printers).
    if (profile.max_offset_from_normal > 0.f) {
        const int limit = int(profile.max_offset_from_normal + 0.5f);
        target = std::max(base_temp - limit, std::min(base_temp + limit, target));
    }
    // Printer-specific hard limits (heater range), when configured.
    if (profile.target_min > 0.f)
        target = std::max(int(profile.target_min + 0.5f), target);
    if (profile.target_max > 0.f)
        target = std::min(int(profile.target_max + 0.5f), target);
    // Global sanity bounds. Firmware min/max temp protections stay in charge;
    // never emit a nonsensical target.
    target = std::max(1, std::min(600, target));

    clamped = (target != raw);
    return target;
}

namespace {

constexpr float FT_EPSILON = 1e-4f;

struct FTGroup
{
    size_t  first_segment = 0;
    size_t  last_segment  = 0; // inclusive
    FTRole  role          = FTRole::Count;
    float   start   = 0.f;
    float   end     = 0.f;
    int     target  = 0;
    bool    clamped      = false; // target was limited by the profile clamps
    bool    from_context = false; // target comes from the layer context
    bool    toolchange  = false;
    bool    dynamic_fan = false;
    float   max_flow    = 0.f;
};

std::vector<FTGroup> build_groups(const std::vector<FTSegment> &segments, const FTProfile &profile,
    int base_temp, const std::vector<int> &overrides, const std::vector<char> &relative_overrides,
    const std::vector<char> &vetoed)
{
    // Resolve the target of one segment. A vetoed segment (fail-closed
    // rejection of a below-normal target that would leave the buffer cold at
    // the boundary) always resolves to the normal temperature, ignoring both
    // the role override and the layer context.
    auto resolved = [&](size_t i, const FTSegment &seg, bool &clamped, bool &from_context) {
        clamped = false;
        from_context = false;
        if (seg.role >= FTRole::Count)
            return base_temp;
        if (vetoed[i])
            return base_temp;
        const int ov = overrides[size_t(seg.role)];
        if (ov == 0) {
            // Inherit; the layer context (first layer above supports, spatial
            // scope resolved by the caller) applies to base-temperature
            // groups of this buffer.
            if (seg.context_target != 0) {
                from_context = true;
                return seg.context_target;
            }
            return base_temp;
        }
        const bool relative = size_t(seg.role) < relative_overrides.size() && relative_overrides[size_t(seg.role)] != 0;
        return ft_resolve_target(ov, relative, base_temp, profile, clamped);
    };

    std::vector<FTGroup> groups;
    for (size_t i = 0; i < segments.size(); ++ i) {
        const FTSegment &seg = segments[i];
        bool clamped = false, from_context = false;
        const int target = resolved(i, seg, clamped, from_context);
        if (! groups.empty() && groups.back().target == target) {
            FTGroup &g = groups.back();
            g.last_segment = i;
            g.end          = seg.start_time + seg.duration;
            g.toolchange  |= seg.toolchange;
            g.dynamic_fan |= seg.dynamic_fan;
            g.max_flow     = std::max(g.max_flow, seg.flow_mm3s);
            g.clamped     |= clamped;
            g.from_context |= from_context;
        } else {
            FTGroup g;
            g.first_segment = i;
            g.last_segment  = i;
            g.role          = seg.role;
            g.start         = seg.start_time;
            g.end           = seg.start_time + seg.duration;
            g.target        = target;
            g.clamped       = clamped;
            g.from_context  = from_context;
            g.toolchange    = seg.toolchange;
            g.dynamic_fan   = seg.dynamic_fan;
            g.max_flow      = seg.flow_mm3s;
            groups.emplace_back(std::move(g));
        }
    }

    // Consolidation (spec §4): a group shorter than the minimum useful
    // duration that sits between two groups sharing the same target is
    // absorbed into that target, so rapid alternation around short segments
    // does not produce rapid temperature changes.
    if (profile.min_feature_duration > 0.f && groups.size() >= 3) {
        bool absorbed = true;
        while (absorbed) {
            absorbed = false;
            for (size_t i = 1; i + 1 < groups.size(); ++ i) {
                FTGroup &prev = groups[i - 1];
                FTGroup &cur  = groups[i];
                FTGroup &next = groups[i + 1];
                if ((cur.end - cur.start) < profile.min_feature_duration &&
                    prev.target == next.target && prev.target != cur.target) {
                    // Extend the previous group over the absorbed one.
                    prev.last_segment = next.last_segment;
                    prev.end          = next.end;
                    prev.toolchange  |= cur.toolchange | next.toolchange;
                    prev.dynamic_fan |= cur.dynamic_fan | next.dynamic_fan;
                    prev.max_flow     = std::max(prev.max_flow, std::max(cur.max_flow, next.max_flow));
                    prev.clamped     |= cur.clamped | next.clamped;
                    prev.from_context |= cur.from_context | next.from_context;
                    groups.erase(groups.begin() + i, groups.begin() + i + 2);
                    absorbed = true;
                    break;
                }
            }
        }
    }
    return groups;
}

// First-order thermal model: move the modeled temperature toward the active
// target for dt seconds at the heating / passive cooling rate.
float ft_advance_temp(float temp, float target, float dt, const FTProfile &profile)
{
    if (dt <= 0.f || temp == target)
        return temp;
    if (target > temp)
        return std::min(target, temp + profile.heating_rate * dt);
    return std::max(target, temp - profile.cooling_rate * dt);
}

// Modeled nozzle temperature at time t (buffer-relative), replaying the
// emitted transitions. This is the modeled bound used by the cross-buffer
// fail-closed invariant - the rates are user-estimated inputs, not
// measurements.
float ft_modeled_temp(const std::vector<FTTransition> &transitions, float t, int start_temp,
    const FTProfile &profile)
{
    if (t <= 0.f)
        return float(start_temp);
    // Transitions are appended in group order; replay in time order.
    std::vector<FTTransition> sorted(transitions);
    std::sort(sorted.begin(), sorted.end(),
        [](const FTTransition &a, const FTTransition &b) { return a.time < b.time; });
    float temp          = float(start_temp);
    float t_prev        = 0.f;
    float active_target = float(start_temp);
    for (const FTTransition &tr : sorted) {
        if (tr.time >= t)
            break;
        temp          = ft_advance_temp(temp, active_target, tr.time - t_prev, profile);
        active_target = float(tr.target);
        t_prev        = tr.time;
    }
    return ft_advance_temp(temp, active_target, t - t_prev, profile);
}

// One scheduling pass over the buffer. vetoed[i] forces segment i to the
// normal temperature (fail-closed rejection of a below-normal target).
FTResult schedule_pass(const std::vector<FTSegment> &segments, const FTProfile &profile,
    int base_temp, int current_target, const std::vector<int> &overrides,
    const std::vector<char> &relative_overrides, const std::vector<char> &vetoed)
{
    FTResult result;
    result.final_target = current_target;

    const std::vector<FTGroup> groups = build_groups(segments, profile, base_temp, overrides, relative_overrides, vetoed);

    int active = current_target > 0 ? current_target : base_temp;

    // Low-temperature flow cap, per group (fail closed). A group over the
    // cap must never run below the normal extrusion temperature.
    std::vector<char> over_cap(groups.size(), 0);
    if (profile.max_flow > 0.f) {
        for (size_t gi = 0; gi < groups.size(); ++ gi)
            over_cap[gi] = groups[gi].max_flow > profile.max_flow;
    }

    float last_insert = -1.f;
    bool  have_insert = false;

    for (size_t gi = 0; gi < groups.size(); ++ gi) {
        const FTGroup &g = groups[gi];
        const float duration = g.end - g.start;

        FTDecision decision;
        decision.role          = g.role;
        decision.first_segment = g.first_segment;
        decision.last_segment  = g.last_segment;
        decision.start_time    = g.start;
        decision.duration      = duration;
        decision.target        = g.target;

        auto skip = [&](const char *reason) {
            decision.action = FTAction::Skipped;
            decision.reason = reason;
            decision.target = active; // the feature runs at the active temperature
            result.decisions.emplace_back(std::move(decision));
        };

        // Flow-cap invariant (fail closed): a group that resolves below the
        // normal extrusion temperature while extruding above the cap is
        // upgraded to the normal temperature.
        const bool over_cap_g = over_cap[gi] != 0;
        int  target = g.target;
        if (over_cap_g && target < base_temp)
            target = base_temp;
        // A recovery into high-flow extrusion is mandatory: it is never
        // skipped and never delayed behind the last cold feature.
        const bool mandatory_recovery = over_cap_g && active < base_temp;

        if (g.toolchange) {
            skip("tool change inside feature");
            continue;
        }
        if (g.dynamic_fan && ! mandatory_recovery) {
            skip("dynamic overhang fan override active");
            continue;
        }

        decision.target = target;
        if (target == active) {
            decision.action = FTAction::Applied;
            decision.reason = "already at target";
            if (g.from_context)
                decision.reason += "; first-layer-above-supports context (spatial match)";
            if (target != g.target)
                decision.reason += "; below-normal override upgraded to the normal temperature for high-flow extrusion";
            result.decisions.emplace_back(std::move(decision));
            continue;
        }
        if (! mandatory_recovery && duration < profile.min_feature_duration) {
            skip("feature below the minimum useful duration");
            continue;
        }

        const int  delta   = target - active;
        const bool heating = delta > 0;
        const float rate   = heating ? profile.heating_rate : profile.cooling_rate;
        if (rate <= 0.f) {
            skip("invalid thermal profile rate");
            continue;
        }
        if (! mandatory_recovery && std::abs(delta) < int(profile.min_change_magnitude + 0.5f)) {
            skip("change below the minimum magnitude");
            continue;
        }
        // Target unreachable within the feature itself -> not a useful
        // transition (skip instead of introducing a deviation for nothing).
        const float t_needed = std::max(0.f, float(std::abs(delta)) / rate + profile.response_time - profile.dispatch_lead);
        if (! mandatory_recovery && t_needed > duration) {
            skip("feature too short for the temperature transition");
            continue;
        }

        // Fail-closed recovery admission for a cooling below the normal
        // extrusion temperature: the printer must be able to return to the
        // normal temperature (within the transition tolerance) before the
        // next over-cap extrusion group begins. Heating may not start inside
        // a colder feature, so the recovery can start at the earliest at the
        // end of the last below-normal group before that over-cap group.
        if (! heating && target < base_temp) {
            size_t k = groups.size();
            for (size_t j = gi + 1; j < groups.size(); ++ j)
                if (over_cap[j]) {
                    k = j;
                    break;
                }
            if (k < groups.size()) {
                size_t last_cold = gi;
                int    t_min     = g.target;
                for (size_t j = gi; j < k; ++ j)
                    if (groups[j].target < base_temp) {
                        last_cold = j;
                        t_min     = std::min(t_min, groups[j].target);
                    }
                const float t_rec    = std::max(0.f, float(base_temp - t_min) / profile.heating_rate +
                    profile.response_time - profile.dispatch_lead);
                const float tol_time = profile.transition_tolerance / profile.heating_rate;
                if (groups[k].start - groups[last_cold].end < t_rec - tol_time) {
                    skip("recovery to the normal temperature cannot complete before the next high-flow extrusion");
                    continue;
                }
            }
        }

        // Insertion point. Cooling may pre-condition the preceding feature by
        // at most max_deviation below its own target; heating never starts
        // inside a colder feature.
        float insert;
        if (mandatory_recovery) {
            // Recovery before high-flow extrusion: insert as early as the
            // last below-normal feature allows, so the transition completes
            // (within the transition tolerance) at the group start.
            float earliest = 0.f;
            for (size_t j = 0; j < gi; ++ j)
                if (groups[j].target < base_temp && ! over_cap[j])
                    earliest = groups[j].end;
            insert = std::max(std::max(g.start - t_needed, earliest), 0.f);
        } else {
            insert = g.start - t_needed;
            if (gi > 0) {
                const FTGroup &prev = groups[gi - 1];
                if (heating)
                    insert = std::max(insert, prev.end);
                else
                    insert = std::max(insert, prev.end - profile.max_deviation / profile.cooling_rate);
            }
            if (insert < 0.f) {
                if (heating || gi == 0) {
                    // The buffer start is a safe insertion point: no
                    // extrusion of this buffer precedes it, so the command
                    // cannot cut into a warmer feature. Heating is always
                    // safe; a cold first group starts ramping at the buffer
                    // start instead of inside the previous buffer (that
                    // buffer's extrusion is already finished when the
                    // command fires). A cold later group would cut into the
                    // preceding group's extrusion -> fail closed.
                    insert = 0.f;
                } else {
                    skip("insufficient lookahead in this buffer");
                    continue;
                }
            }
            if (! heating && t_needed > 0.f && gi > 0 && insert >= g.start - FT_EPSILON) {
                // The deviation budget left no room to pre-condition: the
                // transition would only fire at the feature start with no
                // benefit -> skip (fail closed on uncertainty).
                skip("no room to pre-condition within the deviation budget");
                continue;
            }
            if (have_insert && insert - last_insert < profile.min_time_between_changes) {
                skip("closer than the minimum time between temperature changes");
                continue;
            }
        }

        // Trailing override. A cold trailing group can no longer leave the
        // buffer cold: the boundary fail-closed invariant (below) rejects
        // any schedule that ends below the normal temperature minus the
        // transition tolerance. Only a trailing HEAT above the deviation
        // budget is rejected here: the model would end above the normal
        // temperature with no guaranteed return.
        if (gi + 1 == groups.size() && target > base_temp &&
            std::abs(target - base_temp) > int(profile.max_deviation + 0.5f)) {
            skip("recovery to the subsequent extrusion temperature cannot be guaranteed");
            continue;
        }

        decision.action = g.clamped ? FTAction::Clamped : FTAction::Applied;
        decision.reason = std::string(heating ? "heating to target" : "cooling to target");
        if (g.from_context)
            decision.reason += "; first-layer-above-supports context (spatial match)";
        if (target != g.target)
            decision.reason += "; below-normal override upgraded to the normal temperature for high-flow extrusion";
        decision.target = target;
        result.decisions.emplace_back(std::move(decision));

        result.transitions.emplace_back(FTTransition{ insert, target });
        last_insert = insert;
        have_insert = true;
        active      = target;
    }

    result.final_target = active;
    return result;
}

} // namespace

FTResult feature_temperature_schedule(
    const std::vector<FTSegment> &segments,
    const FTProfile              &profile,
    int                           base_temp,
    int                           current_target,
    const std::vector<int>       &overrides,
    const std::vector<char>      &relative_overrides)
{
    // Fail closed: without a normal extrusion temperature there is nothing to
    // deviate from and no way to recover.
    if (base_temp <= 0)
        return FTResult{};

    // Boundary fail-closed invariant: the modeled temperature at the end of
    // the buffer's extrusion must be within the transition tolerance of the
    // normal extrusion temperature. The next buffer's extrusion plan is
    // unknown when this buffer is scheduled - its first extrusion may be
    // high-flow and start immediately - so a colder end state cannot be
    // recovered at the boundary. A cooling decision that violates the
    // invariant is vetoed (its segments run at the normal temperature) and
    // the schedule is recomputed, until the invariant holds or no applied
    // below-normal decision is left.
    const float boundary_time = segments.empty() ? 0.f :
        segments.back().start_time + segments.back().duration;
    const int   tol           = int(profile.transition_tolerance + 0.5f);

    std::vector<char> vetoed(segments.size(), 0);
    FTResult result;
    bool any_veto = false;
    // Each iteration vetoes at least one applied below-normal group, so the
    // loop terminates; the cap is a defensive bound only.
    for (int attempt = 0; attempt <= int(segments.size()) + 1; ++ attempt) {
        result = schedule_pass(segments, profile, base_temp, current_target, overrides, relative_overrides, vetoed);
        result.boundary_temp = ft_modeled_temp(result.transitions, boundary_time, current_target, profile);
        if (result.boundary_temp >= float(base_temp - tol))
            break;
        long last_cold = -1;
        for (size_t i = 0; i < result.decisions.size(); ++ i)
            if (result.decisions[i].action != FTAction::Skipped && result.decisions[i].target < base_temp)
                last_cold = long(i);
        if (last_cold < 0)
            // No decision of this buffer created the cold end state: it was
            // carried in from outside the scheduled scope (e.g. a first-layer
            // temperature below the normal temperature). Accepted and
            // documented: the scheduler recovers as early as the buffer
            // allows, the residual exposure equals the stock first-layer
            // transition behavior.
            break;
        for (size_t s = result.decisions[last_cold].first_segment;
             s <= result.decisions[last_cold].last_segment && s < vetoed.size(); ++ s)
            vetoed[s] = 1;
        any_veto = true;
    }

    if (any_veto) {
        // Report the rejections in the affected decisions so the emitted
        // G-code diagnostics show why a configured cold target was not
        // applied.
        std::vector<bool> annotated(result.decisions.size(), false);
        for (size_t s = 0; s < vetoed.size(); ++ s) {
            if (! vetoed[s])
                continue;
            for (size_t di = 0; di < result.decisions.size(); ++ di) {
                if (annotated[di] ||
                    s < result.decisions[di].first_segment || s > result.decisions[di].last_segment)
                    continue;
                result.decisions[di].reason +=
                    "; below-normal target rejected: recovery before the next buffer's extrusion cannot be guaranteed (fail closed)";
                annotated[di] = true;
                break;
            }
        }
    }
    return result;
}

} // namespace Slic3r
