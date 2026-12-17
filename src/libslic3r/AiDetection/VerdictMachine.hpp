///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#ifndef slic3r_AiDetection_VerdictMachine_hpp_
#define slic3r_AiDetection_VerdictMachine_hpp_

#include "YoloDetector.hpp"

#include <string>
#include <vector>

namespace Slic3r { namespace ai {

// Print-fail verdict state machine (design §2.6 step 3 / §1.5; fleet
// a3dp_pi5_detector.py:297-327):
//   - alert_consecutive (3) consecutive flagged frames -> exactly one alert
//   - any clean frame resets the consecutive counter
//   - incident closes after close_consecutive (3) consecutive clean frames
//   - while an incident is open, re-alert only after realert_min_s (1800 s)
//   - fail-open: unavailable detector/snapshot frames never alert or block

struct VerdictConfig {
    int               alert_consecutive = 3;
    int               close_consecutive = 3;
    double            realert_min_s     = 1800.0;
    float             conf_threshold    = 0.30f;   // Pi deploy value
    std::vector<int>  alarm_classes     = {0};     // spaghetti only (Pi deploy); empty = any class
};

enum class FrameKind {
    Clean,        // evaluated, nothing alarming
    Flagged,      // evaluated, an alarm-class detection above threshold
    Unavailable   // snapshot failed / detector dead — fail open, never alert
};

struct FrameVerdict {
    FrameKind   kind = FrameKind::Clean;
    int         cls  = -1;
    float       conf = 0.0f;
    std::string reason;
};

// Port of the Python verdict pick: detections are already conf-filtered; take the highest-conf
// detection, flag it only if its class is in alarm_classes (empty = any). A non-alarm best class
// counts as Clean (counters reset), matching a3dp_pi5_detector.py:300-308.
FrameVerdict classify_detections(const std::vector<YoloDetection>& dets, float conf_threshold,
                                 const std::vector<int>& alarm_classes);

struct AlertDecision {
    bool        alert          = false;
    bool        re_alert       = false; // true when this alert is a cooldown re-alert
    bool        incident_closed = false;
    int         consecutive_bad = 0;
    int         cls  = -1;
    float       conf = 0.0f;
    std::string reason; // alert_consecutive | realert_cooldown | clean | fail_open_unavailable
};

class VerdictMachine {
public:
    explicit VerdictMachine(const VerdictConfig& cfg = VerdictConfig()) : m_cfg(cfg) {}

    void          reset();
    AlertDecision update(const FrameVerdict& verdict, double now_s);

    bool          incident_open() const { return m_incident_open; }
    int           consecutive_bad() const { return m_consecutive_bad; }
    int           consecutive_clean() const { return m_consecutive_clean; }
    const VerdictConfig& config() const { return m_cfg; }

    // A verdict older than this is stale and must not block a print (GATE-CONTRACT, design §1.5).
    static bool   is_stale(double last_verdict_time_s, double now_s, double max_age_s = 300.0);

private:
    VerdictConfig m_cfg;
    int           m_consecutive_bad   = 0;
    int           m_consecutive_clean = 0;
    bool          m_incident_open     = false;
    double        m_last_alert_s      = 0.0;
};

}} // namespace Slic3r::ai

#endif // slic3r_AiDetection_VerdictMachine_hpp_
