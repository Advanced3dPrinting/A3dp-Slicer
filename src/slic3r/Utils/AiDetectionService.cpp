///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#include "AiDetectionService.hpp"

#include "Http.hpp"
#include "libslic3r/AiDetection/MoonrakerQuery.hpp"
#include "libslic3r/AiDetection/OctoPrintQuery.hpp"
#include "libslic3r/AiDetection/YoloSession.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <filesystem>

namespace Slic3r {

namespace {

uint64_t now_unix()
{
    return static_cast<uint64_t>(std::time(nullptr));
}

// Moonraker-family monitor host (design §2.6 step 1/4). Every query asks for ONE object; the
// pause verification issues two separate single-object GETs (comma-combined queries return an
// empty status on these hosts).
class MoonrakerMonitorHost : public ai::MonitorHost
{
public:
    explicit MoonrakerMonitorHost(const AiProbeRequest& req) : m_req(req) {}

    bool pause_supported() const override { return true; } // only constructed for Moonraker-family

    ai::HostPoll query_print_state() override
    {
        ai::HostPoll         poll;
        const AiDetectionService::HttpReply      r = AiDetectionService::http_get(
            ai::moonraker_single_object_query_url(m_req.inputs.print_host, "print_stats"), m_req.apikey, m_req.cafile, true);
        if (r.status != 200) {
            poll.state = ai::HostPrintState::Unreachable;
            poll.error = r.error.empty() ? ("http " + std::to_string(r.status)) : r.error;
            return poll;
        }
        const ai::PrintStatsQuery q = ai::parse_print_stats_query(r.body);
        if (!q.ok) {
            poll.state = ai::HostPrintState::Unreachable;
            poll.error = q.error;
            return poll;
        }
        poll.raw_state = q.state;
        poll.state     = ai::classify_print_state(q.state);
        return poll;
    }

    bool query_bed_target(double& target_c) override
    {
        const AiDetectionService::HttpReply r = AiDetectionService::http_get(
            ai::moonraker_single_object_query_url(m_req.inputs.print_host, "heater_bed"), m_req.apikey, m_req.cafile, true);
        if (r.status != 200)
            return false;
        return ai::parse_heater_bed_target(r.body, target_c);
    }

    bool send_pause() override
    {
        const AiDetectionService::HttpReply r = AiDetectionService::http_post_json(ai::moonraker_gcode_script_url(m_req.inputs.print_host),
                                                               m_req.apikey, m_req.cafile, ai::moonraker_pause_body());
        if (r.status != 200) {
            BOOST_LOG_TRIVIAL(warning) << "AI detection monitor: PAUSE POST failed status=" << r.status
                                       << " err=" << r.error;
            return false;
        }
        return true;
    }

    bool verify_paused(int timeout_s) override
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_s < 1 ? 1 : timeout_s);
        for (;;) {
            bool       is_paused    = false;
            bool       pause_ok     = false;
            bool       state_paused = false;
            const AiDetectionService::HttpReply pr = AiDetectionService::http_get(
                ai::moonraker_single_object_query_url(m_req.inputs.print_host, "pause_resume"), m_req.apikey, m_req.cafile, true);
            if (pr.status == 200)
                pause_ok = ai::parse_pause_resume_query(pr.body, is_paused);
            const AiDetectionService::HttpReply ps = AiDetectionService::http_get(
                ai::moonraker_single_object_query_url(m_req.inputs.print_host, "print_stats"), m_req.apikey, m_req.cafile, true);
            if (ps.status == 200) {
                const ai::PrintStatsQuery q = ai::parse_print_stats_query(ps.body);
                state_paused = q.ok && q.state == "paused";
            }
            if (pause_ok && is_paused && state_paused)
                return true;
            if (std::chrono::steady_clock::now() >= deadline)
                return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
    }

