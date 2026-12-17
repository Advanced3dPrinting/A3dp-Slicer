///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#ifndef slic3r_AiDetection_FailMonitor_hpp_
#define slic3r_AiDetection_FailMonitor_hpp_

#include "AiDetectionSettings.hpp"
#include "MoonrakerQuery.hpp"
#include "VerdictMachine.hpp"
#include "YoloDetector.hpp"
#include "YoloSession.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace Slic3r { namespace ai {

// Print-fail monitor (design §2.6, P6). Pure, wx-free state machine: HTTP, ORT and wx live in the
// callers (AiDetectionService + GUI/AiDetectionDialog); everything verdict/alert/pause/archive
// related is driven here so the offline harness can script host, camera and detector.

// Exact UI copy from design §2.3 (print-fail alert + pause dialogs + status line).
namespace copy {

constexpr const char* kFailAlertTitle      = "Possible print failure detected";
constexpr const char* kFailAlertView       = "View snapshot";
constexpr const char* kFailAlertPause      = "Pause print";
constexpr const char* kFailAlertDismiss    = "Dismiss";
constexpr const char* kPauseConfirmed      = "Print paused by AI detection. Check the print, then resume from the printer screen or Mainsail.";
constexpr const char* kCameraOfflineStatus = "AI detection paused: camera offline";

} // namespace copy

// "spaghetti" / "stringing" / "zits" for class ids 0..2.
const char* yolo_class_name(int cls);
// Maps the [ai_detection] alarm_classes names onto class ids. Unknown names are ignored; an empty
// list means "any class" (VerdictConfig convention) and a list with no known name falls back to
// all three alarm classes.
std::vector<int> alarm_class_ids(const std::vector<std::string>& names);

// NN% with rounding, matching the copy templates ("confidence 94%").
int         format_conf_percent(float conf);
// "60" for 60.0, "60.5" otherwise (M140 S<target> re-assert).
std::string format_gcode_temperature(double target_c);

// §2.3 copy templates.
//   body : The detector saw “<class>” in N consecutive frames (confidence NN%). Suggested: check
//          the camera / Mainsail.
//   toast: Possible print failure: <class> (NN%) — click to view
//   auto : Auto-paused after N consecutive failure frames (class, NN%). Resume from the printer
//          screen once you have checked the print.
std::string fail_alert_body(const std::string& cls_name, int consecutive, float conf);
std::string fail_alert_toast(const std::string& cls_name, float conf);
std::string auto_paused_message(int consecutive, const std::string& cls_name, float conf);

// ---- Host / camera / detector interfaces (implemented by AiDetectionService / tests) --------

class MonitorHost {
public:
    virtual ~MonitorHost() = default;
    // True when the host family has a verified pause write path: Moonraker family (Moonraker, and
    // Snapmaker U1 once feature/snapmaker-u1 merges) and OctoPrint family (OctoPrint, Klipper —
    // POST /api/job pause, P7). Gates auto_pause and the alert dialog's "Pause print" button.
    virtual bool      pause_supported() const = 0;
    // Host print-state query: Moonraker GET /printer/objects/query?print_stats, or OctoPrint
    // GET /api/job (single-object on Moonraker hosts).
    virtual HostPoll  query_print_state() = 0;
    // GET /printer/objects/query?heater_bed before pausing (pre-pause bed target).
    virtual bool      query_bed_target(double& target_c) = 0;
    // POST /printer/gcode/script {"script":"PAUSE"}.
    virtual bool      send_pause() = 0;
    // Polls pause_resume.is_paused AND print_stats.state=="paused" until both hold or timeout_s
    // seconds elapse (design §2.6 step 4: 10 s).
    virtual bool      verify_paused(int timeout_s) = 0;
    // POST /printer/gcode/script {"script":"<script>"} (M140 S<target> re-assert).
    virtual bool      send_gcode(const std::string& script) = 0;
};

class MonitorCamera {
public:
    virtual ~MonitorCamera() = default;
    // Snapshot JPEG bytes. false + reason on failure (fail-open).
    virtual bool fetch(std::vector<uint8_t>& jpeg, std::string& error) = 0;
};

class MonitorDetector {
public:
    virtual ~MonitorDetector() = default;
    // decode -> rotate -> YOLO -> classify. FrameKind::Unavailable on any failure (fail-open).
    virtual FrameVerdict evaluate(const std::vector<uint8_t>& jpeg) = 0;
};

// Real detector: JPEG decode (libjpeg) -> optional 180 rotation -> cached ONNX Runtime session ->
// yolo_preprocess/postprocess -> classify_detections. Never throws: any failure becomes
// FrameVerdict{Unavailable}.
class YoloMonitorDetector : public MonitorDetector {
public:
    YoloMonitorDetector(std::unique_ptr<YoloSession> session, float conf_threshold,
                        std::vector<int> alarm_classes, bool rotate_180);
    FrameVerdict evaluate(const std::vector<uint8_t>& jpeg) override;

    const std::string& last_error() const { return m_last_error; }

private:
    std::unique_ptr<YoloSession> m_session;
    float                        m_conf = 0.30f;
    std::vector<int>             m_alarm_classes;
    bool                         m_rotate_180 = false;
    std::string                  m_last_error;
};

// ---- Monitor configuration / outputs --------------------------------------------------------

