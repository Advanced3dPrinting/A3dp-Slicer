# AI detection P7 — Bambu chamber-camera frames: transport audit + design note

**Status: audited, not implemented in P7.** Recorded for the follow-up that lands after
`feature/bambu-network` (tip `7394b1ccf8`) and the AI-detection series are both on the same line.
Nothing in P7 touches a real Bambu printer, and no Bambu code was added to the P6-based branch.

## 1. What actually carries the frames (the ticket premise is wrong)

The P7 brief says "the X1 chamber camera frames arrive over the MQTT connection the
`feature/bambu-network` branch already owns". That is not what the transports do
(OpenBambuAPI `mqtt.md` + `video.md`, checked 2026-12-17):

| Printer family | Transport | Endpoint / auth | Payload | Offline-friendly snapshot? |
|---|---|---|---|---|
| X1, X1C, P2S | RTSPS over TLS | `rtsps://{ip}:322/streaming/live/1`, user `bblp`, password = LAN access code | H.264 in RTSP/RTP | **No** without an RTSP client + H.264 decoder |
| H2S, H2D | RTSPS over TLS | same URL; **LAN liveview off by default** (`ipcam.rtsp_url = "disable"`, port 322 closes immediately) until enabled on the touchscreen (Settings → General → LAN Mode Liveview) | H.264 in RTSP/RTP | No (same dependency) + user toggle required |
| A1, P1 series | Raw TCP over TLS | `{ip}:6000`, auth packet: 4 B size `0x40`, 4 B type `0x3000`, 4 B flags `0`, 4 B `0`, 32 B ASCII user `bblp` NUL-padded, 32 B ASCII access code NUL-padded | Per frame: 16 B little-endian header (payload size, itrack `0`, flags `1`, `0`) + `payload_size` bytes of JPEG (`FF D8` … `FF D9`, 1280×720), payload may arrive in ≤4096 B chunks | **Yes** — straight JPEG, no decode needed |
| MQTT `:8883` (`device/{serial}/report`) — what `feature/bambu-network` owns | MQTT 3.1.1 over TLS | `bblp` + access code | JSON only: `print.push_status` (`gcode_state`, `chamber_temper`, `bed_temper`, `ipcam{ipcam_dev,ipcam_record,resolution,timelapse}`, `xcam{…}`), `mc_print.push_info` log lines, `pushing.pushall` | **No image frames on MQTT at all** |

Consequences:

* The MQTT connection can only tell us **whether a camera exists and is on**
  (`ipcam.ipcam_dev`, `ipcam.rtsp_url`, `ipcam.record`), the print state (`gcode_state`: RUNNING /
  PAUSE / FINISH / FAILED / IDLE) and chamber temperature. It never delivers pixels.
* The ticket's line "P1S/A1 have no chamber camera (those hosts stay 'no camera')" contradicts
  `video.md`: the A1/P1 series run the port-6000 JPEG server, and the X1/P2S/H2 families run
  RTSP. Read it as "not supported by the slicer yet", not "no camera hardware". The fleet's two
  Bambu printers must be checked on hardware (which family, is `ipcam_dev` = 1, is LAN liveview
  enabled) before promising snapshots for a given model.

Sources: `https://raw.githubusercontent.com/Doridian/OpenBambuAPI/main/video.md` (transport
table and the 64-byte auth packet / 16-byte frame header layout),
`https://raw.githubusercontent.com/Doridian/OpenBambuAPI/main/mqtt.md` (`pprint.push_status`
report with the `ipcam` block, `pushing.pushall`, `camera.ipcam_record_set`).

## 2. Why it cannot be stacked cleanly in P7

* The Bambu host class (`Bambu : PrintHost` with LAN serial / access code, the minimal MQTT client
  over libcurl `CONNECT_ONLY`) and the `htBambu` enum value exist only on
  `feature/bambu-network`. That branch is not merged to `test`, and it is not an ancestor of the
  `feature/ai-detection-*` line: on this branch `PrintHostType` ends at `htMiniDeltaLCD`, and
  `src/slic3r/Utils/Bambu.{hpp,cpp}` does not exist.