    bool send_gcode(const std::string& script) override
    {
        const AiDetectionService::HttpReply r = AiDetectionService::http_post_json(ai::moonraker_gcode_script_url(m_req.inputs.print_host),
                                                               m_req.apikey, m_req.cafile, ai::moonraker_gcode_script_body(script));
        return r.status == 200;
    }

private:
    AiProbeRequest m_req;
};

// OctoPrint-family monitor host (design §1.3, §2.6, P7 host coverage). Same OctoPrint REST API
// as Utils/OctoPrint.cpp: /api/job for print state and pause, /api/printer for the pre-pause bed
// target, /api/printer/command for the M140 re-assert; X-Api-Key auth from printhost_apikey.
// OctoPrint answers successful POSTs with 204 No Content, so any 2xx counts as success.
class OctoPrintMonitorHost : public ai::MonitorHost
{
public:
    explicit OctoPrintMonitorHost(const AiProbeRequest& req) : m_req(req) {}

    bool pause_supported() const override { return true; } // OctoPrint POST /api/job pause

    ai::HostPoll query_print_state() override
    {
        ai::HostPoll poll;
        const AiDetectionService::HttpReply r = AiDetectionService::http_get(
            ai::octoprint_job_url(m_req.inputs.print_host), m_req.apikey, m_req.cafile, true);
        if (r.status != 200) {
            poll.state = ai::HostPrintState::Unreachable;
            poll.error = r.error.empty() ? ("http " + std::to_string(r.status)) : r.error;
            return poll;
        }
        const ai::OctoPrintJobQuery q = ai::parse_octoprint_job(r.body);
        if (!q.ok) {
            poll.state = ai::HostPrintState::Unreachable;
            poll.error = q.error;
            return poll;
        }
        poll.raw_state = q.state;
        poll.state     = ai::classify_octoprint_state(q.state);
        return poll;
    }

    bool query_bed_target(double& target_c) override
    {
        const AiDetectionService::HttpReply r = AiDetectionService::http_get(
            ai::octoprint_printer_url(m_req.inputs.print_host), m_req.apikey, m_req.cafile, true);
        if (r.status != 200)
            return false;
        if (!ai::parse_octoprint_printer_bed_target(r.body, target_c))
            return false;
        // target 0 = bed heater off: nothing to re-assert (same fail-open as an unknown target).
        return target_c > 0.0;
    }

    bool send_pause() override
    {
        const AiDetectionService::HttpReply r = AiDetectionService::http_post_json(
            ai::octoprint_job_url(m_req.inputs.print_host), m_req.apikey, m_req.cafile, ai::octoprint_pause_body());
        if (r.status < 200 || r.status >= 300) {
            BOOST_LOG_TRIVIAL(warning) << "AI detection monitor: OctoPrint PAUSE POST failed status=" << r.status
                                       << " err=" << r.error;
            return false;
        }
        return true;
    }

    bool verify_paused(int timeout_s) override
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_s < 1 ? 1 : timeout_s);
        for (;;) {
            const AiDetectionService::HttpReply r = AiDetectionService::http_get(
                ai::octoprint_job_url(m_req.inputs.print_host), m_req.apikey, m_req.cafile, true);
            if (r.status == 200) {
                const ai::OctoPrintJobQuery q = ai::parse_octoprint_job(r.body);
                if (q.ok && ai::classify_octoprint_state(q.state) == ai::HostPrintState::Paused)
                    return true;
            }
            if (std::chrono::steady_clock::now() >= deadline)
                return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
    }

    bool send_gcode(const std::string& script) override
    {
        const AiDetectionService::HttpReply r = AiDetectionService::http_post_json(
            ai::octoprint_command_url(m_req.inputs.print_host), m_req.apikey, m_req.cafile, ai::octoprint_gcode_body(script));
        return r.status >= 200 && r.status < 300;
    }

private:
    AiProbeRequest m_req;
};

// Monitor host adapter for an armed printer (design §2.6 host rules, P7): Moonraker family ->
// MoonrakerMonitorHost (single-object print_stats/pause_resume/heater_bed + gcode/script),
// OctoPrint family -> OctoPrintMonitorHost. Other host types never reach here: the arming path
// rejects them fail-closed (no monitor, never crashes).
std::unique_ptr<ai::MonitorHost> make_monitor_host(const AiProbeRequest& req)
{
    if (ai::is_octoprint_family(req.inputs.host_type))
        return std::make_unique<OctoPrintMonitorHost>(req);
    return std::make_unique<MoonrakerMonitorHost>(req);
}

