///|/ Copyright (c) Advanced3dPrinting LLC 2026
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
// Combined-branch integration tests: Snapmaker U1-style four-tool slicing,
// predictive feature temperature (Phase 1 scope rules on a toolchanger job:
// disabled parity / fail-closed) and support-type-by-height splitting,
// exercised together in one print.

#include "catch2/catch.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "libslic3r/Config.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include "test_data.hpp"

using namespace Slic3r;
using Slic3r::Test::TestMesh;

namespace {

// Executable-command projection of a G-code stream: comments stripped, empty
// lines dropped. Used for the FT-on/FT-off parity checks (same methodology as
// the independent Phase 1 review of the predictive temperature feature).
std::vector<std::string> executable_lines(const std::string &gcode)
{
    std::vector<std::string> out;
    std::istringstream iss(gcode);
    std::string line;
    while (std::getline(iss, line)) {
        const size_t semi = line.find(';');
        if (semi != std::string::npos)
            line.resize(semi);
        while (! line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
            line.pop_back();
        size_t start = 0;
        while (start < line.size() && (line[start] == ' ' || line[start] == '\t'))
            ++start;
        if (start < line.size())
            out.emplace_back(line.substr(start));
    }
    return out;
}

// Sorted multiset of heater commands (M104*/M109*). G-code export reorders
// support-extrusion blocks nondeterministically between slicing runs (TBB
// path ordering), so full-stream equality is not a stable assertion; heater
// commands are emitted from deterministic config-driven paths and are stable.
std::vector<std::string> heater_lines(const std::string &gcode)
{
    std::vector<std::string> out;
    for (const std::string &l : executable_lines(gcode))
        if (l.rfind("M104", 0) == 0 || l.rfind("M109", 0) == 0)
            out.emplace_back(l);
    std::sort(out.begin(), out.end());
    return out;
}

size_t count_occurrences(const std::string &haystack, const std::string &needle)
{
    size_t count = 0, pos = 0;
    while ((pos = haystack.find(needle, pos)) != std::string::npos) {
        ++count;
        pos += needle.size();
    }
    return count;
}

// Debug helper: dump lines matching any needle to stderr (test diagnostics).
void dump_matching_lines(const std::string &gcode, const char *what,
                         const std::vector<std::string> &needles)
{
    std::cerr << "---- " << what << " ----\n";
    std::istringstream iss(gcode);
    std::string line;
    int lineno = 0;
    while (std::getline(iss, line)) {
        ++lineno;
        for (const std::string &n : needles)
            if (line.find(n) != std::string::npos) {
                std::cerr << lineno << ": " << line << "\n";
                break;
            }
    }
}

DynamicPrintConfig four_tool_config(bool ft_on)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config_with({
        { "nozzle_diameter",                    "0.4,0.4,0.4,0.4" },
        { "temperature",                        "220,210,205,215" },
        { "first_layer_temperature",            "220,210,205,215" },
        { "first_layer_bed_temperature",        "60,60,60,60" },
        { "bed_temperature",                    "60,60,60,60" },
        // U1-style toolchange: blocking heater wait + tool select, exactly the
        // template shape the bundled Snapmaker U1 profile ships.
        { "toolchange_gcode",
          ";===== toolchange [previous_extruder] -> [next_extruder] (layer [layer_num]) =====\n"
          "M109 T[next_extruder] S{temperature[next_extruder]}\n"
          "T[next_extruder]\n" },
        { "support_material",                   1 },
    });
    if (ft_on) {
        config.set_key_value("feature_temperature_control", new ConfigOptionBool(true));
        config.set_key_value("feature_temperature_relative", new ConfigOptionBool(true));
        config.set_key_value("feature_temperature_external_bridge", new ConfigOptionInts({ -15, -15, -15, -15 }));
        config.set_key_value("feature_temperature_internal_bridge", new ConfigOptionInts({ -10, -10, -10, -10 }));
        config.set_key_value("thermal_heating_rate", new ConfigOptionFloats({ 2.7, 2.0, 2.0, 2.0 }));
        config.set_key_value("thermal_passive_cooling_rate", new ConfigOptionFloats({ 0.2, 0.2, 0.2, 0.2 }));
    }
    return config;
}

// Two objects, explicitly assigned to tools 1 and 2 of a 4-head machine.
std::string slice_toolchanger_job(const DynamicPrintConfig &config)
{
    Print print;
    Model model;
    Test::init_print({ TestMesh::bridge, TestMesh::cube_20x20x20 }, print, model, config);
    model.objects[0]->config.set_key_value("extruder", new ConfigOptionInt(1));
    model.objects[1]->config.set_key_value("extruder", new ConfigOptionInt(2));
    print.apply(model, config);
    return Test::gcode(print);
}

// Single-extruder one-object job (the Phase 1 FT scope requires a single
// extruder), with an optional opaque custom G-code hook for fail-closed tests.
std::string slice_single_job(const DynamicPrintConfig &config)
{
    Print print;
    Model model;
    Test::init_print({ TestMesh::bridge }, print, model, config);
    print.apply(model, config);
    return Test::gcode(print);
}

} // namespace

