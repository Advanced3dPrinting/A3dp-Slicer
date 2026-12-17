///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#ifndef slic3r_AiDetection_CameraProbe_hpp_
#define slic3r_AiDetection_CameraProbe_hpp_

#include "libslic3r/PrintConfig.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Slic3r { namespace ai {

// Camera availability probe + Device-page gate semantics (design §1.3, §2.3, §2.4).
// Pure data/logic only: no networking, no wx, no filesystem access. The GUI-side
// Slic3r::AiDetectionService performs the HTTP GETs through Utils/Http.

enum class ProbeState {
    Unknown,      // no verdict yet
    Probing,      // a probe is in flight (GUI-side state, never cached)
    Ready,        // a snapshot URL answered with a valid JPEG
    Unavailable   // no candidate produced a valid JPEG snapshot
};

const char* probe_state_name(ProbeState state);

// Probe timeouts and verdict freshness (design §1.3/§2.4).
constexpr long   kProbeTimeoutConnectS = 3;
constexpr long   kProbeTimeoutMaxS     = 5;
constexpr uint64_t kProbeStaleSeconds  = 300; // Ready verdict older than this is treated as Unavailable
constexpr size_t kMinSnapshotBytes     = 4096; // must be strictly greater than 4 KB

// Cached verdict for one printer (keyed by print_host).
struct ProbeCache {
    ProbeState  state      = ProbeState::Unknown;
    std::string url;            // snapshot URL that answered (Ready only)
    uint64_t    checked_at = 0; // unix seconds; 0 = never probed

    bool       is_stale(uint64_t now) const;
    // Ready verdicts older than kProbeStaleSeconds degrade to Unavailable (design §1.3).
    ProbeState effective_state(uint64_t now) const;
};

// How a candidate URL is consumed by the probe.
enum class ProbeCandidateKind {
    Snapshot,   // GET it and validate the body as a JPEG snapshot
    WebcamList  // Moonraker GET /server/webcams/list (JSON), expanded into Snapshot candidates
};

struct ProbeCandidate {
    ProbeCandidateKind kind = ProbeCandidateKind::Snapshot;
    std::string        url;
    bool               needs_auth = false; // Moonraker API call: carries X-Api-Key / CA file
};

struct ProbeInputs {
    PrintHostType host_type    = htOctoPrint;
    std::string   print_host;     // physical printer print_host (may omit the scheme)
    std::string   snapshot_url;   // ai_camera_snapshot_url (explicit override; empty = auto-probe)
};

// Host families (design §1.3, §2.6). Shared by the probe candidate list and the print-fail
// monitor host selection so both agree on which hosts get the Moonraker/OctoPrint paths.
//
// Moonraker family: a stock Moonraker API underneath, so /server/webcams/list +
// /webcam/?action=snapshot probing and the single-object print_stats/heater_bed/pause_resume
// monitor path apply. Moonraker plus Snapmaker U1 (htSnapmaker exists only on
// feature/snapmaker-u1 until it merges; the enum member is compile-guarded with
// A3DP_HAVE_HT_SNAPMAKER, detected from PrintConfig.hpp at configure time, so this file
// compiles on both branches).
bool is_moonraker_family(PrintHostType host_type);
// OctoPrint family: OctoPrint REST API (/api/job, /api/printer, /api/printer/command).
// htKlipper is an OctoPrint subclass in Utils/Klipper.hpp (same API, same X-Api-Key auth).
bool is_octoprint_family(PrintHostType host_type);

// Candidate URL list for a printer (design §1.3 step 1):
//   (a) ai_camera_snapshot_url if set (it overrides auto-probing)
//   (b) Moonraker family (is_moonraker_family: Moonraker, Snapmaker U1): GET
//       <host>/server/webcams/list first; snapshot_url/stream_url from the list are tried in
//       order, then <host>/webcam/?action=snapshot
//   (c) OctoPrint family (is_octoprint_family: htOctoPrint, htKlipper): <host>/webcam/?action=snapshot,
//       then the host root
//   (d) Bambu and all other host types: no HTTP camera candidate (P7 Bambu design note: the X1
//       chamber camera is an RTSPS :322 stream, A1/P1 a JPEG-over-TLS :6000 stream — neither is
//       an HTTP snapshot endpoint, and the Bambu host class lives on feature/bambu-network)
std::vector<ProbeCandidate> build_probe_candidates(const ProbeInputs& in);
// Same, with explicit webcam-list URLs already resolved (snapshot URLs first, then stream URLs).
std::vector<std::string> parse_webcam_list_urls(const std::string& json);

// Snapshot response validation (design §1.3 step 2): HTTP 200 + JPEG body (FF D8 SOI marker)
// + more than 4 KB. Content-Type image/jpeg is not read (Utils/Http does not expose response
// headers); the SOI check is the accepted alternative for the same rule. A 200 HTML page (login
// screen / wrong nginx route) fails the SOI check -> no camera.
bool is_valid_snapshot_response(unsigned http_status, const std::string& body);
bool is_valid_snapshot_response(unsigned http_status, const uint8_t* data, size_t size);

// ---- Device-page gate (design §2.4) --------------------------------------------------------

enum class DeviceBarStatus {
    CheckingCamera,     // Unknown/Probing
    NoCamera,           // Unavailable
    Ready,              // camera ready, bed reference + failure model usable
    ReadyBedOnly,       // camera ready, failure model not installed (bed check can run)
    ReadyNeedBedRef     // camera ready, bed reference missing (capture one to enable bed check)
};

struct DeviceGateInputs {
    ProbeState probe                   = ProbeState::Unknown; // effective state (staleness applied)
    bool       bed_ref_exists          = false;
    bool       failure_model_installed = false;
    bool       bed_check               = true;
    bool       fail_detection          = true;
    bool       stored_enabled          = false; // ai_detection_enabled as stored in the printer config
};

struct DeviceGateResult {
    DeviceBarStatus status            = DeviceBarStatus::CheckingCamera;
    bool            checkbox_enabled  = false;
    bool            checkbox_checked  = false; // always the stored value (never rewritten by the gate)
    bool            capture_enabled   = false; // "Capture empty bed…" needs a Ready camera
    bool            effective_enabled = false; // stored value AND gate open (what would actually run)
};

// Checkbox enabled iff probe Ready AND (bed reference exists OR failure model installed)
// AND (bed_check || fail_detection). Unknown/Probing -> disabled + CheckingCamera.
// Unavailable -> disabled + NoCamera; the stored value is reported untouched.
DeviceGateResult evaluate_device_gate(const DeviceGateInputs& in);

}} // namespace Slic3r::ai

#endif // slic3r_AiDetection_CameraProbe_hpp_