const char* monitor_host_label(PrintHostType host_type)
{
    if (ai::is_octoprint_family(host_type))
        return "octoprint";
#ifdef A3DP_HAVE_HT_SNAPMAKER
    if (host_type == htSnapmaker)
        return "snapmaker_u1";
#endif
    return "moonraker";
}

bool host_has_monitor_support(PrintHostType host_type)
{
    return ai::is_moonraker_family(host_type) || ai::is_octoprint_family(host_type);
}

// Monitor snapshot source: reuse the probe fetch policy (cached Ready URL when fresh, else walk
// the candidates and refresh the cache) — one code path with the P4 capture job / P5 bed check.
class ServiceMonitorCamera : public ai::MonitorCamera
{
public:
    ServiceMonitorCamera(AiDetectionService* svc, const AiProbeRequest& req) : m_svc(svc), m_req(req) {}

    bool fetch(std::vector<uint8_t>& jpeg, std::string& error) override
    {
        if (m_svc == nullptr) {
            error = "no_service";
            return false;
        }
        return m_svc->fetch_snapshot_now(m_req, jpeg, error);
    }

private:
    AiDetectionService* m_svc = nullptr;
    AiProbeRequest      m_req;
};

} // namespace

// Worker-thread-owned runtime for one armed monitor.
struct AiDetectionService::MonitorRuntime {
    AiProbeRequest                    probe;
    std::unique_ptr<ai::MonitorHost>  host;
    std::unique_ptr<ai::MonitorCamera> camera;
    std::unique_ptr<ai::MonitorDetector> detector;
    std::unique_ptr<ai::FailMonitor>  monitor;
    double                            cadence_s = 10.0;
    std::chrono::steady_clock::time_point next_tick;
};

AiProbeRequest AiProbeRequest::from_config(const DynamicPrintConfig& cfg)
{
    AiProbeRequest req;
    if (const auto* ht = cfg.option<ConfigOptionEnum<PrintHostType>>("host_type"))
        req.inputs.host_type = ht->value;
    if (cfg.has("print_host"))
        req.inputs.print_host = cfg.opt_string("print_host");
    if (cfg.has("ai_camera_snapshot_url"))
        req.inputs.snapshot_url = cfg.opt_string("ai_camera_snapshot_url");
    if (cfg.has("printhost_apikey"))
        req.apikey = cfg.opt_string("printhost_apikey");
    if (cfg.has("printhost_cafile"))
        req.cafile = cfg.opt_string("printhost_cafile");
    req.host_key = req.inputs.print_host;
    return req;
}

AiDetectionService::AiDetectionService()
{
    m_thread = std::thread([this]() { this->worker_loop(); });
}

AiDetectionService::~AiDetectionService()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_quit = true;
        m_jobs.clear();
    }
    m_cv.notify_all();
    if (m_thread.joinable())
        m_thread.join();
}

void AiDetectionService::set_probe_callback(ProbeCallback cb)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_probe_cb = std::move(cb);
}

void AiDetectionService::set_monitor_callback(MonitorCallback cb)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_monitor_cb = std::move(cb);
}

uint64_t AiDetectionService::request_probe(const AiProbeRequest& req)
{
    Job job;
    job.kind = Job::Kind::Probe;
    job.req  = req;
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        job.generation = m_next_generation++;
        gen = job.generation;
        m_latest_probe_gen[req.host_key] = gen;
        m_jobs.push_back(std::move(job));
    }
    m_cv.notify_one();
    return gen;
}

uint64_t AiDetectionService::fetch_snapshot(const AiProbeRequest& req, SnapshotCallback cb)
{
    Job job;
    job.kind = Job::Kind::Fetch;
    job.req  = req;
    job.snapshot_cb = std::move(cb);
    uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        job.generation = m_next_generation++;
        gen = job.generation;
        m_jobs.push_back(std::move(job));
    }
    m_cv.notify_one();
    return gen;
}

ai::ProbeCache AiDetectionService::cached(const std::string& host_key) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_cache.find(host_key);
    return it == m_cache.end() ? ai::ProbeCache{} : it->second;
}