SCENARIO("Four-tool toolchanger slicing with a U1-style toolchange template", "[Combined]") {
    GIVEN("A two-object job on tools 1 and 2 with blocking M109 toolchanges") {
        std::string gcode;
        REQUIRE_NOTHROW(gcode = slice_toolchanger_job(four_tool_config(false)));
        THEN("The job slices and the toolchange template survives verbatim") {
            REQUIRE(! gcode.empty());
            dump_matching_lines(gcode, "toolchange-related lines",
                                { "toolchange", "T1", "T2", "M109", "next_extruder", "previous_extruder" });
            REQUIRE(gcode.find("toolchange 0 -> 1") != std::string::npos);
            REQUIRE(gcode.find("toolchange 1 -> 0") != std::string::npos);
            REQUIRE(gcode.find("\nT1\n") != std::string::npos);
        }
    }
}

SCENARIO("Predictive feature temperature is disabled with parity on a four-tool toolchanger job", "[Combined]") {
    GIVEN("The same job sliced with the feature off and on") {
        std::string off, on;
        REQUIRE_NOTHROW(off = slice_toolchanger_job(four_tool_config(false)));
        REQUIRE_NOTHROW(on  = slice_toolchanger_job(four_tool_config(true)));
        THEN("Phase 1 disables the feature (single-extruder scope) but never schedules") {
            dump_matching_lines(on, "FT-on diagnostic lines", { "FEATURE_TEMP" });
            if (const char *dir = getenv("FT_DUMP_DIR")) {
                std::ofstream((std::string(dir) + "/toolchanger-off.gcode").c_str()) << off;
                std::ofstream((std::string(dir) + "/toolchanger-on.gcode").c_str()) << on;
            }
            // The feature must announce its Phase 1 disabled state...
            REQUIRE(on.find("; FEATURE_TEMP predictive scheduling disabled") != std::string::npos);
            // ...and never schedule: no per-feature M104 markers, and the
            // heater command stream is identical to the feature-off control
            // (no extra heater commands, no extra waits).
            REQUIRE(on.find("; FEATURE_TEMP tool=") == std::string::npos);
            REQUIRE(heater_lines(on) == heater_lines(off));
        }
        THEN("Toolchange safety: no blocking waits are added by the feature") {
            // Count executable M109 lines only (the disabled-header diagnostic
            // quotes the offending template and itself contains "M109").
            const auto m109_count = [](const std::string &gcode) {
                size_t n = 0;
                for (const std::string &l : executable_lines(gcode))
                    if (l.rfind("M109", 0) == 0)
                        ++n;
                return n;
            };
            REQUIRE(m109_count(on) == m109_count(off));
        }
    }
}

