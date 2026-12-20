///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#include "CameraProbe.hpp"
#include "ImageIo.hpp"

#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>

#include <algorithm>
#include <cctype>
#include <sstream>

namespace Slic3r { namespace ai {

const char* probe_state_name(ProbeState state)
{
    switch (state) {
    case ProbeState::Unknown:     return "unknown";
    case ProbeState::Probing:     return "probing";
    case ProbeState::Ready:       return "ready";
    case ProbeState::Unavailable: return "unavailable";
    }
    return "unknown";
}

bool ProbeCache::is_stale(uint64_t now) const
{
    return state == ProbeState::Ready && checked_at > 0 && now > checked_at + kProbeStaleSeconds;
}

ProbeState ProbeCache::effective_state(uint64_t now) const
{
    if (state == ProbeState::Ready && is_stale(now))
        return ProbeState::Unavailable;
    return state;
}

namespace {

std::string trim_copy(const std::string& s)
{
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

// Prefix http:// when the configured host has no scheme; drop trailing slashes so paths can be
// appended as "/<path>". Empty input yields an empty string.
std::string normalize_host_base(const std::string& raw)
{
    std::string h = trim_copy(raw);
    if (h.empty())
        return h;
    if (h.find("://") == std::string::npos)
        h = "http://" + h;
    while (!h.empty() && h.back() == '/')
        h.pop_back();
    return h;
}

} // namespace

bool is_moonraker_family(PrintHostType host_type)
{
    if (host_type == htMoonraker)
        return true;
#ifdef A3DP_HAVE_HT_SNAPMAKER
    // Snapmaker U1 runs stock Moonraker underneath (Utils/Snapmaker.hpp:45 on feature/snapmaker-u1).
    if (host_type == htSnapmaker)
        return true;
#endif
    return false;
}

bool is_octoprint_family(PrintHostType host_type)
{
    return host_type == htOctoPrint || host_type == htKlipper;
}

std::vector<ProbeCandidate> build_probe_candidates(const ProbeInputs& in)
{
    std::vector<ProbeCandidate> out;

    // (a) Explicit snapshot URL override: it is the only candidate (ai_camera_snapshot_url
    //     "empty = auto-probe", design §2.2).
    const std::string explicit_url = trim_copy(in.snapshot_url);
    if (!explicit_url.empty()) {
        out.push_back({ ProbeCandidateKind::Snapshot, explicit_url, false });
        return out;
    }

    const std::string host = normalize_host_base(in.print_host);
    if (host.empty())
        return out;

    if (is_moonraker_family(in.host_type)) {
        // (b) Moonraker family (Moonraker, Snapmaker U1): webcam list API (auth) first, then the
        //     Mainsail/Fluidd nginx route.
        out.push_back({ ProbeCandidateKind::WebcamList, host + "/server/webcams/list", true });
        out.push_back({ ProbeCandidateKind::Snapshot,   host + "/webcam/?action=snapshot", false });
        return out;
    }
    if (is_octoprint_family(in.host_type)) {
        // (c) OctoPrint family (OctoPrint, Klipper): webcam snapshot route, then the host root.
        out.push_back({ ProbeCandidateKind::Snapshot, host + "/webcam/?action=snapshot", false });
        out.push_back({ ProbeCandidateKind::Snapshot, host + "/", false });
        return out;
    }
    // (d) Bambu / Duet / FlashAir / AstroBox / Repetier / PrusaLink / PrusaConnect / MPMDv2 /
    //     MKS / MiniDeltaLCD: no HTTP camera candidate (design §1.3; P7 Bambu design note).
    return out;
}

std::vector<std::string> parse_webcam_list_urls(const std::string& json)
{
    namespace pt = boost::property_tree;
    std::vector<std::string> snapshot_urls, stream_urls;
    try {
        pt::ptree tree;
        std::istringstream iss(json);
        pt::read_json(iss, tree);

        const pt::ptree* webcams = nullptr;
        if (auto result = tree.get_child_optional("result"))
            webcams = result->get_child_optional("webcams") ? &result->get_child("webcams") : nullptr;
        if (!webcams)
            webcams = tree.get_child_optional("webcams") ? &tree.get_child("webcams") : nullptr;
        if (!webcams)
            return {};

        for (const auto& entry : *webcams) {
            const std::string snap = trim_copy(entry.second.get<std::string>("snapshot_url", std::string()));
            const std::string strm = trim_copy(entry.second.get<std::string>("stream_url", std::string()));
            if (!snap.empty())
                snapshot_urls.push_back(snap);
            if (!strm.empty())
                stream_urls.push_back(strm);
        }
    } catch (const std::exception&) {
        return {};
    }

    // snapshot_url entries first (they answer with a single JPEG), then stream_url entries
    // (design §1.3: "first snapshot_url/stream_url reachable"); a stream endpoint normally fails
    // the snapshot validation below, which is harmless.
    snapshot_urls.insert(snapshot_urls.end(), stream_urls.begin(), stream_urls.end());
    return snapshot_urls;
}

bool is_valid_snapshot_response(unsigned http_status, const uint8_t* data, size_t size)
{
    return http_status == 200 && size > kMinSnapshotBytes && is_jpeg(data, size);
}

bool is_valid_snapshot_response(unsigned http_status, const std::string& body)
{
    return is_valid_snapshot_response(http_status, reinterpret_cast<const uint8_t*>(body.data()), body.size());
}

DeviceGateResult evaluate_device_gate(const DeviceGateInputs& in)
{
    DeviceGateResult r;
    r.checkbox_checked = in.stored_enabled; // stored value is never rewritten by the gate

    const bool has_any_detector = in.bed_ref_exists || in.failure_model_installed;
    const bool any_enabled      = in.bed_check || in.fail_detection;

    switch (in.probe) {
    case ProbeState::Unknown:
    case ProbeState::Probing:
        r.status           = DeviceBarStatus::CheckingCamera;
        r.checkbox_enabled = false;
        r.capture_enabled  = false;
        break;
    case ProbeState::Unavailable:
        r.status           = DeviceBarStatus::NoCamera;
        r.checkbox_enabled = false;
        r.capture_enabled  = false;
        break;
    case ProbeState::Ready:
        r.checkbox_enabled = has_any_detector && any_enabled;
        r.capture_enabled  = true;
        if (!in.bed_ref_exists)
            r.status = DeviceBarStatus::ReadyNeedBedRef;
        else if (!in.failure_model_installed)
            r.status = DeviceBarStatus::ReadyBedOnly;
        else
            r.status = DeviceBarStatus::Ready;
        break;
    }
    r.effective_enabled = r.checkbox_checked && r.checkbox_enabled;
    return r;
}

}} // namespace Slic3r::ai
