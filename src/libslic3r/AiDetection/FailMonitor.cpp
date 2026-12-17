///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#include "FailMonitor.hpp"
#include "ImageIo.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace Slic3r { namespace ai {

namespace {

std::string format_conf(float conf)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f", conf);
    return buf;
}

std::string format_utc_date(uint64_t now_unix)
{
    const std::time_t t = static_cast<std::time_t>(now_unix);
    std::tm tm{};
#if defined(_WIN32)
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
    return buf;
}

std::string format_utc_time(uint64_t now_unix)
{
    const std::time_t t = static_cast<std::time_t>(now_unix);
    std::tm tm{};
#if defined(_WIN32)
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%02d%02d%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buf;
}

} // namespace

const char* yolo_class_name(int cls)
{
    switch (cls) {
    case 0: return "spaghetti";
    case 1: return "stringing";
    case 2: return "zits";
    default: return "failure";
    }
}

std::vector<int> alarm_class_ids(const std::vector<std::string>& names)
{
    if (names.empty())
        return {}; // "any class" (VerdictConfig convention)
    std::vector<int> ids;
    bool             any_known = false;
    for (const std::string& n : names) {
        for (int c = 0; c < kYoloNumClasses; ++c) {
            if (n == yolo_class_name(c)) {
                any_known = true;
                if (std::find(ids.begin(), ids.end(), c) == ids.end())
                    ids.push_back(c);
            }
        }
    }
    if (!any_known)
        return {0, 1, 2}; // all alarm classes when nothing matched (fail toward detecting)
    return ids;
}

int format_conf_percent(float conf)
{
    return int(std::lround(double(conf) * 100.0));
}

std::string format_gcode_temperature(double target_c)
{
    char buf[32];
    if (std::fabs(target_c - std::round(target_c)) < 1e-6)
        std::snprintf(buf, sizeof(buf), "%.0f", target_c);
    else
        std::snprintf(buf, sizeof(buf), "%.1f", target_c);
    return buf;
}

std::string fail_alert_body(const std::string& cls_name, int consecutive, float conf)
{
    return "The detector saw \xE2\x80\x9C" + cls_name + "\xE2\x80\x9D in " + std::to_string(consecutive) +
           " consecutive frames (confidence " + std::to_string(format_conf_percent(conf)) +
           "%). Suggested: check the camera / Mainsail.";
}

std::string fail_alert_toast(const std::string& cls_name, float conf)
{
    return "Possible print failure: " + cls_name + " (" + std::to_string(format_conf_percent(conf)) +
           "%) \xE2\x80\x94 click to view";
}

std::string auto_paused_message(int consecutive, const std::string& cls_name, float conf)
{
    return "Auto-paused after " + std::to_string(consecutive) + " consecutive failure frames (" + cls_name + ", " +
           std::to_string(format_conf_percent(conf)) +
           "%). Resume from the printer screen once you have checked the print.";
}

const char* loop_end_reason_name(LoopEndReason reason)
{
    switch (reason) {
    case LoopEndReason::None:            return "none";
    case LoopEndReason::HostNotPrinting: return "host_not_printing";
    case LoopEndReason::CameraOffline:   return "camera_offline";
    case LoopEndReason::PrinterChanged:  return "printer_changed";
    case LoopEndReason::Stopped:         return "stopped";
    case LoopEndReason::AppQuit:         return "app_quit";
    }
    return "none";
}

YoloMonitorDetector::YoloMonitorDetector(std::unique_ptr<YoloSession> session, float conf_threshold,
                                         std::vector<int> alarm_classes, bool rotate_180)
    : m_session(std::move(session))
    , m_conf(conf_threshold)
    , m_alarm_classes(std::move(alarm_classes))
    , m_rotate_180(rotate_180)
{
}