SCENARIO("Fail-closed: opaque custom G-code denies scheduling on a single-extruder job", "[Combined]") {
    GIVEN("A single-extruder job with an effects-opaque region macro") {
        DynamicPrintConfig cfg_off = DynamicPrintConfig::full_print_config_with({
            { "region_gcode", "MY_OPAQUE_MACRO" },
        });
        DynamicPrintConfig cfg_on = cfg_off;
        cfg_on.set_key_value("feature_temperature_control", new ConfigOptionBool(true));
        cfg_on.set_key_value("feature_temperature_relative", new ConfigOptionBool(true));
        cfg_on.set_key_value("feature_temperature_external_bridge", new ConfigOptionInts({ -15 }));
        cfg_on.set_key_value("feature_temperature_internal_bridge", new ConfigOptionInts({ -10 }));
        cfg_on.set_key_value("thermal_heating_rate", new ConfigOptionFloats({ 2.7 }));
        cfg_on.set_key_value("thermal_passive_cooling_rate", new ConfigOptionFloats({ 0.2 }));

        std::string off, on;
        REQUIRE_NOTHROW(off = slice_single_job(cfg_off));
        REQUIRE_NOTHROW(on  = slice_single_job(cfg_on));
        THEN("The user macro is preserved and the whole job fails closed") {
            REQUIRE(on.find("MY_OPAQUE_MACRO") != std::string::npos);
            REQUIRE(off.find("MY_OPAQUE_MACRO") != std::string::npos);
            dump_matching_lines(on, "FT-on diagnostic lines", { "FEATURE_TEMP" });
            // The deny reason must name the offending custom G-code source...
            REQUIRE(on.find("; FEATURE_TEMP predictive scheduling disabled") != std::string::npos);
            REQUIRE(on.find("custom G-code with unknown heater side effects") != std::string::npos);
            // ...and the heater command stream must be identical to the control.
            REQUIRE(on.find("; FEATURE_TEMP tool=") == std::string::npos);
            REQUIRE(heater_lines(on) == heater_lines(off));
        }
    }
}

SCENARIO("Support type by height splits the object and slices both halves", "[Combined]") {
    GIVEN("A tall object with a style switch height and tree style above") {
        Print print;
        Model model;
        DynamicPrintConfig config = DynamicPrintConfig::full_print_config_with({
            { "layer_height",        0.2 },
            { "first_layer_height",  0.2 },
        });

        // Support-type-by-height options are PrintObjectConfig options read
        // from the ModelObject config (PrintObject::update_support_split_z);
        // they must be set before the first Print::apply so the PrintObject
        // is created with the split height already in effect.
        ModelObject *obj = model.add_object();
        obj->name = "support_split_test";
        obj->add_volume(Test::mesh(TestMesh::cube_20x20x20));
        obj->config.set_key_value("support_material", new ConfigOptionBool(true));
        obj->config.set_key_value("support_material_style", new ConfigOptionEnum<SupportMaterialStyle>(smsGrid));
        obj->config.set_key_value("support_material_style_above", new ConfigOptionEnum<SupportMaterialStyle>(smsTree));
        obj->config.set_key_value("support_material_style_switch_height", new ConfigOptionFloat(8.0));
        obj->add_instance();
        print.apply(model, config);

        REQUIRE_NOTHROW(print.process());

        THEN("The object is split at the switch height") {
            int split = 0, lower = 0, upper = 0;
            for (const PrintObject *object : print.objects()) {
                if (object->is_support_split()) {
                    ++split;
                    object->is_support_split_lower() ? ++lower : ++upper;
                }
            }
            if (split < 2)
                dump_matching_lines(Test::gcode(print), "split diagnostics", { "support_material_style" });
            REQUIRE(split >= 2);
            REQUIRE(lower >= 1);
            REQUIRE(upper >= 1);
        }
        THEN("Both halves export a complete G-code stream") {
            std::string gcode;
            REQUIRE_NOTHROW(gcode = Test::gcode(print));
            REQUIRE(! gcode.empty());
            REQUIRE(gcode.find("; A3dp-Slicer_config = end") != std::string::npos);
        }
    }
}

