///|/ Copyright (c) 2026 Advanced3dPrinting LLC
///|/
///|/ A3dp-Slicer is released under the terms of the AGPLv3 or higher
///|/
#include "AiDetectionDialog.hpp"

#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/Utils/AiDetectionService.hpp"

#include "libslic3r/AiDetection/AiDetectionSettings.hpp"
#include "libslic3r/AiDetection/GrayImage.hpp"
#include "libslic3r/AiDetection/ImageIo.hpp"
#include "libslic3r/AiDetection/Sha1.hpp"
#include "libslic3r/Utils.hpp"

#include <wx/settings.h>

#include <boost/log/trivial.hpp>
#include <boost/filesystem/path.hpp>

#include <wx/bitmap.h>
#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/dialog.h>
#include <wx/font.h>
#include <wx/gauge.h>
#include <wx/image.h>
#include <wx/sizer.h>
#include <wx/statbmp.h>
#include <wx/stattext.h>
#include <wx/timer.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>

wxDEFINE_EVENT(EVT_AI_MONITOR_EVENT, wxThreadEvent);

namespace Slic3r { namespace GUI {

namespace {

// Busy-dialog deadline for the whole bed check (design §2.5 step 6 / bundle P5: ≤15 s).
constexpr int kBedCheckTimeoutS = 15;
// Lazy timer finished normally vs. hit the deadline (ShowModal return codes).
constexpr int kBusyDialogTimedOutId = wxID_HIGHEST + 1;

bool file_exists_with_min_size(const std::string& path, uint64_t min_bytes)
{
    struct stat st;
    if (::stat(path.c_str(), &st) != 0)
        return false;
    return st.st_size > 0 && uint64_t(st.st_size) >= min_bytes;
}

// <datadir>/ai/bed_ref/<sha1(print_host)[:12]>.png (design §2.2/§2.7).
std::string bed_ref_path(const std::string& print_host)
{
    if (print_host.empty())
        return std::string();
    return (boost::filesystem::path(data_dir()) / "ai" / "bed_ref" / (ai::bed_ref_key(print_host) + ".png")).string();
}

bool failure_model_installed()
{
    const boost::filesystem::path p = boost::filesystem::path(resources_dir()) / "ai" / "models" / "failure-yolo11n.onnx";
    return file_exists_with_min_size(p.string(), 1000000);
}

// ---- Ask dialog (design §2.3) ---------------------------------------------------------------

ai::AskDialogAnswer show_ask_dialog(wxWindow *parent, const ai::AskDialogModel &model)
{
    wxDialog dlg(parent, wxID_ANY, wxString::FromUTF8(model.title.c_str()), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE);

    auto *top = new wxBoxSizer(wxVERTICAL);

    auto *head = new wxStaticText(&dlg, wxID_ANY, wxString::FromUTF8(model.text.c_str()));
    wxFont head_font = head->GetFont();
    head_font.SetWeight(wxFONTWEIGHT_BOLD);
    head->SetFont(head_font);
    top->Add(head, 0, wxLEFT | wxRIGHT | wxTOP, 14);

    wxCheckBox *bed_check  = nullptr;
    wxCheckBox *fail_watch = nullptr;
    if (model.show_bed_check) {
        bed_check = new wxCheckBox(&dlg, wxID_ANY, wxString::FromUTF8(model.bed_check_label.c_str()));
        bed_check->SetValue(model.bed_check_default);
        top->Add(bed_check, 0, wxLEFT | wxRIGHT | wxTOP, 12);
    }
    if (model.show_fail_watch) {
        fail_watch = new wxCheckBox(&dlg, wxID_ANY, wxString::FromUTF8(model.fail_watch_label.c_str()));
        fail_watch->SetValue(model.fail_watch_default);
        top->Add(fail_watch, 0, wxLEFT | wxRIGHT | wxTOP, 10);
    }

    auto *footer = new wxStaticText(&dlg, wxID_ANY, wxString::FromUTF8(model.footer.c_str()));
    wxFont footer_font = footer->GetFont();
    footer_font.SetPointSize(std::max(6, footer_font.GetPointSize() - 1));
    footer->SetFont(footer_font);
    footer->SetForegroundColour(wxSystemSettings::GetColour(wxSYS_COLOUR_GRAYTEXT));
    top->Add(footer, 0, wxLEFT | wxRIGHT | wxTOP, 14);

    auto *btns = new wxBoxSizer(wxHORIZONTAL);
    auto *btn_start  = new wxButton(&dlg, wxID_OK, wxString::FromUTF8(model.start_label.c_str()));
    auto *btn_skip   = new wxButton(&dlg, wxID_NO, wxString::FromUTF8(model.skip_label.c_str()));
    auto *btn_cancel = new wxButton(&dlg, wxID_CANCEL, wxString::FromUTF8(model.cancel_label.c_str()));
    btns->AddStretchSpacer(1);
    btns->Add(btn_skip, 0, wxRIGHT, 8);
    btns->Add(btn_start, 0, wxRIGHT, 8);
    btns->Add(btn_cancel, 0);
    top->Add(btns, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP | wxBOTTOM, 14);

    btn_start->Bind(wxEVT_BUTTON, [&dlg](wxCommandEvent &) { dlg.EndModal(wxID_OK); });
    btn_skip->Bind(wxEVT_BUTTON, [&dlg](wxCommandEvent &) { dlg.EndModal(wxID_NO); });
    btn_cancel->Bind(wxEVT_BUTTON, [&dlg](wxCommandEvent &) { dlg.EndModal(wxID_CANCEL); });
    btn_start->SetDefault();
    btn_start->SetFocus();

    dlg.SetSizerAndFit(top);
    dlg.CentreOnParent();

    const int rc = dlg.ShowModal();
    ai::AskDialogAnswer ans;
    if (rc == wxID_OK) {
        ans.choice     = ai::AskChoice::RunChecks;
        ans.bed_check  = bed_check != nullptr && bed_check->GetValue();
        ans.fail_watch = fail_watch != nullptr && fail_watch->GetValue();
    } else if (rc == wxID_NO) {
        ans.choice = ai::AskChoice::SkipChecks;
    } else {
        ans.choice = ai::AskChoice::Cancel;
    }
    return ans;
}

// ---- Snapshot preview ("View snapshot" on the verdict dialog) -------------------------------

bool make_jpeg_bitmap(const std::vector<uint8_t> &jpeg, const std::string &path, wxBitmap &out)
{
    ai::RGBImage rgb;
    if (!jpeg.empty() && ai::decode_jpeg(jpeg, rgb) && !rgb.empty()) {
        wxImage img(rgb.width, rgb.height);
        std::memcpy(img.GetData(), rgb.data.data(), size_t(rgb.width) * size_t(rgb.height) * 3);
        out = wxBitmap(img);
        return out.IsOk();
    }
    if (!path.empty()) {
        wxImage img(wxString::FromUTF8(path.c_str()), wxBITMAP_TYPE_JPEG);
        if (img.IsOk()) {
            out = wxBitmap(img);
            return out.IsOk();
        }
    }
    return false;
}

void show_snapshot_preview(wxWindow *parent, const wxString &title, const std::vector<uint8_t> &jpeg, const std::string &path)
{
    wxDialog dlg(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER);
    auto *top = new wxBoxSizer(wxVERTICAL);

    wxBitmap bmp;
    if (make_jpeg_bitmap(jpeg, path, bmp)) {
        auto *sb = new wxStaticBitmap(&dlg, wxID_ANY, bmp);
        top->Add(sb, 0, wxALIGN_CENTER_HORIZONTAL | wxALL, 12);
    } else {
        top->Add(new wxStaticText(&dlg, wxID_ANY, _L("No snapshot available.")), 0, wxALL, 12);
    }
    if (!path.empty()) {
        top->Add(new wxStaticText(&dlg, wxID_ANY, wxString::FromUTF8(("Saved: " + path).c_str())), 0, wxLEFT | wxRIGHT | wxBOTTOM, 12);
    }

    auto *close_btn = new wxButton(&dlg, wxID_CANCEL, _L("Close"));
    close_btn->Bind(wxEVT_BUTTON, [&dlg](wxCommandEvent &) { dlg.EndModal(wxID_CANCEL); });
    close_btn->SetDefault();
    top->Add(close_btn, 0, wxALIGN_RIGHT | wxALL, 12);

    dlg.SetSizerAndFit(top);
    dlg.CentreOnParent();
    dlg.ShowModal();
}

void show_snapshot_preview(wxWindow *parent, const ai::BedVerdictDialogModel &model)
{
    show_snapshot_preview(parent, _L("Bed snapshot"), model.snapshot_jpeg, model.snapshot_path);
}

// ---- Bed verdict dialog (design §2.3) -------------------------------------------------------

ai::BedVerdictChoice show_bed_verdict_dialog(wxWindow *parent, const ai::BedVerdictDialogModel &model)
{
    wxDialog dlg(parent, wxID_ANY, wxString::FromUTF8(model.title.c_str()), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE);
    auto *top = new wxBoxSizer(wxVERTICAL);

    auto *body = new wxStaticText(&dlg, wxID_ANY, wxString::FromUTF8(model.body.c_str()));
    body->Wrap(440);
    top->Add(body, 0, wxLEFT | wxRIGHT | wxTOP, 14);

    auto *btns = new wxBoxSizer(wxHORIZONTAL);
    auto *btn_cancel = new wxButton(&dlg, wxID_CANCEL, wxString::FromUTF8(model.cancel_label.c_str()));
    auto *btn_anyway = new wxButton(&dlg, wxID_OK, wxString::FromUTF8(model.anyway_label.c_str()));
    auto *btn_view   = new wxButton(&dlg, wxID_ANY, wxString::FromUTF8(model.view_label.c_str()));
    btn_view->Enable(!model.snapshot_jpeg.empty() || !model.snapshot_path.empty());
    btns->AddStretchSpacer(1);
    btns->Add(btn_view, 0, wxRIGHT, 8);
    btns->Add(btn_anyway, 0, wxRIGHT, 8);
    btns->Add(btn_cancel, 0);
    top->Add(btns, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP | wxBOTTOM, 14);

    // Cancel print is the default (Enter / dialog closed / Esc -> CancelPrint).
    btn_cancel->Bind(wxEVT_BUTTON, [&dlg](wxCommandEvent &) { dlg.EndModal(wxID_CANCEL); });
    btn_anyway->Bind(wxEVT_BUTTON, [&dlg](wxCommandEvent &) { dlg.EndModal(wxID_OK); });
    btn_view->Bind(wxEVT_BUTTON, [&dlg, &model](wxCommandEvent &) { show_snapshot_preview(&dlg, model); });
    btn_cancel->SetDefault();
    btn_cancel->SetFocus();

    dlg.SetSizerAndFit(top);
    dlg.CentreOnParent();

    const int rc = dlg.ShowModal();
    return rc == wxID_OK ? ai::BedVerdictChoice::PrintAnyway : ai::BedVerdictChoice::CancelPrint;
}

// ---- Bed check on a worker thread behind a modal busy dialog --------------------------------

struct BedCheckShared {
    std::mutex         m;
    bool               done      = false;
    bool               abandoned = false;
    ai::BedCheckResult result;
};

// Snapshot source for the bed-check worker: blocking fetch through the AiDetectionService
// (no job queue). Honours the overall 15 s deadline.
class ServiceSnapshotSource : public ai::SnapshotSource
{
public:
    ServiceSnapshotSource(AiDetectionService *service, AiProbeRequest req, std::chrono::steady_clock::time_point deadline)
        : m_service(service), m_req(std::move(req)), m_deadline(deadline) {}

