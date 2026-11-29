#pragma once
///|/ Copyright (c) Advanced3dPrinting LLC 2026
///|/ Experimental predictive feature-specific temperature control (Phase 1)
///|/ Custom G-code eligibility policy: fail closed, deny by default.
///|
///| Architecture decision (Phase 1): there is NO trusted-macro mechanism. The
///| scheduler can only reason about the G-code this generator emits, so any
///| executable (non-comment) custom G-code that can enter a buffered layer is
///| treated as having unknown heater side effects: an unknown macro name (e.g.
///| a Klipper gcode_macro) can expand to SET_HEATER_TEMPERATURE or M104
///| without the slicer seeing it, which would desynchronize the thermal
///| model. Every emission path is therefore inventoried at the scope decision
///| (GCodeGenerator::feature_temperature_evaluate_scope) and scanned with the
///| single eligibility check below; the first offending line disables
///| predictive scheduling for the whole job before the first transition.
///|
///| This header is deliberately dependency-free (std only) so the unit tests
///| can compile and exercise the line classification without the slicer.
#include <string>
#include <vector>

namespace Slic3r {
namespace FeatureTemperaturePolicy {

// Standardized commands with no heater side effects: fan control, display
// messages, temperature report, dwell, motion finish, motors off, pause.
// M104/M109/M141/M155 etc. are NOT safe: a literal heater command inside a
// hook is an explicit user instruction the thermal model cannot own, so it
// disables the feature (same policy as an opaque macro: unknown or
// unaccounted effect => deny).
inline const std::vector<const char *> &safe_custom_gcode_commands()
{
    static const std::vector<const char *> commands = {
        "M105", "M106", "M107", "M117", "M118", "M400", "M600",
        "M601", "M25", "M226", "M0", "M1", "M84", "M18", "G4",
    };
    return commands;
}

// Uppercased command word of a (already trimmed) G-code line: the leading
// token up to the first space or tab. Placeholder expansion cannot
// synthesize a command word that is not literally present in the source
// text, so scanning the raw hook text is sound for command detection.
inline std::string custom_gcode_command_word(const std::string &line)
{
    size_t cmd_end = 0;
    while (cmd_end < line.size() && line[cmd_end] != ' ' && line[cmd_end] != '\t')
        ++ cmd_end;
    std::string cmd = line.substr(0, cmd_end);
    for (char &c : cmd)
        c = (c >= 'a' && c <= 'z') ? char(c - 'a' + 'A') : c;
    return cmd;
}

// True when the line is empty, a comment, or starts with a whitelisted
// command word. On failure the offending trimmed line is copied to
// *offender_out (when non-null).
inline bool custom_gcode_line_is_safe(const std::string &raw_line, std::string *offender_out = nullptr)
{
    // Trim.
    size_t b = 0, e = raw_line.size();
    while (b < e && (raw_line[b] == ' ' || raw_line[b] == '\t' || raw_line[b] == '\r')) ++ b;
    while (e > b && (raw_line[e - 1] == ' ' || raw_line[e - 1] == '\t' || raw_line[e - 1] == '\r')) -- e;
    std::string sline = raw_line.substr(b, e - b);
    if (sline.empty() || sline.front() == ';')
        return true;
    const std::string cmd = custom_gcode_command_word(sline);
    for (const char *token : safe_custom_gcode_commands())
        if (cmd == token)
            return true;
    if (offender_out)
        *offender_out = sline;
    return false;
}

// Scans a full multi-line custom G-code text (any hook value, template or
// model event). Returns the first offending trimmed line, or an empty string
// when every line is empty, a comment, or whitelisted.
inline std::string first_unsafe_custom_gcode_line(const std::string &text)
{
    for (size_t pos = 0; pos < text.size(); ) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos)
            end = text.size();
        std::string offender;
        if (! custom_gcode_line_is_safe(text.substr(pos, end - pos), &offender))
            return offender;
        pos = end + 1;
    }
    return std::string();
}

