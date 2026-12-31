///|/ Copyright (c) Prusa Research 2016 - 2023 Vojtěch Bubník @bubnikv, Lukáš Matěna @lukasmatena, Lukáš Hejl @hejllukas, Oleksandra Iushchenko @YuSanka
///|/ Copyright (c) 2021 Raphael Sobik
///|/ Copyright (c) 2021 Martin Budden
///|/ Copyright (c) 2020 Paul Arden @ardenpm
///|/ Copyright (c) 2016 Joseph Lenox @lordofhyphens
///|/ Copyright (c) 2016 Chow Loong Jin @hyperair
///|/ Copyright (c) Slic3r 2014 - 2015 Alessandro Ranellucci @alranel
///|/ Copyright (c) 2015 Maksim Derbasov @ntfshard
///|/ Copyright (c) 2015 Maciej Dębski
///|/ Copyright (c) 2015 Alexander Rössler @machinekoder
///|/
///|/ PrusaSlicer is released under the terms of the AGPLv3 or higher
///|/
#include "GCodeWriter.hpp"
#include "../CustomGCode.hpp"

#include "LocalesUtils.hpp"

#include <boost/lexical_cast.hpp>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <string_view>
#include <boost/math/special_functions/pow.hpp>
#ifdef __APPLE__
    #include <boost/spirit/include/karma.hpp>
#endif

#define FLAVOR_IS(val) this->m_config.gcode_flavor.value == val
#define FLAVOR_IS_NOT(val) this->m_config.gcode_flavor.value != val
// TODO: switch to gcodeformatter classes
#define COMMENT(comment) if (this->m_config.gcode_comments.value && !comment.empty()) gcode << " ; " << comment;
#define PRECISION(val, precision) to_string_nozero(val, precision)
#define XYZ_NUM(val) PRECISION(val, this->m_config.gcode_precision_xyz.value)
#define FLOAT_PRECISION(val, precision) std::defaultfloat << std::setprecision(precision) << (val)
#define F_NUM(val) FLOAT_PRECISION(val, 8)
#define E_NUM(val) PRECISION(val, this->m_config.gcode_precision_e.value)
using namespace std::string_view_literals;