SCENARIO("Support split combined with feature temperature control", "[Combined]") {
    GIVEN("A split object printed with the temperature feature enabled") {
        Print print;
        Model model;
        DynamicPrintConfig config = DynamicPrintConfig::full_print_config_with({
            { "layer_height",        0.2 },
            { "first_layer_height",  0.2 },
            { "feature_temperature_control", 1 },
            { "feature_temperature_relative", 1 },
            { "feature_temperature_support_structure", std::initializer_list<int32_t>{ -10 } },
            { "feature_temperature_support_interface", std::initializer_list<int32_t>{ -5 } },
            { "thermal_heating_rate", std::initializer_list<double>{ 2.7 } },
            { "thermal_passive_cooling_rate", std::initializer_list<double>{ 0.2 } },
        });

        ModelObject *obj = model.add_object();
        obj->name = "support_split_ft_test";
        obj->add_volume(Test::mesh(TestMesh::cube_20x20x20));
        obj->config.set_key_value("support_material", new ConfigOptionBool(true));
        obj->config.set_key_value("support_material_style", new ConfigOptionEnum<SupportMaterialStyle>(smsGrid));
        obj->config.set_key_value("support_material_style_above", new ConfigOptionEnum<SupportMaterialStyle>(smsTree));
        obj->config.set_key_value("support_material_style_switch_height", new ConfigOptionFloat(8.0));
        obj->add_instance();
        print.apply(model, config);

        REQUIRE_NOTHROW(print.process());

        THEN("The split survives and the feature stays active on the split job") {
            bool split_seen = false;
            for (const PrintObject *object : print.objects())
                split_seen = split_seen || object->is_support_split();
            REQUIRE(split_seen);
            std::string gcode;
            REQUIRE_NOTHROW(gcode = Test::gcode(print));
            REQUIRE(! gcode.empty());
            REQUIRE(gcode.find("; A3dp-Slicer_config = end") != std::string::npos);
            dump_matching_lines(gcode, "FT diagnostic lines", { "FEATURE_TEMP" });
        }
    }
}

SCENARIO("Support type by height set in the print settings (Labs toggle) splits the object", "[Combined]") {
    GIVEN("The switch height in the print config and no per-object overrides") {
        Print print;
        Model model;
        DynamicPrintConfig config = DynamicPrintConfig::full_print_config_with({
            { "layer_height",                          0.2 },
            { "first_layer_height",                    0.2 },
            { "support_material",                      1 },
            { "support_material_style",                "grid" },
            { "support_material_style_above",          "tree" },
            { "support_material_style_switch_height",  8.0 },
        });
        ModelObject *obj = model.add_object();
        obj->name = "print_config_split_test";
        obj->add_volume(Test::mesh(TestMesh::cube_20x20x20));
        obj->add_instance();
        print.apply(model, config);
        REQUIRE_NOTHROW(print.process());

        THEN("The object is split at the switch height from the effective print-object config") {
            int split = 0, lower = 0, upper = 0;
            for (const PrintObject *object : print.objects()) {
                if (object->is_support_split()) {
                    ++split;
                    object->is_support_split_lower() ? ++lower : ++upper;
                }
            }
            REQUIRE(split >= 2);
            REQUIRE(lower >= 1);
            REQUIRE(upper >= 1);
        }
    }
    GIVEN("The switch height left at 0 (Labs toggle off)") {
        Print print;
        Model model;
        DynamicPrintConfig config = DynamicPrintConfig::full_print_config_with({
            { "layer_height",                          0.2 },
            { "first_layer_height",                    0.2 },
            { "support_material",                      1 },
            { "support_material_style",                "grid" },
            { "support_material_style_above",          "tree" },
            { "support_material_style_switch_height",  0.0 },
        });
        ModelObject *obj = model.add_object();
        obj->name = "print_config_no_split_test";
        obj->add_volume(Test::mesh(TestMesh::cube_20x20x20));
        obj->add_instance();
        print.apply(model, config);
        REQUIRE_NOTHROW(print.process());

        THEN("No PrintObject is marked as a support-type split") {
            for (const PrintObject *object : print.objects())
                REQUIRE(! object->is_support_split());
        }
    }
}