FrameVerdict YoloMonitorDetector::evaluate(const std::vector<uint8_t>& jpeg)
{
    FrameVerdict v;
    if (!m_session) {
        v.kind   = FrameKind::Unavailable;
        v.reason = "no_session";
        return v;
    }
    try {
        RGBImage rgb;
        if (!decode_jpeg(jpeg, rgb) || rgb.empty()) {
            m_last_error = "decode_failed";
            v.kind       = FrameKind::Unavailable;
            v.reason     = "decode_failed";
            return v;
        }
        if (m_rotate_180) {
            rgb = rotate180_rgb(rgb);
            if (rgb.empty()) {
                m_last_error = "rotate_failed";
                v.kind       = FrameKind::Unavailable;
                v.reason     = "rotate_failed";
                return v;
            }
        }
        const std::vector<YoloDetection> dets = m_session->detect(rgb, m_conf);
        return classify_detections(dets, m_conf, m_alarm_classes);
    } catch (const std::exception& e) {
        m_last_error = e.what();
        v.kind       = FrameKind::Unavailable;
        v.reason     = std::string("inference_failed: ") + e.what();
        return v;
    } catch (...) {
        m_last_error = "inference_failed";
        v.kind       = FrameKind::Unavailable;
        v.reason     = "inference_failed";
        return v;
    }
}

PauseEvent perform_monitor_pause(MonitorHost& host, bool auto_pause, const std::string& cls_name,
                                 int consecutive, float conf)
{
    PauseEvent pe;
    pe.auto_pause  = auto_pause;
    pe.cls_name    = cls_name;
    pe.consecutive = consecutive;
    pe.conf        = conf;

    // Pre-pause bed target (Moonraker PAUSE macros on these machines drop the bed heater; fleet
    // policy v2 re-asserts M140 S<pre-pause target> after the pause is confirmed).
    double        target = 0.0;
    const bool    have_target = host.query_bed_target(target);
    pe.bed_target_known = have_target;
    pe.bed_target_c     = have_target ? target : 0.0;

    const bool sent      = host.send_pause();
    const bool confirmed = sent && host.verify_paused(kFailMonitorPauseVerifyTimeoutS);
    pe.confirmed         = confirmed;

    if (confirmed) {
        if (have_target) {
            pe.bed_reasserted = host.send_gcode("M140 S" + format_gcode_temperature(target));
        }
        pe.message = auto_pause ? auto_paused_message(consecutive, cls_name, conf) : std::string(copy::kPauseConfirmed);
        std::ostringstream ss;
        ss << "pause_source: " << (auto_pause ? "slicer_yolo" : "slicer_yolo_manual");
        if (!cls_name.empty())
            ss << " cls=" << cls_name << " conf=" << format_conf(conf) << " consecutive=" << consecutive;
        if (have_target)
            ss << " bed_target=" << format_gcode_temperature(target)
               << " M140_reassert=" << (pe.bed_reasserted ? "ok" : "failed");
        else
            ss << " bed_target=unknown";
        pe.log_line = ss.str();
    } else {
        std::ostringstream ss;
        ss << "pause_failed: send_pause=" << (sent ? "ok" : "failed") << " verify_paused=failed";
        pe.log_line = ss.str();
    }
    return pe;
}

FailMonitor::FailMonitor(const FailMonitorConfig& cfg)
    : m_cfg(cfg)
{
    VerdictConfig vc;
    vc.alert_consecutive = std::max(1, cfg.settings.alert_consecutive);
    vc.close_consecutive = kFailMonitorCloseCleanConsecutive;
    vc.realert_min_s     = double(std::max(0, cfg.settings.realert_min_s));
    vc.conf_threshold    = float(cfg.settings.conf_threshold);
    vc.alarm_classes     = cfg.alarm_classes;
    m_vm = VerdictMachine(vc);
}

int FailMonitor::pause_consecutive_threshold() const
{
    // NEVER pause from a single frame, even if auto_pause_consecutive is misconfigured to 1.
    return std::max(kFailMonitorMinPauseConsecutive, m_cfg.settings.auto_pause_consecutive);
}

void FailMonitor::stop(LoopEndReason reason)
{
    if (m_ended)
        return;
    m_stop_requested = true;
    m_stop_reason    = reason;
}