namespace Slic3r {
    
// static
bool GCodeWriter::supports_separate_travel_acceleration(GCodeFlavor flavor)
{
    return (flavor == gcfRepetier || flavor == gcfMarlinFirmware ||  flavor == gcfRepRap);
}

std::string GCodeWriter::get_default_pause_gcode(const GCodeConfig &config)
{
    if (config.pause_print_gcode.value.empty()) {
        if (config.gcode_flavor.value == GCodeFlavor::gcfKlipper) {
            return "PAUSE";
        } else if (config.gcode_flavor.value == GCodeFlavor::gcfRepRap || config.gcode_flavor.value == GCodeFlavor::gcfMarlinLegacy /*prusa only*/) {
            return "M601";
        } else {
            // no pause command for other firmware, for what i am aware. Please submit a pullrequest or issue if they change.
            return "";
        }
    } else {
        return config.pause_print_gcode.value;
    }
}

std::string GCodeWriter::get_default_color_change_gcode(const GCodeConfig &config)
{
    if (config.color_change_gcode.value.empty()) {
        if (config.gcode_flavor.value == GCodeFlavor::gcfRepRap || config.gcode_flavor.value == GCodeFlavor::gcfMarlinLegacy ||
            config.gcode_flavor.value == GCodeFlavor::gcfMarlinFirmware || config.gcode_flavor.value == GCodeFlavor::gcfSmoothie) {
            return "M600";
        } else {
            // no pause command for other firmware, for what i am aware. Please submit a pullrequest or issue if they change.
            return "";
        }
    } else {
        return config.color_change_gcode.value;
    }
}

void GCodeWriter::reset() {
    *this = GCodeWriter{};
}

void GCodeWriter::apply_print_config(const PrintConfig &print_config)
{
    this->m_config.apply(print_config, true);
    m_extrusion_axis = get_extrusion_axis(this->m_config);
    m_single_extruder_multi_material = print_config.single_extruder_multi_material.value;
    m_formatter = GCodeFormatter(this->m_config.gcode_precision_xyz.value, this->m_config.gcode_precision_e.value);
    // Phase 2 (intelligent Z motion): cache the machine velocity limits for generation-time
    // enforcement. Enforcement is active only in machine_limits_usage == Limits; in
    // EmitToGCode / TimeEstimateOnly / Ignore the emitted feedrates stay untouched (legacy
    // behavior). The vectors are [normal, silent] estimator-mode indexed; the generator has no
    // estimator mode, so use the [normal] entry (index 0), like the M201/M203 envelope emission.
    // A missing/empty vector or a zero value means "no limit" (same convention as the estimator).
    // Since the Labs page the enforcement is additionally gated by an explicit opt-in option
    // (zmotion_enforce_machine_limits, default off), so an existing Limits-mode profile keeps its
    // legacy feedrates until the user turns it on.
    this->m_enforce_machine_limits = (print_config.machine_limits_usage.value == MachineLimitsUsage::Limits)
                                  && print_config.zmotion_enforce_machine_limits.value;
    auto feedrate_limit = [](const ConfigOptionFloats &opt) -> double {
        return (opt.empty() || opt.get_at(0) < 0.) ? 0. : opt.get_at(0);
    };
    this->m_machine_x_feedrate_limit = feedrate_limit(print_config.machine_max_feedrate_x);
    this->m_machine_y_feedrate_limit = feedrate_limit(print_config.machine_max_feedrate_y);
    this->m_machine_z_feedrate_limit = feedrate_limit(print_config.machine_max_feedrate_z);
}

void GCodeWriter::apply_print_region_config(const PrintRegionConfig& print_region_config)
{
    m_region_config = &print_region_config;
}

Vec2d GCodeWriter::current_tool_offset() const {
    if (this->tool()) {
        return this->tool()->xy_offset();
    }
    return Vec2d { 0, 0 };
}

std::vector<uint16_t> GCodeWriter::extruder_ids() const {
    std::vector<uint16_t> out;
    out.reserve(m_extruders.size());
    for (const Extruder& e : m_extruders)
        out.push_back(e.id());
    return out;
}

std::vector<uint16_t> GCodeWriter::mill_ids() const {
    std::vector<uint16_t> out;
    out.reserve(m_millers.size());
    for (const Tool& e : m_millers)
        out.push_back(e.id());
    return out;
}

uint16_t GCodeWriter::first_mill() const {
    if (m_millers.empty()) {
        uint16_t max = 0;
        for (const Extruder& e : m_extruders)
            max = std::max(max, e.id());
        max++;
        return (uint16_t)max;
    } else return m_millers.front().id();
}
bool GCodeWriter::tool_is_extruder() const {
    return m_tool && m_tool->id() < first_mill();
}
const Tool* GCodeWriter::get_tool(uint16_t id) const{
    for (const Extruder& e : m_extruders)
        if (id == e.id())
            return &e;
    for (const Tool& e : m_millers)
        if (id == e.id())
            return &e;
    return nullptr;
}

void GCodeWriter::set_extruders(std::vector<uint16_t> extruder_ids)
{
    std::sort(extruder_ids.begin(), extruder_ids.end());
    m_extruders.clear();
    m_extruders.reserve(extruder_ids.size());
    for (uint16_t extruder_id : extruder_ids)
        m_extruders.emplace_back(Extruder(extruder_id, this->m_config));

    /*  we enable support for multiple extruder if any extruder greater than 0 is used
        (even if prints only uses that one) since we need to output Tx commands
        first extruder has index 0 */
    if(!extruder_ids.empty() && !this->multiple_extruders)
        this->multiple_extruders = (*std::max_element(extruder_ids.begin(), extruder_ids.end())) > 0;
}

void GCodeWriter::set_mills(std::vector<uint16_t> mill_ids)
{
    std::sort(mill_ids.begin(), mill_ids.end());
    m_millers.clear();
    m_millers.reserve(mill_ids.size());
    for (uint16_t mill_id : mill_ids) {
        m_millers.emplace_back(Mill(mill_id, this->m_config));
    }

    /*  we enable support for multiple extruder */
    this->multiple_extruders = this->multiple_extruders || !mill_ids.empty();
}

std::string GCodeWriter::preamble()
{
    std::ostringstream gcode;
    
    if (FLAVOR_IS_NOT(gcfMakerWare)) {
        gcode << "G21 ; set units to millimeters\n";
        gcode << "G90 ; use absolute coordinates\n";
    }
    if (FLAVOR_IS(gcfSprinter) ||
        FLAVOR_IS(gcfRepRap) ||
        FLAVOR_IS(gcfMarlinLegacy) ||
        FLAVOR_IS(gcfMarlinFirmware) ||
        FLAVOR_IS(gcfKlipper) ||
        FLAVOR_IS(gcfTeacup) ||
        FLAVOR_IS(gcfRepetier) ||
        FLAVOR_IS(gcfSmoothie)
    )
    {
        if (this->m_config.use_relative_e_distances) {
            gcode << "M83 ; use relative distances for extrusion\n";
        } else {
            gcode << "M82 ; use absolute distances for extrusion\n";
        }
        gcode << this->reset_e(true);
    }
    
    return gcode.str();
}

std::string GCodeWriter::postamble() const
{
    std::ostringstream gcode;
    if (FLAVOR_IS(gcfMachinekit))
          gcode << "M2 ; end of program\n";
    return gcode.str();
}


void GCodeWriter::set_pressure_advance(double pa) {
    m_current_pressure_advance = pa;
}

void GCodeWriter::_write_pressure_advance(std::string &gcode) {
    if (m_current_pressure_advance != m_last_pressure_advance && m_current_pressure_advance >= 0) {
        gcode += write_pressure_advance(m_current_pressure_advance);
    }
}

std::string GCodeWriter::write_pressure_advance(double pa) {
    if (pa < 0)
        return "";
    std::string gcode;
    std::string_view comment = " ; Pressure advance value "sv;
    int16_t tool_id = -1;
    if (m_tool) {
        tool_id = m_tool->id();
    }
    m_last_pressure_advance = pa;
    if (FLAVOR_IS(gcfRepRap) || FLAVOR_IS(gcfSprinter)) {
        if (tool_id >= 0 && !this->m_config.single_extruder_multi_material.value) {
            gcode += "M572 D" + std::to_string(tool_id) + " S" + to_string_nozero(pa, 4);
        } else {
            // is it possible to have no tool id? or a -1 is possible?
            gcode = std::string("M572 S") + to_string_nozero(pa, 4);
        }
    } else if (FLAVOR_IS(gcfKlipper)) {
        gcode = std::string("SET_PRESSURE_ADVANCE ADVANCE=") + to_string_nozero(pa, 4);
        if (this->m_config.tool_name.size() > tool_id && !this->m_config.tool_name.get_at(tool_id).empty()) {
            gcode += std::string(" EXTRUDER=") + this->m_config.tool_name.get_at(tool_id);
            } else if(tool_id > 0){
                gcode += std::string(" EXTRUDER=extruder") + std::to_string(tool_id);
            } else {
                gcode += std::string(" EXTRUDER=extruder");
        }
    } else {
        // if (FLAVOR_IS(gcfMarlinFirmware) || FLAVOR_IS(gcfMarlinLegacy))
        gcode += "M900 K" + to_string_nozero(pa, 4);
    }
    if (this->m_config.gcode_comments) {
        gcode += comment;
    }
    gcode += "\n";
    return gcode;
}

std::string GCodeWriter::set_temperature(const int16_t temperature, bool wait, int tool)
{
    //use m_tool if tool isn't set
    if (tool < 0 && m_tool != nullptr)
        tool = m_tool->id();

    //add offset
    int16_t temp_w_offset = temperature;
    temp_w_offset += int16_t(get_tool(tool)->temp_offset());
    temp_w_offset = std::max(int16_t(0), std::min(int16_t(2000), temp_w_offset));

    // gcfMakerWare and gcfSailfish can't wait for temp
    if ((FLAVOR_IS(gcfMakerWare) || FLAVOR_IS(gcfSailfish)))
        wait = false;

    // temp_w_offset has an effective minimum value of 0, so this cast is safe.
    if (m_last_temperature_with_offset == temp_w_offset && (!wait || m_last_temperature_with_offset_waited))
        return "";
    
    // some firmwares need to emit temp to wait for temp
    bool need_emit_temp = m_last_temperature_with_offset != temp_w_offset;
    bool can_M109 = FLAVOR_IS_NOT(gcfTeacup) && FLAVOR_IS_NOT(gcfRepRap);
    if (wait && can_M109) {
        need_emit_temp = true;
    }

    std::ostringstream gcode;
    // emit temp (and sometimes wait)
    if (need_emit_temp) {
        std::string_view code, comment;
        if (wait && can_M109) {
            code = "M109"sv;
            comment = "set temperature and wait for it to be reached"sv;
        } else {
            if (FLAVOR_IS(gcfRepRap)) { // M104 is deprecated on RepRapFirmware
                code = "G10"sv;
            } else {
                code = "M104"sv;
            }
            comment = "set temperature"sv;
        }

        gcode << code;
        if (FLAVOR_IS(gcfMach3) || FLAVOR_IS(gcfMachinekit)) {
            gcode << " P";
        } else if (FLAVOR_IS(gcfRepRap)) {
            gcode << " P" << tool << " S";
        } else if (wait && (FLAVOR_IS(gcfMarlinFirmware) || FLAVOR_IS(gcfMarlinLegacy)) &&
                   temp_w_offset < m_last_temperature_with_offset) {
            gcode << " R"; // marlin doesn't wait with S if it's a cooling change, it needs a R
        } else {
            gcode << " S";
        }
        gcode << temp_w_offset;
        bool multiple_tools = this->multiple_extruders && !m_single_extruder_multi_material;
        if (tool != -1 && (multiple_tools || FLAVOR_IS(gcfMakerWare) || FLAVOR_IS(gcfSailfish)) &&
            FLAVOR_IS_NOT(gcfRepRap)) {
            gcode << " T" << tool;
        }
        if (this->m_config.gcode_comments && !comment.empty()) {
            gcode << " ; " << comment;
        }
        gcode << "\n";
    }
    // emit wait (for  gcfTeacup, gcfRepRap, gcfNematX)
    if (wait && !can_M109) {
        if ((FLAVOR_IS(gcfTeacup) || FLAVOR_IS(gcfRepRap))) {
            gcode << "M116";
            if (this->m_config.gcode_comments) {
                gcode << " ; wait for temperature to be reached";
            }
            gcode << "\n";
        }
    }
    // update internal var to prevent repeat
    m_last_temperature = temperature;
    m_last_temperature_with_offset = temp_w_offset;
    m_last_temperature_with_offset_waited  = wait;
    return gcode.str();
}

std::string GCodeWriter::set_temperature_unconditional(const int16_t temperature, int tool)
{
    // Invalidate the de-duplication cache so set_temperature() emits the
    // command; set_temperature() then re-syncs the cache to the new target.
    m_last_temperature_with_offset         = -1;
    m_last_temperature_with_offset_waited  = false;
    return this->set_temperature(temperature, false, tool);
}

std::string GCodeWriter::set_bed_temperature(uint32_t temperature, bool wait)
{
    if (temperature == m_last_bed_temperature && (! wait || m_last_bed_temperature_reached))
        return {};

    m_last_bed_temperature = temperature;
    m_last_bed_temperature_reached = wait;

    std::string_view code, comment;
    if (wait && FLAVOR_IS_NOT(gcfTeacup)) {
        if (FLAVOR_IS(gcfMakerWare) || FLAVOR_IS(gcfSailfish)) {
            code = "M109"sv;
        } else {
            code = "M190"sv;
        }
        comment = "set bed temperature and wait for it to be reached"sv;
    } else {
        code = "M140"sv;
        comment = "set bed temperature"sv;
    }

    std::ostringstream gcode;
    gcode << code << " ";
    if (FLAVOR_IS(gcfMach3) || FLAVOR_IS(gcfMachinekit)) {
        gcode << "P";
    } else {
        gcode << "S";
    }
    gcode << temperature;
    if (this->m_config.gcode_comments && !comment.empty()) {
         gcode << " ; " << comment;
    }
    gcode << "\n";

    if (FLAVOR_IS(gcfTeacup) && wait) {
        gcode << "M116";
        if (this->m_config.gcode_comments) {
            gcode << " ; wait for temperature to be reached";
        }
        gcode << "\n";
    }

    return gcode.str();
}

std::string GCodeWriter::set_chamber_temperature(uint32_t temperature, bool wait)
{
    if (temperature == m_last_chamber_temperature && !wait)
        return std::string();

    if (FLAVOR_IS(gcfMarlinFirmware) || FLAVOR_IS(gcfRepRap) || FLAVOR_IS(gcfMachinekit)) {
        // ok
    } else {
        return std::string();
    }

    m_last_chamber_temperature = temperature;

    std::string code, comment;
    if (wait) {
        code = "M191";
        comment = "set chamber temperature and wait for it to be reached";
    } else {
        code = "M141";
        comment = "set chamber temperature";
    }
    
    std::ostringstream gcode;
    gcode << code << " " << "S" << temperature;
    if (this->m_config.gcode_comments && !comment.empty()) {
        gcode << " ; " << comment;
    }
    gcode << "\n";
    
    return gcode.str();
}

void GCodeWriter::set_acceleration(uint32_t acceleration)
{
    if (acceleration == 0 || acceleration == m_current_acceleration)
        return;

    m_current_acceleration = acceleration;
}

void GCodeWriter::set_travel_acceleration(uint32_t acceleration)
{
    //only gcfMarlinFirmware and gcfRepRap can use the travel accel
    // so for the other, override the current accel
    if (FLAVOR_IS_NOT(gcfMarlinFirmware) && FLAVOR_IS_NOT(gcfRepRap))
        set_acceleration(acceleration);

    if (acceleration == m_current_travel_acceleration)
        return;

    m_current_travel_acceleration = acceleration;
}

uint32_t GCodeWriter::get_acceleration() const
{
    return m_current_acceleration;
}

std::string GCodeWriter::write_acceleration(){
    std::ostringstream gcode;
    bool need_write_travel_accel = (FLAVOR_IS(gcfMarlinFirmware) || FLAVOR_IS(gcfRepRap)) &&
                                   m_current_travel_acceleration != m_last_travel_acceleration;
    bool need_write_main_accel = m_current_acceleration != m_last_acceleration &&
                                 m_current_acceleration != 0;
    if (need_write_travel_accel || need_write_main_accel) {
        m_last_acceleration = m_current_acceleration;
        m_last_travel_acceleration = m_current_travel_acceleration;

        //try to set only printing acceleration, travel should be untouched if possible
        if (FLAVOR_IS(gcfRepetier)) {
            // M201: Set max printing acceleration
            if (m_current_acceleration > 0)
                gcode << "M201 X" << m_current_acceleration << " Y" << m_current_acceleration;
        } else if (FLAVOR_IS(gcfSprinter)) {
            // M204: Set printing acceleration
            // This is new MarlinFirmware with separated print/retraction/travel acceleration.
            // Use M204 P, we don't want to override travel acc by M204 S (which is deprecated anyway).
            if (m_current_acceleration > 0)
                gcode << "M204 P" << m_current_acceleration;
        } else if (FLAVOR_IS(gcfMarlinFirmware) || FLAVOR_IS(gcfRepRap)) {
            // M204: Set printing & travel acceleration
            if (m_current_acceleration > 0)
                gcode << "M204 P" << m_current_acceleration << " T" << (m_current_travel_acceleration > 0 ? m_current_travel_acceleration : m_current_acceleration);
            else if(m_current_travel_acceleration > 0)
                gcode << "M204 T" << m_current_travel_acceleration;
        } else { // gcfMarlinLegacy
            // M204: Set default acceleration
            if (m_current_acceleration > 0)
                gcode << "M204 S" << m_current_acceleration;
        }
        if (this->m_config.gcode_comments) gcode << " ; adjust acceleration";
    }
    //if at least something, add comment
    if (gcode.tellp() != std::streampos(0)) {
        if (this->m_config.gcode_comments)
            gcode << " ; adjust acceleration";
        gcode << "\n";
    }
    std::string gcode_str = gcode.str();
    _write_pressure_advance(gcode_str);
    return gcode_str;
}

std::string GCodeWriter::reset_e(bool force)
{
    this->m_de_left = 0;

    if (FLAVOR_IS(gcfMach3)
        || FLAVOR_IS(gcfMakerWare)
        || FLAVOR_IS(gcfSailfish))
        return "";
    
    if (m_tool != nullptr) {
        // if it was already at 0 (not modified with reset) and we don't force a G92 -> return
        if (!m_tool->reset_E() && !force)
            return "";
    }

    if (! m_extrusion_axis.empty() && ! this->m_config.use_relative_e_distances) {
        std::ostringstream gcode;
        gcode << "G92 " << m_extrusion_axis << "0";
        if (this->m_config.gcode_comments) gcode << " ; reset extrusion distance";
        gcode << "\n";
        return gcode.str();
    } else {
        return "";
    }
}

std::string GCodeWriter::update_progress(uint32_t num, uint32_t tot, bool allow_100) const
{
    if (FLAVOR_IS_NOT(gcfMakerWare) && FLAVOR_IS_NOT(gcfSailfish))
        return {};
    
    uint8_t percent = (uint32_t)floor(100.0 * num / tot + 0.5);
    if (!allow_100) percent = std::min(percent, (uint8_t)99);
    
    std::ostringstream gcode;
    gcode << "M73 P" << int(percent);
    if (this->m_config.gcode_comments) gcode << " ; update progress";
    gcode << "\n";
    return gcode.str();
}

std::string GCodeWriter::toolchange_prefix() const
{
    return FLAVOR_IS(gcfMakerWare)                                                  ? "M135 T" :
        FLAVOR_IS(gcfSailfish)                                                      ? "M108 T" :
        FLAVOR_IS(gcfKlipper) && !this->m_config.single_extruder_multi_material.value ? "ACTIVATE_EXTRUDER EXTRUDER=" :
                                                                                      "T";
}

std::string GCodeWriter::toolchange(uint16_t tool_id)
{
    // set the new extruder
	/*auto it_extruder = Slic3r::lower_bound_by_predicate(m_extruders.begin(), m_extruders.end(), [tool_id](const Extruder &e) { return e.id() < tool_id; });
    assert(it_extruder != m_extruders.end() && it_extruder->id() == extruder_id);*/
    //less optimized but it's easier to modify and it's not needed, as it's not called often.
    bool found = false;
    for (Extruder& extruder : m_extruders) {
        if (tool_id == extruder.id()) {
            m_tool = &extruder;
            found = true;
            break;
        }
    }
    if (!found) {
        for (Tool& mill : m_millers) {
            if (tool_id == mill.id()) {
                m_tool = &mill;
                // Milling/laser tool change: by design (upstream commit 2b9bda07d6) NO built-in
                // toolchange command is emitted for a milling tool - the physical tool change and
                // spindle control are owned by the custom milling gcode macros. Return an empty
                // string so that the internal state switch can never leak a meaningless T<n> /
                // ACTIVATE_EXTRUDER command for a non-extruder tool.
                return "";
            }
        }
        // tool_id matched neither a registered extruder nor a registered mill (F-7: possible with a
        // foreign config whose filament vectors have a different length than nozzle_diameter).
        // The internal tool is NOT switched; emitting a toolchange command for a tool that does
        // not exist would silently mill/print under the wrong tool object. Refuse loudly instead.
        // This guard must run regardless of multiple_extruders: with multiple_extruders == false
        // the benign path below returns "" anyway, while with multiple_extruders == true it would
        // otherwise emit T<tool_id> for an unregistered tool.
        BOOST_LOG_TRIVIAL(error) << "GCodeWriter::toolchange: no tool with id " << tool_id
                                 << " is registered; the tool is NOT switched and no toolchange command is emitted.";
        return "";
    }

    // return the toolchange command
    // if we are running a single-extruder setup, just set the extruder and return nothing
    // no, still output TX to let the firmware know to change the filament
    std::ostringstream gcode;
    if (this->multiple_extruders) {
        // if klipper and not in single_extruder_multi_material, then you need to select the extruder by name.
        if (FLAVOR_IS(gcfKlipper) && !this->m_config.single_extruder_multi_material.value) {
            //check if we can use the tool_name field or not
            if (tool_id > 0 && tool_id < this->m_config.tool_name.size() && !this->m_config.tool_name.get_at(tool_id).empty()
                // NOTE: this will probably break if there's more than 10 tools, as it's relying on the
                // ASCII character table.
                && this->m_config.tool_name.get_at(tool_id)[0] != static_cast<char>(('0' + tool_id))) {
                gcode << this->toolchange_prefix() << this->m_config.tool_name.get_at(tool_id);
            } else {
                gcode << this->toolchange_prefix() << "extruder";
                if (tool_id > 0) {
                    gcode << tool_id;
                }
            }
        } else {
            gcode << this->toolchange_prefix() << tool_id;
        }
        if (this->m_config.gcode_comments)
            gcode << (this->m_config.single_extruder_multi_material.value ? " ; change filament" : " ; change extruder");
        gcode << "\n";
        gcode << this->reset_e(true);
    } else {
        // single extruder: the tool was found above and m_tool switched; no command is
        // emitted (this is the benign path for the normal T0 at print start).
    }
    return gcode.str();
}

// !! be careful, prusa pass the F in set_speed(mm/min) as parameter, not the speed (mm/s)
std::string GCodeWriter::set_speed_mm_s(const double speed, const std::string_view comment, const std::string_view cooling_marker)
{
    const double F = speed * 60;
    m_current_speed = speed;
    assert(F > 0.);
    assert(F < 10000000.);
    GCodeG1Formatter w(this->get_default_gcode_formatter());
    w.emit_f(F);
    w.emit_comment(this->m_config.gcode_comments, comment);
    w.emit_string(cooling_marker);
    return w.string();
}

double GCodeWriter::get_speed_mm_s() const
{
    return m_current_speed;
}

std::string GCodeWriter::travel_to_xy(const Vec2d &point, const double speed, const std::string_view comment)
{
    assert(std::abs(point.x()) < 120000.);
    assert(std::abs(point.y()) < 120000.);

    double travel_speed = this->m_config.travel_speed.value;
    if ((speed > 0) & (speed < travel_speed))
        travel_speed = speed;

    m_pos.x() = point.x();
    m_pos.y() = point.y();
    GCodeG1Formatter w(this->get_default_gcode_formatter());
    if (!w.emit_xy(point, m_pos_str_x, m_pos_str_y)) {
        //if point too close to the other, then do not write it, it's useless.
        return "";
    }
    assert(travel_speed > 0.);
    w.emit_f(travel_speed * 60);
    w.emit_comment(this->m_config.gcode_comments, comment);
    return write_acceleration() + w.string();
}

std::string GCodeWriter::travel_arc_to_xy(const Vec2d& point, const Vec2d& center_offset, const bool is_ccw, const double speed, const std::string_view comment)
{
    assert(std::abs(point.x()) < 120000.);
    assert(std::abs(point.y()) < 120000.);
    assert(std::abs(center_offset.x()) < 12000000.);
    assert(std::abs(center_offset.y()) < 12000000.);
    assert(std::abs(center_offset.x()) >= EPSILON * 10 || std::abs(center_offset.y()) >= EPSILON * 10);

    //check that the move is long enough: if not enough precision, the arc can be weird or in opposite.
    GCodeG2G3Formatter w(this->m_config.gcode_precision_xyz.value, this->m_config.gcode_precision_e.value, is_ccw);
    int delta = std::abs(w.quantize_int(this->m_pos.x()) - w.quantize_int(point.x())) +
        std::abs(w.quantize_int(this->m_pos.y()) - w.quantize_int(point.y()));
    bool has_long_enough_move = delta > 10;
    if (!has_long_enough_move) {
        // use strait move
        return travel_to_xy(point, speed, comment);
    }

    double travel_speed = this->m_config.travel_speed.value;
    if ((speed > 0) & (speed < travel_speed))
        travel_speed = speed;

    m_pos.x()             = point.x();
    m_pos.y()             = point.y();
    bool has_x_y = w.emit_xy(point, m_pos_str_x, m_pos_str_y);
    if (!has_x_y) {
        //if point too close to the other, then do not write it, it's useless.
        return "";
    }
    w.emit_ij(center_offset);
    assert(travel_speed > 0.);
    w.emit_f(travel_speed * 60);
    w.emit_comment(this->m_config.gcode_comments, comment);
    return write_acceleration() + w.string();
}

std::string GCodeWriter::travel_to_xyz(const Vec3d &point, const bool is_lift, const double speed, const std::string_view comment)
{
    assert(std::abs(point.x()) < 120000.);
    assert(std::abs(point.y()) < 120000.);
 
    /*  If target Z is lower than current Z but higher than nominal Z we
        don't perform the Z move but we only move in the XY plane and
        adjust the nominal Z by reducing the lift amount that will be 
        used for unlift. */
    if (!is_lift && !this->will_move_z(point.z())) {
        double nominal_z = m_pos.z() - m_lifted;
        m_lifted -= (point.z() - nominal_z);
        // In case that retract_lift == layer_height we could end up with almost zero in_m_lifted
        // and a retract could be skipped (https://github.com/prusa3d/PrusaSlicer/issues/2154
        if (std::abs(m_lifted) < EPSILON)
            m_lifted = 0.;
        return this->travel_to_xy(to_2d(point), speed, comment);
    }
    

    //compute the speed
    double travel_speed = this->m_config.travel_speed.value;
    assert(travel_speed > 0);
    // check if travel_speed_z won't limit the speed
    if (this->m_config.travel_speed_z.value > 0) {
        const double dist_xyz        = (m_pos - point).norm();
        double       duration_xyz = dist_xyz / travel_speed;
        double       min_duration_z  = std::abs(m_pos.z() - point.z()) / this->m_config.travel_speed_z.value;
        if (min_duration_z > duration_xyz) {
            // too fast for travel_speed_z, reduce speed to be in line with expectation.
            travel_speed = travel_speed * duration_xyz / min_duration_z;
        }
    }
    // Phase 2 (intelligent Z motion): in machine-limit enforcement mode, limit the path velocity
    // of a combined XYZ travel move with the projected per-axis machine limits. The whole move is
    // NOT clamped to the Z limit: for each moving axis, v_path * |d_axis| / L must stay below the
    // axis machine feedrate (L = |dx,dy,dz|), the most restrictive axis wins. This mirrors what
    // Klipper/Marlin do internally with axis-component constraints. A zero or missing limit means
    // "unlimited" for that axis (same convention as the time estimator).
    if (this->m_enforce_machine_limits) {
        const Vec3d  delta  = point - m_pos;
        const double length = delta.norm();
        if (length > EPSILON) {
            const double abs_delta[3]   = { std::abs(delta.x()), std::abs(delta.y()), std::abs(delta.z()) };
            const double axis_limit[3]  = { this->m_machine_x_feedrate_limit, this->m_machine_y_feedrate_limit, this->m_machine_z_feedrate_limit };
            double       path_limit     = std::numeric_limits<double>::max();
            for (int axis = 0; axis < 3; ++ axis)
                if (abs_delta[axis] > EPSILON && axis_limit[axis] > 0.)
                    path_limit = std::min(path_limit, axis_limit[axis] * length / abs_delta[axis]);
            travel_speed = std::min(travel_speed, path_limit);
        }
    }
    // check if speed from caller won't limit the speed
    if ((speed > 0) & (speed < travel_speed))
        travel_speed = speed;
    
    if (is_lift) {
        m_lifted += point.z() - m_pos.z();
    } else {
        //  In all the other cases, we perform an actual XYZ move and cancel the lift.
        m_lifted = 0;
    }

    m_pos = point;
    
    GCodeG1Formatter w(this->get_default_gcode_formatter());
    bool has_x_y = w.emit_xy(point.head<2>(), m_pos_str_x, m_pos_str_y);
    if (!has_x_y) {
        //if point too close to the other, then whatever, as long as the z is different.
         //if point too close to the other, then do not write it, it's useless.
         w.clear();
    }
    if (m_config.z_step > SCALING_FACTOR) {
        w.m_gcode_precision_xyz = 6;
    }
    bool has_z = w.emit_z(point.z() + this->m_config.z_offset.value, m_pos_str_z);
    if (!has_x_y && !has_z) {
        //if point too close to the other, no move are needed.
        return "";
    }
    assert(travel_speed > 0.);
    w.emit_f(travel_speed * 60);
    w.emit_comment(this->m_config.gcode_comments, comment);
    return write_acceleration() + w.string();
}

std::string GCodeWriter::travel_to_z(const double z, const std::string_view comment)
{
    /*  If target Z is lower than current Z but higher than nominal Z
        we don't perform the move but we only adjust the nominal Z by
        reducing the lift amount that will be used for unlift. */
    // note that if we move but it's lower and we are lifted, we can wait a bit for unlifting, to avoid possible dance on layer change.
    if (!this->will_move_z(z) || z < m_pos.z() && m_lifted > EPSILON) {
        double nominal_z = m_pos.z() - m_lifted;
        m_lifted -= (z - nominal_z);
        if (std::abs(m_lifted) < EPSILON)
            m_lifted = 0.;
        return "";
    }
    /*  In all the other cases, we perform an actual Z move and cancel
        the lift. */
    m_lifted = 0;
    return this->get_travel_to_z_gcode(z, comment);
}


std::string GCodeWriter::get_travel_to_z_gcode(const double z, const std::string_view comment)
{
    m_pos.z() = z;
    double speed = this->m_config.travel_speed_z.value;
    if (speed == 0.)
        speed = this->m_config.travel_speed.value;
    // Phase 2 (intelligent Z motion): in machine-limit enforcement mode, a pure-Z move (layer
    // change, Z-hop or unhop) may never request more than the machine Z velocity limit. This
    // includes the automatic "travel_speed_z = 0" resolution (legacy fallback to the XY travel
    // speed, which could request e.g. 400 mm/s on a Z axis limited to 1 mm/s) and explicit
    // overrides, as enforcement mode is a hard machine constraint. Outside enforcement mode the
    // legacy feedrates are emitted untouched (the firmware limits and the estimator accounts for
    // the limits). Zero or missing machine_max_feedrate_z means "no limit".
    if (this->m_enforce_machine_limits && this->m_machine_z_feedrate_limit > 0. && speed > this->m_machine_z_feedrate_limit)
        speed = this->m_machine_z_feedrate_limit;

    GCodeG1Formatter w(this->get_default_gcode_formatter());
    if (m_config.z_step > SCALING_FACTOR) {
        w.m_gcode_precision_xyz = 6;
    }
    bool has_z = w.emit_z(z + this->m_config.z_offset.value, m_pos_str_z);
    if (!has_z) {
        return "";
    }
    assert(speed > 0.);
    w.emit_f(speed * 60.0);
    w.emit_comment(this->m_config.gcode_comments, comment);
    return write_acceleration() + w.string();
}

bool GCodeWriter::will_move_z(const double z) const
{
    /* If target Z is lower than current Z but higher than nominal Z
        we don't perform an actual Z move. */
    if (m_lifted > 0) {
        double nominal_z = m_pos.z() - m_lifted;
        if (z >= nominal_z - EPSILON && z <= m_pos.z() + EPSILON)
            return false;
    }
    return true;
}

void GCodeWriter::_extrude_e(GCodeFormatter &w, double dE)
{
    if (this->m_pre_extrude > 0) {
        // also remove a part of the this->m_pre_extrude
        if (this->m_pre_extrude > dE * 0.9) {
            double remove_de = dE * 0.9;
            assert(remove_de < this->m_pre_extrude);
            dE -= remove_de;
            this->m_pre_extrude -= remove_de;
        } else {
            dE -= this->m_pre_extrude;
            this->m_pre_extrude = 0;
        }
    }
    auto [/*double*/ delta_e, /*double*/ e_to_write]  = this->m_tool->extrude(dE + this->m_de_left);
    bool is_extrude  = std::abs(delta_e) > 0.00000001;
    this->m_de_left += dE - delta_e;
    if (is_extrude) {
        w.emit_e(m_extrusion_axis, e_to_write);
    }
}

std::string GCodeWriter::extrude_to_xy(const Vec2d &point, const double dE, const std::string_view comment)
{
    assert(dE == dE);
    assert(m_pos.x() != point.x() || m_pos.y() != point.y());

    m_pos.head<2>() = point.head<2>();
    // auto [/*double*/ delta_e, /*double*/ e_to_write]  = this->m_tool->extrude(dE + this->m_de_left);
    //bool is_extrude  = std::abs(delta_e) > 0.00000001;

    GCodeG1Formatter w(this->get_default_gcode_formatter());
    if (!w.emit_xy(point, m_pos_str_x, m_pos_str_y)) {
        //if point too close to the other, then do not write it, it's useless.
        this->m_tool->cancel_extrude(dE + this->m_de_left);
        this->m_de_left += dE;
        return "";
    }
    _extrude_e(w, dE);
    //this->m_de_left += dE - delta_e;
    //if (is_extrude) {
    //    double delta = w.emit_e(m_extrusion_axis, e_to_write);
    //    this->m_de_left += delta;
    //}
    w.emit_comment(this->m_config.gcode_comments, comment);
    return write_acceleration() + w.string();
}

static constexpr const std::array<double, 10> log_10{1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000, 1000000000};
//BBS: generate G2 or G3 extrude which moves by arc
//point is end point which means X and Y axis
//center_offset is I and J axis
std::string GCodeWriter::extrude_arc_to_xy(const Vec2d& point, const Vec2d& center_offset, const double dE, const bool is_ccw, const std::string_view comment)
{
    assert(std::abs(point.x()) < 120000.);
    assert(std::abs(point.y()) < 120000.);
    assert(std::abs(center_offset.x()) < 12000000.);
    assert(std::abs(center_offset.y()) < 12000000.);
    assert(std::abs(center_offset.x()) >= EPSILON * 10 || std::abs(center_offset.y()) >= EPSILON * 10);
    
    //check that the move is long enough: if not enough precision, the arc can be weird or in opposite.
    GCodeG2G3Formatter w(this->m_config.gcode_precision_xyz.value, this->m_config.gcode_precision_e.value, is_ccw);
    int delta = std::abs(w.quantize_int(this->m_pos.x()) - w.quantize_int(point.x())) +
        std::abs(w.quantize_int(this->m_pos.y()) - w.quantize_int(point.y()));
    bool has_long_enough_move = delta > 10;
    if (!has_long_enough_move) {
        // use strait move
        return extrude_to_xy(point, dE, comment);
    }

    m_pos.x()             = point.x();
    m_pos.y()             = point.y();
    //auto [/*double*/ delta_e, /*double*/ e_to_write]  = this->m_tool->extrude(dE + this->m_de_left);
    ////note: delta_e is the quantized delta.
    //bool is_extrude  = std::abs(delta_e) > 0.00000001;

    bool has_x_y = w.emit_xy(point, m_pos_str_x, m_pos_str_y);
    if (!has_x_y) {
        //if point too close to the other, then do not write it, it's useless.
        this->m_tool->cancel_extrude(dE + this->m_de_left);
        this->m_de_left += dE;
        return "";
    }
    // there is a move, write the arc center.
    w.emit_ij(center_offset);
    //this->m_de_left += dE - delta_e;
    //if (is_extrude) {
    //    double delta = w.emit_e(m_extrusion_axis, e_to_write);
    //    this->m_de_left += delta;
    //}
    _extrude_e(w, dE);
    w.emit_comment(this->m_config.gcode_comments, comment);
    return write_acceleration() + w.string();
}

std::string GCodeWriter::extrude_to_xyz(const Vec3d &point, const double dE, const std::string_view comment)
{
    assert(std::abs(point.x()) < 120000.);
    assert(std::abs(point.y()) < 120000.);
    assert(std::abs(point.z()) < 120000.);
    assert(dE == dE);
    //assert(point.z() >= m_pos.z() - EPSILON);
    m_pos = point;
    m_lifted = 0;
    // auto [/*double*/ delta_e, /*double*/ e_to_write]  = this->m_tool->extrude(dE + this->m_de_left);
    //bool is_extrude  = std::abs(delta_e) > 0.00000001;

    GCodeG1Formatter w(this->get_default_gcode_formatter());
    bool has_x_y = w.emit_xy(Vec2d(point.x(), point.y()), m_pos_str_x, m_pos_str_y);
    if (!has_x_y) {
        w.clear();
    }
    bool has_z = w.emit_z(point.z() + this->m_config.z_offset.value, m_pos_str_z);
    if (!has_z) {
        if (!has_x_y) {
            // m_pos has already been updated to the new (but indistinguishable from current one) posiiton
            // we return nothing, as it's not worth it.
            // just update the missing de.
            this->m_tool->cancel_extrude(dE + this->m_de_left);
            this->m_de_left += dE;
            return "";
        } else {
            w.clear();
            // re-write x & y. the m_pos_str_x & m_pos_str_y must stay the same, the return boolan must be 'false'
            w.emit_xy(Vec2d(point.x(), point.y()), m_pos_str_x, m_pos_str_y);
        }
    }
    //this->m_de_left += dE - delta_e;
    //if (is_extrude) {
    //    double delta = w.emit_e(m_extrusion_axis, e_to_write);
    //    if((delta < 0.00000000001) & (delta > -0.00000000001)) delta = 0;
    //    assert(delta == 0 ); // shoulde be already taken into account by m_tool->extrude
    //    this->m_de_left += delta;
    //}
    _extrude_e(w, dE);
    w.emit_comment(this->m_config.gcode_comments, comment);
    return write_acceleration() + w.string();
}

std::string GCodeWriter::extrude_arc_to_xyz(const Vec3d& point, const Vec2d& center_offset, const double dE, const bool is_ccw, const std::string_view comment)
{
    assert(std::abs(point.x()) < 120000.);
    assert(std::abs(point.y()) < 120000.);
    assert(std::abs(center_offset.x()) < 12000000.);
    assert(std::abs(center_offset.y()) < 12000000.);
    assert(std::abs(center_offset.x()) >= EPSILON * 10 || std::abs(center_offset.y()) >= EPSILON * 10);
    
    //check that the move is long enough: if not enough precision, the arc can be weird or in opposite.
    GCodeG2G3Formatter w(this->m_config.gcode_precision_xyz.value, this->m_config.gcode_precision_e.value, is_ccw);
    int delta = std::abs(w.quantize_int(this->m_pos.x()) - w.quantize_int(point.x())) +
        std::abs(w.quantize_int(this->m_pos.y()) - w.quantize_int(point.y()));
    bool has_long_enough_move = delta > 10;
    if (!has_long_enough_move) {
        // use strait move
        return extrude_to_xyz(point, dE, comment);
    }

    m_pos = point;
    //auto [/*double*/ delta_e, /*double*/ e_to_write]  = this->m_tool->extrude(dE + this->m_de_left);
    //bool is_extrude  = std::abs(delta_e) > 0.00000001;

    bool has_x_y = w.emit_xy(Vec2d(point.x(), point.y()), m_pos_str_x, m_pos_str_y);
    bool has_z = w.emit_z(point.z() + this->m_config.z_offset.value, m_pos_str_z);
    if (!has_x_y && !has_z) {
        // m_pos has already been updated to the new (but indistinguishable from current one) posiiton
        // we return nothing, as it's not worth it.
        this->m_tool->cancel_extrude(dE + this->m_de_left);
        this->m_de_left += dE;
        return "";
    }
    w.emit_ij(center_offset);
    //this->m_de_left += dE - delta_e;
    //if (is_extrude) {
    //    double delta = w.emit_e(m_extrusion_axis, e_to_write);
    //    this->m_de_left += delta;
    //}
    _extrude_e(w, dE);
    w.emit_comment(this->m_config.gcode_comments, comment);
    return write_acceleration() + w.string();
}

std::string GCodeWriter::pre_extrude(const double dE, const std::string_view comment)
{
    GCodeG1Formatter w(this->get_default_gcode_formatter());
    _extrude_e(w, dE);
    w.emit_comment(this->m_config.gcode_comments, comment);
    this->m_pre_extrude += dE; 
    return write_acceleration() + w.string();
}

std::string GCodeWriter::retract(bool before_wipe)
{
    double factor = before_wipe ? m_tool->retract_before_wipe() : 1.;
    assert((factor >= 0. || before_wipe) && factor <= 1. + EPSILON);
    // if before_wipe but no retract_before_wipe, then no retract
    if (factor == 0)
        return "";
    //check for override
    if (m_region_config && m_region_config->print_retract_length.is_enabled()) {
        return this->_retract(
            factor * m_region_config->print_retract_length,
            factor * m_tool->retract_restart_extra(),
            std::nullopt,
            "retract"
        );
    }
    return this->_retract(
        factor * m_tool->retract_length(),
        factor * m_tool->retract_restart_extra(),
        std::nullopt,
        "retract"
    );
}

std::string GCodeWriter::retract_for_toolchange(bool before_wipe)
{
    double factor = before_wipe ? m_tool->retract_before_wipe() : 1.;
    assert(factor >= 0. && factor <= 1. + EPSILON);
    return this->_retract(
        factor * m_tool->retract_length_toolchange(),
        std::nullopt,
        factor * m_tool->retract_restart_extra_toolchange(),
        "retract for toolchange"
    );
}

std::string GCodeWriter::_retract(double length, std::optional<double> restart_extra, std::optional<double> restart_extra_toolchange, const std::string_view comment)
{
    assert(std::abs(length) < 10000.0);
    assert(!restart_extra || std::abs(*restart_extra) < 10000.0);
    assert(!restart_extra_toolchange || std::abs(*restart_extra_toolchange) < 10000.0);

    std::string gcode;
    
    /*  If firmware retraction is enabled, we use a fake value of 1
        since we ignore the actual configured retract_length which 
        might be 0, in which case the retraction logic gets skipped. */
    if (this->m_config.use_firmware_retraction)
        length = 1;
    
    // If we use volumetric E values we turn lengths into volumes */
    if (this->m_config.use_volumetric_e) {
        double d = m_tool->filament_diameter();
        double area = d * d * PI/4;
        assert(length * area < std::numeric_limits<int32_t>::max());
        assert(length * area > 0);
        assert(!restart_extra || *restart_extra * area < std::numeric_limits<int32_t>::max());
        assert(!restart_extra || *restart_extra * area > -std::numeric_limits<int32_t>::max());
        assert(!restart_extra_toolchange || *restart_extra_toolchange * area < std::numeric_limits<int32_t>::max());
        assert(!restart_extra_toolchange || *restart_extra_toolchange * area > -std::numeric_limits<int32_t>::max());
        length = length * area;
        if(restart_extra)
            restart_extra = *restart_extra * area;
        if(restart_extra_toolchange)
            restart_extra_toolchange = *restart_extra_toolchange * area;
    }
    
    auto [dE, emit_E] = m_tool->retract(length, restart_extra, restart_extra_toolchange);
    assert(dE >= 0);
    assert(dE < 10000000);
    if (dE != 0) {
        // write pa if it's set for retraction
        _write_pressure_advance(gcode);
        //write retract gcode
        if (this->m_config.use_firmware_retraction) {
            if (FLAVOR_IS(gcfMachinekit))
                gcode += "G22 ; retract\n";
            else
                gcode += "G10 ; retract\n";
        } else if (!m_extrusion_axis.empty()) {
            GCodeG1Formatter w(this->get_default_gcode_formatter());
            w.emit_e(m_extrusion_axis, emit_E);
            if (int speed = m_tool->retract_speed(); speed > 0.) {
                w.emit_f(speed * 60.);
            }
            w.emit_comment(this->m_config.gcode_comments, comment);
            gcode += w.string();
        }
    }

    // extrusion pressure is reset
    m_de_left = 0;
    
    if (FLAVOR_IS(gcfMakerWare))
        gcode += "M103 ; extruder off\n";
    
    return gcode;
}

std::string GCodeWriter::unretract()
{
    //assert(m_de_left == 0); //TOSO 2.7 test it
    std::string gcode;
    
    if (FLAVOR_IS(gcfMakerWare))
        gcode += "M101 ; extruder on\n";
    
    auto [dE, emit_E] = m_tool->unretract();
    assert(dE >= 0);
    assert(dE < 10000000);
    if (dE != 0) {
        // write pa if it's set for retraction
        _write_pressure_advance(gcode);
        //write unretract gcode
        if (this->m_config.use_firmware_retraction) {
            gcode += (FLAVOR_IS(gcfMachinekit) ? "G23 ; unretract\n" : "G11 ; unretract\n");
            gcode += this->reset_e();
        } else if (! m_extrusion_axis.empty()) {
            // use G1 instead of G0 because G0 will blend the restart with the previous travel move
            GCodeG1Formatter w(this->get_default_gcode_formatter());
            w.emit_e(m_extrusion_axis, emit_E);
            if (int speed = m_tool->deretract_speed(); speed > 0.) {
                w.emit_f(speed * 60.);
            }
            w.emit_comment(this->m_config.gcode_comments, "unretract");
            gcode += w.string();
        }
    }
    
    return gcode;
}

void GCodeWriter::update_position_by_lift(const Vec3d &new_pos)
{
    // move z ==> update lift
    m_lifted = m_lifted + new_pos.z() - m_pos.z();
    //update position
    m_pos = new_pos;
}

/*
* Compute the lift z diff with current position.
* 
**/
double GCodeWriter::will_lift(int layer_id) const{
    // check whether the above/below conditions are met
    double target_lift = 0;
    if(this->tool_is_extruder()){
        bool can_lift = this->m_config.retract_lift_first_layer.get_at(m_tool->id()) && layer_id == 0;
        if (!can_lift) {
            //these two should be in the Tool class methods....
            double above = this->m_config.retract_lift_above.get_at(m_tool->id());
            double below = this->m_config.retract_lift_below.get_at(m_tool->id());
            can_lift = (m_pos.z() >= above - EPSILON && (below == 0 || m_pos.z() <= below + EPSILON));
        }
        if(can_lift)
            target_lift = m_tool->retract_lift();
    } else {
        target_lift = m_tool->retract_lift();
    }

    // use the override if set
    if (target_lift > 0 && m_region_config && m_region_config->print_retract_lift.is_enabled()) {
        target_lift = m_region_config->print_retract_lift.value;
    }

    // one-time extra lift (often for dangerous travels)
    target_lift += this->m_extra_lift;

    // compare against epsilon to be sure
    if (std::abs(target_lift) < EPSILON) {
        return 0;
    }
    if (std::abs(target_lift - m_lifted) < EPSILON) {
        return m_lifted;
    }
    return target_lift;
}

/*  If this method is called more than once before calling unlift(),
    it will not perform subsequent lifts, even if Z was raised manually
    (i.e. with travel_to_z()) and thus _lifted was reduced. */
std::string GCodeWriter::lift(int layer_id)
{
    // get our lift move
    double target_lift = will_lift(layer_id);
    // extra_lift is already integrated in will_lift, set it to 0 to ensure it's only used once.
    this->m_extra_lift = 0;
    
    // compare against epsilon because travel_to_z() does math on it
    // and subtracting layer_height from retract_lift might not give
    // exactly zero
    if (std::abs(m_lifted) < target_lift - EPSILON && target_lift > 0) {
        std::string str =  this->get_travel_to_z_gcode(m_pos.z() + target_lift - m_lifted, "lift Z");
        m_lifted = target_lift;
        return str;
    }
    return "";
}

// Phase 3 (intelligent Z motion): lift to an explicit height (adaptive Z-hop). Same bookkeeping
// as lift(), but the target height is decided by the caller (already bounds-checked there);
// consumes the one-time extra lift. Emits nothing when the nozzle is already at or above the
// target - the higher established lift is kept (never less clearance than decided).
std::string GCodeWriter::lift_to(double target_lift)
{
    this->m_extra_lift = 0;
    if (std::abs(m_lifted) < target_lift - EPSILON && target_lift > 0) {
        std::string str = this->get_travel_to_z_gcode(m_pos.z() + target_lift - m_lifted, "lift Z");
        m_lifted = target_lift;
        return str;
    }
    return "";
}

std::string GCodeWriter::unlift()
{
    std::string gcode;
    if (m_lifted > 0) {
        gcode += this->get_travel_to_z_gcode(m_pos.z() - m_lifted, "restore layer Z");
    }
    m_lifted = 0;
    return gcode;
}

std::string GCodeWriter::set_fan(const GCodeConfig& config, uint16_t extruder_idx, uint8_t speed, const std::string_view comment/*=""*/)
{

    std::ostringstream gcode;
    assert(extruder_idx < config.extruder_fan_offset.size());
    assert(extruder_idx < config.fan_name.size());

    const GCodeFlavor gcode_flavor = config.gcode_flavor;
    
    double fan_baseline = (config.fan_percentage ? 100.0 : 255.0);

    //add fan_offset
    int16_t fan_speed = int8_t(std::min(uint8_t(100), speed));
    fan_speed += (uint8_t)config.extruder_fan_offset.get_abs_value(extruder_idx, 1.0);
    fan_speed = std::max(int16_t(0), std::min(int16_t(100), fan_speed));

    //check if we should use a special fan
    if ((gcfKlipper == gcode_flavor) && !config.fan_name.get_at(extruder_idx).empty()) {
        //note: if another fan has to be set to 0 before, it's the caller rsponsibility.*
        fan_baseline = 1.0;
        gcode << "SET_FAN_SPEED FAN=" << config.fan_name.get_at(extruder_idx);
        gcode << " SPEED=" << PRECISION((fan_baseline * (fan_speed / 100.0)), 3) << "\n";
    } else {
        // write it
        if (fan_speed == 0) {
            if ((gcfTeacup == gcode_flavor || gcfRepRap == gcode_flavor)) {
                gcode << "M106 S0";
            } else if ((gcfMakerWare == gcode_flavor) || (gcfSailfish == gcode_flavor)) {
                gcode << "M127";
            } else {
                gcode << "M107";
            }
            if (config.gcode_comments.value)
                gcode << " ; " << (comment.empty() ? "disable fan" : comment);
            gcode << "\n";
        } else {
            if ((gcfMakerWare == gcode_flavor) || (gcfSailfish == gcode_flavor)) {
                gcode << "M126 T";
            } else {
                gcode << "M106 ";
                if ((gcfMach3 == gcode_flavor) || (gcfMachinekit == gcode_flavor)) {
                    gcode << "P";
                } else {
                    gcode << "S";
                }
            }
            gcode << (fan_baseline * (fan_speed / 100.0));
            if (config.gcode_comments.value)
                gcode << " ; " << (comment.empty() ? "enable fan" : comment);
        }
        gcode << "\n";
    }
    return gcode.str();
}

std::string GCodeWriter::set_fan(const uint8_t speed, uint16_t default_tool)
{
    const Tool *tool = m_tool == nullptr ? get_tool(default_tool) : m_tool;
    if(!tool) BOOST_LOG_TRIVIAL(error) << "Error: trying to set fan without any tool accociated.\n";
    m_last_fan_speed = speed;
    return GCodeWriter::set_fan(this->m_config, tool ? tool->id() : 0, speed);
}

} // namespace Slic3r
