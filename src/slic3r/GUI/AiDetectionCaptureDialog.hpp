///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#ifndef slic3r_AiDetectionCaptureDialog_hpp_
#define slic3r_AiDetectionCaptureDialog_hpp_

#include <wx/dialog.h>
#include <wx/stattext.h>
#include <wx/statbmp.h>
#include <wx/button.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "libslic3r/AiDetection/CameraProbe.hpp"
#include "libslic3r/AiDetection/GrayImage.hpp"
#include "slic3r/Utils/AiDetectionService.hpp"

namespace Slic3r { namespace GUI {

// Modal "Capture empty bed…" dialog (design §2.3): shows the instruction, fetches one snapshot on
// the AiDetectionService worker, normalizes it to 640x480 gray (rotated when ai_rotate_180),
// saves <datadir>/ai/bed_ref/<sha1(print_host)[:12]>.png + .json sidecar, and shows the captured
// frame for confirmation.
class AiDetectionCaptureDialog : public wxDialog
{
public:
    AiDetectionCaptureDialog(wxWindow *parent, AiDetectionService &service, AiProbeRequest req, bool rotate_180,
                             std::string roi, std::string ref_path);
    ~AiDetectionCaptureDialog() override = default;

    bool              reference_saved() const { return m_saved; }
    const std::string &saved_path() const { return m_saved_path; }

private:
    struct SnapshotWait {
        std::mutex           m;
        bool                 done = false;
        bool                 ok   = false;
        std::string          url;
        std::string          error;
        std::vector<uint8_t> bytes;
    };

    void on_capture(wxCommandEvent &evt);
    void on_close(wxCommandEvent &evt);
    void show_gray_preview(const ai::GrayImage &gray);

    AiDetectionService *m_service = nullptr;
    AiProbeRequest      m_req;
    bool                m_rotate_180 = false;
    std::string         m_roi;
    std::string         m_ref_path;
    bool                m_busy  = false;
    bool                m_saved = false;
    std::string         m_saved_path;

    wxStaticText   *m_instruction  = nullptr;
    wxStaticText   *m_status       = nullptr;
    wxStaticBitmap *m_preview      = nullptr;
    wxButton       *m_capture_btn  = nullptr;
    wxButton       *m_close_btn    = nullptr;
};

}} // namespace Slic3r::GUI

#endif // slic3r_AiDetectionCaptureDialog_hpp_