MonitorStep FailMonitor::step(MonitorHost& host, MonitorCamera& camera, MonitorDetector& detector, double now_s)
{
    MonitorStep out;
    if (m_ended) {
        out.ended      = true;
        out.end_reason = m_end_reason;
        return out;
    }
    if (m_stop_requested) {
        m_ended        = true;
        m_end_reason   = m_stop_reason;
        out.ended      = true;
        out.end_reason = m_end_reason;
        out.log_lines.push_back(std::string("AI detection monitor: loop ended reason=") + loop_end_reason_name(m_end_reason) +
                                " host=" + m_cfg.host_key);
        return out;
    }

    // 1. Host print-state gate (Moonraker single-object query, evaluated only while printing).
    const HostPoll poll = host.query_print_state();
    if (poll.state != HostPrintState::Printing) {
        ++m_not_printing_polls;
        if (m_not_printing_polls >= kFailMonitorNotPrintingPolls) {
            m_ended        = true;
            m_end_reason   = LoopEndReason::HostNotPrinting;
            out.ended      = true;
            out.end_reason = m_end_reason;
            out.log_lines.push_back("AI detection monitor: host not printing for 2 polls (state=" +
                                    (poll.raw_state.empty() ? std::string("unreachable") : poll.raw_state) +
                                    ") — loop ended, no user output (finished print with no alerts)");
            return out;
        }
        return out; // first non-printing poll: fail-open, wait for the next poll
    }
    m_not_printing_polls = 0;

    // 2. Snapshot (fail-open; 2 consecutive failures suspend the monitor).
    std::vector<uint8_t> jpeg;
    std::string          cam_error;
    if (!camera.fetch(jpeg, cam_error)) {
        ++m_camera_fail_polls;
        FrameVerdict unavailable;
        unavailable.kind   = FrameKind::Unavailable;
        unavailable.reason = "snapshot_failed";
        m_vm.update(unavailable, now_s);
        if (m_camera_fail_polls >= kFailMonitorCameraOfflinePolls) {
            m_ended        = true;
            m_end_reason   = LoopEndReason::CameraOffline;
            out.ended      = true;
            out.end_reason = m_end_reason;
            out.status_lines.push_back(copy::kCameraOfflineStatus);
            out.log_lines.push_back("AI detection monitor: camera offline for 2 polls (" +
                                    (cam_error.empty() ? std::string("snapshot failed") : cam_error) +
                                    ") — monitoring suspended, no verdicts/alerts");
            return out;
        }
        return out;
    }
    m_camera_fail_polls = 0;

    // 3. Decode + inference + verdict classification. Unavailable detector = fail-open.
    const FrameVerdict verdict = detector.evaluate(jpeg);
    if (verdict.kind == FrameKind::Unavailable) {
        m_vm.update(verdict, now_s);
        out.log_lines.push_back("AI detection monitor: detector unavailable (" + verdict.reason +
                                ") — fail-open, no alert");
        return out;
    }
    const AlertDecision decision = m_vm.update(verdict, now_s);
    if (verdict.kind == FrameKind::Flagged) {
        out.log_lines.push_back("AI detection monitor: flagged frame cls=" + std::string(yolo_class_name(verdict.cls)) +
                                " conf=" + format_conf(verdict.conf) + " consecutive=" + std::to_string(decision.consecutive_bad));
    }

    // 4. Alert (alert_consecutive consecutive flagged frames -> exactly one alert per incident,
    //    re-alert only after realert_min_s).
    const bool pause_due = m_cfg.settings.auto_pause && host.pause_supported() && !m_pause_attempted &&
                           !m_auto_paused && decision.consecutive_bad >= pause_consecutive_threshold();

    if (decision.alert) {
        ++m_alerts_emitted;
        const std::string cls_name = yolo_class_name(verdict.cls);
        std::string       saved_path;
        if (!m_cfg.frames_root.empty()) {
            // Archive names use wall-clock UTC time, never the caller's monotonic now_s.
            const uint64_t wall_s = m_cfg.wall_now ? m_cfg.wall_now() : static_cast<uint64_t>(std::time(nullptr));
            std::string err;
            if (archive_frame_jpeg(m_cfg.frames_root, jpeg, wall_s, &saved_path, &err)) {
                const int removed = prune_frame_archive(m_cfg.frames_root, m_cfg.settings.frame_retention_days, wall_s);
                if (removed > 0)
                    out.log_lines.push_back("AI detection monitor: pruned " + std::to_string(removed) + " expired frame(s)");
            } else {
                out.log_lines.push_back("AI detection monitor: frame archive failed (" + err + ")");
            }
        }
        out.has_alert          = true;
        out.alert.title        = copy::kFailAlertTitle;
        out.alert.body         = fail_alert_body(cls_name, decision.consecutive_bad, verdict.conf);
        out.alert.toast        = fail_alert_toast(cls_name, verdict.conf);
        out.alert.cls_name     = cls_name;
        out.alert.consecutive  = decision.consecutive_bad;
        out.alert.conf         = verdict.conf;
        out.alert.re_alert     = decision.re_alert;
        // §2.3: "Pause print" is offered only when auto_pause is on and the host is Moonraker —
        // and not when this frame is already auto-pausing.
        out.alert.offer_pause  = m_cfg.settings.auto_pause && host.pause_supported() && !pause_due && !m_auto_paused;
        out.alert.snapshot_path = saved_path;
        out.alert.snapshot_jpeg = jpeg;
        out.log_lines.push_back("AI detection monitor: ALERT cls=" + cls_name + " conf=" + format_conf(verdict.conf) +
                                " consecutive=" + std::to_string(decision.consecutive_bad) +
                                (decision.re_alert ? " re_alert=1" : " re_alert=0") +
                                (saved_path.empty() ? std::string("") : " frame=" + saved_path));
    }

    // 5. Opt-in declarative pause (auto_pause=1 only; never from a single frame).
    if (pause_due) {
        m_pause_attempted = true;
        const PauseEvent pe = perform_monitor_pause(host, true, yolo_class_name(verdict.cls),
                                                    decision.consecutive_bad, verdict.conf);
        out.has_pause = true;
        out.pause     = pe;
        out.log_lines.push_back(pe.log_line);
        if (pe.confirmed) {
            m_auto_paused = true;
            if (out.has_alert)
                out.alert.offer_pause = false;
        }
    }

    return out;
}

