///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#include "MoonrakerQuery.hpp"

#include "../../nlohmann/json.hpp"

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

// Moonraker answers a successful query with {"result":{"status":{<object>:{...}}}}; an error
// comes back as {"error":{"code":..,"message":".."}} (HTTP status is still 200 for JSON-RPC
// style errors on some builds). Both shapes are handled. `out` receives a copy of the object
// status (never a pointer into a local document).
bool object_status(const std::string& body, const std::string& object, nlohmann::json& out, std::string& error)
{
    try {
        const nlohmann::json doc = nlohmann::json::parse(body);
        if (!doc.is_object()) {
            error = "moonraker response is not a JSON object";
            return false;
        }
        if (auto it = doc.find("error"); it != doc.end() && !it->is_null()) {
            error = "moonraker error: " + (it->is_object() && it->contains("message") && it->at("message").is_string()
                                               ? it->at("message").get<std::string>()
                                               : it->dump());
            return false;
        }
        auto result = doc.find("result");
        if (result == doc.end() || !result->is_object()) {
            error = "moonraker response has no result object";
            return false;
        }
        auto status = result->find("status");
        if (status == result->end() || !status->is_object()) {
            error = "moonraker response has no result.status object";
            return false;
        }
        auto obj = status->find(object);
        if (obj == status->end() || !obj->is_object()) {
            error = "moonraker response has no result.status." + object;
            return false;
        }
        out = *obj;
        return true;
    } catch (const std::exception& e) {
        error = std::string("moonraker JSON parse error: ") + e.what();
        return false;
    }
}

} // namespace

std::string moonraker_base_url(const std::string& host)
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

std::string moonraker_single_object_query_url(const std::string& host, const std::string& object)
{
    const std::string base = moonraker_base_url(host);
    if (base.empty())
        return std::string();
    return base + "/printer/objects/query?" + trim_copy(object);
}

std::string moonraker_gcode_script_url(const std::string& host)
{
    const std::string base = moonraker_base_url(host);
    if (base.empty())
        return std::string();
    return base + "/printer/gcode/script";
}

std::string moonraker_gcode_script_body(const std::string& script)
{
    return nlohmann::json{{"script", script}}.dump();
}

std::string moonraker_pause_body()
{
    return moonraker_gcode_script_body("PAUSE");
}

PrintStatsQuery parse_print_stats_query(const std::string& json)
{
    PrintStatsQuery      q;
    std::string          error;
    nlohmann::json       obj;
    if (!object_status(json, "print_stats", obj, error)) {
        q.error = error;
        return q;
    }
    auto state = obj.find("state");
    if (state == obj.end() || !state->is_string() || state->get<std::string>().empty()) {
        q.error = "print_stats.state missing";
        return q;
    }
    q.ok    = true;
    q.state = state->get<std::string>();
    return q;
}

bool parse_pause_resume_query(const std::string& json, bool& is_paused)
{
    std::string    error;
    nlohmann::json obj;
    if (!object_status(json, "pause_resume", obj, error))
        return false;
    auto v = obj.find("is_paused");
    if (v == obj.end() || !v->is_boolean())
        return false;
    is_paused = v->get<bool>();
    return true;
}

bool parse_heater_bed_target(const std::string& json, double& target_c)
{
    std::string    error;
    nlohmann::json obj;
    if (!object_status(json, "heater_bed", obj, error))
        return false;
    auto v = obj.find("target");
    if (v == obj.end() || !v->is_number())
        return false;
    target_c = v->get<double>();
    return true;
}

HostPrintState classify_print_state(const std::string& state)
{
    if (state == "printing")
        return HostPrintState::Printing;
    if (state == "paused")
        return HostPrintState::Paused;
    return HostPrintState::Other;
}

}} // namespace Slic3r::ai