AiDetectionService::HttpReply AiDetectionService::http_get(const std::string& url, const std::string& apikey, const std::string& cafile, bool with_auth)
{
    HttpReply reply;
    Http http = Http::get(url);
    http.timeout_connect(ai::kProbeTimeoutConnectS).timeout_max(ai::kProbeTimeoutMaxS).size_limit(8 * 1024 * 1024);
    if (with_auth) {
        if (!apikey.empty())
            http.header("X-Api-Key", apikey);
        if (!cafile.empty())
            http.ca_file(cafile);
    }
    http.on_complete([&reply](std::string body, unsigned status) {
        reply.status = status;
        reply.body   = std::move(body);
    });
    http.on_error([&reply](std::string body, std::string error, unsigned status) {
        reply.status = status;
        reply.error  = std::move(error);
        reply.body   = std::move(body);
    });
    http.perform_sync();
    return reply;
}

AiDetectionService::HttpReply AiDetectionService::http_post_json(const std::string& url, const std::string& apikey, const std::string& cafile, const std::string& json_body)
{
    HttpReply reply;
    Http http = Http::post(url);
    http.timeout_connect(ai::kProbeTimeoutConnectS).timeout_max(ai::kProbeTimeoutMaxS).size_limit(8 * 1024 * 1024);
    http.header("Content-Type", "application/json");
    if (!apikey.empty())
        http.header("X-Api-Key", apikey);
    if (!cafile.empty())
        http.ca_file(cafile);
    http.set_post_body(json_body);
    http.on_complete([&reply](std::string body, unsigned status) {
        reply.status = status;
        reply.body   = std::move(body);
    });
    http.on_error([&reply](std::string body, std::string error, unsigned status) {
        reply.status = status;
        reply.error  = std::move(error);
        reply.body   = std::move(body);
    });
    http.perform_sync();
    return reply;
}

ai::ProbeCache AiDetectionService::run_candidates(const AiProbeRequest& req, std::vector<uint8_t>* out_jpeg)
{
    ai::ProbeCache verdict;
    verdict.state = ai::ProbeState::Unavailable;

    const std::vector<ai::ProbeCandidate> candidates = ai::build_probe_candidates(req.inputs);
    for (const ai::ProbeCandidate& cand : candidates) {
        if (cand.kind == ai::ProbeCandidateKind::WebcamList) {
            // Moonraker webcam list (auth-protected API): expand into snapshot/stream URLs in order.
            const AiDetectionService::HttpReply list = http_get(cand.url, req.apikey, req.cafile, true);
            if (list.status != 200)
                continue;
            for (const std::string& url : ai::parse_webcam_list_urls(list.body)) {
                const AiDetectionService::HttpReply snap = http_get(url, req.apikey, req.cafile, false);
                if (ai::is_valid_snapshot_response(snap.status, snap.body)) {
                    verdict.state      = ai::ProbeState::Ready;
                    verdict.url        = url;
                    verdict.checked_at = now_unix();
                    if (out_jpeg)
                        out_jpeg->assign(snap.body.begin(), snap.body.end());
                    return verdict;
                }
            }
        } else {
            const AiDetectionService::HttpReply snap = http_get(cand.url, req.apikey, req.cafile, cand.needs_auth);
            if (ai::is_valid_snapshot_response(snap.status, snap.body)) {
                verdict.state      = ai::ProbeState::Ready;
                verdict.url        = cand.url;
                verdict.checked_at = now_unix();
                if (out_jpeg)
                    out_jpeg->assign(snap.body.begin(), snap.body.end());
                return verdict;
            }
        }
    }
    verdict.checked_at = now_unix();
    return verdict;
}

void AiDetectionService::store_verdict(const std::string& host_key, const ai::ProbeCache& verdict, uint64_t generation, bool notify)
{
    ProbeCallback cb;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_cache[host_key] = verdict;
        cb = m_probe_cb;
    }
    BOOST_LOG_TRIVIAL(info) << "AI detection: camera probe host=" << host_key
                            << " state=" << ai::probe_state_name(verdict.state)
                            << (verdict.state == ai::ProbeState::Ready ? " url=" + verdict.url : std::string(""));
    if (notify && cb)
        cb(host_key, verdict, generation);
}

ai::ProbeCache AiDetectionService::probe_now(const AiProbeRequest& req)
{
    const ai::ProbeCache verdict = run_candidates(req, nullptr);
    store_verdict(req.host_key, verdict, 0, false);
    return verdict;
}

