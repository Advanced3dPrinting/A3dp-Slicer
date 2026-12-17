///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#include "VerdictMachine.hpp"

#include <algorithm>

namespace Slic3r { namespace ai {

namespace {
bool is_alarm_class(int cls, const std::vector<int>& alarm_classes)
{
    return alarm_classes.empty() ||
           std::find(alarm_classes.begin(), alarm_classes.end(), cls) != alarm_classes.end();
}
} // namespace

FrameVerdict classify_detections(const std::vector<YoloDetection>& dets, float conf_threshold,
                                 const std::vector<int>& alarm_classes)
{
    FrameVerdict v;
    // yolo_postprocess already returns conf-descending detections, but callers may hand us any
    // vector — pick the best detection above threshold explicitly.
    const YoloDetection* best = nullptr;
    for (const YoloDetection& d : dets) {
        if (d.conf > conf_threshold && (!best || d.conf > best->conf))
            best = &d;
    }
    if (!best)
        return v;
    v.cls  = best->cls;
    v.conf = best->conf;
    if (is_alarm_class(best->cls, alarm_classes)) {
        v.kind = FrameKind::Flagged;
        v.reason = "detection";
    } else {
        v.kind = FrameKind::Clean;
        v.reason = "non_alarm_class";
    }
    return v;
}

void VerdictMachine::reset()
{
    m_consecutive_bad   = 0;
    m_consecutive_clean = 0;
    m_incident_open     = false;
    m_last_alert_s      = 0.0;
}

bool VerdictMachine::is_stale(double last_verdict_time_s, double now_s, double max_age_s)
{
    return (now_s - last_verdict_time_s) > max_age_s;
}

AlertDecision VerdictMachine::update(const FrameVerdict& v, double now_s)
{
    AlertDecision d;
    const int alert_n = std::max(1, m_cfg.alert_consecutive);
    const int close_n = std::max(1, m_cfg.close_consecutive);

    if (v.kind == FrameKind::Unavailable) {
        // Fail-open: a dead detector or failed snapshot produces no evidence and no alert.
        m_consecutive_bad = 0;
        d.consecutive_bad = m_consecutive_bad;
        d.reason = "fail_open_unavailable";
        return d;
    }

    if (v.kind == FrameKind::Clean) {
        m_consecutive_bad = 0;
        d.consecutive_bad = m_consecutive_bad;
        d.reason = "clean";
        if (m_incident_open) {
            ++m_consecutive_clean;
            if (m_consecutive_clean >= close_n) {
                m_incident_open     = false;
                m_consecutive_clean = 0;
                d.incident_closed   = true;
                d.reason            = "incident_closed";
            }
        } else {
            m_consecutive_clean = 0;
        }
        return d;
    }

    // Flagged frame.
    m_consecutive_clean = 0;
    ++m_consecutive_bad;
    d.consecutive_bad = m_consecutive_bad;
    d.cls  = v.cls;
    d.conf = v.conf;

    if (m_consecutive_bad >= alert_n && !m_incident_open) {
        m_incident_open = true;
        m_last_alert_s  = now_s;
        d.alert         = true;
        d.reason        = "alert_consecutive";
    } else if (m_incident_open && (now_s - m_last_alert_s) > m_cfg.realert_min_s) {
        m_last_alert_s = now_s;
        d.alert        = true;
        d.re_alert     = true;
        d.reason       = "realert_cooldown";
    } else {
        d.reason = "flagged";
    }
    return d;
}

}} // namespace Slic3r::ai