    bool fetch(std::vector<uint8_t> &jpeg, std::string &error) override
    {
        if (std::chrono::steady_clock::now() >= m_deadline) {
            error = "timed_out";
            return false;
        }
        if (m_service == nullptr) {
            error = "snapshot_failed";
            return false;
        }
        return m_service->fetch_snapshot_now(m_req, jpeg, error);
    }

private:
    AiDetectionService *m_service = nullptr;
    AiProbeRequest      m_req;
    std::chrono::steady_clock::time_point m_deadline;
};

class AiBedCheckBusyDialog : public wxDialog
{
public:
    AiBedCheckBusyDialog(wxWindow *parent, std::shared_ptr<BedCheckShared> shared)
        : wxDialog(parent, wxID_ANY, _L("Bed check"), wxDefaultPosition, wxDefaultSize, wxCAPTION)
        , m_shared(std::move(shared))
        , m_start(std::chrono::steady_clock::now())
    {
        auto *top = new wxBoxSizer(wxVERTICAL);
        top->Add(new wxStaticText(this, wxID_ANY, _L("Checking that the bed is clear…")), 0, wxALL, 16);
        m_gauge = new wxGauge(this, wxID_ANY, 100, wxDefaultPosition, wxSize(300, 16));
        m_gauge->Pulse();
        top->Add(m_gauge, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 16);
        SetSizerAndFit(top);
        CentreOnParent();
        Bind(wxEVT_TIMER, &AiBedCheckBusyDialog::on_timer, this);
        m_timer.SetOwner(this);
        m_timer.Start(50);
    }