bool AiDetectionService::fetch_snapshot_now(const AiProbeRequest& req, std::vector<uint8_t>& bytes, std::string& error)
{
    bytes.clear();
    error.clear();
    const uint64_t       now   = now_unix();
    const ai::ProbeCache prior = cached(req.host_key);

    // Reuse the cached Ready URL when fresh; fall back to walking the candidate list (which also
    // refreshes the cached verdict) — same policy as the reference-capture fetch job.
    if (prior.effective_state(now) == ai::ProbeState::Ready && !prior.url.empty()) {
        const AiDetectionService::HttpReply snap = http_get(prior.url, req.apikey, req.cafile, false);
        if (ai::is_valid_snapshot_response(snap.status, snap.body)) {
            ai::ProbeCache v = prior;
            v.state      = ai::ProbeState::Ready;
            v.checked_at = now;
            store_verdict(req.host_key, v, 0, true);
            bytes.assign(snap.body.begin(), snap.body.end());
            return true;
        }
    }

    std::vector<uint8_t> walked;
    const ai::ProbeCache verdict = run_candidates(req, &walked);
    store_verdict(req.host_key, verdict, 0, true);
    if (verdict.state == ai::ProbeState::Ready && !walked.empty()) {
        bytes = std::move(walked);
        return true;
    }
    // Mid-check camera loss: if the cached probe was not Ready either, this is "no camera";
    // otherwise the snapshot fetch just failed.
    error = (prior.effective_state(now) != ai::ProbeState::Ready) ? "no_camera" : "snapshot_failed";
    return false;
}

void AiDetectionService::set_pending_fail_watch(bool armed, const std::string& host_key)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_pending_fail_watch.armed    = armed;
    m_pending_fail_watch.host_key = armed ? host_key : std::string();
    m_pending_fail_watch.armed_at = armed ? now_unix() : 0;
    BOOST_LOG_TRIVIAL(info) << "AI detection: pending fail watch armed=" << (armed ? 1 : 0)
                            << (armed ? " host=" + host_key : std::string(""));
}

AiDetectionService::PendingFailWatch AiDetectionService::pending_fail_watch() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_pending_fail_watch;
}

// ---- P6 monitor API ------------------------------------------------------------------------

void AiDetectionService::arm_fail_monitor(const FailMonitorArmConfig& cfg)
{
    Job job;
    job.kind    = Job::Kind::StartMonitor;
    job.arm_cfg = cfg;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_jobs.push_back(std::move(job));
    }
    m_cv.notify_one();
}

void AiDetectionService::stop_fail_monitor()
{
    Job job;
    job.kind = Job::Kind::StopMonitor;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_jobs.push_back(std::move(job));
    }
    m_cv.notify_one();
}

void AiDetectionService::request_manual_pause()
{
    Job job;
    job.kind = Job::Kind::ManualPause;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_jobs.push_back(std::move(job));
    }
    m_cv.notify_one();
}

bool AiDetectionService::fail_monitor_armed() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_monitor_active;
}

void AiDetectionService::log_step(const ai::MonitorStep& step)
{
    for (const std::string& line : step.log_lines)
        BOOST_LOG_TRIVIAL(info) << line;
    for (const std::string& line : step.status_lines)
        BOOST_LOG_TRIVIAL(info) << "AI detection: " << line;
}

void AiDetectionService::emit_step(const ai::MonitorStep& step)
{
    log_step(step);
    MonitorCallback cb;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        cb = m_monitor_cb;
    }
    if (cb)
        cb(step);
}

