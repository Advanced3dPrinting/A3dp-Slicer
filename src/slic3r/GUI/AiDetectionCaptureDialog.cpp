///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#include "AiDetectionCaptureDialog.hpp"

#include "slic3r/GUI/I18N.hpp"
#include "libslic3r/AiDetection/GrayImage.hpp"
#include "libslic3r/AiDetection/ImageIo.hpp"

#include <wx/image.h>
#include <wx/sizer.h>
#include <wx/bitmap.h>

#include <boost/filesystem.hpp>

#include <chrono>
#include <ctime>
#include <fstream>

namespace Slic3r { namespace GUI {

namespace {

const char* const kCaptureInstruction = "With the bed empty and the lights on, click Capture.";

// Sidecar next to the reference PNG: {created_utc, bed_temp_c, rotate_180, roi} (design §2.2).
// Phase 4 never queries the printer (no printer commands), so bed_temp_c is null.
bool write_bed_ref_sidecar(const std::string& path, uint64_t created_utc, bool rotate_180, const std::string& roi)
{
    auto esc = [](const std::string& s) {
        std::string out;
        for (char c : s) {
            if (c == '"' || c == '\\')
                out.push_back('\\');
            out.push_back(c);
        }
        return out;
    };
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f)
        return false;
    f << "{\n"
      << "  \"created_utc\": " << created_utc << ",\n"
      << "  \"bed_temp_c\": null,\n"
      << "  \"rotate_180\": " << (rotate_180 ? "true" : "false") << ",\n"
      << "  \"roi\": \"" << esc(roi) << "\"\n"
      << "}\n";
    return bool(f);
}

std::string sidecar_path_for(const std::string& png_path)
{
    const std::string ext = ".png";
    if (png_path.size() > ext.size() && png_path.compare(png_path.size() - ext.size(), ext.size(), ext) == 0)
        return png_path.substr(0, png_path.size() - ext.size()) + ".json";
    return png_path + ".json";
}

} // namespace

AiDetectionCaptureDialog::AiDetectionCaptureDialog(wxWindow *parent, AiDetectionService &service, AiProbeRequest req,
                                                   bool rotate_180, std::string roi, std::string ref_path)
    : wxDialog(parent, wxID_ANY, _L("Capture empty bed"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
    , m_service(&service)
    , m_req(std::move(req))
    , m_rotate_180(rotate_180)
    , m_roi(std::move(roi))
    , m_ref_path(std::move(ref_path))
{
    auto *top = new wxBoxSizer(wxVERTICAL);

    m_instruction = new wxStaticText(this, wxID_ANY, _L(kCaptureInstruction));
    top->Add(m_instruction, 0, wxALL, 12);

    m_preview = new wxStaticBitmap(this, wxID_ANY, wxBitmap());
    m_preview->Hide();
    top->Add(m_preview, 0, wxALIGN_CENTER_HORIZONTAL | wxLEFT | wxRIGHT | wxBOTTOM, 12);

    m_status = new wxStaticText(this, wxID_ANY, wxEmptyString);
    top->Add(m_status, 0, wxLEFT | wxRIGHT | wxBOTTOM, 12);

    auto *btns = new wxBoxSizer(wxHORIZONTAL);
    m_capture_btn = new wxButton(this, wxID_ANY, _L("Capture"));
    m_close_btn   = new wxButton(this, wxID_ANY, _L("Close"));
    btns->AddStretchSpacer(1);
    btns->Add(m_capture_btn, 0, wxRIGHT, 8);
    btns->Add(m_close_btn, 0);
    top->Add(btns, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 12);

    SetSizerAndFit(top);
    m_capture_btn->Bind(wxEVT_BUTTON, &AiDetectionCaptureDialog::on_capture, this);
    m_close_btn->Bind(wxEVT_BUTTON, &AiDetectionCaptureDialog::on_close, this);
    m_capture_btn->SetFocus();
    CentreOnParent();
}

void AiDetectionCaptureDialog::on_close(wxCommandEvent &)
{
    if (m_busy)
        return;
    EndModal(wxID_CANCEL);
}

void AiDetectionCaptureDialog::on_capture(wxCommandEvent &)
{
    if (m_busy || m_service == nullptr)
        return;
    m_busy = true;
    m_capture_btn->Disable();
    m_close_btn->Disable();
    m_status->SetLabel(_L("Capturing…"));
    Update();

    auto wait = std::make_shared<SnapshotWait>();
    std::weak_ptr<SnapshotWait> wait_weak = wait;
    m_service->fetch_snapshot(m_req, [wait_weak](bool ok, const std::string &url, const std::string &error, std::vector<uint8_t> bytes) {
        std::shared_ptr<SnapshotWait> w = wait_weak.lock();
        if (!w)
            return;
        std::lock_guard<std::mutex> lk(w->m);
        w->done  = true;
        w->ok    = ok;
        w->url   = url;
        w->error = error;
        w->bytes = std::move(bytes);
    });

    // Wait for the worker while keeping the dialog responsive (bounded: probe timeouts are 3+5 s).
    bool        done = false;
    const auto  deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    for (;;) {
        {
            std::lock_guard<std::mutex> lk(wait->m);
            done = wait->done;
        }
        if (done || std::chrono::steady_clock::now() > deadline)
            break;
        wxMilliSleep(20);
        wxYield();
    }

    m_busy = false;
    m_capture_btn->Enable();
    m_close_btn->Enable();

    if (!done) {
        m_status->SetLabel(_L("Capture timed out — no snapshot received."));
        Layout();
        return;
    }
    if (!wait->ok || wait->bytes.empty()) {
        m_status->SetLabel(wxString::Format(_L("Capture failed: %s"), wxString::FromUTF8(wait->error.empty() ? "no snapshot" : wait->error.c_str())));
        Layout();
        return;
    }

    ai::RGBImage rgb;
    if (!ai::decode_jpeg(wait->bytes, rgb)) {
        m_status->SetLabel(_L("Capture failed: the snapshot is not a JPEG image."));
        Layout();
        return;
    }

    // Normalize to 640x480 gray (design §2.5 step 2); rotate when the camera is mounted upside down.
    ai::GrayImage gray = ai::rgb_to_gray(rgb);
    if (gray.empty()) {
        m_status->SetLabel(_L("Capture failed: the snapshot is empty."));
        Layout();
        return;
    }
    if (gray.width != ai::kBedFrameWidth || gray.height != ai::kBedFrameHeight)
        gray = ai::resize_bilinear_gray(gray, ai::kBedFrameWidth, ai::kBedFrameHeight);
    if (m_rotate_180)
        gray = ai::rotate180(gray);

    const boost::filesystem::path png_path(m_ref_path);
    boost::system::error_code ec;
    if (!png_path.parent_path().empty())
        boost::filesystem::create_directories(png_path.parent_path(), ec);
    if (!ai::write_png_gray(png_path.string(), gray)) {
        m_status->SetLabel(_L("Capture failed: could not save the bed reference."));
        Layout();
        return;
    }
    if (!write_bed_ref_sidecar(sidecar_path_for(m_ref_path), uint64_t(std::time(nullptr)), m_rotate_180, m_roi)) {
        m_status->SetLabel(_L("Capture failed: could not save the bed reference metadata."));
        Layout();
        return;
    }

    m_saved      = true;
    m_saved_path = m_ref_path;
    show_gray_preview(gray);
    m_status->SetLabel(wxString::Format(_L("Bed reference saved: %s"), wxString::FromUTF8(m_ref_path.c_str())));
    Layout();
    // Shrink/grow the dialog to fit the captured image, keeping it on screen.
    if (m_preview->GetBitmap().IsOk()) {
        Fit();
        CentreOnParent();
    }
}

void AiDetectionCaptureDialog::show_gray_preview(const ai::GrayImage &gray)
{
    if (gray.empty())
        return;
    wxImage img(gray.width, gray.height);
    unsigned char *rgb = img.GetData();
    const size_t n = size_t(gray.width) * size_t(gray.height);
    for (size_t i = 0; i < n; ++i) {
        const uint8_t v = gray.data[i];
        rgb[i * 3 + 0] = v;
        rgb[i * 3 + 1] = v;
        rgb[i * 3 + 2] = v;
    }
    m_preview->SetBitmap(wxBitmap(img));
    m_preview->Show();
}

}} // namespace Slic3r::GUI
