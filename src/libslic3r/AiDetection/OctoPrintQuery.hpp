///|/ Copyright (c) Advanced3dPrinting LLC 2026
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#ifndef slic3r_AiDetection_OctoPrintQuery_hpp_
#define slic3r_AiDetection_OctoPrintQuery_hpp_

#include "MoonrakerQuery.hpp" // HostPrintState, HostPoll (shared host-poll vocabulary)

#include <string>

namespace Slic3r { namespace ai {

// OctoPrint-family host helpers for the print-fail monitor (design §2.6, P7 host coverage).
// Pure URL/JSON code — no Http, no wx — so the offline harness covers the exact strings the
// GUI-side AiDetectionService sends. This is the same OctoPrint REST API Utils/OctoPrint.cpp
// already talks to (same X-Api-Key header with printhost_apikey):
//
//   GET  <base>/api/job               {"state":"Printing", ...}       print state (job gate)
//   POST <base>/api/job               {"command":"pause","action":"pause"}   pause
//   GET  <base>/api/printer           {"temperature":{"bed":{"target":..}}}  pre-pause bed target
//   POST <base>/api/printer/command   {"commands":["M140 S60"]}       M140 re-assert
//
// OctoPrint answers successful POSTs with 204 No Content, so callers accept any 2xx.

// Trim, prefix "http://" when no scheme, drop trailing slashes. Empty input -> empty string.
std::string octoprint_base_url(const std::string& host);
std::string octoprint_job_url(const std::string& host);
std::string octoprint_printer_url(const std::string& host);
std::string octoprint_command_url(const std::string& host);

// JSON request bodies.
std::string octoprint_pause_body();      // {"command":"pause","action":"pause"}
std::string octoprint_resume_body();     // {"command":"pause","action":"resume"}
std::string octoprint_gcode_body(const std::string& script); // {"commands":["<script>"]}
std::string octoprint_bed_target_body(double target_c);      // {"command":"target","target":<T>}

// GET /api/job -> {"state":"Printing","progress":{...},"job":{...}}
struct OctoPrintJobQuery {
    bool        ok    = false;
    std::string state; // raw "state" value
    std::string error;
};
OctoPrintJobQuery parse_octoprint_job(const std::string& json);

// GET /api/printer -> temperature.bed.target (absent/null when the key lacks temperature access
// or the bed heater is off -> false, caller treats the pre-pause target as unknown).
bool parse_octoprint_printer_bed_target(const std::string& json, double& target_c);

// OctoPrint /api/job state -> HostPrintState (case-insensitive):
//   "printing", "resuming" -> Printing
//   "paused",   "pausing"  -> Paused
//   anything else (Operational, Finishing, Cancelling, Error, Offline, Starting, ...) -> Other
HostPrintState classify_octoprint_state(const std::string& state);

}} // namespace Slic3r::ai

#endif // slic3r_AiDetection_OctoPrintQuery_hpp_
