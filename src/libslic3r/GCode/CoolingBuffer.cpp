///|/ Copyright (c) Prusa Research 2017 - 2023 Lukáš Matěna @lukasmatena, Pavel Mikuš @Godrak, Vojtěch Bubník @bubnikv
///|/ Copyright (c) Slic3r 2016 Alessandro Ranellucci @alranel
///|/
///|/ ported from lib/Slic3r/GCode/CoolingBuffer.pm:
///|/ Copyright (c) Prusa Research 2016 - 2017 Vojtěch Bubník @bubnikv
///|/ Copyright (c) Slic3r 2013 - 2016 Alessandro Ranellucci @alranel
///|/ Copyright (c) 2016 Chow Loong Jin @hyperair
///|/
///|/ PrusaSlicer is released under the terms of the AGPLv3 or higher
///|/
#include "libslic3r/GCode.hpp"
#include "CoolingBuffer.hpp"
#include <algorithm>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/algorithm/string/replace.hpp>
#include <boost/log/trivial.hpp>
#include <cassert>
#include <cfloat>
#include <iostream>
#include <unordered_set>

#if 0
    #define DEBUG
    #define _DEBUG
    #undef NDEBUG
#endif


#include <fast_float/fast_float.h>

namespace Slic3r {

CoolingBuffer::CoolingBuffer(GCodeGenerator &gcodegen) : m_config(gcodegen.config()), m_current_extruder(0)
{
    this->reset(gcodegen.writer().get_position());
    m_gcodegen = &gcodegen;
    m_writer   = &gcodegen.writer();

    const std::vector<Extruder> &extruders = gcodegen.writer().extruders();
    m_extruder_ids.reserve(extruders.size());
    for (const Extruder &ex : extruders) {
        m_num_extruders = std::max(uint16_t(ex.id() + 1), m_num_extruders);
        m_extruder_ids.emplace_back(ex.id());
    }
}

void CoolingBuffer::reset(const Vec3d &position)
{
    assert(m_current_pos.size() == 7);
    m_current_pos[AxisIdx::X] = float(position.x());
    m_current_pos[AxisIdx::Y] = float(position.y());
    m_current_pos[AxisIdx::Z] = float(position.z());
    m_current_pos[AxisIdx::E] = 0.f;
    m_current_pos[AxisIdx::F] = float(m_config.travel_speed.value);
    // 5 : i (G2/G3)
    // 6 : j (G2/G3)
    m_current_pos[AxisIdx::I] = 0.f;
    m_current_pos[AxisIdx::J] = 0.f;
    m_fan_speed = -1;
}

struct CoolingLine
{
    enum Type : uint32_t {
        TYPE_NONE               = 0,
        //first 5 bits are for the gcodeextrusiontype (not a flag)

        TYPE_SET_TOOL           = 1 << 7,
        TYPE_EXTRUDE_START      = 1 << 8,
        TYPE_EXTRUDE_END        = 1 << 9,
        TYPE_G0                 = 1 << 10,
        TYPE_G1                 = 1 << 11,
        // if adjustable, that means that the lines after that can have their speed modified. end after a TYPE_EXTRUDE_END
        TYPE_ADJUSTABLE         = 1 << 12,
        // TYPE_ADJUSTABLE_MAYBE = do not adjust this section speed if possible (should be combined with TYPE_ADJUSTABLE)
        TYPE_ADJUSTABLE_MAYBE   = 1 << 13,
        // The line sets a feedrate.
        TYPE_HAS_F              = 1 << 14,
        TYPE_WIPE               = 1 << 15,
        TYPE_G4                 = 1 << 16,
        TYPE_G92                = 1 << 17,
        TYPE_STORE_FOR_WT       = 1 << 18,
        TYPE_RESTORE_AFTER_WT   = 1 << 19,
        // G2 or G3: Arc interpolation
        TYPE_G2G3              = 1 << 20,
        //TYPE_G2                 = 1 << 20, == TYPE_G2G3_CW
        //TYPE_G3                 = 1 << 21, == TYPE_G2G3_CCW
        TYPE_G2_CW              = 1 << 21,
        // Arc interpolation, counter-clockwise.
        TYPE_G3_CCW           = 1 << 22,
        // Arc interpolation, arc defined by IJ (offset of arc center from its start position).
        TYPE_G2G3_IJ            = 1 << 23,
        // Arc interpolation, arc defined by R (arc radius, positive - smaller, negative - larger).
        TYPE_G2G3_R             = 1 << 24,
        // Would be TYPE_ADJUSTABLE, but the block of G-code lines has zero extrusion length, thus the block
        // cannot have its speed adjusted. This should not happen (sic!). (delete the block if no g1)
        TYPE_ADJUSTABLE_EMPTY   = 1 << 25,
        // Custom fan speed (introduced for overhang fan speed)
        TYPE_SET_FAN_SPEED      = 1 << 26,
        TYPE_RESET_FAN_SPEED    = 1 << 27,
        TYPE_SET_MIN_FAN_SPEED      = 1 << 28,
        TYPE_RESET_MIN_FAN_SPEED    = 1 << 29,
        // M104/M109 heater command emitted by the generator (or custom
        // G-code) inside this layer buffer. Used by the feature-temperature
        // scheduler to synchronize its persistent thermal model.
        TYPE_HEATER                 = 1 << 30,
        // Object identity marker (";_FTOBJ_<id>") emitted by the generator
        // when the feature-temperature control is active. Carries the owning
        // print object of the extrusion that follows, for the spatial scope
        // of the first-layer-above-supports context.
        TYPE_FTOBJ                  = 1u << 31,    };
    static inline GCodeExtrusionRole to_extrusion_role(uint32_t type) {
        return GCodeExtrusionRole(uint8_t(type & 0x1F));
    }

    CoolingLine(unsigned int type, size_t  line_start, size_t  line_end) :
        type(type), line_start(line_start), line_end(line_end),
        length(0.f), e_length(0.f), has_move(false), feedrate(0.f), time(0.f), time_max(0.f), slowdown(false) {}
    bool adjustable(bool slowdown_external_perimeters) const {
        return (this->type & TYPE_ADJUSTABLE) && 
               (slowdown_external_perimeters || ((this->type & TYPE_ADJUSTABLE_MAYBE) == 0)) &&
               this->time < this->time_max;
    }

    bool adjustable() const {
        return ((this->type & TYPE_ADJUSTABLE) == TYPE_ADJUSTABLE) && this->time < this->time_max;
    }

    uint32_t  type;
    // Start of this line at the G-code snippet.
    size_t  line_start;
    // End of this line at the G-code snippet.
    size_t  line_end;
    // XY Euclidian length of this segment.
    float   length;
    // Extruder-axis length of this segment (mm of filament), used by the
    // feature-temperature scheduler for volumetric flow estimates.
    float   e_length;
    // XY footprint of this move (min/max over start and end point), used by
    // the feature-temperature scheduler for the spatial scope of the
    // first-layer-above-supports context. Only valid for move lines.
    float   pos_x_min = 0.f, pos_y_min = 0.f, pos_x_max = 0.f, pos_y_max = 0.f;
    // Owning print object id from a ";_FTOBJ_<id>" marker (TYPE_FTOBJ).
    long    ft_object = -1;
    // is this line move at least a coordinate (x, y, z, e, i,j) (iirc, it's everything but F)
    bool    has_move;
    // Current feedrate, possibly adjusted.
    float   feedrate;
    // Current duration of this segment.
    float   time;
    // Maximum duration of this segment.
    float   time_max;
    // Requested fan speed
    int     fan_speed;
    // If marked with the "slowdown" flag, the line has been slowed down.
    bool    slowdown;
    // for TYPE_SET_TOOL
    uint16_t new_tool;
};

// Calculate the required per extruder time stretches.
struct PerExtruderAdjustments 
{
    // Calculate the total elapsed time per this extruder, adjusted for the slowdown.
    float elapsed_time_total() const {
        float time_total = time_support;
        for (const CoolingLine &line : lines)
            time_total += line.time;
        return time_total;
    }
    // Calculate the total elapsed time when slowing down 
    // to the minimum extrusion feed rate defined for the current material.
    float maximum_time_after_slowdown(bool slowdown_external_perimeters) const {
        float time_total = time_support;
        for (const CoolingLine &line : lines)
            if (line.adjustable(slowdown_external_perimeters)) {
                if (line.time_max == FLT_MAX)
                    return FLT_MAX;
                else
                    time_total += line.time_max;
            } else
                time_total += line.time;
        return time_total;
    }
    // Calculate the adjustable part of the total time.
    float adjustable_time(bool slowdown_external_perimeters) const {
        float time_total = 0.f;
        for (const CoolingLine &line : lines)
            if (line.adjustable(slowdown_external_perimeters))
                time_total += line.time;
        return time_total;
    }
    // Calculate the non-adjustable part of the total time.
    float non_adjustable_time(bool slowdown_external_perimeters) const {
        float time_total = time_support;
        for (const CoolingLine &line : lines)
            if (! line.adjustable(slowdown_external_perimeters))
                time_total += line.time;
        return time_total;
    }
    // Slow down the adjustable extrusions to the minimum feedrate allowed for the current extruder material.
    // Used by both proportional and non-proportional slow down.
    float slowdown_to_minimum_feedrate(bool slowdown_external_perimeters) {
        float time_total = time_support;
        for (CoolingLine &line : lines) {
            if (line.adjustable(slowdown_external_perimeters)) {
                assert(line.time_max >= 0.f && line.time_max < FLT_MAX);
                line.slowdown = true;
                line.time     = line.time_max;
                assert(line.time > 0);
                if (line.time > 0.f)
                    line.feedrate = line.length / line.time;
            }
            time_total += line.time;
        }
        return time_total;
    }
    // Slow down each adjustable G-code line proportionally by a factor.
    // Used by the proportional slow down.
    float slow_down_proportional(float factor, bool slowdown_external_perimeters) {
        assert(factor >= 1.f);
        float time_total = time_support;
        for (CoolingLine &line : lines) {
            if (line.adjustable(slowdown_external_perimeters)) {
                line.slowdown = true;
                line.time     = std::min(line.time_max, line.time * factor);
                assert(line.time > 0);
                if (line.time > 0.f)
                    line.feedrate = line.length / line.time;
            }
            time_total += line.time;
        }
        return time_total;
    }

    // Sort the lines, adjustable first, higher feedrate first.
    // Used by non-proportional slow down.
    void sort_lines_by_decreasing_feedrate() {
        std::sort(lines.begin(), lines.end(), [](const CoolingLine &l1, const CoolingLine &l2) {
            bool adj1 = l1.adjustable();
            bool adj2 = l2.adjustable();
            return (adj1 == adj2) ? l1.feedrate > l2.feedrate : adj1;
        });
        for (n_lines_adjustable = 0; 
            n_lines_adjustable < lines.size() && this->lines[n_lines_adjustable].adjustable();
            ++ n_lines_adjustable);
        time_non_adjustable = 0.f;
        for (size_t i = n_lines_adjustable; i < lines.size(); ++ i)
            time_non_adjustable += lines[i].time;
    }

    // Calculate the maximum time stretch when slowing down to min_feedrate.
    // Slowdown to min_feedrate shall be allowed for this extruder's material.
    // Used by non-proportional slow down.
    float time_stretch_when_slowing_down_to_feedrate(float min_feedrate) const {
        float time_stretch = 0.f;
        assert(this->min_print_speed < min_feedrate + EPSILON);
        for (size_t i = 0; i < n_lines_adjustable; ++ i) {
            const CoolingLine &line = lines[i];
            if (line.feedrate > min_feedrate) {
                assert(min_feedrate > 0);
                time_stretch += line.time * (line.feedrate / min_feedrate - 1.f);
        }
        }
        return time_stretch;
    }

    // Slow down all adjustable lines down to min_feedrate.
    // Slowdown to min_feedrate shall be allowed for this extruder's material.
    // Used by non-proportional slow down.
    void slow_down_to_feedrate(float min_feedrate) {
        assert(this->min_print_speed < min_feedrate + EPSILON);
        for (size_t i = 0; i < n_lines_adjustable; ++ i) {
            CoolingLine &line = lines[i];
            if (line.feedrate > min_feedrate) {
                assert(min_feedrate > 0);
                line.time *= std::max(1.f, line.feedrate / min_feedrate);
                line.feedrate = min_feedrate;
                assert(line.time_max > 0);
                //test to never go over max_time
                if (line.time > line.time_max) {
                    line.time = line.time_max;
                    assert(line.time > 0);
                    if (line.time > 0.f)
                        line.feedrate = line.length / line.time;
                }
                line.slowdown = true;
            }
        }
    }

