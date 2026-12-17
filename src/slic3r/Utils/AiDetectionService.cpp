///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#include "AiDetectionService.hpp"

#include "Http.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <boost/log/trivial.hpp>

#include <chrono>
#include <ctime>

namespace Slic3r {

namespace {

uint64_t now_unix()
{
    return static_cast<uint64_t>(std::time(nullptr));
}

} // namespace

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

ai::ProbeCache AiDetectionService::run_candidates(const AiProbeRequest& req, std::vector<uint8_t>* out_jpeg)
{
    ai::ProbeCache verdict;
    verdict.state = ai::ProbeState::Unavailable;

    const std::vector<ai::ProbeCandidate> candidates = ai::build_probe_candidates(req.inputs);
    for (const ai::ProbeCandidate& cand : candidates) {
        if (cand.kind == ai::ProbeCandidateKind::WebcamList) {
            // Moonraker webcam list (auth-protected API): expand into snapshot/stream URLs in order.
            const HttpReply list = http_get(cand.url, req.apikey, req.cafile, true);
            if (list.status != 200)
                continue;
            for (const std::string& url : ai::parse_webcam_list_urls(list.body)) {
                const HttpReply snap = http_get(url, req.apikey, req.cafile, false);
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
            const HttpReply snap = http_get(cand.url, req.apikey, req.cafile, cand.needs_auth);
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
        const HttpReply snap = http_get(prior.url, req.apikey, req.cafile, false);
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

void AiDetectionService::worker_loop()
{
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_cv.wait(lock, [this]() { return m_quit || !m_jobs.empty(); });
            if (m_quit)
                return;
            job = std::move(m_jobs.front());
            m_jobs.pop_front();
            if (job.kind == Job::Kind::Probe) {
                auto it = m_latest_probe_gen.find(job.req.host_key);
                if (it != m_latest_probe_gen.end() && it->second != job.generation)
                    continue; // superseded by a newer request for the same printer
            }
        }

        if (job.kind == Job::Kind::Probe) {
            const ai::ProbeCache verdict = run_candidates(job.req, nullptr);
            store_verdict(job.req.host_key, verdict, job.generation, true);
        } else {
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
        }
    }
}

} // namespace Slic3r