void AiDetectionService::start_monitor_on_worker(const FailMonitorArmConfig& cfg)
{
    // Printer changed (or re-armed): end any previous monitor first.
    if (m_monitor && m_monitor->monitor) {
        m_monitor->monitor->stop(ai::LoopEndReason::PrinterChanged);
        ai::MonitorStep ended;
        ended.ended      = true;
        ended.end_reason = ai::LoopEndReason::PrinterChanged;
        ended.log_lines.push_back("AI detection monitor: loop ended reason=printer_changed (re-armed)");
        m_monitor.reset();
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_monitor_active      = false;
            m_manual_pause_armed  = false;
        }
        emit_step(ended);
    }
    if (cfg.probe.host_key.empty()) {
        BOOST_LOG_TRIVIAL(warning) << "AI detection monitor: empty host_key — not armed";
        return;
    }
    // P7 host coverage: Moonraker family (Moonraker + Snapmaker U1 once that branch merges) and
    // OctoPrint family (OctoPrint, Klipper). Every other host type (Bambu, PrusaLink, Duet, ...)
    // logs and stays disarmed — fail-closed, no monitor, never crashes (design §2.6 host rules).
    if (!host_has_monitor_support(cfg.probe.inputs.host_type)) {
        BOOST_LOG_TRIVIAL(info) << "AI detection monitor: host type " << int(cfg.probe.inputs.host_type)
                                << " has no monitor support (Moonraker/OctoPrint families only) — not armed";
        return;
    }

    // §2.7 model verification on load: user override first (hash checked), then bundled; a
    // mismatch is logged and falls back to bundled. Any failure degrades, never crashes.
    const ai::ResolvedFailureModel rm = ai::resolve_failure_model(cfg.resources_dir, cfg.data_dir);
    if (!rm.ok) {
        BOOST_LOG_TRIVIAL(warning) << "AI detection monitor: failure model unavailable (" << rm.error
                                   << ") — print-fail watch disabled (fail-open)";
        return;
    }
    if (!rm.rejection.empty()) {
        BOOST_LOG_TRIVIAL(warning) << "AI detection monitor: user override model rejected (" << rm.rejection
                                   << ") — falling back to bundled model " << rm.path;
    }

    std::unique_ptr<ai::YoloSession> session;
    try {
        session = std::make_unique<ai::YoloSession>(rm.path, 1, 1);
        std::string err;
        if (!session->self_test(err)) {
            BOOST_LOG_TRIVIAL(warning) << "AI detection monitor: model dry-run failed (" << err
                                       << ") — print-fail watch disabled (fail-open)";
            return;
        }
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(warning) << "AI detection monitor: cannot create ORT session (" << e.what()
                                   << ") — print-fail watch disabled (fail-open)";
        return;
    }

    auto rt = std::make_unique<MonitorRuntime>();
    rt->probe   = cfg.probe;
    rt->cadence_s = double(std::max(1, cfg.settings.cadence_s));

    ai::FailMonitorConfig mc;
    mc.settings      = cfg.settings;
    mc.alarm_classes = ai::alarm_class_ids(cfg.settings.alarm_classes);
    mc.host_key      = cfg.probe.host_key;
    mc.frames_root   = (std::filesystem::path(cfg.data_dir) / "ai" / "frames").string();
    mc.host_label    = monitor_host_label(cfg.probe.inputs.host_type);
    rt->monitor   = std::make_unique<ai::FailMonitor>(mc);
    rt->host      = make_monitor_host(cfg.probe);
    rt->camera    = std::make_unique<ServiceMonitorCamera>(this, cfg.probe);
    rt->detector  = std::make_unique<ai::YoloMonitorDetector>(std::move(session),
                                                              float(cfg.settings.conf_threshold),
                                                              ai::alarm_class_ids(cfg.settings.alarm_classes),
                                                              cfg.rotate_180);
    rt->next_tick = std::chrono::steady_clock::now() + std::chrono::milliseconds(int64_t(rt->cadence_s * 1000.0));

    BOOST_LOG_TRIVIAL(info) << "AI detection monitor: armed host=" << cfg.probe.host_key
                            << " cadence_s=" << rt->cadence_s
                            << " conf_threshold=" << cfg.settings.conf_threshold
                            << " alert_consecutive=" << cfg.settings.alert_consecutive
                            << " auto_pause=" << (cfg.settings.auto_pause ? 1 : 0)
                            << " auto_pause_consecutive=" << cfg.settings.auto_pause_consecutive
                            << " model=" << rm.path << (rm.used_override ? " (user override)" : " (bundled)");

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_monitor_active     = true;
        m_manual_pause_probe = cfg.probe;
        m_manual_pause_armed = true;
    }
    m_monitor = std::move(rt);
}

void AiDetectionService::stop_monitor_on_worker()
{
    if (!m_monitor || !m_monitor->monitor)
        return;
    m_monitor->monitor->stop(ai::LoopEndReason::Stopped);
    ai::MonitorStep ended;
    ended.ended      = true;
    ended.end_reason = ai::LoopEndReason::Stopped;
    ended.log_lines.push_back("AI detection monitor: loop ended reason=stopped");
    m_monitor.reset();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_monitor_active     = false;
        m_manual_pause_armed = false;
    }
    emit_step(ended);
}

