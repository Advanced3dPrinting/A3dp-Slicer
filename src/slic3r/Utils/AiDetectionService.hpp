///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#ifndef slic3r_AiDetectionService_hpp_
#define slic3r_AiDetectionService_hpp_

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "libslic3r/AiDetection/CameraProbe.hpp"
#include "libslic3r/AiDetection/FailMonitor.hpp"

namespace Slic3r {

class DynamicPrintConfig;

// Inputs for one printer's camera probe (physical printer config fields, design §2.2 A).
struct AiProbeRequest {
    std::string    host_key; // print_host as configured (cache key + bed-reference hash input)
    ai::ProbeInputs inputs;  // host_type, print_host, ai_camera_snapshot_url
    std::string    apikey;   // printhost_apikey (sent as Moonraker X-Api-Key on the webcam list call)
    std::string    cafile;   // printhost_cafile

    static AiProbeRequest from_config(const DynamicPrintConfig& cfg);
};

// Camera probe + print-fail monitor worker (design §1.3, §2.1, §2.6). One worker thread owns all
// blocking HTTP/ORT work; the UI thread only queues requests and receives results through
// callbacks (which run on the worker thread — GUI callers marshal them with wxQueueEvent).
class AiDetectionService
{
public:
    // Called on the worker thread with the verdict for `host_key` / `generation`.
    using ProbeCallback = std::function<void(const std::string& host_key, const ai::ProbeCache& verdict, uint64_t generation)>;
    // Called on the worker thread with one captured snapshot (JPEG bytes) or an error string.
    using SnapshotCallback = std::function<void(bool ok, const std::string& url, const std::string& error, std::vector<uint8_t> bytes)>;
    // P6: called on the worker thread once per monitor poll that produced something to report
    // (alert, pause, status line, loop end). GUI marshals with wxQueueEvent.
    using MonitorCallback = std::function<void(const ai::MonitorStep& step)>;

    AiDetectionService();
    ~AiDetectionService();
    AiDetectionService(const AiDetectionService&) = delete;
    AiDetectionService& operator=(const AiDetectionService&) = delete;

    // Thread-safe. Passing an empty function clears the callback.
    void set_probe_callback(ProbeCallback cb);
    void set_monitor_callback(MonitorCallback cb);

    // Queues a probe request; returns its generation. Only the newest queued generation per
    // host_key is executed (an older queued request for the same printer is skipped).
    uint64_t request_probe(const AiProbeRequest& req);

    // Queues a single-snapshot fetch for the reference capture. Uses the cached Ready URL when it
    // is fresh, otherwise walks the probe candidates. Callback runs on the worker thread.
    uint64_t fetch_snapshot(const AiProbeRequest& req, SnapshotCallback cb);

    // Cached verdict for a host_key (thread-safe). State Unknown when never probed; callers apply
    // ProbeCache::effective_state(now) for the 300 s staleness rule.
    ai::ProbeCache cached(const std::string& host_key) const;

    // Runs the probe on the calling thread and stores the verdict. Exposed for tests/tools; the
    // GUI uses request_probe().
    ai::ProbeCache probe_now(const AiProbeRequest& req);

    // Blocking single-snapshot fetch for the print-start bed-check worker (P5). Safe to call from
    // any thread; does not go through the job queue (Utils/Http calls are independent). Uses the
    // cached Ready URL when fresh, otherwise walks the probe candidates (and refreshes the cache).
    // Returns false with a machine reason in `error` ("no_camera" when the cached probe verdict is
    // not Ready and no candidate answers, otherwise "snapshot_failed").
    bool fetch_snapshot_now(const AiProbeRequest& req, std::vector<uint8_t>& bytes, std::string& error);

    // P5/P6: pending fail-watch flag carried from the print-start ask dialog to the monitor loop.
    struct PendingFailWatch {
        bool        armed    = false;
        std::string host_key;
        uint64_t    armed_at = 0; // unix seconds
    };
    void             set_pending_fail_watch(bool armed, const std::string& host_key);
    PendingFailWatch pending_fail_watch() const;