// ---- Frame archive --------------------------------------------------------------------------

std::string frame_archive_path(const std::string& frames_root, uint64_t now_unix)
{
    if (frames_root.empty())
        return std::string();
    const std::filesystem::path root(frames_root);
    return (root / format_utc_date(now_unix) / (format_utc_time(now_unix) + ".jpg")).string();
}

bool archive_frame_jpeg(const std::string& frames_root, const std::vector<uint8_t>& jpeg,
                        uint64_t now_unix, std::string* out_path, std::string* err)
{
    if (frames_root.empty() || jpeg.empty()) {
        if (err)
            *err = "empty frames_root or frame";
        return false;
    }
    const std::filesystem::path path(frame_archive_path(frames_root, now_unix));
    std::error_code             ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        if (err)
            *err = "mkdir failed: " + ec.message();
        return false;
    }
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) {
        if (err)
            *err = "cannot open " + path.string();
        return false;
    }
    f.write(reinterpret_cast<const char*>(jpeg.data()), std::streamsize(jpeg.size()));
    if (!f) {
        if (err)
            *err = "write failed: " + path.string();
        return false;
    }
    if (out_path)
        *out_path = path.string();
    return true;
}

int prune_frame_archive(const std::string& frames_root, int retention_days, uint64_t now_unix)
{
    if (frames_root.empty() || retention_days <= 0)
        return 0;
    namespace fs = std::filesystem;
    const fs::path root(frames_root);
    std::error_code ec;
    if (!fs::is_directory(root, ec))
        return 0;

    const uint64_t cutoff = now_unix > uint64_t(retention_days) * 86400u
                                ? now_unix - uint64_t(retention_days) * 86400u
                                : 0;
    int removed = 0;
    for (const auto& entry : fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec)) {
        if (ec)
            break;
        if (!entry.is_regular_file(ec))
            continue;
        // Date directories are laid out as <YYYY-MM-DD>/<HHMMSS>.jpg; only prune archived frames.
        const std::string ext = entry.path().extension().string();
        if (ext != ".jpg" && ext != ".jpeg")
            continue;
        std::error_code fec;
        const auto ftime = fs::last_write_time(entry.path(), fec);
        if (fec)
            continue;
        // last_write_time is file_clock; convert to unix seconds via the epoch offset.
        const auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
            ftime - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
        const uint64_t mtime = uint64_t(std::chrono::duration_cast<std::chrono::seconds>(sctp.time_since_epoch()).count());
        if (mtime < cutoff) {
            std::error_code rec;
            if (fs::remove(entry.path(), rec) && !rec)
                ++removed;
        }
    }
    // Remove date directories that became empty (root itself is kept).
    for (const auto& entry : fs::directory_iterator(root, ec)) {
        if (ec)
            break;
        std::error_code dec;
        if (entry.is_directory(dec) && fs::is_empty(entry.path(), dec) && !dec)
            fs::remove(entry.path(), dec);
    }
    return removed;
}

}} // namespace Slic3r::ai
