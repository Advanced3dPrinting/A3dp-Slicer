///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#ifndef slic3r_AiDetection_MoonrakerQuery_hpp_
#define slic3r_AiDetection_MoonrakerQuery_hpp_

#include <string>

namespace Slic3r { namespace ai {

// Moonraker-family host helpers for the print-fail monitor (design §2.6, §1.5).
// Pure URL/JSON code — no Http, no wx — so the offline harness covers the exact strings the
// GUI-side AiDetectionService sends.
//
// Single-object queries only: "?print_stats,pause_resume" style comma-combined queries return
// an empty status on these hosts (KB print-monitoring note), so every helper below asks for
// exactly one object and the pause verification issues two separate GETs.

enum class HostPrintState {
    Printing,     // print_stats.state == "printing"
    Paused,       // print_stats.state == "paused"
    Other,        // standby / complete / cancelled / error / anything else
    Unreachable   // HTTP or JSON failure — fail-open, treated as "not printing"
};

struct HostPoll {
    HostPrintState state = HostPrintState::Unreachable;
    std::string    raw_state; // print_stats.state when parsed
    std::string    error;     // transport/parse reason when !ok
};

// Trim, prefix "http://" when no scheme, drop trailing slashes. Empty input -> empty string.
std::string moonraker_base_url(const std::string& host);
// <base>/printer/objects/query?<object> — ONE object name, no commas.
std::string moonraker_single_object_query_url(const std::string& host, const std::string& object);
// <base>/printer/gcode/script
std::string moonraker_gcode_script_url(const std::string& host);

// JSON request bodies for POST /printer/gcode/script.
std::string moonraker_gcode_script_body(const std::string& script);
std::string moonraker_pause_body(); // {"script":"PAUSE"}

// GET /printer/objects/query?print_stats -> {"result":{"status":{"print_stats":{"state":"..."}}}}
struct PrintStatsQuery {
    bool        ok    = false;
    std::string state;
    std::string error;
};
PrintStatsQuery parse_print_stats_query(const std::string& json);

// GET /printer/objects/query?pause_resume -> result.status.pause_resume.is_paused
bool parse_pause_resume_query(const std::string& json, bool& is_paused);

// GET /printer/objects/query?heater_bed -> result.status.heater_bed.target
bool parse_heater_bed_target(const std::string& json, double& target_c);

// "printing" -> Printing, "paused" -> Paused, anything else -> Other.
HostPrintState classify_print_state(const std::string& state);

}} // namespace Slic3r::ai

#endif // slic3r_AiDetection_MoonrakerQuery_hpp_
