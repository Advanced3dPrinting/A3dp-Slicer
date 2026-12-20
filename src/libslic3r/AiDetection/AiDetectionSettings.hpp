///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#ifndef slic3r_AiDetection_Settings_hpp_
#define slic3r_AiDetection_Settings_hpp_

#include <string>
#include <vector>

namespace Slic3r {

class AppConfig;

namespace ai {

// Global AI-detection tunables, AppConfig section [ai_detection] (design §2.2 B).
// Every key is optional: a missing or malformed value falls back to the documented default
// below, so an untouched A3dp-Slicer.ini behaves exactly like the design's sample block.
struct AiDetectionSettings {
    bool prompt_on_start            = true;   // ask "Run AI checks?" on Upload-and-Print
    bool bed_check                  = true;   // enable the bed-clear option in the ask dialog
    bool fail_detection             = true;   // enable the print-fail watch option
    int  cadence_s                  = 10;     // failure snapshot interval, clamped 5..60
    double conf_threshold           = 0.30;   // YOLO conf floor (Pi deploy value)
    std::vector<std::string> alarm_classes = { "spaghetti", "stringing", "zits" };
    int  alert_consecutive          = 3;      // agreeing bad frames before an alert
    int  realert_min_s              = 1800;   // re-alert cooldown
    bool auto_pause                 = false;  // OFF by default (single-model YOLO pause unsupported)
    int  auto_pause_consecutive     = 3;
    int  frame_retention_days       = 7;      // local snapshot archive under <datadir>/ai/frames
    int  camera_probe_interval_s    = 60;     // Device-page re-probe interval while visible
    int  bed_pixel_thresh           = 18;     // /255 gray per-pixel diff threshold
    double bed_area_occ             = 0.003;  // 0.3 % of ROI = occupied
    double bed_area_clear           = 0.001;  // 0.1 % of ROI = clear
    int  bed_hysteresis_n           = 2;      // consecutive agreeing frames

    // Reads the [ai_detection] section through app_config->get("ai_detection", key), applying the
    // defaults above for absent/invalid entries.
    static AiDetectionSettings load(const AppConfig& cfg);
};

}} // namespace Slic3r::ai

#endif // slic3r_AiDetection_Settings_hpp_