    // ---- P6 print-fail monitor (design §2.6) ---------------------------------------------------

    struct FailMonitorArmConfig {
        AiProbeRequest          probe;         // selected physical printer (host_key/print_host/host_type/auth)
        ai::AiDetectionSettings settings;      // [ai_detection] tunables from AppConfig
        bool                    rotate_180 = false; // per-printer ai_rotate_180
        std::string             resources_dir; // <resources> (contains ai/models/MANIFEST.json + bundled failure-yolo11n.onnx)
        std::string             data_dir;      // <datadir>/ai/{models,frames}
    };

    // Arms the monitor after export_gcode with StartPrint and the user's fail-watch choice.
    // Replaces any running monitor (printer changed). Model verification + ORT session dry-run
    // happen on the worker thread; any failure logs and leaves print-fail watch disabled (fail-open,
    // never crashes). Moonraker-family hosts only in P6.
    void arm_fail_monitor(const FailMonitorArmConfig& cfg);
    // Ends the running monitor (loop end reason Stopped).
    void stop_fail_monitor();
    // Alert-dialog "Pause print": queues the same pause path as auto_pause (pre-pause bed target ->
    // PAUSE -> verify within 10 s -> M140 S<target> re-assert) for the armed host. Result arrives
    // through the monitor callback as a PauseEvent.
    void request_manual_pause();
    bool fail_monitor_armed() const;

    // HTTP helpers (public so the monitor host/camera adapters reuse the probe's timeout/auth
    // policy; plain blocking libcurl via Utils/Http).
    struct HttpReply {
        unsigned    status = 0;
        std::string body;
        std::string error;
    };
    static HttpReply http_get(const std::string& url, const std::string& apikey, const std::string& cafile, bool with_auth);
    static HttpReply http_post_json(const std::string& url, const std::string& apikey, const std::string& cafile, const std::string& json_body);

private:
    struct Job {
        enum class Kind { Probe, Fetch, StartMonitor, StopMonitor, ManualPause } kind = Kind::Probe;
        uint64_t                generation = 0;
        AiProbeRequest          req;
        SnapshotCallback        snapshot_cb;
        FailMonitorArmConfig    arm_cfg;
    };

    // Worker-thread-owned monitor runtime (defined in the .cpp).
    struct MonitorRuntime;

    // Walks the candidate list; fills verdict {Ready,url,checked_at} or {Unavailable,"",checked_at}.
    // When `out_jpeg` is non-null the first valid snapshot's bytes are returned there.
    static ai::ProbeCache run_candidates(const AiProbeRequest& req, std::vector<uint8_t>* out_jpeg);

    void store_verdict(const std::string& host_key, const ai::ProbeCache& verdict, uint64_t generation, bool notify);
    void worker_loop();

    // Monitor (run on the worker thread only; m_monitor is never touched from the UI thread).
    void monitor_tick();
    void start_monitor_on_worker(const FailMonitorArmConfig& cfg);
    void stop_monitor_on_worker();
    void manual_pause_on_worker();
    void emit_step(const ai::MonitorStep& step);
    void log_step(const ai::MonitorStep& step);

    mutable std::mutex          m_mutex;
    std::condition_variable     m_cv;
    std::deque<Job>             m_jobs;
    bool                        m_quit = false;
    uint64_t                    m_next_generation = 1;
    std::map<std::string, uint64_t> m_latest_probe_gen;
    std::map<std::string, ai::ProbeCache> m_cache;
    PendingFailWatch            m_pending_fail_watch;
    ProbeCallback               m_probe_cb;
    MonitorCallback             m_monitor_cb;          // guarded by m_mutex
    AiProbeRequest              m_manual_pause_probe;  // last armed probe, guarded by m_mutex
    bool                        m_manual_pause_armed = false;
    bool                        m_monitor_active      = false; // guarded by m_mutex
    std::unique_ptr<MonitorRuntime> m_monitor;         // worker thread only
    std::thread                 m_thread;
};

} // namespace Slic3r

#endif // slic3r_AiDetectionService_hpp_
