// Webview Panel created by Steve.
#include "PrinterWebView.hpp"

#include "slic3r/GUI/wxExtensions.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "libslic3r_version.h"

#include <wx/sizer.h>
#include <wx/string.h>
#include <wx/toolbar.h>
#include <wx/textdlg.h>
#include <wx/stattext.h>
#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/bmpcbox.h>
#include <wx/statbox.h>
#include <wx/statbmp.h>
#include <wx/filedlg.h>
#include <wx/dnd.h>
#include <wx/progdlg.h>
#include <wx/wupdlock.h>
#include <wx/numdlg.h>
#include <wx/debug.h>
#include <wx/busyinfo.h>

#include "A3DPWebView.hpp"
#include "AiDetectionCaptureDialog.hpp"
#include <wx/webview.h>
#include <wx/msw/webview_edge.h>
#include <wx/msw/webview_ie.h>
#include "slic3r/GUI/PresetComboBoxes.hpp"

#include "libslic3r/AiDetection/AiDetectionSettings.hpp"
#include "libslic3r/AiDetection/GrayImage.hpp"
#include "libslic3r/AiDetection/Sha1.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/Utils/AiDetectionService.hpp"
#include "slic3r/GUI/I18N.hpp"

#include <algorithm>
#include <ctime>
#include <sys/stat.h>
#include <boost/filesystem/path.hpp>

// Todo add if mac

#if _MSW_
#include <WebView2.h>
#endif