    // Extruder, for which the G-code will be adjusted.
    unsigned int                extruder_id         = 0;
    // Is the cooling slow down logic enabled for this extruder's material?
    bool                        cooling_slow_down_enabled = false;
    // Slow down the print down to min_print_speed if the total layer time is below slowdown_below_layer_time.
    float                       slowdown_below_layer_time = 0.f;
    // Minimum print speed allowed for this extruder.
    float                       min_print_speed     = 0.f;
    // Max speed reduction allowed for this extruder.
    float                       max_speed_reduction = 1;

    // Parsed lines.
    std::vector<CoolingLine>    lines;
    // The following two values are set by sort_lines_by_decreasing_feedrate():
    // Number of adjustable lines, at the start of lines.
    size_t                      n_lines_adjustable  = 0;
    // Non-adjustable time of lines starting with n_lines_adjustable. 
    float                       time_non_adjustable = 0;
    // Current total time for this extruder.
    float                       time_total          = 0;
    // Maximum time for this extruder, when the maximum slow down is applied.
    float                       time_maximum = 0;
    //time spent on support from the previous layer
    float                       time_support = 0;

    // Temporaries for processing the slow down. Both thresholds go from 0 to n_lines_adjustable.
    size_t                      idx_line_begin      = 0;
    size_t                      idx_line_end        = 0;
};

// Calculate a new feedrate when slowing down by time_stretch for segments faster than min_feedrate.
// Used by non-proportional slow down.
float new_feedrate_to_reach_time_stretch(
    std::vector<PerExtruderAdjustments*>::const_iterator it_begin, std::vector<PerExtruderAdjustments*>::const_iterator it_end, 
    float min_feedrate, float time_stretch, size_t max_iter = 20)
{
	float new_feedrate = min_feedrate;
    for (size_t iter = 0; iter < max_iter; ++ iter) {
        float nomin = 0;
        float denom = time_stretch;
        for (auto it = it_begin; it != it_end; ++ it) {
			assert((*it)->min_print_speed < min_feedrate + EPSILON);
			for (size_t i = 0; i < (*it)->n_lines_adjustable; ++i) {
				const CoolingLine &line = (*it)->lines[i];
                if (line.feedrate > min_feedrate) {
                    nomin += line.time * line.feedrate;
                    denom += line.time;
                }
            }
        }

        // Handle cases when all lines have feedrate below or equal to min_feedrate
        // or when the accumulated sum of time is a very small number.
        assert(denom > 0);
        if (nomin <= 0 || denom <= EPSILON)
            return min_feedrate;

        new_feedrate = nomin / denom;
        assert(new_feedrate > min_feedrate - EPSILON);
        if (new_feedrate < min_feedrate + EPSILON)
            goto finished;

        for (auto it = it_begin; it != it_end; ++ it)
			for (size_t i = 0; i < (*it)->n_lines_adjustable; ++i) {
				const CoolingLine &line = (*it)->lines[i];
                if (line.feedrate > min_feedrate && line.feedrate < new_feedrate)
                    // Some of the line segments taken into account in the calculation of nomin / denom are now slower than new_feedrate, 
                    // which makes the new_feedrate lower than it should be.
                    // Re-run the calculation with a new min_feedrate limit, so that the segments with current feedrate lower than new_feedrate
                    // are not taken into account.
                    goto not_finished_yet;
            }
        goto finished;
not_finished_yet:
        min_feedrate = new_feedrate;
    }
    // Failed to find the new feedrate for the time_stretch.

finished:
    // Test whether the time_stretch was achieved.
#ifndef NDEBUG
    {
        float time_stretch_final = 0.f;
        for (auto it = it_begin; it != it_end; ++ it)
            time_stretch_final += (*it)->time_stretch_when_slowing_down_to_feedrate(new_feedrate);
        //assert(std::abs(time_stretch - time_stretch_final) < EPSILON);
    }
#endif /* NDEBUG */

	return new_feedrate;
}

std::string CoolingBuffer::process_layer(std::string &&gcode_in, size_t layer_id, bool flush, bool is_support_only)
{
    // Cache the input G-code.
    if (m_gcode.empty())
        m_gcode = std::move(gcode_in);
    else
        m_gcode += gcode_in;

    std::string out;
    if (flush) {
        std::map<size_t, float>& last_different_layer_time = is_support_only ? saved_layer_time_object : saved_layer_time_support;
        // previous_layer_time is also use at temporary store for the diff between our layer_time and its.
        std::map<size_t, float>  previous_layer_time = is_support_only ? saved_layer_time_support : saved_layer_time_object;
        std::map<size_t, float>& my_layer_time = previous_layer_time;
        std::vector<PerExtruderAdjustments> per_extruder_adjustments = this->parse_layer_gcode(m_gcode, m_current_pos);
        //save our layer time in case of unchync
        my_layer_time.clear();
        for (PerExtruderAdjustments& adj : per_extruder_adjustments) {
            my_layer_time[adj.extruder_id] = adj.elapsed_time_total();
            auto it = previous_layer_time.find(adj.extruder_id);
            if (it != previous_layer_time.end()) {
                previous_layer_time[adj.extruder_id] = (previous_layer_time[adj.extruder_id] + my_layer_time[adj.extruder_id]) / 2 - my_layer_time[adj.extruder_id];
            } else {
                previous_layer_time[adj.extruder_id] = 0;
            }
        }
        //add unsynch layer time (support for object, and object for support)
        if (!last_different_layer_time.empty()) {
            for (PerExtruderAdjustments& adj : per_extruder_adjustments) {
                auto it = last_different_layer_time.find(adj.extruder_id);
                if (it != last_different_layer_time.end()) {
                    adj.time_support += it->second;
                }
            }
            last_different_layer_time.clear();
        }
        //add half diff with previous one, to avoid flip-flop quick change in fan speed.
        if (!previous_layer_time.empty()) {
            for (PerExtruderAdjustments& adj : per_extruder_adjustments) {
                auto it = previous_layer_time.find(adj.extruder_id);
                if (it != previous_layer_time.end()) {
                    adj.time_support += it->second;
                }
            }
        }
        //compute slowdown
        float layer_time_stretched = this->calculate_layer_slowdown(per_extruder_adjustments);
        //compute fans & gcode
        out = this->apply_layer_cooldown(m_gcode, layer_id, layer_time_stretched, per_extruder_adjustments);
        m_gcode.clear();
    }
    return out;
}

// Parse the layer G-code for the moves, which could be adjusted.
// Return the list of parsed lines, bucketed by an extruder.
std::vector<PerExtruderAdjustments> CoolingBuffer::parse_layer_gcode(const std::string &gcode, std::array<float, 7> &current_pos) const
{
    std::vector<PerExtruderAdjustments> per_extruder_adjustments(m_extruder_ids.size());
    std::vector<size_t>                 map_extruder_to_per_extruder_adjustment(m_num_extruders, 0);
    for (size_t i = 0; i < m_extruder_ids.size(); ++ i) {
        PerExtruderAdjustments &adj         = per_extruder_adjustments[i];
        uint16_t                extruder_id = m_extruder_ids[i];
        adj.extruder_id               = extruder_id;
        adj.cooling_slow_down_enabled = m_config.slowdown_below_layer_time.get_at(extruder_id) > 0;
        adj.slowdown_below_layer_time = float(m_config.slowdown_below_layer_time.get_at(extruder_id));
        adj.min_print_speed           = float(m_config.min_print_speed.get_at(extruder_id));
        adj.max_speed_reduction       = float(m_config.max_speed_reduction.get_at(extruder_id) / 100);
        map_extruder_to_per_extruder_adjustment[extruder_id] = i;
    }

    uint16_t        current_extruder  = m_current_extruder;
    PerExtruderAdjustments *adjustment  = &per_extruder_adjustments[map_extruder_to_per_extruder_adjustment[current_extruder]];
    const char       *line_start = gcode.c_str();
    const char       *line_end   = line_start;
    const char        extrusion_axis = get_extrusion_axis(m_config)[0];
    // Index of an existing CoolingLine of the current adjustment, which holds the feedrate setting command
    // for a sequence of extrusion moves.
    size_t            active_speed_modifier = size_t(-1);
    // type to add to each next G1 (just for adjustable for now)
    size_t            current_stamp = CoolingLine::TYPE_NONE;

    std::array<float, AxisIdx::Count> new_pos;
    auto finalize_sm = [&](bool ignore_empty) {
        if (active_speed_modifier != size_t(-1)) {
            assert(active_speed_modifier < adjustment->lines.size());
            CoolingLine &sm = adjustment->lines[active_speed_modifier];
            // There should be at least some extrusion move inside the adjustment block.
            // However if the block has no extrusion (which is wrong), fix it for the cooling buffer to work.
            //FIXME: Pressure equalizer add EXTRUDE_SET_SPEED_TAG withotu removing the previous one at the line before.
            if (!ignore_empty && sm.length <= 0) {
                // the mouvment has been deleted because it'ts too short for the precision.
                // so soft-delete the CoolingLine (will be deleted in the apply layer cooldown func)
                sm.type = CoolingLine::TYPE_ADJUSTABLE_EMPTY;
                return;
            }
            assert(ignore_empty || sm.length > 0);
            assert(ignore_empty || sm.time > 0);
            if (sm.time <= 0) {
                // Likely a zero length extrusion, it should not be emitted, however the zero extrusions should
                // not confuse firmware either. Prohibit time adjustment of a block of zero length extrusions by
                // the cooling buffer.
                sm.type &= ~CoolingLine::TYPE_ADJUSTABLE;
                // But the start / end comment shall be removed.
                sm.type |= CoolingLine::TYPE_ADJUSTABLE_EMPTY;
            }
        }
    };

    for (; *line_start != 0; line_start = line_end) 
    {
        while (*line_end != '\n' && *line_end != 0)
            ++ line_end;
        // sline will not contain the trailing '\n'.
        std::string_view sline(line_start, line_end - line_start);
        // CoolingLine will contain the trailing '\n'.
        if (*line_end == '\n')
            ++ line_end;
        CoolingLine line(0, line_start - gcode.c_str(), line_end - gcode.c_str());
        if (boost::starts_with(sline, "G0 "))
            line.type = CoolingLine::TYPE_G0;
        else if (boost::starts_with(sline, "G1 "))
            line.type = CoolingLine::TYPE_G1;
        else if (boost::starts_with(sline, "G2 "))
            // Arc, clockwise.
            line.type = CoolingLine::TYPE_G2G3 | CoolingLine::TYPE_G2_CW;
        else if (boost::starts_with(sline, "G3 "))
            // Arc, counter-clockwise.
            line.type = CoolingLine::TYPE_G2G3 | CoolingLine::TYPE_G3_CCW;
        else if (boost::starts_with(sline, "G92 "))
            line.type = CoolingLine::TYPE_G92;
        if (line.type) {
            // G0, G1, G2, G3 or G92
            // Initialize current_pos from new_pos, set IJKR to zero.
            std::fill(std::copy(std::begin(current_pos), std::end(current_pos), std::begin(new_pos)),
                std::end(new_pos), 0.f);
            if (m_config.use_relative_e_distances.value)
                // Reset extruder accumulator.
                current_pos[AxisIdx::E] = 0.f;
            // Parse the G-code line.
            for (auto c = sline.begin() + 3;;) {
                // Skip whitespaces.
                for (; c != sline.end() && (*c == ' ' || *c == '\t'); ++ c);
                if (c == sline.end() || *c == ';')
                    break;

                // Parse the axis.
                size_t axis = (*c >= 'X' && *c <= 'Z') ? (*c - 'X') :
                              (*c == extrusion_axis) ? AxisIdx::E : (*c == 'F') ? AxisIdx::F : 
                              (*c >= 'I' && *c <= 'K') ? int(AxisIdx::I) + (*c - 'I') : 
                              (*c == 'R') ? AxisIdx::R : size_t(-1);
                line.has_move = line.has_move || axis != 4;
                if (axis != size_t(-1)) {
                    //auto [pend, ec] = 
                        fast_float::from_chars(&*(++ c), sline.data() + sline.size(), new_pos[axis]);
                    if (axis == AxisIdx::F) {
                        // Convert mm/min to mm/sec.
                        new_pos[AxisIdx::F] /= 60.f;
                        if ((line.type & CoolingLine::TYPE_G92) == 0) {
                            // This is G0 or G1 line and it sets the feedrate. This mark is used for reducing the duplicate F calls.
                            line.type |= CoolingLine::TYPE_HAS_F;
                        }
                    } else if (axis >= AxisIdx::I && axis <= AxisIdx::J)
                        line.type |= CoolingLine::TYPE_G2G3_IJ;
                    else if (axis == AxisIdx::R)
                        line.type |= CoolingLine::TYPE_G2G3_R;
                }
                // Skip this word.
                for (; c != sline.end() && *c != ' ' && *c != '\t'; ++ c);
            }
            // If G2 or G3, then either center of the arc or radius has to be defined.
            assert(!(line.type & CoolingLine::TYPE_G2G3) ||
                (line.type & (CoolingLine::TYPE_G2G3_IJ | CoolingLine::TYPE_G2G3_R)));
            assert(!(line.type & CoolingLine::TYPE_G2G3) ||
                (line.type & (CoolingLine::TYPE_G2_CW | CoolingLine::TYPE_G3_CCW)));
            // Arc is defined either by IJ or by R, not by both.
            assert(! ((line.type & CoolingLine::TYPE_G2G3_IJ) && (line.type & CoolingLine::TYPE_G2G3_R)));
            assert(! ((line.type & CoolingLine::TYPE_G2_CW) && (line.type & CoolingLine::TYPE_G3_CCW)));
            bool wipe               = boost::contains(sline, ";_WIPE");
            if (wipe)
                line.type |= CoolingLine::TYPE_WIPE;
            if (boost::contains(sline, ";_EXTRUDE_SET_SPEED") && !wipe) {
                finalize_sm(true);
                active_speed_modifier = adjustment->lines.size();
                line.type |= CoolingLine::TYPE_ADJUSTABLE;
                current_stamp |= CoolingLine::TYPE_ADJUSTABLE;
                if (boost::contains(sline, ";_EXTRUDE_SET_SPEED_MAYBE")) {
                    line.type |= CoolingLine::TYPE_ADJUSTABLE_MAYBE;
                    current_stamp |= CoolingLine::TYPE_ADJUSTABLE_MAYBE;
                }
            }
            if ((line.type & CoolingLine::TYPE_G92) == 0) {
                // G0, G1, G2, G3. Calculate the duration.
                assert((line.type & CoolingLine::TYPE_G0) != 0 + (line.type & CoolingLine::TYPE_G1) != 0 + (line.type & CoolingLine::TYPE_G2G3_IJ) != 0 == 1);
                float dif[4];
                for (size_t i = 0; i < 4; ++ i)
                    dif[i] = new_pos[i] - current_pos[i];
                float dxy2;
                if (line.type & CoolingLine::TYPE_G2G3) {
                    // Measure arc length.
                    if (line.type & CoolingLine::TYPE_G2G3_IJ) {
                        dxy2 = sqr(Geometry::ArcWelder::arc_length<Vec2d,Vec2d,Vec2d,double>(
                            Vec2d(current_pos[AxisIdx::X], current_pos[AxisIdx::Y]),
                            Vec2d(new_pos[AxisIdx::X], new_pos[AxisIdx::Y]),
                            Vec2d(current_pos[AxisIdx::X] + new_pos[AxisIdx::I], current_pos[AxisIdx::Y] + new_pos[AxisIdx::J]),
                            line.type & CoolingLine::TYPE_G3_CCW));
                    } else if (line.type & CoolingLine::TYPE_G2G3_R) {
                        dxy2 = sqr(Geometry::ArcWelder::arc_length(
                            Vec2d(current_pos[AxisIdx::X], current_pos[AxisIdx::Y]),
                            Vec2d(new_pos[AxisIdx::X], new_pos[AxisIdx::Y]),
                            double(new_pos[AxisIdx::R])));
                    } else
                        dxy2 = 0;
                } else
                    dxy2 = sqr(dif[AxisIdx::X]) + sqr(dif[AxisIdx::Y]);
                float dxyz2 = dxy2 + sqr(dif[AxisIdx::Z]);
                // Extruder-axis motion, used by the feature-temperature
                // scheduler for volumetric flow estimates.
                line.e_length = dif[AxisIdx::E];
                if ((line.type & CoolingLine::TYPE_G92) == 0) {
                    // XY footprint of this move (start and end point), used
                    // by the feature-temperature scheduler for the spatial
                    // scope of the first-layer-above-supports context.
                    line.pos_x_min = std::min(current_pos[AxisIdx::X], new_pos[AxisIdx::X]);
                    line.pos_x_max = std::max(current_pos[AxisIdx::X], new_pos[AxisIdx::X]);
                    line.pos_y_min = std::min(current_pos[AxisIdx::Y], new_pos[AxisIdx::Y]);
                    line.pos_y_max = std::max(current_pos[AxisIdx::Y], new_pos[AxisIdx::Y]);
                }
                if (dxyz2 > 0.f) {
                    // Movement in xyz, calculate time from the xyz Euclidian distance.
                    line.length = sqrt(dxyz2);
                } else if (std::abs(dif[AxisIdx::E]) > 0.f) {
                    // Movement in the extruder axis.
                    line.length = std::abs(dif[AxisIdx::E]);
                }
                line.feedrate = new_pos[AxisIdx::F];
                if (line.feedrate > 0.f && line.length > 0.f) {
                    // there can be no active_speed_modifier in custom gcode. 
                    assert(active_speed_modifier != size_t(-1) || current_stamp == CoolingLine::TYPE_NONE);
                    line.type |= current_stamp;
                }
                // _EXTRUDE_SET_SPEED[_MAYBE] should be on the same line as a speed (F axis)
                assert((line.type & CoolingLine::TYPE_ADJUSTABLE) == 0 || line.feedrate > 0.f);
                if (line.length > 0) {
                    assert(line.feedrate > 0);
                    line.time = line.length / line.feedrate;
                    assert(line.time > 0);
                }
                line.time_max = line.time;
                if ((line.type & CoolingLine::TYPE_ADJUSTABLE) || active_speed_modifier != size_t(-1)) {
                    assert(adjustment->min_print_speed >= 0);
                    line.time_max = (adjustment->min_print_speed == 0.f) ? FLT_MAX : std::max(line.time, line.length / adjustment->min_print_speed);
                    if(adjustment->max_speed_reduction > 0)
                        line.time_max = std::min(line.time_max, line.time / (1- adjustment->max_speed_reduction));
                }
                if (active_speed_modifier < adjustment->lines.size() && (line.type & (CoolingLine::TYPE_G1 | CoolingLine::TYPE_G2G3))) {
                    // Inside the ";_EXTRUDE_SET_SPEED" blocks, there must not be a G1 Fxx entry.
                    assert((line.type & CoolingLine::TYPE_HAS_F) == 0);
                    CoolingLine &sm = adjustment->lines[active_speed_modifier];
                    assert(sm.feedrate > 0.f);
                    sm.length   += line.length;
                    sm.e_length += line.e_length;
                    sm.time     += line.time;
                    // Extend the speed-modifier block's XY footprint with the
                    // merged move (feature-temperature spatial scope).
                    sm.pos_x_min = std::min(sm.pos_x_min, line.pos_x_min);
                    sm.pos_y_min = std::min(sm.pos_y_min, line.pos_y_min);
                    sm.pos_x_max = std::max(sm.pos_x_max, line.pos_x_max);
                    sm.pos_y_max = std::max(sm.pos_y_max, line.pos_y_max);
                    if (sm.time_max != FLT_MAX) {
                        if (line.time_max == FLT_MAX)
                            sm.time_max = FLT_MAX;
                        else
                            sm.time_max += line.time_max;
                    }
                    // Don't store this line.
                    line.type = 0;
                }
            }
            std::copy(std::begin(new_pos), std::begin(new_pos) + 5, std::begin(current_pos));
        } else if (boost::starts_with(sline, ";_EXTRUDE_END")) {
            // Closing a block of non-zero length extrusion moves.
            line.type = CoolingLine::TYPE_EXTRUDE_END;
            finalize_sm(false);
            active_speed_modifier = size_t(-1);
            current_stamp         = CoolingLine::TYPE_NONE;
        } else if (boost::starts_with(sline, "M104") || boost::starts_with(sline, "M109")) {
            // Heater command inside the layer buffer (generator-emitted or
            // from custom G-code). The feature-temperature scheduler treats
            // these as authoritative for the active tool.
            line.type = CoolingLine::TYPE_HEATER;
        } else if (boost::starts_with(sline, ";_FTOBJ_")) {
            // Object identity marker emitted by the generator when the
            // feature-temperature control is active: the extrusion that
            // follows belongs to the print object with this id.
            line.type = CoolingLine::TYPE_FTOBJ;
            line.ft_object = atol(sline.data() + 8);
        } else if (boost::starts_with(sline, ";_TOOLCHANGE")) {
            //not using m_toolchange_prefix anymore because there is no use case for it, there is always a _TOOLCHANGE for when a fan change is needed.
            int prefix = 13;
            uint16_t new_extruder = (uint16_t)atoi(sline.data() + 12);
            auto res = std::from_chars(sline.data() + prefix, sline.data() + sline.size(), new_extruder);
            if (res.ec != std::errc::invalid_argument) {
            // Only change extruder in case the number is meaningful. User could provide an out-of-range index through custom gcodes - those shall be ignored.
            if (new_extruder < map_extruder_to_per_extruder_adjustment.size()) {
                // Switch the tool.
                line.type = CoolingLine::TYPE_SET_TOOL;
                line.new_tool = new_extruder;
                if (new_extruder != current_extruder) {
                    current_extruder = new_extruder;
                        adjustment         = &per_extruder_adjustments[map_extruder_to_per_extruder_adjustment[current_extruder]];
                }
            } else {
                // Only log the error in case of MM printer. Single extruder printers likely ignore any T anyway.
                if (map_extruder_to_per_extruder_adjustment.size() > 1)
                    BOOST_LOG_TRIVIAL(error) << "CoolingBuffer encountered an invalid toolchange, maybe from a custom gcode: " << sline;
            }
            }
        } else if (boost::starts_with(sline, ";_EXTRUDETYPE_") && sline.size() > 14) {
            //set the extrusiontype
            line.type |= CoolingLine::Type(sline[14] - 'A') | CoolingLine::Type::TYPE_EXTRUDE_START;
            assert(CoolingLine::to_extrusion_role(uint32_t(sline[14] - 'A')) != GCodeExtrusionRole::None);
            if (CoolingLine::to_extrusion_role(uint32_t(sline[14] - 'A')) == GCodeExtrusionRole::None) {
                line.type |=  uint32_t(GCodeExtrusionRole::Custom);
            }
        } else if (boost::starts_with(sline, "G4 ")) {
            // Parse the wait time.
            line.type = CoolingLine::TYPE_G4;
            size_t pos_S = sline.find('S', 3);
            size_t pos_P = sline.find('P', 3);
            bool   has_S = pos_S > 0;
            bool   has_P = pos_P > 0;
            if (has_S || has_P) {
                //auto [pend, ec] = 
                    fast_float::from_chars(sline.data() + (has_S ? pos_S : pos_P) + 1, sline.data() + sline.size(), line.time);
                if (has_P)
                    line.time *= 0.001f;
            } else
                line.time = 0;
            line.time_max = line.time;
        } else if (boost::starts_with(sline, ";_STORE_FAN_SPEED_WT")) {
            line.type = CoolingLine::TYPE_STORE_FOR_WT;
        } else if (boost::starts_with(sline, ";_RESTORE_FAN_SPEED_WT")) {
            line.type = CoolingLine::TYPE_RESTORE_AFTER_WT;
        }
//FIXME use TYPE_EXTRUDE_START & to_extrusion_role_gcode
        if (boost::contains(sline, ";_SET_MIN_FAN_SPEED")) {
            auto speed_start = sline.find_last_of('D');
            int  speed       = 0;
            for (char num : sline.substr(speed_start + 1)) {
                speed = speed * 10 + (num - '0');
            }
            line.type |= CoolingLine::TYPE_SET_MIN_FAN_SPEED;
            line.fan_speed = speed;
        } else if (boost::contains(sline, ";_RESET_MIN_FAN_SPEED")) {
            line.type |= CoolingLine::TYPE_RESET_MIN_FAN_SPEED;
        }
        if (boost::contains(sline, ";_SET_FAN_SPEED")) {
            auto speed_start = sline.find_last_of('D');
            int  speed       = 0;
            for (char num : sline.substr(speed_start + 1)) {
                speed = speed * 10 + (num - '0');
            }
            line.type |= CoolingLine::TYPE_SET_FAN_SPEED;
            line.fan_speed = speed;
        } else if (boost::contains(sline, ";_RESET_FAN_SPEED")) {
            line.type |= CoolingLine::TYPE_RESET_FAN_SPEED;
        }

        if (line.type != 0)
            adjustment->lines.emplace_back(std::move(line));
    }

    return per_extruder_adjustments;
}

// Slow down an extruder range proportionally down to slowdown_below_layer_time.
// Return the total time for the complete layer.
static inline float extruder_range_slow_down_proportional(
    std::vector<PerExtruderAdjustments*>::iterator it_begin,
    std::vector<PerExtruderAdjustments*>::iterator it_end,
    // Elapsed time for the extruders already processed.
    float elapsed_time_total0,
    // Initial total elapsed time before slow down.
    float elapsed_time_before_slowdown,
    // Target time for the complete layer (all extruders applied).
    float slowdown_below_layer_time)
{
    // Total layer time after the slow down has been applied.
    float total_after_slowdown = elapsed_time_before_slowdown;
    // Now decide, whether the external perimeters shall be slowed down as well.
    float max_time_nep = elapsed_time_total0;
    for (auto it = it_begin; it != it_end; ++ it)
        max_time_nep += (*it)->maximum_time_after_slowdown(false);
    if (max_time_nep > slowdown_below_layer_time) {
        // It is sufficient to slow down the non-external perimeter moves to reach the target layer time.
        // Slow down the non-external perimeters proportionally.
        float non_adjustable_time = elapsed_time_total0;
        for (auto it = it_begin; it != it_end; ++ it)
            non_adjustable_time += (*it)->non_adjustable_time(false);
        // The following step is a linear programming task due to the minimum movement speeds of the print moves.
        // Run maximum 5 iterations until a good enough approximation is reached.
        for (size_t iter = 0; iter < 5; ++ iter) {
            float denom = total_after_slowdown - non_adjustable_time;
            assert(denom > 0.f);
            if (denom <= 0.f)
                break;
            float factor = (slowdown_below_layer_time - non_adjustable_time) / denom;
            assert(factor > 1.f);
            total_after_slowdown = elapsed_time_total0;
            for (auto it = it_begin; it != it_end; ++ it)
                total_after_slowdown += (*it)->slow_down_proportional(factor, false);
            if (total_after_slowdown > 0.95f * slowdown_below_layer_time)
                break;
        }
    } else {
        // Slow down everything. First slow down the non-external perimeters to maximum.
        for (auto it = it_begin; it != it_end; ++ it)
            (*it)->slowdown_to_minimum_feedrate(false);
        // Slow down the external perimeters proportionally.
        float non_adjustable_time = elapsed_time_total0;
        for (auto it = it_begin; it != it_end; ++ it)
            non_adjustable_time += (*it)->non_adjustable_time(true);
        for (size_t iter = 0; iter < 5; ++ iter) {
            float denom = total_after_slowdown - non_adjustable_time;
            assert(denom > 0.f);
            if (denom <= 0.f)
                break;
            float factor = (slowdown_below_layer_time - non_adjustable_time) / denom;
            assert(factor > 1.f);
            total_after_slowdown = elapsed_time_total0;
            for (auto it = it_begin; it != it_end; ++ it)
                total_after_slowdown += (*it)->slow_down_proportional(factor, true);
            if (total_after_slowdown > 0.95f * slowdown_below_layer_time)
                break;
        }
    }
    return total_after_slowdown;
}

// Slow down an extruder range to slowdown_below_layer_time.
// Return the total time for the complete layer.
static inline void extruder_range_slow_down_non_proportional(
    std::vector<PerExtruderAdjustments*>::iterator it_begin,
    std::vector<PerExtruderAdjustments*>::iterator it_end,
    float time_stretch)
{
    // Slow down. Try to equalize the feedrates.
    std::vector<PerExtruderAdjustments*> by_min_print_speed(it_begin, it_end);
    // Find the next highest adjustable feedrate among the extruders.
    float feedrate = 0;
    for (PerExtruderAdjustments *adj : by_min_print_speed) {
        adj->idx_line_begin = 0;
        adj->idx_line_end   = 0;
        assert(adj->idx_line_begin < adj->n_lines_adjustable); //w8 for prusa to correct the root cause
        if (adj->lines[adj->idx_line_begin].feedrate > feedrate)
            feedrate = adj->lines[adj->idx_line_begin].feedrate;
    }
    assert(feedrate > 0.f);
    // Sort by min_print_speed, maximum speed first.
    // multiplied by max_speed_reduction to be able to sort them when only this one change.
    std::sort(by_min_print_speed.begin(), by_min_print_speed.end(), 
        [](const PerExtruderAdjustments *p1, const PerExtruderAdjustments *p2){ 
        return (1 - p1->max_speed_reduction) * p1->min_print_speed > (1 - p2->max_speed_reduction) * p2->min_print_speed; });
    // Slow down, fast moves first.
    for (;;) {
        // For each extruder, find the span of lines with a feedrate close to feedrate.
        for (PerExtruderAdjustments *adj : by_min_print_speed) {
            for (adj->idx_line_end = adj->idx_line_begin;
                adj->idx_line_end < adj->n_lines_adjustable && adj->lines[adj->idx_line_end].feedrate > feedrate - EPSILON;
                 ++ adj->idx_line_end) ;
        }
        // Find the next highest adjustable feedrate among the extruders.
        float feedrate_next = 0.f;
        for (PerExtruderAdjustments *adj : by_min_print_speed)
            if (adj->idx_line_end < adj->n_lines_adjustable && adj->lines[adj->idx_line_end].feedrate > feedrate_next)
                feedrate_next = adj->lines[adj->idx_line_end].feedrate;
        // Slow down, limited by max(feedrate_next, min_print_speed).
        for (auto adj = by_min_print_speed.begin(); adj != by_min_print_speed.end();) {
            // Slow down at most by time_stretch.
            //note: the max_speed reduction is used via the max_time, nothing else to do as it's a proportional limit.
            if ((*adj)->min_print_speed == 0.f) {
                // All the adjustable speeds are now lowered to the same speed,
                // and the minimum speed is set to zero.
                float time_adjustable = 0.f;
                for (auto it = adj; it != by_min_print_speed.end(); ++ it)
                    time_adjustable += (*it)->adjustable_time(true);
                assert(time_adjustable > 0);
                if (time_adjustable <= 0.f)
                    return;
                float rate = (time_adjustable + time_stretch) / time_adjustable;
                for (auto it = adj; it != by_min_print_speed.end(); ++ it)
                    (*it)->slow_down_proportional(rate, true);
                return;
            } else {
                float feedrate_limit = std::max(feedrate_next, (*adj)->min_print_speed);
                bool  done           = false;
                float time_stretch_max = 0.f;
                for (auto it = adj; it != by_min_print_speed.end(); ++ it)
                    time_stretch_max += (*it)->time_stretch_when_slowing_down_to_feedrate(feedrate_limit);
                if (time_stretch_max >= time_stretch) {
                    feedrate_limit = new_feedrate_to_reach_time_stretch(adj, by_min_print_speed.end(), feedrate_limit, time_stretch, 20);
                    done = true;
                } else
                    time_stretch -= time_stretch_max;
                for (auto it = adj; it != by_min_print_speed.end(); ++ it)
                    (*it)->slow_down_to_feedrate(feedrate_limit);
                if (done)
                    return;
            }
            // Skip the other extruders with nearly the same min_print_speed, as they have been processed already.
            auto next = adj;
            for (++ next; next != by_min_print_speed.end() && (*next)->min_print_speed > (*adj)->min_print_speed - EPSILON && (*next)->max_speed_reduction < (*adj)->max_speed_reduction + EPSILON; ++ next);
            adj = next;
        }
        if (feedrate_next == 0.f)
            // There are no other extrusions available for slow down.
            break;
        for (PerExtruderAdjustments *adj : by_min_print_speed) {
            adj->idx_line_begin = adj->idx_line_end;
            feedrate = feedrate_next;
        }
    }
}

// Calculate slow down for all the extruders.
float CoolingBuffer::calculate_layer_slowdown(std::vector<PerExtruderAdjustments> &per_extruder_adjustments)
{
    // Sort the extruders by an increasing slowdown_below_layer_time.
    // The layers with a lower slowdown_below_layer_time are slowed down
    // together with all the other layers with slowdown_below_layer_time above.
    std::vector<PerExtruderAdjustments*> by_slowdown_time;
    by_slowdown_time.reserve(per_extruder_adjustments.size());
    // Only insert entries, which are adjustable (have cooling enabled and non-zero stretchable time).
    // Collect total print time of non-adjustable extruders.
    float elapsed_time_total0 = 0.f;
    for (PerExtruderAdjustments &adj : per_extruder_adjustments) {
        // Curren total time for this extruder.
        adj.time_total  = adj.elapsed_time_total();
        // Maximum time for this extruder, when all extrusion moves are slowed down to min_extrusion_speed.
        adj.time_maximum = adj.maximum_time_after_slowdown(true);
        if (adj.cooling_slow_down_enabled && adj.lines.size() > 0) {
            by_slowdown_time.emplace_back(&adj);
            if (! m_cooling_logic_proportional)
                // sorts the lines, also sets adj.time_non_adjustable
                adj.sort_lines_by_decreasing_feedrate();
        } else
            elapsed_time_total0 += adj.elapsed_time_total();
    }
    std::sort(by_slowdown_time.begin(), by_slowdown_time.end(),
        [](const PerExtruderAdjustments *adj1, const PerExtruderAdjustments *adj2)
            { return adj1->slowdown_below_layer_time < adj2->slowdown_below_layer_time; });

    for (auto cur_begin = by_slowdown_time.begin(); cur_begin != by_slowdown_time.end(); ++ cur_begin) {
        PerExtruderAdjustments &adj = *(*cur_begin);
        // Calculate the current adjusted elapsed_time_total over the non-finalized extruders.
        float total = elapsed_time_total0;
        for (auto it = cur_begin; it != by_slowdown_time.end(); ++ it)
            total += (*it)->time_total;
        float slowdown_below_layer_time = adj.slowdown_below_layer_time * 1.001f;
        if (total > slowdown_below_layer_time) {
            // The current total time is above the minimum threshold of the rest of the extruders, don't adjust anything.
        } else {
            // Adjust this and all the following (higher m_config.slowdown_below_layer_time) extruders.
            // Sum maximum slow down time as if everything was slowed down including the external perimeters.
            float max_time = elapsed_time_total0;
            for (auto it = cur_begin; it != by_slowdown_time.end(); ++ it)
                max_time += (*it)->time_maximum;
            if (max_time > slowdown_below_layer_time) {
                if (m_cooling_logic_proportional)
                    extruder_range_slow_down_proportional(cur_begin, by_slowdown_time.end(), elapsed_time_total0, total, slowdown_below_layer_time);
                else
                    extruder_range_slow_down_non_proportional(cur_begin, by_slowdown_time.end(), slowdown_below_layer_time - total);
            } else {
                // Slow down to maximum possible.
                for (auto it = cur_begin; it != by_slowdown_time.end(); ++ it)
                    (*it)->slowdown_to_minimum_feedrate(true);
            }
        }
        elapsed_time_total0 += adj.elapsed_time_total();
    }

    return elapsed_time_total0;
}

// list of fan that can be increased (erNone is the default) via fan_below_layer_time and slowdown_below_layer_time
// the commented ones won't buldge even is the layer time is low.
std::vector<GCodeExtrusionRole> etype_can_increase_fan = {
     GCodeExtrusionRole::None,
     GCodeExtrusionRole::BridgeInfill,
     GCodeExtrusionRole::InternalBridgeInfill,
    // GCodeExtrusionRole::TopSolidInfill,
    // GCodeExtrusionRole::Ironing,
    // GCodeExtrusionRole::SupportMaterialInterface,
    // GCodeExtrusionRole::SupportMaterial,
     GCodeExtrusionRole::ExternalPerimeter,
     GCodeExtrusionRole::ThinWall,
     GCodeExtrusionRole::Perimeter,
     GCodeExtrusionRole::SolidInfill,
     GCodeExtrusionRole::InternalInfill,
     GCodeExtrusionRole::OverhangPerimeter,
     GCodeExtrusionRole::GapFill };
// list of fan that won't be reduced in the first layers by full_fan_speed_layer (after disable_fan_first_layers)
std::vector<GCodeExtrusionRole> etype_can_ramp_up_fan = {
     GCodeExtrusionRole::None,
    // GCodeExtrusionRole::BridgeInfill,
    // GCodeExtrusionRole::InternalBridgeInfill,
     GCodeExtrusionRole::TopSolidInfill,
     GCodeExtrusionRole::Ironing,
    // GCodeExtrusionRole::SupportMaterialInterface,
     GCodeExtrusionRole::SupportMaterial,
     GCodeExtrusionRole::ExternalPerimeter,
     GCodeExtrusionRole::ThinWall,
     GCodeExtrusionRole::Perimeter,
     GCodeExtrusionRole::SolidInfill,
     GCodeExtrusionRole::InternalInfill,
    // GCodeExtrusionRole::OverhangPerimeter,
     GCodeExtrusionRole::GapFill };

namespace {
// Map the G-code extrusion role emitted with the cooling markers to the
// feature-temperature role set. Roles without an override resolve to the
// normal temperature (FTRole::Count).
FTRole ft_role_from_gcode_extrusion_role(GCodeExtrusionRole role)
{
    switch (role) {
    case GCodeExtrusionRole::ExternalPerimeter:        return FTRole::ExternalPerimeter;
    case GCodeExtrusionRole::Perimeter:                return FTRole::InternalPerimeter;
    case GCodeExtrusionRole::OverhangPerimeter:        return FTRole::Overhang;
    case GCodeExtrusionRole::InternalInfill:           return FTRole::SparseInfill;
    case GCodeExtrusionRole::SolidInfill:              return FTRole::SolidInfill;
    case GCodeExtrusionRole::TopSolidInfill:           return FTRole::TopSolidInfill;
    case GCodeExtrusionRole::BridgeInfill:             return FTRole::ExternalBridge;
    case GCodeExtrusionRole::InternalBridgeInfill:     return FTRole::InternalBridge;
    case GCodeExtrusionRole::GapFill:                  return FTRole::GapFill;
    case GCodeExtrusionRole::SupportMaterial:          return FTRole::SupportStructure;
    case GCodeExtrusionRole::SupportMaterialInterface: return FTRole::SupportInterface;
    default:                                           return FTRole::Count;
    }
}

const char *ft_role_display_name(FTRole role)
{
    switch (role) {
    case FTRole::ExternalPerimeter:        return "external_perimeter";
    case FTRole::InternalPerimeter:        return "internal_perimeter";
    case FTRole::SparseInfill:             return "sparse_infill";
    case FTRole::SolidInfill:              return "solid_infill";
    case FTRole::TopSolidInfill:           return "top_solid_infill";
    case FTRole::ExternalBridge:           return "external_bridge";
    case FTRole::InternalBridge:           return "internal_bridge";
    case FTRole::Overhang:                 return "overhang";
    case FTRole::SupportStructure:         return "support_structure";
    case FTRole::SupportInterface:         return "support_interface";
    case FTRole::LayerContextAboveSupports: return "first_layer_above_supports";
    default:                               return "base";
    }
}
} // namespace

// Experimental predictive feature-specific temperature control (Phase 1).
// Build the feature timeline from the parsed (post-slowdown) lines, run the
// pure scheduler (FeatureTemperature.hpp) and collect the text to insert
// before each line: plain non-blocking M104 commands plus ; FEATURE_TEMP
// Fail-closed policy (audit §F): the feature auto-disables for
// the whole print when the configuration is unsupported (spiral vase,
// pressure equalizer, wipe tower, Prusa XL backtraced M104, generator print
// temperature overrides) or when ANY executable custom G-code with unknown
// heater side effects is configured on any emission path - the centralized
// inventory (GCodeGenerator::feature_temperature_evaluate_scope +
// FeatureTemperaturePolicy.hpp) covers global hooks, per-region
// region_gcode, per-object object_gcode, project custom events, milling and
// laser hooks, gcode_substitutions and post_process, evaluated once before
// the first transition. Buffers containing a tool change and the first layer
// keep the normal temperature entirely.
void CoolingBuffer::schedule_feature_temperatures(
    // Source G-code of this layer buffer (the parsed lines index into it).
    const std::string                      &gcode,
    const std::vector<const CoolingLine*> &lines,
    size_t                                 layer_id,
    std::vector<std::pair<const CoolingLine*, std::string>> &insertions)
{
    // One-time evaluation of the fail-closed scope. The decision is computed
    // ONCE by the G-code generator (GCodeGenerator::feature_temperature_
    // disabled_reason) so that the generator-side suppression of the heater
    // re-assert commands (GCode.cpp) and this scheduler always agree.
    if (! m_ft.decided) {
        m_ft.decided = true;
        if (m_config.feature_temperature_control.value) {
            const std::string &disabled_because = m_gcodegen->feature_temperature_disabled_reason();
            if (! disabled_because.empty()) {
                m_ft.enabled = false;
                BOOST_LOG_TRIVIAL(info) << "Predictive feature temperature control disabled: " << disabled_because;
            } else
                m_ft.enabled = true;
        }
    }
    if (! m_ft.enabled)
        return;
    // The first-layer temperature logic owns the nozzle on layer 0.
    if (layer_id == 0 || lines.empty())
        return;

    // Fail closed on tool changes: no scheduling in a buffer containing one,
    // and the active target is forgotten (toolchange temperature logic owns
    // the nozzle and the M104 de-duplication cache of GCodeWriter).
    bool toolchange_seen = false;
    for (const CoolingLine *line : lines)
        if (line->type & CoolingLine::TYPE_SET_TOOL) {
            toolchange_seen = true;
            break;
        }
    if (toolchange_seen) {
        if (m_config.gcode_comments)
            insertions.emplace_back(lines.front(),
                "; FEATURE_TEMP disabled for this layer: tool change\n");
        m_ft.current_target.clear();
        m_ft.pending_regions.clear();
        return;
    }

    const uint16_t tool = m_current_extruder;
    const int base_temp = int(m_config.temperature.get_at(tool));
    if (base_temp <= 0)
        return;

    // Synchronize the persistent thermal model with generator-emitted heater
    // commands (defense in depth: the scope check disables the feature when
    // ambiguous custom G-code is configured and the generator-side heater
    // re-assertions are suppressed while the feature is active - but any
    // heater command that still reaches a layer buffer is authoritative).
    // Scheduling in such a buffer is abandoned: the command chronology
    // around a generator M104/M109 cannot be verified.
    {
        bool heater_seen         = false;
        bool heater_untrackable  = false;
        int  heater_target       = -1;
        for (const CoolingLine *line : lines) {
            if (! (line->type & CoolingLine::TYPE_HEATER))
                continue;
            heater_seen = true;
            std::string_view sline(gcode.data() + line->line_start, line->line_end - line->line_start);
            // Trailing newline / comment off.
            size_t end = sline.find(';');
            if (end == std::string_view::npos)
                end = sline.size();
            sline = sline.substr(0, end);
            int  target = -1;
            int  cmd_tool = -1;
            bool other_param = false;
            for (size_t i = 4; i < sline.size(); ++ i) {
                const char c = sline[i];
                if (c == 'S' || c == 's') {
                    target = atoi(sline.data() + i + 1);
                } else if (c == 'T' || c == 't') {
                    cmd_tool = atoi(sline.data() + i + 1);
                } else if (c == 'P' || c == 'p') {
                    other_param = true;
                }
            }
            if (other_param) {
                // Backtraced heater command for a heater we cannot attribute.
                heater_untrackable = true;
            } else if (cmd_tool < 0 || uint16_t(cmd_tool) == tool) {
                // Targets the active tool (explicitly or by omission).
                if (target >= 0)
                    heater_target = target;
            }
            // T for another tool does not touch this tool's heater.
        }
        if (heater_seen) {
            if (m_config.gcode_comments)
                insertions.emplace_back(lines.front(),
                    "; FEATURE_TEMP disabled for this layer: generator heater command\n");
            if (heater_untrackable) {
                m_ft.enabled = false;
                m_ft.current_target.clear();
                m_ft.pending_regions.clear();
                BOOST_LOG_TRIVIAL(info) << "Predictive feature temperature control disabled: untrackable heater command in the layer G-code";
            } else if (heater_target >= 0)
                m_ft.current_target[tool] = heater_target;
            return;
        }
    }

    const FTProfile profile{
        float(m_config.thermal_heating_rate.get_at(tool)),
        float(m_config.thermal_passive_cooling_rate.get_at(tool)),
        float(m_config.thermal_response_time.get_at(tool)),
        float(m_config.thermal_transition_tolerance.get_at(tool)),
        float(m_config.thermal_min_temperature_change.get_at(tool)),
        float(m_config.thermal_min_feature_duration.get_at(tool)),
        float(m_config.thermal_min_time_between_changes.get_at(tool)),
        float(m_config.thermal_max_deviation.get_at(tool)),
        float(m_config.thermal_max_offset_from_normal.get_at(tool)),
        float(m_config.thermal_target_min.get_at(tool)),
        float(m_config.thermal_target_max.get_at(tool)),
        float(m_config.thermal_dispatch_lead.get_at(tool)),
        float(m_config.thermal_max_flow_at_target.get_at(tool)) };
    if (profile.heating_rate <= 0.f || profile.cooling_rate <= 0.f) {
        m_ft.enabled = false;
        BOOST_LOG_TRIVIAL(info) << "Predictive feature temperature control disabled: thermal_heating_rate and thermal_passive_cooling_rate must be positive";
        return;
    }

    // Feature overrides of the current tool.
    std::vector<int> overrides(size_t(FTRole::Count), 0);
    overrides[size_t(FTRole::ExternalPerimeter)]            = int(m_config.feature_temperature_external_perimeter.get_at(tool));
    overrides[size_t(FTRole::InternalPerimeter)]            = int(m_config.feature_temperature_internal_perimeter.get_at(tool));
    overrides[size_t(FTRole::SparseInfill)]                 = int(m_config.feature_temperature_sparse_infill.get_at(tool));
    overrides[size_t(FTRole::SolidInfill)]                  = int(m_config.feature_temperature_solid_infill.get_at(tool));
    overrides[size_t(FTRole::TopSolidInfill)]               = int(m_config.feature_temperature_top_solid_infill.get_at(tool));
    overrides[size_t(FTRole::ExternalBridge)]               = int(m_config.feature_temperature_external_bridge.get_at(tool));
    overrides[size_t(FTRole::InternalBridge)]               = int(m_config.feature_temperature_internal_bridge.get_at(tool));
    overrides[size_t(FTRole::Overhang)]                     = int(m_config.feature_temperature_overhang.get_at(tool));
    overrides[size_t(FTRole::SupportStructure)]             = int(m_config.feature_temperature_support_structure.get_at(tool));
    overrides[size_t(FTRole::SupportInterface)]             = int(m_config.feature_temperature_support_interface.get_at(tool));
    overrides[size_t(FTRole::GapFill)]                      = int(m_config.feature_temperature_gap_fill.get_at(tool));
    // The "first layer above supports" pseudo-role is a layer context with
    // spatial scope, resolved below (feature_temperature_first_layer_above_
    // supports) and carried per segment; it is not an extrusion role.

    // Walk the buffer: build the feature timeline from the role markers,
    // with the XY footprint and the owning print object of every feature
    // segment (spatial scope of the first-layer-above-supports context).
    struct SegAux
    {
        float min_x = 0.f, min_y = 0.f, max_x = 0.f, max_y = 0.f;
        bool  has_bbox  = false;
        long  object_id = -1;
    };
    const double filament_diam = m_config.filament_diameter.get_at(tool);
    const float  filament_area = float(M_PI * 0.25 * filament_diam * filament_diam);
    std::vector<FTSegment> segments;
    std::vector<SegAux>    aux;
    std::vector<GCodeExtrusionRole> role_stack;
    float cum_time = 0.f;
    long  current_object = -1;
    FTSegment *current = nullptr;
    for (const CoolingLine *line : lines) {
        if (line->type & CoolingLine::TYPE_FTOBJ) {
            // Object identity marker: the extrusion that follows belongs to
            // this print object.
            current_object = line->ft_object;
            continue;
        }
        if (line->type & CoolingLine::TYPE_EXTRUDE_START) {
            const GCodeExtrusionRole r = CoolingLine::to_extrusion_role(uint32_t(line->type));
            role_stack.emplace_back(r);
            // A role marker is a feature boundary.
            current = nullptr;
        } else if (line->type & CoolingLine::TYPE_EXTRUDE_END) {
            if (! role_stack.empty())
                role_stack.pop_back();
            current = nullptr;
        } else if (line->type & (CoolingLine::TYPE_SET_FAN_SPEED | CoolingLine::TYPE_SET_MIN_FAN_SPEED)) {
            // Dynamic overhang fan override active inside the current feature.
            if (current)
                current->dynamic_fan = true;
        }
        // Attribute the line to an open feature segment.
        if (! role_stack.empty() && ! (line->type & CoolingLine::TYPE_EXTRUDE_END)) {
            if (current == nullptr) {
                FTSegment segment;
                segment.role       = ft_role_from_gcode_extrusion_role(role_stack.back());
                segment.start_time = cum_time;
                segments.emplace_back(segment);
                aux.emplace_back();
                aux.back().object_id = current_object;
                current = &segments.back();
            }
            current->duration += line->time;
            if (line->e_length > 0.f && line->time > 0.f)
                current->flow_mm3s = std::max(current->flow_mm3s, line->e_length / line->time * filament_area);
            if (line->type & (CoolingLine::TYPE_G0 | CoolingLine::TYPE_G1 | CoolingLine::TYPE_G2G3)) {
                // Extend the segment's XY footprint with this move.
                SegAux &a = aux.back();
                if (! a.has_bbox) {
                    a.min_x = line->pos_x_min; a.max_x = line->pos_x_max;
                    a.min_y = line->pos_y_min; a.max_y = line->pos_y_max;
                    a.has_bbox = true;
                } else {
                    a.min_x = std::min(a.min_x, line->pos_x_min);
                    a.min_y = std::min(a.min_y, line->pos_y_min);
                    a.max_x = std::max(a.max_x, line->pos_x_max);
                    a.max_y = std::max(a.max_y, line->pos_y_max);
                }
            }
        } else
            current = nullptr;
        cum_time += line->time;
    }
    // Marker-only segments carry no extrusion time.
    {
        size_t out = 0;
        for (size_t i = 0; i < segments.size(); ++ i)
            if (segments[i].duration > 0.f) {
                segments[out] = segments[i];
                aux[out]      = aux[i];
                ++ out;
            }
        segments.resize(out);
        aux.resize(out);
    }

    // "First layer above supports" is a layer context, not an extrusion
    // role, with SPATIAL scope: the context target applies only to the
    // base-temperature extrusion of the object whose XY footprint overlaps
    // the support material printed below it (owning object identity is
    // matched as well). A support region recorded in a buffer is consumed by
    // the first LATER buffer that extrudes no support material for that
    // object - the layer directly above the support top - and never by the
    // support buffer itself (XY overlap alone cannot distinguish extrusion
    // above a support region from extrusion beside it at the same z).
    // Unconsumed regions stay pending while support for the object keeps
    // printing and get a two-buffer grace afterwards; no M104 is ever
    // emitted ahead of support extrusion.
    const int fas_override = int(m_config.feature_temperature_first_layer_above_supports.get_at(tool));
    const bool fas_active  = fas_override != 0;
    int        fas_target  = 0;
    if (fas_active) {
        bool clamped = false;
        fas_target = ft_resolve_target(fas_override, m_config.feature_temperature_relative.value, base_temp, profile, clamped);
    }
    constexpr float FT_FAS_OVERLAP_EPS = 1e-3f;
    struct FTRegion
    {
        int  target = 0;
        long object_id = -1;
        float min_x = 0.f, min_y = 0.f, max_x = 0.f, max_y = 0.f;
        int  buffers_left = 0;
        bool consumed = false;
    };
    // Objects with support material extruded in this buffer.
    std::set<long> support_objects;
    std::vector<FTRegion> local_regions;
    if (fas_active) {
        for (size_t i = 0; i < segments.size(); ++ i) {
            const FTRole role = segments[i].role;
            if (role != FTRole::SupportStructure && role != FTRole::SupportInterface)
                continue;
            const SegAux &a = aux[i];
            support_objects.insert(a.object_id);
            if (a.has_bbox)
                local_regions.push_back(FTRegion{ fas_target, a.object_id, a.min_x, a.min_y, a.max_x, a.max_y, 2, false });
        }
    }
    std::vector<FTRegion> regions;
    for (const FeatureTemperatureState::SupportRegion &r : m_ft.pending_regions[tool])
        regions.push_back(FTRegion{ r.target, r.object_id, r.min_x, r.min_y, r.max_x, r.max_y, r.buffers_left, false });
    // Qualify object segments against the carried regions: an object
    // qualifies when any of its object-material segments overlaps a matching
    // support region in this support-free-for-that-object buffer; all of its
    // base-temperature object segments in this buffer then receive the
    // context (the whole first object layer above the support).
    if (fas_active) {
        for (size_t i = 0; i < segments.size(); ++ i) {
            const FTRole role = segments[i].role;
            if (role == FTRole::SupportStructure || role == FTRole::SupportInterface)
                continue;
            const long object_id = aux[i].object_id;
            if (role >= FTRole::Count || overrides[size_t(role)] != 0)
                continue; // not a base-temperature candidate
            const SegAux &a = aux[i];
            if (! a.has_bbox)
                continue;
            for (FTRegion &reg : regions) {
                if (reg.consumed || reg.object_id < 0 || reg.object_id != object_id)
                    continue;
                if (support_objects.count(reg.object_id))
                    continue; // support for this object still printing: not above it yet
                if (a.min_x <= reg.max_x + FT_FAS_OVERLAP_EPS && reg.min_x <= a.max_x + FT_FAS_OVERLAP_EPS &&
                    a.min_y <= reg.max_y + FT_FAS_OVERLAP_EPS && reg.min_y <= a.max_y + FT_FAS_OVERLAP_EPS) {
                    segments[i].context_target = fas_target;
                    reg.consumed = true;
                    break;
                }
            }
        }
    }

    // Active temperature carried across buffers. The first scheduled buffer
    // starts at the first-layer temperature when one is configured: the
    // layer-0 preamble left the nozzle there.
    int current_target = base_temp;
    auto active_it = m_ft.current_target.find(tool);
    if (active_it != m_ft.current_target.end())
        current_target = active_it->second;
    else if (layer_id == 1 && m_config.first_layer_temperature.get_at(tool) > 0)
        current_target = int(m_config.first_layer_temperature.get_at(tool));

    // Apply the consumed layer context: base-temperature segments qualified
    // above carry the context target, and the scheduler's model matches the
    // emitted commands: the base-temperature groups of this buffer resolve
    // to it and their own transitions emit the M104 at the exact point it
    // takes effect. A blanket buffer-start command here would pair with the
    // first group's transition and command a temperature no extrusion ever
    // sees.
    // Signed-offset interpretation of the override values (config option
    // feature_temperature_relative): when set, every non-zero value is a
    // signed offset from the normal temperature (+ hotter, - colder) instead
    // of the legacy absolute/offset sign split. The first-layer-above-
    // supports pseudo-role resolves with the same interpretation above.
    std::vector<char> ft_relative(size_t(FTRole::Count), m_config.feature_temperature_relative.value ? 1 : 0);
    FTResult result = feature_temperature_schedule(segments, profile, base_temp, current_target, overrides, ft_relative);
    m_ft.current_target[tool] = result.final_target;

    // Update the pending support regions for the following buffers: consumed
    // regions are dropped; a region whose object still prints support here
    // is carried unchanged (it cannot be above the support yet); an
    // unconsumed region in a support-free buffer uses up one buffer of its
    // two-buffer grace; this buffer's own support regions become pending for
    // the following buffers.
    if (fas_active) {
        std::vector<FeatureTemperatureState::SupportRegion> carried;
        for (const FTRegion &reg : regions) {
            if (reg.consumed)
                continue;
            int buffers_left = reg.buffers_left;
            if (! support_objects.count(reg.object_id))
                -- buffers_left; // support-free buffer: grace consumed
            if (buffers_left > 0)
                carried.push_back(FeatureTemperatureState::SupportRegion{
                    reg.target, reg.object_id, reg.min_x, reg.min_y, reg.max_x, reg.max_y, buffers_left });
        }
        for (const FTRegion &reg : local_regions)
            carried.push_back(FeatureTemperatureState::SupportRegion{
                reg.target, reg.object_id, reg.min_x, reg.min_y, reg.max_x, reg.max_y, reg.buffers_left });
        m_ft.pending_regions[tool] = std::move(carried);
    } else
        m_ft.pending_regions[tool].clear();

    // Map transitions and decision diagnostics back to buffer lines: an
    // insertion lands before the first line whose start time reaches the
    // insertion time.
    size_t t_idx = 0;
    size_t d_idx = 0;
    float  cum_before = 0.f;
    for (const CoolingLine *line : lines) {
        while (t_idx < result.transitions.size() && cum_before >= result.transitions[t_idx].time) {
            const FTTransition &transition = result.transitions[t_idx];
            std::string text = m_writer->set_temperature_unconditional(transition.target, int(tool));
            if (m_config.gcode_comments)
                text += "; FEATURE_TEMP tool=" + std::to_string(tool) + " target=" +
                        std::to_string(transition.target) + " scheduled (predicted)\n";
            insertions.emplace_back(line, std::move(text));
            ++ t_idx;
        }
        while (d_idx < result.decisions.size() && cum_before >= result.decisions[d_idx].start_time) {
            const FTDecision &decision = result.decisions[d_idx];
            if (m_config.gcode_comments) {
                std::string text = "; FEATURE_TEMP " + std::string(ft_role_display_name(decision.role)) +
                    " start=" + std::to_string(decision.start_time) +
                    " duration=" + std::to_string(decision.duration);
                switch (decision.action) {
                case FTAction::Applied: text += " target=" + std::to_string(decision.target) + " applied (predicted): " + decision.reason; break;
                case FTAction::Clamped: text += " target=" + std::to_string(decision.target) + " clamped to printer limits: " + decision.reason; break;
                case FTAction::Skipped: text += " skipped: " + decision.reason; break;
                }
                text += "\n";
                insertions.emplace_back(line, std::move(text));
            }
            ++ d_idx;
        }
        cum_before += line->time;
    }
    // Transitions scheduled between the last line's start time and the buffer
    // end (e.g. a layer-context pre-transition clamped to the buffer tail)
    // would be dropped by the per-line mapping above: attach them to the last
    // line so they fire within this buffer.
    if (! lines.empty())
        while (t_idx < result.transitions.size()) {
            const FTTransition &transition = result.transitions[t_idx];
            std::string text = m_writer->set_temperature_unconditional(transition.target, int(tool));
            if (m_config.gcode_comments)
                text += "; FEATURE_TEMP tool=" + std::to_string(tool) + " target=" +
                        std::to_string(transition.target) + " scheduled at buffer tail (predicted)\n";
            insertions.emplace_back(lines.back(), std::move(text));
            ++ t_idx;
        }
}

// Apply slow down over G-code lines stored in per_extruder_adjustments, enable fan if needed.
// Returns the adjusted G-code.
std::string CoolingBuffer::apply_layer_cooldown(
    // Source G-code for the current layer.
    const std::string                      &gcode,
    // ID of the current layer, used to disable fan for the first n layers.
    size_t                                  layer_id, 
    // Total time of this layer after slow down, used to control the fan.
    float                                   layer_time,
    // Per extruder list of G-code lines and their cool down attributes.
    std::vector<PerExtruderAdjustments>    &per_extruder_adjustments)
{
    // First sort the adjustment lines by of multiple extruders by their position in the source G-code.
    std::vector<const CoolingLine*> lines;
    {
        size_t n_lines = 0;
        for (const PerExtruderAdjustments &adj : per_extruder_adjustments)
            n_lines += adj.lines.size();
        lines.reserve(n_lines);
        for (const PerExtruderAdjustments &adj : per_extruder_adjustments)
            for (const CoolingLine &line : adj.lines)
                lines.emplace_back(&line);
        std::sort(lines.begin(), lines.end(), [](const CoolingLine *ln1, const CoolingLine *ln2) { return ln1->line_start < ln2->line_start; } );
    }
    // Second generate the adjusted G-code.
    std::string new_gcode;
    new_gcode.reserve(gcode.size() * 2);
    // Experimental predictive feature-specific temperature control: run the
    // scheduler on the parsed (post-slowdown, position-sorted) lines and
    // splice the plain non-blocking M104 commands and diagnostic comments in
    // at the scheduled positions below.
    std::vector<std::pair<const CoolingLine*, std::string>> feature_temp_insertions;
    this->schedule_feature_temperatures(gcode, lines, layer_id, feature_temp_insertions);
    size_t feature_temp_idx = 0;
    bool fan_control[ uint8_t(GCodeExtrusionRole::Count)];
    int fan_speeds[ uint8_t(GCodeExtrusionRole::Count)];
    int default_fan_speed[ uint8_t(GCodeExtrusionRole::Count)];
#define EXTRUDER_CONFIG(OPT) m_config.OPT.get_at(m_current_extruder)
#define FAN_CONFIG(OPT) m_config.OPT.is_enabled(m_current_extruder) ? m_config.OPT.get_at(m_current_extruder) : -1
    const int min_fan_speed             = m_config.fan_printer_min_speed;
    assert(min_fan_speed >= 0);
    int initial_default_fan_speed = FAN_CONFIG(default_fan_speed);
    //if default_fan_speed activated, be sure it's at least the mins
    if (initial_default_fan_speed > 0 && initial_default_fan_speed < min_fan_speed)
        initial_default_fan_speed = min_fan_speed;
    // 0 was deprecated, replaced by 1: allow 1 to still be 0 (and it's now deprecated)
    if (initial_default_fan_speed == 1)
        initial_default_fan_speed = 0;
    //initialise the speed array
    for (uint8_t i = 0; i < uint8_t(GCodeExtrusionRole::Count); i++) {
        fan_control[i] = false;
        fan_speeds[i] = 0;
        default_fan_speed[i] = initial_default_fan_speed;
        // 0 was deprecated, replaced by 1: allow 1 to still be 0 (and it's now deprecated)
        if (default_fan_speed[i] == 1) default_fan_speed[i] = 0;
    }
    //set the fan controls
    default_fan_speed[ uint8_t(GCodeExtrusionRole::BridgeInfill)] = FAN_CONFIG(bridge_fan_speed);
    default_fan_speed[ uint8_t(GCodeExtrusionRole::InternalBridgeInfill)] = FAN_CONFIG(internal_bridge_fan_speed);
    default_fan_speed[ uint8_t(GCodeExtrusionRole::TopSolidInfill)] = FAN_CONFIG(top_fan_speed);
    default_fan_speed[ uint8_t(GCodeExtrusionRole::Ironing)] = default_fan_speed[ uint8_t(GCodeExtrusionRole::TopSolidInfill)];
    default_fan_speed[ uint8_t(GCodeExtrusionRole::SupportMaterialInterface)] = FAN_CONFIG(support_material_interface_fan_speed);
    default_fan_speed[ uint8_t(GCodeExtrusionRole::SupportMaterial)] = FAN_CONFIG(support_material_fan_speed);
    default_fan_speed[ uint8_t(GCodeExtrusionRole::ExternalPerimeter)] = FAN_CONFIG(external_perimeter_fan_speed);
    default_fan_speed[ uint8_t(GCodeExtrusionRole::ThinWall)] = default_fan_speed[ uint8_t(GCodeExtrusionRole::ExternalPerimeter)];
    default_fan_speed[ uint8_t(GCodeExtrusionRole::Perimeter)] = FAN_CONFIG(perimeter_fan_speed);
    default_fan_speed[ uint8_t(GCodeExtrusionRole::SolidInfill)] = FAN_CONFIG(solid_infill_fan_speed);
    default_fan_speed[ uint8_t(GCodeExtrusionRole::InternalInfill)] = FAN_CONFIG(infill_fan_speed);
    default_fan_speed[ uint8_t(GCodeExtrusionRole::OverhangPerimeter)] = FAN_CONFIG(overhangs_fan_speed);
    default_fan_speed[ uint8_t(GCodeExtrusionRole::GapFill)] = FAN_CONFIG(gap_fill_fan_speed);
    if (m_config.overhangs_dynamic_fan_speed.is_enabled(m_current_extruder)) {
        //const GraphData graph = m_config.overhangs_dynamic_fan_speed.get_at(m_current_extruder);
        //default_fan_speed[ uint8_t(GCodeExtrusionRole::OverhangPerimeter)] = graph.data().front().y();
        default_fan_speed[ uint8_t(GCodeExtrusionRole::OverhangPerimeter)] =  -1;
    }
    // if disabled, and default is not default
    if (default_fan_speed[uint8_t(GCodeExtrusionRole::TopSolidInfill)] < 0) {
        default_fan_speed[ uint8_t(GCodeExtrusionRole::TopSolidInfill)] = default_fan_speed[ uint8_t(GCodeExtrusionRole::SolidInfill)];
    }
    if (default_fan_speed[uint8_t(GCodeExtrusionRole::SupportMaterialInterface)] < 0) {
        default_fan_speed[ uint8_t(GCodeExtrusionRole::SupportMaterialInterface)] = default_fan_speed[ uint8_t(GCodeExtrusionRole::SupportMaterial)];
    }
    if (default_fan_speed[uint8_t(GCodeExtrusionRole::InternalBridgeInfill)] < 0) {
        default_fan_speed[ uint8_t(GCodeExtrusionRole::InternalBridgeInfill)] = default_fan_speed[ uint8_t(GCodeExtrusionRole::BridgeInfill)];
    }
    // if default is enabled, it takes over the settings that are disabled.
    if (initial_default_fan_speed >= 0) {
        for (int i = 0; i < uint8_t(GCodeExtrusionRole::Count); i++) {
            // this setting is disbaled. As default is not, it will use the default value
            // (but for overhangs that use perimeter/external (they are given by the gcode tags)
            //TODO: a different tag for both
            if (default_fan_speed[i] < 0 && i != uint8_t(GCodeExtrusionRole::OverhangPerimeter)) {
                default_fan_speed[i] = initial_default_fan_speed;
            }
        }
    }
    auto change_extruder_set_fan = [this, layer_id, layer_time, &new_gcode, 
            &fan_control, &fan_speeds, &default_fan_speed, initial_default_fan_speed, min_fan_speed]()
    {
        std::pair<int, int> custom_fan_speed_limits{fan_speeds[0], 100 }; // TODO REVIEW 2.7: min-max. min is min_fan_speed if always on.
        int disable_fan_first_layers = EXTRUDER_CONFIG(disable_fan_first_layers);
        // Is the fan speed ramp enabled?
        int full_fan_speed_layer = EXTRUDER_CONFIG(full_fan_speed_layer);
        if (int(layer_id) >= disable_fan_first_layers) {
            int   max_fan_speed             = EXTRUDER_CONFIG(max_fan_speed);
            float slowdown_below_layer_time = float(EXTRUDER_CONFIG(slowdown_below_layer_time));
            float fan_below_layer_time      = float(EXTRUDER_CONFIG(fan_below_layer_time));
            for (int i = 0; i <  uint8_t(GCodeExtrusionRole::Count); i++) {
                fan_speeds[i] = default_fan_speed[i];
            }
            //fan_speeds[0] carry the current default value. ensure it's not negative.
            //if (initial_default_fan_speed <= 0) {
            //    fan_speeds[0] = 0;
            //}
            if (layer_time < slowdown_below_layer_time && fan_below_layer_time > 0) {
                // Layer time very short. Enable the fan to a full throttle.
                //fan_speed_new = std::max(max_fan_speed, fan_speed_new);
                for (size_t etype_idx = 0; etype_idx < etype_can_increase_fan.size(); etype_idx++) {
                    uint16_t idx = uint8_t(etype_can_increase_fan[etype_idx]);
                    fan_speeds[idx] = std::max(max_fan_speed, fan_speeds[idx]);
                }
                custom_fan_speed_limits.first = fan_speeds[0];
            } else if (layer_time < fan_below_layer_time) {
                // Layer time quite short. Enable the fan proportionally according to the current layer time.
                assert(layer_time >= slowdown_below_layer_time);
                double t = (layer_time - slowdown_below_layer_time) / (fan_below_layer_time - slowdown_below_layer_time);
                for (size_t etype_idx = 0; etype_idx < etype_can_increase_fan.size(); etype_idx++) {
                    uint16_t idx = uint8_t(etype_can_increase_fan[etype_idx]);
                    if (fan_speeds[idx] < max_fan_speed && fan_speeds[idx] >=0) // if max speed is lower, this will reduce speed, so don't do it.
                        fan_speeds[idx] = std::clamp(int(t * (fan_speeds[idx] < 0 ? 0 : fan_speeds[idx]) + (1. - t) * max_fan_speed + 0.5), 0, 100);
                }
                custom_fan_speed_limits.first = fan_speeds[0];
            }

            // Is the fan speed ramp enabled?
            int full_fan_speed_layer = EXTRUDER_CONFIG(full_fan_speed_layer);
            // When ramping up fan speed from disable_fan_first_layers to full_fan_speed_layer, if disable_fan_first_layers is zero,
            // the not-fan layer is a hypothetical -1 layer.
            if (int(layer_id) >= disable_fan_first_layers && int(layer_id) + 1 < full_fan_speed_layer) {
                // Ramp up the fan speed from disable_fan_first_layers to full_fan_speed_layer.
                float factor = float(int(layer_id + 1) - disable_fan_first_layers) / float(full_fan_speed_layer - disable_fan_first_layers);
                for (size_t etype_idx = 0; etype_idx < etype_can_ramp_up_fan.size(); etype_idx++) {
                    uint16_t idx = uint8_t(etype_can_ramp_up_fan[etype_idx]);
                    if (fan_speeds[idx] > 0) {
                        fan_speeds[idx] = std::clamp(int(float(fan_speeds[idx] < 0 ? 0 : fan_speeds[idx]) * factor + 0.01f), 0, 100);
                    }
                }
                custom_fan_speed_limits.second = fan_speeds[0];
            }
            //only activate fan control if the fan speed is higher than min
            fan_control[0] = fan_speeds[0] >= 0;
            for (size_t i = 1; i < uint8_t(GCodeExtrusionRole::Count); i++) {
                fan_control[i] = fan_speeds[i] >= 0;
            }

            // if bridge_fan is disabled, it takes the value of default_fan
            if (!fan_control[uint8_t(GCodeExtrusionRole::BridgeInfill)] && fan_control[0]) {
                fan_control[uint8_t(GCodeExtrusionRole::BridgeInfill)] = true;
                fan_speeds[uint8_t(GCodeExtrusionRole::BridgeInfill)] = fan_speeds[0];
            }

            // if internal_bridge_fan is disabled, it takes the value of bridge_fan
            if (!fan_control[ uint8_t(GCodeExtrusionRole::InternalBridgeInfill)] && fan_control[ uint8_t(GCodeExtrusionRole::BridgeInfill)]) {
                fan_control[ uint8_t(GCodeExtrusionRole::InternalBridgeInfill)] = true;
                fan_speeds[ uint8_t(GCodeExtrusionRole::InternalBridgeInfill)] = fan_speeds[ uint8_t(GCodeExtrusionRole::BridgeInfill)];
            }

            // if external_perimeter_fan is disabled, it takes the value of perimeter_fan
            if (!fan_control[ uint8_t(GCodeExtrusionRole::ExternalPerimeter)] && fan_control[ uint8_t(GCodeExtrusionRole::Perimeter)]) {
                fan_control[ uint8_t(GCodeExtrusionRole::ExternalPerimeter)] = true;
                fan_speeds[ uint8_t(GCodeExtrusionRole::ExternalPerimeter)] = fan_speeds[ uint8_t(GCodeExtrusionRole::Perimeter)];
            }

            // if top_fan is disabled, it takes the value of solid_fan
            if (!fan_control[ uint8_t(GCodeExtrusionRole::TopSolidInfill)] && fan_control[ uint8_t(GCodeExtrusionRole::SolidInfill)]) {
                fan_control[ uint8_t(GCodeExtrusionRole::TopSolidInfill)] = true;
                fan_speeds[ uint8_t(GCodeExtrusionRole::TopSolidInfill)] = fan_speeds[ uint8_t(GCodeExtrusionRole::SolidInfill)];
            }

        } else { // fan disabled
            fan_control[0] = true;
            fan_speeds[0] = 0;
            for (int i = 1; i < uint8_t(GCodeExtrusionRole::Count); i++) {
                fan_control[i] = false;
                fan_speeds[i] = 0;
            }
            custom_fan_speed_limits.second = 0;
        }
        // apply min fan speed, after the eventual speedup.
        for (uint8_t i = 1; i < uint8_t(GCodeExtrusionRole::Count); i++) {
            if (fan_control[i] && fan_speeds[i] > 0) {
                fan_speeds[i] = std::max(fan_speeds[i], min_fan_speed);
            }
        }
        if (fan_speeds[0] != m_fan_speed && fan_control[0]) {
            m_fan_speed = fan_speeds[0];
            new_gcode += GCodeWriter::set_fan(m_config, m_current_extruder, m_fan_speed, std::string("set fan for new extruder"));
        }
        custom_fan_speed_limits.first = std::min(custom_fan_speed_limits.first, custom_fan_speed_limits.second);
        return custom_fan_speed_limits;
    };
    //set to know all fan modifiers that can be applied ( TYPE_BRIDGE_FAN_END, TYPE_TOP_FAN_START, TYPE_SUPP_INTER_FAN_START, TYPE_EXTERNAL_PERIMETER).
    std::vector<GCodeExtrusionRole> extrude_tree;
    const char         *pos               = gcode.c_str();
    int                 current_feedrate  = 0;
    int                 stored_fan_speed  = m_fan_speed < 0 ? 0 : m_fan_speed;
    int                 current_fan_speed = -1;
    int                 override_fan_speed = -1;
    int                 override_min_fan_speed = -1;
    const std::string   comment_speed = m_config.gcode_comments ? " ; speed changed by the cooling algorithm" : "";
    std::pair<int,int> fan_speed_limits = change_extruder_set_fan();
    bool speed_need_set = false;
    for (const CoolingLine *line : lines) {
        const char *line_start  = gcode.c_str() + line->line_start;
        const char *line_end    = gcode.c_str() + line->line_end;
        bool fan_need_set = false;
        if (line_start > pos) {
            new_gcode.append(pos, line_start - pos);
            const char *fpos = strstr(new_gcode.data() + new_gcode.size() - (line_start - pos), " F");
            speed_need_set = fpos != nullptr;
        }
        // Splice in the scheduled feature-temperature M104 commands and
        // diagnostic comments ahead of the line they were scheduled for.
        for (; feature_temp_idx < feature_temp_insertions.size() && feature_temp_insertions[feature_temp_idx].first == line; ++ feature_temp_idx)
            new_gcode += feature_temp_insertions[feature_temp_idx].second;
        if (line->type & CoolingLine::TYPE_SET_TOOL) {
            if (line->new_tool != m_current_extruder) {
                m_current_extruder = line->new_tool;
                fan_speed_limits = change_extruder_set_fan();
            }
            //write line if it's not a cooling marker comment
            if (!boost::starts_with(line_start, ";_")) {
                new_gcode.append(line_start, line_end - line_start);
            }
        } else if (line->type & CoolingLine::TYPE_STORE_FOR_WT) {
            stored_fan_speed = m_fan_speed < 0 ? 0 : m_fan_speed;
        } else if (line->type & CoolingLine::TYPE_RESTORE_AFTER_WT) {
            new_gcode += GCodeWriter::set_fan(m_config, m_current_extruder, stored_fan_speed, "restore fan after wipe tower");
        } else if (line->type & CoolingLine::TYPE_EXTRUDE_START) {
            assert(CoolingLine::to_extrusion_role(uint32_t(line->type)) != GCodeExtrusionRole::None);
            extrude_tree.push_back(CoolingLine::to_extrusion_role(uint32_t(line->type)));
            fan_need_set = true;
        } else if (line->type & CoolingLine::TYPE_SET_MIN_FAN_SPEED) {
            override_min_fan_speed = std::clamp(line->fan_speed, fan_speed_limits.first, fan_speed_limits.second);
            fan_need_set = true;
        } else if (line->type & CoolingLine::TYPE_RESET_MIN_FAN_SPEED){
            override_min_fan_speed = -1;
            fan_need_set = true;
        } else if (line->type & CoolingLine::TYPE_SET_FAN_SPEED) {
            override_fan_speed = std::clamp(line->fan_speed, fan_speed_limits.first, fan_speed_limits.second);
            fan_need_set = true;
        } else if (line->type & CoolingLine::TYPE_RESET_FAN_SPEED){
            override_fan_speed = -1;
            fan_need_set = true;
        } else if (line->type & CoolingLine::TYPE_EXTRUDE_END) {
            assert(extrude_tree.size() > 0);
            if (extrude_tree.size() > 0) {
                extrude_tree.pop_back();
                fan_need_set = true;
            }
        } else if (line->type &
                   (CoolingLine::TYPE_ADJUSTABLE | CoolingLine::TYPE_ADJUSTABLE_EMPTY |
                    CoolingLine::TYPE_ADJUSTABLE_MAYBE | CoolingLine::TYPE_WIPE | CoolingLine::TYPE_HAS_F)) {

            // Find the start of a comment, or roll to the end of line.
            const char *end = line_start;
            for (; end < line_end && *end != ';'; ++ end);
            // Find the 'F' word.
            const char *fpos            = strstr(line_start + 2, " F") + 2;
            int         new_feedrate    = current_feedrate;
            // Modify the F word of the current G-code line.
            bool        modify          = false;
            // Remove the F word from the current G-code line.
            bool        remove          = false;
            assert(fpos != nullptr);
            if (line->slowdown) {
                new_feedrate = int(floor(60. * line->feedrate + 0.5));
            } else {
                // auto res =
                std::from_chars(fpos, line_end, new_feedrate);
            }
            if (new_feedrate == current_feedrate && !speed_need_set) {
                // No need to change the F value.
                if ((line->type &
                     (CoolingLine::TYPE_ADJUSTABLE | CoolingLine::TYPE_ADJUSTABLE_EMPTY |
                      CoolingLine::TYPE_ADJUSTABLE_MAYBE | CoolingLine::TYPE_WIPE)) ||
                    !line->has_move) {
                    // Feedrate does not change and this line does not move the print head. Skip the complete G-code
                    // line including the G-code comment.
                    end = line_end;
                } else {
                    // Remove the feedrate from the G0/G1 line. The G-code line may become empty!
                    remove = true;
                }
            } else if (line->slowdown) {
                // The F value will be overwritten.
                modify = true;
            } else {
                // The F value is different from current_feedrate, but not slowed down, thus the G-code line will not be modified.
                // Emit the line without the comment.
                new_gcode.append(line_start, end - line_start);
                current_feedrate = new_feedrate;
                speed_need_set = false;
            }
            if (modify || remove) {
                if (modify) {
                    // Replace the feedrate.
                    new_gcode.append(line_start, fpos - line_start);
                    current_feedrate = new_feedrate;
                    char buf[64];
                    sprintf(buf, "%d", int(current_feedrate));
                    new_gcode += buf;
                    speed_need_set = false;
                } else /*if (remove)*/ {
                    assert(!speed_need_set);
                    // Remove the feedrate word.
                    const char *f = fpos;
                    // Roll the pointer before the 'F' word.
                    for (f -= 2; f > line_start && (*f == ' ' || *f == '\t'); -- f);
                    // Append up to the F word, without the trailing whitespace.
                    //but only if there are something else than a simple "G1" (F is always put at the end of a G1 command)
                    if (f - line_start > 2)
                        new_gcode.append(line_start, f - line_start + 1);
                }
                // Skip the non-whitespaces of the F parameter up the comment or end of line.
                for (; fpos != end && *fpos != ' ' && *fpos != ';' && *fpos != '\n'; ++ fpos);
                // Append the rest of the line without the comment.
                if (remove && (fpos == end || *fpos == '\n') && (new_gcode == "G1" || boost::ends_with(new_gcode, "\nG1"))) {
                    // The G-code line only contained the F word, now it is empty. Remove it completely including the comments.
                    new_gcode.resize(new_gcode.size() - 2);
                    end = line_end;
                } else {
                    // The G-code line may not be empty yet. Emit the rest of it.
                    new_gcode.append(fpos, end - fpos);
                }
            }
            // Process the rest of the line.
            if (end < line_end) {
                if (line->type &
                    (CoolingLine::TYPE_ADJUSTABLE | CoolingLine::TYPE_ADJUSTABLE_EMPTY |
                     CoolingLine::TYPE_ADJUSTABLE_MAYBE | CoolingLine::TYPE_WIPE)) {
                    // Process comments, remove ";_EXTRUDE_SET_SPEED", ";_EXTRUDE_SET_SPEED_MAYBE", ";_WIPE"
                    std::string comment(end, line_end);
                    if (line->type & (CoolingLine::TYPE_ADJUSTABLE_MAYBE)) {
                        if (comment == ";_EXTRUDE_SET_SPEED_MAYBE") {
                            comment.clear();
                        } else {
                            boost::replace_all(comment, "_EXTRUDE_SET_SPEED_MAYBE", "");
                        }
                    } else if (line->type & (CoolingLine::TYPE_ADJUSTABLE_EMPTY)) {
                        if (comment == ";_EXTRUDE_SET_SPEED_MAYBE") {
                            comment.clear();
                        } else {
                            boost::replace_all(comment, "_EXTRUDE_SET_SPEED_MAYBE", "");
                            boost::replace_all(comment, "_EXTRUDE_SET_SPEED", "");
                        }
                    } else {
                        if (comment == ";_EXTRUDE_SET_SPEED") {
                            comment.clear();
                        } else {
                            boost::replace_all(comment, "_EXTRUDE_SET_SPEED", "");
                        }
                    }
                    if (line->type & CoolingLine::TYPE_WIPE) {
                        if (comment == ";_WIPE") {
                            comment.clear();
                        } else {
                            boost::replace_all(comment, "_WIPE", "");
                        }
                    }
                    assert((comment.empty() && new_gcode.back() == '\n') ||
                           (!comment.empty() && comment.back() == '\n' && new_gcode.back() != '\n'));
                    new_gcode += comment;
                } else {
                    assert((new_gcode.back() == '\n' && line_end == end) ||
                           (new_gcode.back() != '\n' && (*(line_end - 1)) == '\n'));
                    // Just attach the rest of the source line.
                    new_gcode.append(end, line_end - end);
                }
            }
            if (modify) {
                if (!comment_speed.empty()) {
                    assert(new_gcode.back() == '\n');
                    new_gcode.resize(new_gcode.size() - 1);
                    new_gcode.append(comment_speed);
                    new_gcode.append("\n");
                }
            }
        } else if (line->type == CoolingLine::TYPE_ADJUSTABLE_EMPTY) {
            // nothing useful, don't write it (an extrusion that don't move because it wasn't printed as it's too small).
            if (m_config.gcode_comments) {
                std::string deleted(line_start, line_end - line_start);
                boost::replace_all(deleted, "\n", "");
            }
        } else {
            new_gcode.append(line_start, line_end - line_start);
        }
        if (fan_need_set) {
            if (override_fan_speed >= 0 && override_fan_speed > current_fan_speed) {
                current_fan_speed = override_fan_speed;
                new_gcode += GCodeWriter::set_fan(m_config, m_current_extruder, current_fan_speed, "set override fan");
            } else {
                //use the most current fan
                bool fan_set = false;
                for (size_t i = extrude_tree.size() - 1; i < extrude_tree.size(); --i) {
                    // if not overhangs, then get the previous one (perimeter or external perimeter)
                    //if(override_min_fan_speed > 0 && extrude_tree[i] == GCodeExtrusionRole::OverhangPerimeter)
                    //    continue;
                    if (fan_control[uint8_t(extrude_tree[i])]) {
                        if (std::max(override_min_fan_speed, fan_speeds[uint8_t(extrude_tree[i])]) != current_fan_speed) {
                            if (fan_speeds[uint8_t(extrude_tree[i])] >= 0) {
                                current_fan_speed = fan_speeds[uint8_t(extrude_tree[i])];
                            }
                            std::string comment;
                            if (override_min_fan_speed > current_fan_speed) {
                                current_fan_speed = override_min_fan_speed;
                                comment = "set override fan";
                            } else {
                                comment = std::string("set fan for ") + gcode_extrusion_role_to_string((extrude_tree[i]));
                            }
                            new_gcode += GCodeWriter::set_fan(m_config, m_current_extruder, current_fan_speed,
                                                              comment);
                        }
                        fan_set = true;
                        break;
                    }
                }
                if (!fan_set && m_fan_speed >= 0) {
                    if (std::max(override_min_fan_speed, m_fan_speed) != current_fan_speed &&
                        (default_fan_speed[0] >= 0 || current_fan_speed > 0)) {
                        current_fan_speed = m_fan_speed;
                        std::string comment;
                        if (override_min_fan_speed > current_fan_speed) {
                            current_fan_speed = override_min_fan_speed;
                            comment = "set override fan";
                        } else {
                            comment = "set default fan";;
                        }
                        // return to default
                        new_gcode += GCodeWriter::set_fan(m_config, m_current_extruder,
                                                          current_fan_speed < 0 ? 0 : current_fan_speed, comment);
                    }
                    fan_set = true;
                }
            }
            fan_need_set = false;
        }
        pos = line_end;
    }
#undef EXTRUDER_CONFIG
#undef FAN_CONFIG
    const char *gcode_end = gcode.c_str() + gcode.size();
    if (pos < gcode_end)
        new_gcode.append(pos, gcode_end - pos);

    // There should be no empty G1 lines emitted.
    assert(new_gcode.find("G1\n") == std::string::npos);
    return new_gcode;
}

} // namespace Slic3r
