///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <catch2/catch.hpp>

#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Preset.hpp"

#include <boost/filesystem.hpp>

#include <fstream>
#include <string>
#include <vector>

using namespace Slic3r;

namespace {

// Mirrors PhysicalPrinterCollection's ctor: every PhysicalPrinter::printer_options() key takes
// print_config_def's default value.
DynamicPrintConfig make_default_physical_printer_config()
{
    DynamicPrintConfig c;
    for (const std::string& key : PhysicalPrinter::printer_options()) {
        const ConfigOptionDef* opt = print_config_def.get(key);
        REQUIRE(opt != nullptr);
        REQUIRE(bool(opt->default_value));
        c.set_key_value(key, opt->default_value->clone());
    }
    return c;
}

std::string temp_ini_path(const std::string& leaf)
{
    boost::filesystem::path dir = boost::filesystem::temp_directory_path() / "ai_detection_tests";
    boost::filesystem::create_directories(dir);
    return (dir / (leaf + "_" + boost::filesystem::unique_path().string() + ".ini")).string();
}

bool has_key(const std::vector<std::string>& keys, const std::string& key)
{
    for (const auto& k : keys) if (k == key) return true;
    return false;
}

} // namespace

SCENARIO("AI detection per-printer config options are defined", "[ai][config]")
{
    const std::vector<std::string> ai_keys = {
        "ai_detection_enabled", "ai_camera_snapshot_url", "ai_rotate_180", "ai_bed_roi"
    };

    THEN("PrintConfigDef holds the four options with the documented types and defaults") {
        const ConfigOptionDef* d_enabled = print_config_def.get("ai_detection_enabled");
        REQUIRE(d_enabled != nullptr);
        REQUIRE(d_enabled->type == coBool);
        REQUIRE(d_enabled->default_value->serialize() == "0");

        const ConfigOptionDef* d_url = print_config_def.get("ai_camera_snapshot_url");
        REQUIRE(d_url != nullptr);
        REQUIRE(d_url->type == coString);
        REQUIRE(d_url->default_value->serialize().empty());

        const ConfigOptionDef* d_rot = print_config_def.get("ai_rotate_180");
        REQUIRE(d_rot != nullptr);
        REQUIRE(d_rot->type == coBool);
        REQUIRE(d_rot->default_value->serialize() == "0");

        const ConfigOptionDef* d_roi = print_config_def.get("ai_bed_roi");
        REQUIRE(d_roi != nullptr);
        REQUIRE(d_roi->type == coString);
        REQUIRE(d_roi->default_value->serialize().empty());
    }

    THEN("they are physical-printer options only, never printer-preset options") {
        for (const std::string& k : ai_keys) {
            REQUIRE(has_key(PhysicalPrinter::printer_options(), k));
            REQUIRE_FALSE(has_key(Preset::printer_options(), k));
        }
    }

    THEN("the physical-printer default config carries them with the documented defaults") {
        const DynamicPrintConfig c = make_default_physical_printer_config();
        REQUIRE(c.has("ai_detection_enabled"));
        REQUIRE_FALSE(c.opt_bool("ai_detection_enabled"));
        REQUIRE(c.opt_string("ai_camera_snapshot_url").empty());
        REQUIRE_FALSE(c.opt_bool("ai_rotate_180"));
        REQUIRE(c.opt_string("ai_bed_roi").empty());
    }
}

SCENARIO("AI detection options round-trip through a physical printer ini", "[ai][config]")
{
    THEN("stored values survive save -> load -> update_from_config") {
        PhysicalPrinter printer("Printer 1", make_default_physical_printer_config());
        printer.config.option<ConfigOptionBool>("ai_detection_enabled")->value = true;
        printer.config.option<ConfigOptionString>("ai_camera_snapshot_url")->value = "http://192.168.50.219/webcam/?action=snapshot";
        printer.config.option<ConfigOptionBool>("ai_rotate_180")->value = true;
        printer.config.option<ConfigOptionString>("ai_bed_roi")->value = "40,60,560,360";
        printer.file = temp_ini_path("physical_printer_ai");
        printer.save();

        // Flat key = value ini, same loader call as PhysicalPrinterCollection::load_printers.
        DynamicPrintConfig loaded;
        ConfigSubstitutions subs = loaded.load_from_ini(printer.file, ForwardCompatibilitySubstitutionRule::Disable);
        REQUIRE(subs.empty());
        PhysicalPrinter reloaded("Printer 1", make_default_physical_printer_config());
        reloaded.file = printer.file;
        reloaded.update_from_config(loaded);

        REQUIRE(reloaded.config.opt_bool("ai_detection_enabled"));
        REQUIRE(reloaded.config.opt_string("ai_camera_snapshot_url") == "http://192.168.50.219/webcam/?action=snapshot");
        REQUIRE(reloaded.config.opt_bool("ai_rotate_180"));
        REQUIRE(reloaded.config.opt_string("ai_bed_roi") == "40,60,560,360");

        // The ini carries the keys in plain text next to the print-host options.
        {
            std::ifstream f(printer.file);
            const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            REQUIRE(text.find("ai_detection_enabled = 1") != std::string::npos);
            REQUIRE(text.find("ai_camera_snapshot_url = http://192.168.50.219/webcam/?action=snapshot") != std::string::npos);
            REQUIRE(text.find("ai_rotate_180 = 1") != std::string::npos);
            REQUIRE(text.find("ai_bed_roi = 40,60,560,360") != std::string::npos);
        }
    }

    THEN("an ini without the ai_* keys loads with the defaults (old physical printers)") {
        const std::string path = temp_ini_path("physical_printer_legacy");
        {
            std::ofstream f(path);
            f << "preset_names = \n"
                 "printer_technology = FFF\n"
                 "host_type = octoprint\n"
                 "print_host = 192.168.50.219\n"
                 "printhost_apikey = \n"
                 "printhost_port = \n";
        }
        DynamicPrintConfig loaded;
        ConfigSubstitutions subs = loaded.load_from_ini(path, ForwardCompatibilitySubstitutionRule::Disable);
        REQUIRE(subs.empty());
        PhysicalPrinter reloaded("Printer 1", make_default_physical_printer_config());
        reloaded.file = path;
        reloaded.update_from_config(loaded);

        REQUIRE_FALSE(reloaded.config.opt_bool("ai_detection_enabled"));
        REQUIRE(reloaded.config.opt_string("ai_camera_snapshot_url").empty());
        REQUIRE_FALSE(reloaded.config.opt_bool("ai_rotate_180"));
        REQUIRE(reloaded.config.opt_string("ai_bed_roi").empty());
        REQUIRE(reloaded.config.opt_string("print_host") == "192.168.50.219");
    }

    THEN("two printers keep independent stored toggles") {
        PhysicalPrinter a("Printer A", make_default_physical_printer_config());
        PhysicalPrinter b("Printer B", make_default_physical_printer_config());
        a.config.option<ConfigOptionBool>("ai_detection_enabled")->value = true;
        b.config.option<ConfigOptionBool>("ai_detection_enabled")->value = false;
        a.file = temp_ini_path("pp_a");
        b.file = temp_ini_path("pp_b");
        a.save();
        b.save();

        DynamicPrintConfig la, lb;
        la.load_from_ini(a.file, ForwardCompatibilitySubstitutionRule::Disable);
        lb.load_from_ini(b.file, ForwardCompatibilitySubstitutionRule::Disable);
        REQUIRE(la.opt_bool("ai_detection_enabled"));
        REQUIRE_FALSE(lb.opt_bool("ai_detection_enabled"));
    }
}