constexpr int    kFailMonitorCloseCleanConsecutive = 3;  // incident closes after 3 clean frames
constexpr int    kFailMonitorNotPrintingPolls      = 2;  // loop ends after 2 non-printing polls
constexpr int    kFailMonitorCameraOfflinePolls    = 2;  // suspend after 2 snapshot failures
constexpr int    kFailMonitorPauseVerifyTimeoutS   = 10; // verify pause within 10 s
constexpr int    kFailMonitorMinPauseConsecutive   = 2;  // NEVER pause from a single frame

struct FailMonitorConfig {
    AiDetectionSettings settings;
    std::vector<int>    alarm_classes;      // resolved class ids (alarm_class_ids)
    std::string         host_key;           // print_host (logging / incident scope)
    std::string         frames_root;        // <datadir>/ai/frames ("" = no archive)
    std::string         host_label = "moonraker";
    // Wall-clock unix seconds for archive naming/pruning; empty = std::time(nullptr). Verdict
    // timing stays on the caller's monotonic now_s; tests inject a fixed clock here.
    std::function<uint64_t()> wall_now;
};

enum class LoopEndReason {
    None,
    HostNotPrinting, // 2 consecutive polls without state=="printing" (print finished / aborted)
    CameraOffline,   // 2 consecutive snapshot failures (status line emitted once)
    PrinterChanged,  // re-armed for another printer
    Stopped,         // stop_fail_monitor()
    AppQuit
};
const char* loop_end_reason_name(LoopEndReason reason);

struct PauseEvent {
    bool        confirmed      = false;
    bool        auto_pause     = false; // true = immediate auto_pause=1 path, false = manual button
    std::string message;                // dialog copy (§2.3) when confirmed
    std::string log_line;               // confirmed: contains "pause_source: slicer_yolo..."
    std::string cls_name;
    int         consecutive    = 0;
    float       conf           = 0.0f;
    bool        bed_target_known = false;
    double      bed_target_c   = 0.0;
    bool        bed_reasserted = false;
};

struct FailAlertDialogModel {
    std::string title = copy::kFailAlertTitle;
    std::string body;
    std::string toast;
    std::string cls_name;
    int         consecutive = 0;
    float       conf   = 0.0f;
    bool        re_alert = false;
    bool        offer_pause = false; // §2.3: only when auto_pause enabled & host is Moonraker
    std::string snapshot_path;
    std::vector<uint8_t> snapshot_jpeg;
    std::string view_label    = copy::kFailAlertView;
    std::string pause_label   = copy::kFailAlertPause;
    std::string dismiss_label = copy::kFailAlertDismiss;
};

struct MonitorStep {
    bool                ended      = false;
    LoopEndReason       end_reason = LoopEndReason::None;
    bool                has_alert  = false;
    FailAlertDialogModel alert;
    bool                has_pause  = false;
    PauseEvent          pause;
    std::vector<std::string> status_lines; // user-visible status lines (notification)
    std::vector<std::string> log_lines;    // trace log lines (BOOST_LOG_TRIVIAL(info))
};

// Shared pause sequence (design §2.6 step 4): pre-pause bed target -> PAUSE -> verify within 10 s
// -> M140 S<pre-pause target> re-assert -> pause_source log line. Used by the auto_pause path in
// FailMonitor::step and by the alert dialog's manual "Pause print" button.
PauseEvent perform_monitor_pause(MonitorHost& host, bool auto_pause, const std::string& cls_name,
                                 int consecutive, float conf);

class FailMonitor {
public:
    explicit FailMonitor(const FailMonitorConfig& cfg);

    // One poll cycle at time now_s (monotonic seconds). Call every cadence_s.
    MonitorStep step(MonitorHost& host, MonitorCamera& camera, MonitorDetector& detector, double now_s);

    // Ends the loop at the next step (printer changed / stopped / app quit).
    void          stop(LoopEndReason reason);
    bool          ended() const { return m_ended; }
    LoopEndReason end_reason() const { return m_end_reason; }
    int           alerts_emitted() const { return m_alerts_emitted; }
    int           consecutive_flagged() const { return m_vm.consecutive_bad(); }
    bool          auto_paused() const { return m_auto_paused; }
    const FailMonitorConfig& config() const { return m_cfg; }

private:
    int  pause_consecutive_threshold() const;
    FailMonitorConfig m_cfg;

    VerdictMachine m_vm;
    int            m_not_printing_polls = 0;
    int            m_camera_fail_polls  = 0;
    int            m_alerts_emitted     = 0;
    bool           m_pause_attempted    = false;
    bool           m_auto_paused        = false;
    bool           m_stop_requested     = false;
    LoopEndReason  m_stop_reason        = LoopEndReason::None;
    bool           m_ended              = false;
    LoopEndReason  m_end_reason         = LoopEndReason::None;
};

// ---- Local frame archive (design §2.6 step 3, §2.7) -----------------------------------------

// <frames_root>/<YYYY-MM-DD>/<HHMMSS>.jpg (UTC). Returns the path (empty when frames_root is
// empty).
std::string frame_archive_path(const std::string& frames_root, uint64_t now_unix);
// Writes the JPEG (creating directories). Returns false + err on I/O failure.
bool        archive_frame_jpeg(const std::string& frames_root, const std::vector<uint8_t>& jpeg,
                               uint64_t now_unix, std::string* out_path, std::string* err = nullptr);
// Deletes archived frames older than retention_days (mtime based) and removes emptied date
// directories. Returns the number of removed files. retention_days <= 0 disables pruning.
int         prune_frame_archive(const std::string& frames_root, int retention_days, uint64_t now_unix);

}} // namespace Slic3r::ai

#endif // slic3r_AiDetection_FailMonitor_hpp_