* Implementing Bambu frames here would mean duplicating the MQTT/TLS client and inventing a
  second `htBambu` enum, which would collide at merge time in `PrintConfig.hpp`,
  `Utils/PrintHost.cpp`, `GUI/PhysicalPrinterDialog.cpp` — the exact files `feature/bambu-network`
  changes.
* P7 already prepares the seam: `src/libslic3r/CMakeLists.txt` detects `htSnapmaker` / `htBambu`
  in `PrintConfig.hpp` at configure time and defines `A3DP_HAVE_HT_SNAPMAKER` /
  `A3DP_HAVE_HT_BAMBU`. Until those merges, Bambu hosts are "unknown" → probe candidates empty,
  monitor refuses to arm (fail-closed, logged, no crash). When `feature/bambu-network` lands,
  `htBambu` is defined, the guards compile, and `is_moonraker_family` / `is_octoprint_family`
  stay false until a dedicated Bambu adapter is written.

## 3. What implementing it later takes

1. **Snapshot provider, not an HTTP candidate.** Bambu cameras are not HTTP snapshot endpoints, so
   `build_probe_candidates()` keeps returning empty for `htBambu`; instead
   `AiDetectionService::fetch_snapshot_now()` needs a host-type branch returning a
   `MonitorCamera`-style provider (the wx-free `ai::MonitorCamera` interface already exists and is
   what the fail monitor consumes).
2. **A1/P1 TCP-6000 JPEG grabber** (the tractable first cut):
   * TLS connect to `{ip}:6000` using the same certificate policy as the bambu-network MQTT/FTPS
     client (self-signed printer cert; do not disable verification silently — reuse the branch's
     CA/cert pinning), user `bblp` + LAN access code from `printhost_apikey` (never logged).
   * Send the 64-byte auth packet exactly as in §1; read the 16-byte LE frame header, then
     `payload_size` bytes (loop until complete; guard max size ~8 MB like `http_get`).
   * Validate `FF D8` start / `FF D9` end and > 4 KiB (same rules as the P4 snapshot validator);
     one frame per monitor tick (connect → auth → one frame → close); a long-lived stream is an
     optional later optimisation.
   * Offline harness: Python `ssl`+`socket` mock speaking the auth packet + frame header, with
     the existing `parity_img_32.jpg` flagged frame and `parity_img_00.jpg` clear frame; reuse
     `FailMonitor` unchanged.
3. **X1/P2S/H2 families (RTSP :322)** need an RTSP/RTP depacketizer plus H.264 decode before a
   snapshot exists. That is a heavy new dependency (FFmpeg/OpenH264) or the proprietary cloud
   relay — out of scope for a wx-free `libslic3r` grabber. Recommended first pass: X1-family hosts
   report "camera not supported by AI detection" in the Device bar; optionally read
   `ipcam.rtsp_url` / `ipcam.ipcam_dev` over the existing MQTT connection to explain why.
4. **Bambu monitor host adapter** (print state + pause): map MQTT `gcode_state` to
   `HostPrintState` (RUNNING → Printing, PAUSE → Paused, FINISH/FAILED/IDLE → Other); pause via
   the branch's `print.pause` request and the `result == success` report; there is no
   `M140 S<t>` re-assert equivalent (Bambu uses its own bed-target command) so the pause path
   must be its own verified sequence, and auto-pause stays disabled until a supervised live test.
5. **Hardware-gated checks (Rob, supervised):** confirm family + `ipcam.ipcam_dev` on the fleet's
   two Bambu printers, confirm the :6000 frame arrives (P1/A1) or enable LAN liveview (H2),
   then one supervised live pause test. No printer commands from tests.

## 4. Code comments already pointing here

* `src/libslic3r/AiDetection/CameraProbe.hpp/.cpp`: "(d) Bambu and all other host types: no HTTP
  camera candidate (P7 Bambu design note)".
* `tests/ai_detection/test_camera_probe.cpp` and `tests/ai_detection_service/test_ai_host_coverage.cpp`:
  `#ifdef A3DP_HAVE_HT_BAMBU` guarded assertions (empty candidate list, monitor not armed).
