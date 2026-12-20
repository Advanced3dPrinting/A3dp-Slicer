///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#include "AiDetectionSettings.hpp"
#include "libslic3r/AppConfig.hpp"

#include <algorithm>
#include <cstdlib>

namespace Slic3r { namespace ai {

namespace {

bool parse_bool(const std::string& raw, bool fallback)
{
    if (raw.empty())
        return fallback;
    if (raw == "1" || raw == "true" || raw == "True" || raw == "yes")
        return true;
    if (raw == "0" || raw == "false" || raw == "False" || raw == "no")
        return false;
    return fallback;
}

int parse_int(const std::string& raw, int fallback, int lo, int hi)
{
    if (raw.empty())
        return fallback;
    char* end = nullptr;
    const long v = std::strtol(raw.c_str(), &end, 10);
    if (end == raw.c_str() || *end != '\0')
        return fallback;
    if (v < lo)
        return lo;
    if (v > hi)
        return hi;
    return int(v);
}

double parse_double(const std::string& raw, double fallback)
{
    if (raw.empty())
        return fallback;
    char* end = nullptr;
    const double v = std::strtod(raw.c_str(), &end);
    if (end == raw.c_str() || *end != '\0')
        return fallback;
    return v;
}

std::vector<std::string> parse_class_list(const std::string& raw, const std::vector<std::string>& fallback)
{
    if (raw.empty())
        return fallback;
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos <= raw.size()) {
        const size_t comma = raw.find(',', pos);
        std::string item = raw.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        const size_t b = item.find_first_not_of(" \t");
        const size_t e = item.find_last_not_of(" \t");
        if (b != std::string::npos)
            out.push_back(item.substr(b, e - b + 1));
        if (comma == std::string::npos)
            break;
        pos = comma + 1;
    }
    return out;
}

} // namespace

AiDetectionSettings AiDetectionSettings::load(const AppConfig& cfg)
{
    AiDetectionSettings s;
    const auto get = [&cfg](const char* key) { return cfg.get("ai_detection", key); };

    s.prompt_on_start         = parse_bool(get("prompt_on_start"), s.prompt_on_start);
    s.bed_check               = parse_bool(get("bed_check"), s.bed_check);
    s.fail_detection          = parse_bool(get("fail_detection"), s.fail_detection);
    s.cadence_s               = parse_int(get("cadence_s"), s.cadence_s, 5, 60);
    s.conf_threshold          = parse_double(get("conf_threshold"), s.conf_threshold);
    s.alarm_classes           = parse_class_list(get("alarm_classes"), s.alarm_classes);
    s.alert_consecutive       = parse_int(get("alert_consecutive"), s.alert_consecutive, 1, 1000);
    s.realert_min_s           = parse_int(get("realert_min_s"), s.realert_min_s, 0, 1000000);
    s.auto_pause              = parse_bool(get("auto_pause"), s.auto_pause);
    s.auto_pause_consecutive  = parse_int(get("auto_pause_consecutive"), s.auto_pause_consecutive, 1, 1000);
    s.frame_retention_days    = parse_int(get("frame_retention_days"), s.frame_retention_days, 0, 3650);
    s.camera_probe_interval_s = parse_int(get("camera_probe_interval_s"), s.camera_probe_interval_s, 5, 3600);
    s.bed_pixel_thresh        = parse_int(get("bed_pixel_thresh"), s.bed_pixel_thresh, 1, 255);
    s.bed_area_occ            = parse_double(get("bed_area_occ"), s.bed_area_occ);
    s.bed_area_clear          = parse_double(get("bed_area_clear"), s.bed_area_clear);
    s.bed_hysteresis_n        = parse_int(get("bed_hysteresis_n"), s.bed_hysteresis_n, 1, 100);
    return s;
}

}} // namespace Slic3r::ai
