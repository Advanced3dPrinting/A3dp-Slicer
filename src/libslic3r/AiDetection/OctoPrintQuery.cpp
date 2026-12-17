///|/ Copyright (c) Advanced3dPrinting LLC 2026
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#include "OctoPrintQuery.hpp"

#include "../../nlohmann/json.hpp"

#include <cmath>
#include <cctype>

namespace Slic3r { namespace ai {

namespace {

std::string trim_copy(const std::string& s)
{
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

std::string lower_copy(std::string s)
{
    for (char& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

} // namespace

std::string octoprint_base_url(const std::string& host)
{
    std::string h = trim_copy(host);
    if (h.empty())
        return h;
    if (h.find("://") == std::string::npos)
        h = "http://" + h;
    while (!h.empty() && h.back() == '/')
        h.pop_back();
    return h;
}

std::string octoprint_job_url(const std::string& host)
{
    const std::string base = octoprint_base_url(host);
    return base.empty() ? std::string() : base + "/api/job";
}

std::string octoprint_printer_url(const std::string& host)
{
    const std::string base = octoprint_base_url(host);
    return base.empty() ? std::string() : base + "/api/printer";
}

std::string octoprint_command_url(const std::string& host)
{
    const std::string base = octoprint_base_url(host);
    return base.empty() ? std::string() : base + "/api/printer/command";
}

std::string octoprint_pause_body()
{
    return nlohmann::json{{"command", "pause"}, {"action", "pause"}}.dump();
}

std::string octoprint_resume_body()
{
    return nlohmann::json{{"command", "pause"}, {"action", "resume"}}.dump();
}

std::string octoprint_gcode_body(const std::string& script)
{
    return nlohmann::json{{"commands", nlohmann::json::array({script})}}.dump();
}

std::string octoprint_bed_target_body(double target_c)
{
    nlohmann::json body{{"command", "target"}};
    if (std::floor(target_c) == target_c)
        body["target"] = static_cast<long long>(std::llround(target_c));
    else
        body["target"] = target_c;
    return body.dump();
}

OctoPrintJobQuery parse_octoprint_job(const std::string& json)
{
    OctoPrintJobQuery q;
    try {
        const nlohmann::json doc = nlohmann::json::parse(json);
        if (!doc.is_object()) {
            q.error = "octoprint /api/job response is not a JSON object";
            return q;
        }
        auto state = doc.find("state");
        if (state == doc.end() || !state->is_string() || state->get<std::string>().empty()) {
            q.error = "octoprint /api/job state missing";
            return q;
        }
        q.ok    = true;
        q.state = state->get<std::string>();
        return q;
    } catch (const std::exception& e) {
        q.error = std::string("octoprint JSON parse error: ") + e.what();
        return q;
    }
}

bool parse_octoprint_printer_bed_target(const std::string& json, double& target_c)
{
    try {
        const nlohmann::json doc = nlohmann::json::parse(json);
        if (!doc.is_object())
            return false;
        auto temperature = doc.find("temperature");
        if (temperature == doc.end() || !temperature->is_object())
            return false;
        auto bed = temperature->find("bed");
        if (bed == temperature->end() || !bed->is_object())
            return false;
        auto target = bed->find("target");
        if (target == bed->end() || !target->is_number())
            return false;
        target_c = target->get<double>();
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

HostPrintState classify_octoprint_state(const std::string& state)
{
    const std::string s = lower_copy(trim_copy(state));
    if (s == "printing" || s == "resuming")
        return HostPrintState::Printing;
    if (s == "paused" || s == "pausing")
        return HostPrintState::Paused;
    return HostPrintState::Other;
}

}} // namespace Slic3r::ai