namespace Slic3r {

namespace GUI {

wxDEFINE_EVENT(EVT_AI_PROBE_RESULT, wxThreadEvent);

namespace {

// Exact Device-page copy (design §2.3).
const char* const kAiBarCheckboxLabel  = "AI detection (local)";
const char* const kAiBarCaptureLabel   = "Capture empty bed…";
const char* const kAiBarTooltip        = "Runs on this computer only. Snapshots are not uploaded anywhere.";
const char* const kAiStatusReady       = "Camera ready";
const char* const kAiStatusChecking    = "Checking for camera…";
const char* const kAiStatusNoCamera    = "No camera detected — AI detection unavailable";
const char* const kAiStatusBedOnly     = "Camera ready — bed check only (failure model not installed)";
const char* const kAiStatusNeedBedRef  = "Camera ready — capture an empty-bed reference to enable the bed check";

const wxString ai_status_text(ai::DeviceBarStatus s)
{
    switch (s) {
    case ai::DeviceBarStatus::CheckingCamera:    return _L(kAiStatusChecking);
    case ai::DeviceBarStatus::NoCamera:          return _L(kAiStatusNoCamera);
    case ai::DeviceBarStatus::Ready:             return _L(kAiStatusReady);
    case ai::DeviceBarStatus::ReadyBedOnly:      return _L(kAiStatusBedOnly);
    case ai::DeviceBarStatus::ReadyNeedBedRef:   return _L(kAiStatusNeedBedRef);
    }
    return _L(kAiStatusChecking);
}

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

bool bed_ref_exists(const std::string& print_host)
{
    const std::string p = bed_ref_path(print_host);
    return !p.empty() && file_exists_with_min_size(p, 1);
}

// Bundled failure model: resources/ai/models/failure-yolo11n.onnx (design §2.7). The manifest
// hash verification happens when the model is actually loaded (phase 5+); the Device bar only
// needs to know whether the artifact is installed.
bool failure_model_installed()
{
    const boost::filesystem::path p = boost::filesystem::path(resources_dir()) / "ai" / "models" / "failure-yolo11n.onnx";
    return file_exists_with_min_size(p.string(), 1000000);
}

const DynamicPrintConfig* selected_physical_printer_config()
{
    PresetBundle* pb = wxGetApp().preset_bundle.get();
    if (pb == nullptr)
        return nullptr;
    return pb->physical_printers.get_selected_printer_config();
}

} // namespace

WebViewPanel::WebViewPanel(wxWindow *parent) : wxPanel(parent, wxID_ANY)
{
    wxBoxSizer *sizer = new wxBoxSizer(wxVERTICAL);
    this->Bind(wxEVT_COMBOBOX, &WebViewPanel::on_select_preset, this);

    m_webView = CreateWebView(this);  // Correct parent is `this`, not `parent`
    
    auto init_combo = [this](DevicePresetComboBox **combo, wxString label, Preset::Type preset_type, bool filament) {
        *combo = new DevicePresetComboBox(this, preset_type);
    };
    
    init_combo(&m_combo_printer, "Printer", Preset::TYPE_PRINTER, false);
    m_combo_printer->update();
    m_combo_printer->SetMaxSize(wxSize(600, 100));
    
    sizer->Add(m_combo_printer, 0, wxEXPAND | wxALL, 5);  // Add padding around the combo box

    // AI detection bar (design §1.1/§2.3): native row between the printer combo and the webview.
    {
        wxBoxSizer *ai_row = new wxBoxSizer(wxHORIZONTAL);
        m_ai_check = new wxCheckBox(this, wxID_ANY, _L(kAiBarCheckboxLabel));
        m_ai_check->SetToolTip(_L(kAiBarTooltip));
        m_ai_check->Disable();
        ai_row->Add(m_ai_check, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 10);

        m_ai_status = new wxStaticText(this, wxID_ANY, _L(kAiStatusChecking));
        m_ai_status->SetToolTip(_L(kAiBarTooltip));
        ai_row->Add(m_ai_status, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 10);

        m_ai_capture_btn = new wxButton(this, wxID_ANY, _L(kAiBarCaptureLabel));
        m_ai_capture_btn->Disable();
        ai_row->Add(m_ai_capture_btn, 0, wxALIGN_CENTER_VERTICAL);

        sizer->Add(ai_row, 0, wxEXPAND | wxLEFT | wxRIGHT, 5);

        m_ai_check->Bind(wxEVT_CHECKBOX, &WebViewPanel::on_ai_check, this);
        m_ai_capture_btn->Bind(wxEVT_BUTTON, &WebViewPanel::on_ai_capture, this);
        m_ai_alive = std::make_shared<char>(0);
        Bind(EVT_AI_PROBE_RESULT, &WebViewPanel::on_ai_probe_result, this);
        m_ai_probe_timer.SetOwner(this);
        Bind(wxEVT_TIMER, &WebViewPanel::on_ai_probe_timer, this);
    }

    sizer->Add(m_webView, 1, wxEXPAND | wxALL, 5);  // Add padding around the web view and make it expand to fill the remaining space
    this->Show();

    this->SetSizer(sizer);

    // Theme the AI-bar row right away (the plain wx controls otherwise keep OS default colours:
    // black-on-dark in dark mode, white-on-white in light mode over a dark Windows theme).
    sys_color_changed();

    // Camera probe results come back on the AiDetectionService worker thread; marshal them to the
    // UI thread with a queued event (wxQueueEvent is thread-safe).
    std::weak_ptr<char> alive_weak = m_ai_alive;
    wxGetApp().ai_detection_service().set_probe_callback(
        [this, alive_weak](const std::string& host_key, const ai::ProbeCache& verdict, uint64_t generation) {
            std::shared_ptr<char> alive = alive_weak.lock();
            if (!alive)
                return;
            auto *evt = new wxThreadEvent(EVT_AI_PROBE_RESULT);
            AiProbePayload payload;
            payload.host_key   = host_key;
            payload.verdict    = verdict;
            payload.generation = generation;
            evt->SetPayload(payload);
            wxQueueEvent(this, evt);
        });
}

WebViewPanel::~WebViewPanel()
{
    m_ai_probe_timer.Stop();
    m_ai_alive.reset();
    if (wxTheApp != nullptr)
        wxGetApp().ai_detection_service().set_probe_callback(nullptr);
}

// The AI bar is built from plain wx controls (checkbox / static text / button) that no dialog
// path ever themes, so they keep the OS default colours: black-on-dark under dark_color_mode=1
// and white-on-white when the app is light but Windows is in its dark theme. Apply the app
// palette the same way dialogs do (UpdateDlgDarkUI) — row background, checkbox label, status
// text and capture button all follow dark_color_mode. No-op off Windows.
void WebViewPanel::sys_color_changed()
{
    wxGetApp().UpdateDarkUI(this);
    if (m_ai_check != nullptr)
        wxGetApp().UpdateDarkUI(m_ai_check);
    if (m_ai_status != nullptr)
        wxGetApp().UpdateDarkUI(m_ai_status);
    if (m_ai_capture_btn != nullptr)
        wxGetApp().UpdateDarkUI(m_ai_capture_btn);
    Layout();
    Refresh();
}

wxWebView* WebViewPanel::CreateWebView(wxWindow* parent) {

    wxWebView *webview = WebView::CreateWebView(parent, "");

    webview->EnableContextMenu(true);
    webview->EnableAccessToDevTools(true);

    return webview;
}

void WebViewPanel::on_select_preset(wxCommandEvent &evt)
{
    DevicePresetComboBox *combo       = static_cast<DevicePresetComboBox *>(evt.GetEventObject());
    Preset::Type          preset_type = combo->get_type();

    // see https://github.com/prusa3d/PrusaSlicer/issues/3889
    // Under OSX: in case of use of a same names written in different case (like "ENDER" and "Ender"),
    // m_presets_choice->GetSelection() will return first item, because search in PopupListCtrl is case-insensitive.
    // So, use GetSelection() from event parameter
    int selection = evt.GetSelection();

    auto idx = combo->get_extruder_idx();

    std::string preset_name =
        wxGetApp().preset_bundle->get_preset_name_by_alias(preset_type,
                                                           Preset::remove_suffix_modified(combo->GetString(selection).ToUTF8().data()));

    if (preset_type == Preset::TYPE_FFF_FILAMENT) {
        wxGetApp().preset_bundle->set_filament_preset(idx, preset_name);
    }

    bool select_preset = !combo->selection_is_changed_according_to_physical_printers();
    // TODO: ?
    DynamicPrintConfig phys = wxGetApp().preset_bundle->physical_printers.get_selected_printer().config;
    
    this->m_webView->LoadURL("http://" + phys.opt_string("print_host"));
    combo->update();

    // Printer combo change re-probes the camera for the newly selected printer (design §2.4).
    this->request_ai_probe();
    
#ifdef __WXMSW__
    // From the Win 2004 preset combobox lose a focus after change the preset selection
    // and that is why the up/down arrow doesn't work properly
    // (see https://github.com/prusa3d/PrusaSlicer/issues/5531 ).
    // So, set the focus to the combobox explicitly
    combo->SetFocus();
#endif
}

void WebViewPanel::load_url(wxString &url)
{
    if (m_webView == nullptr)
        return;

    m_webView->LoadURL(url);

    if (url.IsEmpty()) {
        std::cout << "URL is empty";
    }
}

void WebViewPanel::on_device_tab_shown()
{
    const ai::AiDetectionSettings s = ai::AiDetectionSettings::load(*wxGetApp().app_config);
    m_ai_probe_timer.Start(std::max(5, s.camera_probe_interval_s) * 1000); // periodic re-probe while visible
    request_ai_probe();
}

void WebViewPanel::on_device_tab_hidden()
{
    m_ai_probe_timer.Stop();
}

void WebViewPanel::request_ai_probe()
{
    const DynamicPrintConfig *cfg = selected_physical_printer_config();
    if (cfg == nullptr) {
        refresh_ai_bar();
        return;
    }

    AiProbeRequest req = AiProbeRequest::from_config(*cfg);
    m_ai_checked_host = req.host_key;
    if (req.host_key.empty()) {
        // No print_host configured for this printer: there is nothing to probe.
        m_ai_verdict        = ai::ProbeCache{};
        m_ai_verdict.state  = ai::ProbeState::Unavailable;
        m_ai_verdict.checked_at = uint64_t(std::time(nullptr));
        m_ai_probe_inflight = false;
        refresh_ai_bar();
        return;
    }

    m_ai_probe_inflight = true;
    m_ai_request_generation = wxGetApp().ai_detection_service().request_probe(req);
    refresh_ai_bar();
}

void WebViewPanel::on_ai_probe_timer(wxTimerEvent &)
{
    if (!IsShownOnScreen())
        return;
    // Re-probe every camera_probe_interval_s; refresh_ai_bar applies the 300 s staleness rule.
    request_ai_probe();
}

void WebViewPanel::on_ai_probe_result(wxThreadEvent &evt)
{
    const AiProbePayload payload = evt.GetPayload<AiProbePayload>();
    if (payload.host_key != m_ai_checked_host)
        return; // verdict for a printer that is no longer selected
    if (payload.generation != 0 && payload.generation < m_ai_request_generation)
        return; // superseded by a newer request
    m_ai_verdict        = payload.verdict;
    m_ai_probe_inflight = false;
    refresh_ai_bar();
}

void WebViewPanel::refresh_ai_bar()
{
    if (m_ai_check == nullptr)
        return;

    const DynamicPrintConfig *cfg = selected_physical_printer_config();
    if (cfg == nullptr) {
        m_ai_check->SetValue(false);
        m_ai_check->Disable();
        m_ai_capture_btn->Disable();
        m_ai_status->SetLabel(_L(kAiStatusChecking));
        return;
    }

    const std::string host = (cfg->has("print_host")) ? cfg->opt_string("print_host") : std::string();
    const bool stored = (cfg->has("ai_detection_enabled")) ? cfg->opt_bool("ai_detection_enabled") : false;
    const ai::AiDetectionSettings s = ai::AiDetectionSettings::load(*wxGetApp().app_config);

    const uint64_t now = uint64_t(std::time(nullptr));
    ai::ProbeState probe = ai::ProbeState::Unknown;
    if (!host.empty() && host == m_ai_checked_host)
        probe = m_ai_verdict.effective_state(now);

    // Ready stays Ready while a periodic re-probe runs (no flicker); Unknown/Probing show as
    // "Checking for camera…" (design §2.4 rule 2).
    ai::ProbeState shown = probe;
    if (shown == ai::ProbeState::Unknown || (m_ai_probe_inflight && shown != ai::ProbeState::Ready))
        shown = ai::ProbeState::Probing;

    ai::DeviceGateInputs in;
    in.probe                   = shown;
    in.bed_ref_exists          = bed_ref_exists(host);
    in.failure_model_installed = failure_model_installed();
    in.bed_check               = s.bed_check;
    in.fail_detection          = s.fail_detection;
    in.stored_enabled          = stored;

    const ai::DeviceGateResult gate = ai::evaluate_device_gate(in);

    if (m_ai_check->GetValue() != gate.checkbox_checked)
        m_ai_check->SetValue(gate.checkbox_checked);
    m_ai_check->Enable(gate.checkbox_enabled);
    m_ai_status->SetLabel(ai_status_text(gate.status));
    m_ai_capture_btn->Enable(gate.capture_enabled);

    this->Layout();
}

void WebViewPanel::on_ai_check(wxCommandEvent &evt)
{
    PresetBundle *pb = wxGetApp().preset_bundle.get();
    if (pb == nullptr)
        return;
    DynamicPrintConfig *cfg = pb->physical_printers.get_selected_printer_config();
    if (cfg == nullptr || !cfg->has("ai_detection_enabled"))
        return;

    const bool checked = evt.IsChecked();
    cfg->option<ConfigOptionBool>("ai_detection_enabled")->value = checked;

    // Persist per printer in physical_printer/*.ini (design §2.2 A).
    PhysicalPrinterCollection &printers = pb->physical_printers;
    PhysicalPrinter &printer = printers.get_selected_printer();
    if (!printer.file.empty()) {
        printer.save();
    } else {
        PhysicalPrinter copy(printer);
        printers.save_printer(copy);
    }
    refresh_ai_bar();
}

void WebViewPanel::on_ai_capture(wxCommandEvent &)
{
    const DynamicPrintConfig *cfg = selected_physical_printer_config();
    if (cfg == nullptr)
        return;
    AiProbeRequest req = AiProbeRequest::from_config(*cfg);
    if (req.host_key.empty())
        return;

    const bool rotate_180 = cfg->has("ai_rotate_180") ? cfg->opt_bool("ai_rotate_180") : false;
    const std::string roi = cfg->has("ai_bed_roi") ? cfg->opt_string("ai_bed_roi") : std::string();

    AiDetectionCaptureDialog dlg(this, wxGetApp().ai_detection_service(), req, rotate_180, roi, bed_ref_path(req.host_key));
    dlg.ShowModal();

    // The reference may have just been created -> the bar status changes.
    refresh_ai_bar();
}

} // namespace GUI

} // namespace Slic3r