// ---------------------------------------------------------------------------
// Start-script (machine start_gcode) persistent-effects check.
//
// A start script runs before the first buffered layer and its effects persist
// into every scheduled buffer: heater, bed, fan (M106/M107), print speed
// (M220), extrusion flow (M221), pressure advance, acceleration and any
// unknown firmware macro can all invalidate the thermal model's assumptions.
// Merely resetting the nozzle temperature at the end of the script is NOT
// sufficient - the script is eligible only when every executable line is
// either provably inert for the thermal/time model or establishes exactly the
// initial state the model assumes:
//   - inert commands (whitelist): motion/homing, unit and positioning mode,
//     extrusion mode, display messages, temperature report, dwell, pause,
//     motors off.
//   - M104/M109 (nozzle) and M140/M190 (bed): allowed, but the FINAL target
//     the script leaves must equal the temperature the model assumes at
//     layer 1 (first layer temperature, else the normal extrusion
//     temperature; bed: first layer bed temperature). A literal M104 that
//     merely "resets" the heater to an arbitrary value still denies.
//   - everything else (unknown macros, M106/M107, M220/M221, M900, tool
//     selects, ...) denies.
// The scan runs on the EXPANDED start G-code (placeholder parser applied), so
// a template value like M109 S[first_layer_temperature] is checked as the
// literal temperature it becomes. Parameters are matched case-sensitively
// (conventional uppercase G-code); anything else fails closed.
// end_gcode is NOT scanned: it runs after the last buffered layer and no
// scheduled extrusion follows it, so its persistent effects are ruled out by
// position (later postprocessors are denied separately).
//
inline const std::vector<const char *> &inert_start_gcode_commands()
{
    static const std::vector<const char *> commands = {
        "G0", "G1", "G2", "G3", "G4", "G20", "G21", "G28", "G90", "G91", "G92",
        "M0", "M1", "M82", "M83", "M84", "M18", "M105", "M117", "M118", "M400",
        "M600", "M601", "M25", "M226",
    };
    return commands;
}

// Value of a temperature parameter in a comment-stripped, trimmed line:
// primary first (R = set-and-wait on M109/M190), then secondary (S).
// Returns -1 when the parameter is absent or not a plain number
// (unverifiable => deny).
inline int start_gcode_temp_param(const std::string &line, char primary, char secondary)
{
    for (char param : { primary, secondary }) {
        if (param == 0)
            continue;
        size_t pos = line.find(param);
        while (pos != std::string::npos) {
            size_t d = pos + 1;
            if (d < line.size() && line[d] >= '0' && line[d] <= '9') {
                int value = 0;
                while (d < line.size() && line[d] >= '0' && line[d] <= '9') {
                    value = value * 10 + (line[d] - '0');
                    ++ d;
                }
                return value;
            }
            pos = line.find(param, pos + 1);
        }
    }
    return -1;
}

// Scans an EXPANDED start script. Returns an empty string when every
// executable line is inert or establishes the assumed initial heater/bed
// state; otherwise the offending trimmed line (an unknown command, an
// unverifiable heater command, or the line that leaves a mismatched final
// heater/bed state).
inline std::string first_unsafe_start_gcode_line(const std::string &text,
    int assumed_nozzle_temp, int assumed_bed_temp)
{
    int         last_nozzle     = -1;
    int         last_bed        = -1;
    std::string last_nozzle_line, last_bed_line;
    for (size_t pos = 0; pos < text.size(); ) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos)
            end = text.size();
        std::string raw = text.substr(pos, end - pos);
        pos = end + 1;
        size_t b = 0, e = raw.size();
        while (b < e && (raw[b] == ' ' || raw[b] == '\t' || raw[b] == '\r')) ++ b;
        while (e > b && (raw[e - 1] == ' ' || raw[e - 1] == '\t' || raw[e - 1] == '\r')) -- e;
        if (b >= e)
            continue;
        std::string sline = raw.substr(b, e - b);
        if (sline.front() == ';')
            continue;
        std::string code_part = sline;
        size_t comment = code_part.find(';');
        if (comment != std::string::npos)
            code_part = code_part.substr(0, comment);
        const std::string cmd = custom_gcode_command_word(sline);
        bool inert = false;
        for (const char *token : inert_start_gcode_commands())
            if (cmd == token) {
                inert = true;
                break;
            }
        if (inert)
            continue;
        if (cmd == "M104" || cmd == "M109") {
            const int value = start_gcode_temp_param(code_part, cmd == "M109" ? 'R' : 'S', 'S');
            if (value < 0)
                return sline; // unverifiable heater command
            last_nozzle      = value;
            last_nozzle_line = sline;
            continue;
        }
        if (cmd == "M140" || cmd == "M190") {
            const int value = start_gcode_temp_param(code_part, cmd == "M190" ? 'R' : 'S', 'S');
            if (value < 0)
                return sline;
            last_bed      = value;
            last_bed_line = sline;
            continue;
        }
        return sline; // unknown command: unaccounted persistent effects
    }
    // Final-state rule: a script that touches the heaters is eligible only
    // when it leaves exactly the state the model assumes at layer 1.
    if (last_nozzle >= 0 && (assumed_nozzle_temp <= 0 || last_nozzle != assumed_nozzle_temp))
        return last_nozzle_line;
    if (last_bed >= 0 && (assumed_bed_temp <= 0 || last_bed != assumed_bed_temp))
        return last_bed_line;
    return std::string();
}

} // namespace FeatureTemperaturePolicy
} // namespace Slic3r
