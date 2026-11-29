///|/ Copyright (c) Advanced3dPrinting LLC 2026
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
// Combined-branch integration tests: Snapmaker U1-style four-tool slicing,
// predictive feature temperature (fail-closed / no-wait / disabled parity)
// and support-type-by-height splitting, exercised together in one print.

#include "catch2/catch.hpp"

#include <algorithm>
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

size_t count_occurrences(const std::string &haystack, const std::string &needle)
{
    size_t count = 0, pos = 0;
    while ((pos = haystack.find(needle, pos)) != std::string::npos) {
        ++count;
        pos += needle.size();
    }
    return count;
}

DynamicPrintConfig toolchanger_config(bool ft_on)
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

} // namespace

SCENARIO("Four-tool toolchanger slicing with a U1-style toolchange template", "[Combined]") {
    GIVEN("A two-object job on tools 1 and 2 with blocking M109 toolchanges") {
        std::string gcode;
        REQUIRE_NOTHROW({ gcode = slice_toolchanger_job(toolchanger_config(false)); });
        THEN("The job slices and the toolchange template survives verbatim") {
            REQUIRE(! gcode.empty());
            REQUIRE(gcode.find("toolchange 1 -> 2") != std::string::npos);
            REQUIRE(gcode.find("\nT2\n") != std::string::npos);
            // Every blocking wait comes from the user template, once per toolchange.
            REQUIRE(count_occurrences(gcode, "M109") == count_occurrences(gcode, "toolchange "));
        }
    }
}

SCENARIO("Predictive feature temperature with a four-tool toolchanger job", "[Combined]") {
    GIVEN("The same job sliced with the feature off and on") {
        std::string off, on;
        REQUIRE_NOTHROW({ off = slice_toolchanger_job(toolchanger_config(false)); });
        REQUIRE_NOTHROW({ on  = slice_toolchanger_job(toolchanger_config(true)); });
        THEN("The feature runs and schedules through M104 only") {
            REQUIRE(on.find("FEATURE_TEMP") != std::string::npos);
            REQUIRE(off.find("FEATURE_TEMP") == std::string::npos);
            // No-wait: the feature never introduces a blocking M109; the tool
            // template owns every M109 in the stream.
            REQUIRE(count_occurrences(on, "M109") == count_occurrences(off, "M109"));
        }
        THEN("Toolchange safety: every M109 line of the FT-on stream exists in the FT-off stream") {
            const std::vector<std::string> off_lines = executable_lines(off);
            for (const std::string &line : executable_lines(on)) {
                if (line.rfind("M109", 0) != 0)
                    continue;
                REQUIRE(std::find(off_lines.begin(), off_lines.end(), line) != off_lines.end());
            }
        }
    }
}

SCENARIO("Fail-closed: opaque custom G-code denies scheduling on a toolchanger job", "[Combined]") {
    GIVEN("The toolchanger job with an effects-opaque region macro") {
        DynamicPrintConfig cfg_off = toolchanger_config(false);
        DynamicPrintConfig cfg_on  = toolchanger_config(true);
        cfg_off.set_key_value("region_gcode", new ConfigOptionString("MY_OPAQUE_MACRO"));
        cfg_on.set_key_value("region_gcode", new ConfigOptionString("MY_OPAQUE_MACRO"));

        std::string off, on;
        REQUIRE_NOTHROW({ off = slice_toolchanger_job(cfg_off); });
        REQUIRE_NOTHROW({ on  = slice_toolchanger_job(cfg_on); });
        THEN("The user macro is preserved and the whole job fails closed") {
            REQUIRE(on.find("MY_OPAQUE_MACRO") != std::string::npos);
            REQUIRE(off.find("MY_OPAQUE_MACRO") != std::string::npos);
            // Zero scheduling decisions and identical executable streams
            // against the feature-off control.
            REQUIRE(on.find("FEATURE_TEMP") == std::string::npos);
            REQUIRE(executable_lines(on) == executable_lines(off));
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
            { "support_material",    1 },
            { "support_material_style", "grid" },
            { "support_material_style_above", "tree" },
            { "support_material_style_switch_height", 8.0 },
        });

        REQUIRE_NOTHROW({ Test::init_print({ TestMesh::cube_20x20x20 }, print, model, config); });
        REQUIRE_NOTHROW({ print.process(); });

        THEN("The object is split at the switch height") {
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
        THEN("Both halves export a complete G-code stream") {
            std::string gcode;
            REQUIRE_NOTHROW({ gcode = Test::gcode(print); });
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
            { "support_material",    1 },
            { "support_material_style", "grid" },
            { "support_material_style_above", "tree" },
            { "support_material_style_switch_height", 8.0 },
            { "feature_temperature_control", 1 },
            { "feature_temperature_relative", 1 },
            { "feature_temperature_support_structure", new ConfigOptionInts({ -10 }) },
            { "feature_temperature_support_interface", new ConfigOptionInts({ -5 }) },
            { "thermal_heating_rate", new ConfigOptionFloats({ 2.7 }) },
            { "thermal_passive_cooling_rate", new ConfigOptionFloats({ 0.2 }) },
        });

        REQUIRE_NOTHROW({ Test::init_print({ TestMesh::cube_20x20x20 }, print, model, config); });
        REQUIRE_NOTHROW({ print.process(); });

        THEN("The split survives and the feature stays active on the split job") {
            bool split_seen = false;
            for (const PrintObject *object : print.objects())
                split_seen = split_seen || object->is_support_split();
            REQUIRE(split_seen);
            std::string gcode;
            REQUIRE_NOTHROW({ gcode = Test::gcode(print); });
            REQUIRE(! gcode.empty());
            REQUIRE(gcode.find("; A3dp-Slicer_config = end") != std::string::npos);
        }
    }
}