    bool               timed_out() const { return m_timed_out; }
    ai::BedCheckResult result() const { return m_result; }

private:
    void on_timer(wxTimerEvent &)
    {
        {
            std::lock_guard<std::mutex> lk(m_shared->m);
            if (m_shared->done) {
                m_result = m_shared->result;
                m_timer.Stop();
                EndModal(wxID_OK);
                return;
            }
        }
        if (std::chrono::steady_clock::now() - m_start >= std::chrono::seconds(kBedCheckTimeoutS)) {
            m_timed_out = true;
            {
                std::lock_guard<std::mutex> lk(m_shared->m);
                m_shared->abandoned = true;
            }
            m_timer.Stop();
            EndModal(kBusyDialogTimedOutId);
            return;
        }
        m_gauge->Pulse();
    }

    std::shared_ptr<BedCheckShared>       m_shared;
    wxGauge                              *m_gauge = nullptr;
    wxTimer                               m_timer;
    std::chrono::steady_clock::time_point m_start;
    bool                                  m_timed_out = false;
    ai::BedCheckResult                    m_result;
};

ai::BedCheckResult run_bed_check_modal(wxWindow *parent, AiDetectionService *service, const AiProbeRequest &req,
                                       const ai::BedCheckConfig &cfg, const ai::GrayImage &reference)
{
    auto shared = std::make_shared<BedCheckShared>();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(kBedCheckTimeoutS);

    // Worker thread: 2 snapshots ~1.5 s apart, decode + BedDiff against the reference.
    std::thread worker([shared, service, req, cfg, reference, deadline]() {
        ServiceSnapshotSource source(service, req, deadline);
        ai::BedCheckResult r = ai::run_bed_check(cfg, reference, source);
        std::lock_guard<std::mutex> lk(shared->m);
        if (!shared->abandoned) {
            shared->result = std::move(r);
            shared->done   = true;
        }
    });

    AiBedCheckBusyDialog busy(parent, shared);
    const int rc = busy.ShowModal();

    ai::BedCheckResult result;
    if (rc == wxID_OK && !busy.timed_out()) {
        result = busy.result();
        if (worker.joinable())
            worker.join();
    } else {
        // ≤15 s deadline hit: fail-open skip; the worker keeps its shared state alive and its
        // late result is discarded.
        if (worker.joinable())
            worker.detach();
        result.outcome   = ai::BedCheckOutcome::Unavailable;
        result.reason    = "timed_out";
        result.timestamp = uint64_t(std::time(nullptr));
        BOOST_LOG_TRIVIAL(warning) << "AI detection: bed check timed out after " << kBedCheckTimeoutS << " s";
    }
    return result;
}

} // namespace

// ---- P6 print-fail alert UX (design §2.3, §2.6) ---------------------------------------------

namespace {

enum class FailAlertUiChoice { Dismiss, PausePrint };

FailAlertUiChoice show_fail_alert_dialog(wxWindow *parent, const ai::FailAlertDialogModel &model)
{
    wxDialog dlg(parent, wxID_ANY, wxString::FromUTF8(model.title.c_str()), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE);
    auto *top = new wxBoxSizer(wxVERTICAL);

    auto *body = new wxStaticText(&dlg, wxID_ANY, wxString::FromUTF8(model.body.c_str()));
    body->Wrap(440);
    top->Add(body, 0, wxLEFT | wxRIGHT | wxTOP, 14);

    auto *btns = new wxBoxSizer(wxHORIZONTAL);
    auto *btn_view    = new wxButton(&dlg, wxID_ANY, wxString::FromUTF8(model.view_label.c_str()));
    auto *btn_pause   = model.offer_pause ? new wxButton(&dlg, wxID_ANY, wxString::FromUTF8(model.pause_label.c_str())) : nullptr;
    auto *btn_dismiss = new wxButton(&dlg, wxID_CANCEL, wxString::FromUTF8(model.dismiss_label.c_str()));
    btn_view->Enable(!model.snapshot_jpeg.empty() || !model.snapshot_path.empty());
    btns->AddStretchSpacer(1);
    btns->Add(btn_view, 0, wxRIGHT, 8);
    if (btn_pause != nullptr)
        btns->Add(btn_pause, 0, wxRIGHT, 8);
    btns->Add(btn_dismiss, 0);
    top->Add(btns, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP | wxBOTTOM, 14);

    btn_view->Bind(wxEVT_BUTTON, [&dlg, &model](wxCommandEvent &) {
        show_snapshot_preview(&dlg, _L("Print snapshot"), model.snapshot_jpeg, model.snapshot_path);
    });
    if (btn_pause != nullptr)
        btn_pause->Bind(wxEVT_BUTTON, [&dlg](wxCommandEvent &) { dlg.EndModal(wxID_OK); });
    btn_dismiss->Bind(wxEVT_BUTTON, [&dlg](wxCommandEvent &) { dlg.EndModal(wxID_CANCEL); });
    btn_dismiss->SetDefault();
    btn_dismiss->SetFocus();

    dlg.SetSizerAndFit(top);
    dlg.CentreOnParent();

    const int rc = dlg.ShowModal();
    return (rc == wxID_OK && btn_pause != nullptr) ? FailAlertUiChoice::PausePrint : FailAlertUiChoice::Dismiss;
}

void show_pause_confirmed_dialog(wxWindow *parent, const std::string &message)
{
    wxDialog dlg(parent, wxID_ANY, _L("AI detection"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE);
    auto *top = new wxBoxSizer(wxVERTICAL);
    auto *body = new wxStaticText(&dlg, wxID_ANY, wxString::FromUTF8(message.c_str()));
    body->Wrap(440);
    top->Add(body, 0, wxLEFT | wxRIGHT | wxTOP, 14);
    auto *ok = new wxButton(&dlg, wxID_OK, _L("OK"));
    ok->Bind(wxEVT_BUTTON, [&dlg](wxCommandEvent &) { dlg.EndModal(wxID_OK); });
    ok->SetDefault();
    ok->SetFocus();
    top->Add(ok, 0, wxALIGN_RIGHT | wxALL, 14);
    dlg.SetSizerAndFit(top);
    dlg.CentreOnParent();
    dlg.ShowModal();
}

std::shared_ptr<char> g_ai_monitor_alive;

} // namespace

void handle_ai_monitor_step(wxWindow *parent, const ai::MonitorStep &step)
{
    Plater             *plater = wxGetApp().plater();
    NotificationManager *nm    = plater != nullptr ? plater->get_notification_manager() : nullptr;

    for (const std::string &line : step.status_lines) {
        BOOST_LOG_TRIVIAL(info) << "AI detection: " << line;
        if (nm != nullptr)
            nm->push_notification(NotificationType::CustomNotification,
                                  NotificationManager::NotificationLevel::RegularNotificationLevel, line);
    }

    if (step.has_alert) {
        // Toast first, then the modal alert dialog (non-modal notification + dialog, §2.3).
        if (nm != nullptr)
            nm->push_notification(NotificationType::CustomNotification,
                                  NotificationManager::NotificationLevel::RegularNotificationLevel, step.alert.toast);
        const FailAlertUiChoice choice = show_fail_alert_dialog(parent, step.alert);
        if (choice == FailAlertUiChoice::PausePrint) {
            BOOST_LOG_TRIVIAL(info) << "AI detection: user chose Pause print from the alert dialog (class="
                                    << step.alert.cls_name << ")";
            wxGetApp().ai_detection_service().request_manual_pause();
        }
    }

    if (step.has_pause && step.pause.confirmed)
        show_pause_confirmed_dialog(parent, step.pause.message);
}

void install_ai_monitor_events(wxWindow *plater_window)
{
    if (plater_window == nullptr)
        return;
    g_ai_monitor_alive = std::make_shared<char>(0);
    std::weak_ptr<char> alive_weak = g_ai_monitor_alive;
    plater_window->Bind(EVT_AI_MONITOR_EVENT, [plater_window](wxThreadEvent &evt) {
        const ai::MonitorStep step = evt.GetPayload<ai::MonitorStep>();
        handle_ai_monitor_step(plater_window, step);
    });
    wxGetApp().ai_detection_service().set_monitor_callback([plater_window, alive_weak](const ai::MonitorStep &step) {
        if (!alive_weak.lock())
            return;
        auto *evt = new wxThreadEvent(EVT_AI_MONITOR_EVENT);
        evt->SetPayload(step);
        wxQueueEvent(plater_window, evt);
    });
}

void uninstall_ai_monitor_events()
{
    g_ai_monitor_alive.reset();
    if (wxTheApp != nullptr)
        wxGetApp().ai_detection_service().set_monitor_callback(nullptr);
}

AiGateGuiResult run_ai_print_start_gate(wxWindow *parent, const DynamicPrintConfig &physical_printer_cfg)
{
    AiGateGuiResult out;

    // Toggle off -> existing send-gcode flow, no service touch, no dialog.
    const bool enabled = physical_printer_cfg.has("ai_detection_enabled") && physical_printer_cfg.opt_bool("ai_detection_enabled");
    if (!enabled)
        return out;

    AiProbeRequest req = AiProbeRequest::from_config(physical_printer_cfg);
    out.host_key = req.host_key;
    if (req.host_key.empty())
        return out;

    AiDetectionService &service = wxGetApp().ai_detection_service();
    const ai::ProbeCache cache  = service.cached(req.host_key);
    const uint64_t       now    = uint64_t(std::time(nullptr));
    const ai::ProbeState probe  = cache.effective_state(now);
    if (probe != ai::ProbeState::Ready)
        return out; // camera not Ready -> no AI dialog, existing flow untouched

    const ai::AiDetectionSettings s = ai::AiDetectionSettings::load(*wxGetApp().app_config);

    ai::PrintStartGateInputs in;
    in.settings                 = s;
    in.ai_enabled               = enabled;
    in.probe                    = probe;
    in.failure_model_installed  = failure_model_installed();
    in.host_key                 = req.host_key;
    in.snapshot_dir             = (boost::filesystem::path(data_dir()) / "ai" / "bed_checks").string();
    in.bed_config.rotate_180    = physical_printer_cfg.has("ai_rotate_180") && physical_printer_cfg.opt_bool("ai_rotate_180");
    in.bed_config.snapshots     = 2;
    in.bed_config.interval_ms   = 1500;
    in.bed_config.diff.pixel_thresh   = s.bed_pixel_thresh;
    in.bed_config.diff.area_occ       = s.bed_area_occ;
    in.bed_config.diff.area_clear     = s.bed_area_clear;
    in.bed_config.diff.consec_occ     = s.bed_hysteresis_n;
    in.bed_config.diff.consec_clear   = s.bed_hysteresis_n;
    in.bed_config.diff.roi            = ai::Roi{0, 0, ai::kBedFrameWidth, ai::kBedFrameHeight};
    if (physical_printer_cfg.has("ai_bed_roi")) {
        const std::string roi_txt = physical_printer_cfg.opt_string("ai_bed_roi");
        if (!roi_txt.empty()) {
            ai::Roi roi;
            if (ai::parse_bed_roi(roi_txt, roi))
                in.bed_config.diff.roi = roi;
            else
                BOOST_LOG_TRIVIAL(warning) << "AI detection: ignoring malformed ai_bed_roi=" << roi_txt;
        }
    }

    const std::string ref_path = bed_ref_path(req.host_key);
    in.bed_ref_exists = !ref_path.empty() && file_exists_with_min_size(ref_path, 1);
    if (in.bed_ref_exists && !ai::read_png_gray(ref_path, in.bed_reference)) {
        BOOST_LOG_TRIVIAL(warning) << "AI detection: bed reference unreadable at " << ref_path;
        in.bed_ref_exists = false;
        in.bed_reference  = ai::GrayImage();
    }

    ai::PrintStartGateHooks hooks;
    hooks.ask = [parent](const ai::AskDialogModel &model) { return show_ask_dialog(parent, model); };
    hooks.verdict = [parent](const ai::BedVerdictDialogModel &model) { return show_bed_verdict_dialog(parent, model); };
    hooks.run_bed_check = [parent, &service, &req](const ai::BedCheckConfig &cfg, const ai::GrayImage &ref) {
        return run_bed_check_modal(parent, &service, req, cfg, ref);
    };
    hooks.status = [](const std::string &line) {
        BOOST_LOG_TRIVIAL(info) << "AI detection: " << line;
        if (Plater *plater = wxGetApp().plater()) {
            if (NotificationManager *nm = plater->get_notification_manager())
                nm->push_notification(NotificationType::CustomNotification,
                                      NotificationManager::NotificationLevel::RegularNotificationLevel, line);
        }
    };

    out.gate = ai::run_print_start_gate(in, hooks);

    if (out.gate.gate_applied) {
        const ai::BedCheckResult &b = out.gate.bed_check;
        BOOST_LOG_TRIVIAL(info) << "AI detection: print-start gate host=" << out.host_key
                                << " decision=" << (out.gate.decision == ai::PrintStartGateDecision::Abort ? "abort" : "proceed")
                                << " ask_dialog=" << (out.gate.ran_ask_dialog ? 1 : 0)
                                << " bed_check=" << (out.gate.ran_bed_check ? 1 : 0)
                                << " bed_state=" << ai::bed_check_outcome_name(b.outcome)
                                << " reason=" << b.reason << " frac=" << b.blob_frac << " conf=" << b.confidence
                                << " ts=" << b.timestamp << " fail_watch=" << (out.gate.fail_watch_armed ? 1 : 0)
                                << (out.gate.bed_snapshot_path.empty() ? std::string("") : " snapshot=" + out.gate.bed_snapshot_path);
        out.outcome = (out.gate.decision == ai::PrintStartGateDecision::Abort) ? AiGateOutcome::Abort : AiGateOutcome::Proceed;
    } else {
        out.outcome = AiGateOutcome::NotApplicable;
    }
    return out;
}

}} // namespace Slic3r::GUI