void AiDetectionService::manual_pause_on_worker()
{
    AiProbeRequest req;
    bool           armed = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        req   = m_manual_pause_probe;
        armed = m_manual_pause_armed;
    }
    if (!armed || req.host_key.empty())
        return;
    if (!host_has_monitor_support(req.inputs.host_type))
        return;
    std::unique_ptr<ai::MonitorHost> host = make_monitor_host(req);
    ai::MonitorStep      step;
    step.has_pause = true;
    step.pause     = ai::perform_monitor_pause(*host, false, std::string(), 0, 0.0f);
    emit_step(step);
}

void AiDetectionService::monitor_tick()
{
    if (!m_monitor || !m_monitor->monitor)
        return;
    MonitorRuntime &rt = *m_monitor;
    const double now_s = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    const ai::MonitorStep step = rt.monitor->step(*rt.host, *rt.camera, *rt.detector, now_s);
    const double          cadence = rt.cadence_s;
    if (step.ended) {
        m_monitor.reset();
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_monitor_active     = false;
            m_manual_pause_armed = false;
        }
    } else {
        // Schedule the next poll cadence_s after this one finished (a pause verification can
        // block up to 10 s, so a fixed grid would bunch up ticks).
        rt.next_tick = std::chrono::steady_clock::now() + std::chrono::milliseconds(int64_t(cadence * 1000.0));
    }
    if (!step.log_lines.empty() || step.has_alert || step.has_pause || !step.status_lines.empty() || step.ended)
        emit_step(step);
}

void AiDetectionService::worker_loop()
{
    for (;;) {
        Job  job;
        bool have_job = false;
        bool run_tick = false;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            for (;;) {
                if (m_quit) {
                    lock.unlock();
                    if (m_monitor)
                        m_monitor.reset(); // destructor of the runtime ends the loop (app quit)
                    return;
                }
                if (!m_jobs.empty()) {
                    job = std::move(m_jobs.front());
                    m_jobs.pop_front();
                    have_job = true;
                    if (job.kind == Job::Kind::Probe) {
                        auto it = m_latest_probe_gen.find(job.req.host_key);
                        if (it != m_latest_probe_gen.end() && it->second != job.generation) {
                            have_job = false;
                            continue; // superseded by a newer request for the same printer
                        }
                    }
                    break;
                }
                if (m_monitor && m_monitor->monitor) {
                    if (std::chrono::steady_clock::now() >= m_monitor->next_tick) {
                        run_tick = true;
                        break;
                    }
                    m_cv.wait_until(lock, m_monitor->next_tick);
                } else {
                    m_cv.wait(lock, [this]() { return m_quit || !m_jobs.empty(); });
                }
            }
        }

        if (run_tick) {
            monitor_tick();
            continue;
        }
        if (!have_job)
            continue;

        switch (job.kind) {
        case Job::Kind::Probe: {
            const ai::ProbeCache verdict = run_candidates(job.req, nullptr);
            store_verdict(job.req.host_key, verdict, job.generation, true);
            break;
        }
        case Job::Kind::Fetch: {
            // Reference capture: reuse the cached Ready snapshot URL when it is fresh, otherwise
            // walk the candidate list (which also refreshes the cached verdict).
            std::vector<uint8_t> bytes;
            std::string          error;
            const bool           ok = fetch_snapshot_now(job.req, bytes, error);
            if (job.snapshot_cb) {
                const std::string url = cached(job.req.host_key).url;
                if (ok)
                    job.snapshot_cb(true, url, std::string(), std::move(bytes));
                else
                    job.snapshot_cb(false, url, error.empty() ? "no camera snapshot available" : error, std::vector<uint8_t>());
            }
            break;
        }
        case Job::Kind::StartMonitor:
            start_monitor_on_worker(job.arm_cfg);
            break;
        case Job::Kind::StopMonitor:
            stop_monitor_on_worker();
            break;
        case Job::Kind::ManualPause:
            manual_pause_on_worker();
            break;
        }
    }
}

} // namespace Slic3r
