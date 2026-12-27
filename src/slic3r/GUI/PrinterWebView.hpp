#ifndef slic3r_PrinterWebView_hpp_
#define slic3r_PrinterWebView_hpp_

#include <wx/wx.h>
#include <wx/timer.h>

#if __MSW__
#include <WebView2.h>
#endif

#include <wx/webview.h>
#include <wx/msw/webview_edge.h>
#include <wx/msw/webview_ie.h>
#include <memory>
#include "slic3r/GUI/PresetComboBoxes.hpp"
#include "libslic3r/AiDetection/CameraProbe.hpp"

namespace Slic3r { namespace GUI {

// Queued from the AiDetectionService worker thread when a camera probe verdict arrives.
wxDECLARE_EVENT(EVT_AI_PROBE_RESULT, wxThreadEvent);

struct AiProbePayload {
    std::string            host_key;
    Slic3r::ai::ProbeCache verdict;
    uint64_t               generation = 0;
};

class WebViewPanel : public wxPanel
{
public:
    WebViewPanel(wxWindow *parent);
    ~WebViewPanel();

    wxWebView *m_webView;
    DevicePresetComboBox* m_combo_printer;
    void on_select_preset(wxCommandEvent &);

    void       load_url(wxString &url);

    // AI detection device bar (design §2.3/§2.4). Driven by MainFrame's Device-tab switch and
    // by the printer combo change; re-probes on camera_probe_interval_s while the tab is visible.
    void on_device_tab_shown();
    void on_device_tab_hidden();

    // Re-applies the app's dark/light palette to the native AI-bar row (checkbox, status text,
    // capture button, row background). Called once from the constructor and on every colour
    // change (MainFrame::on_sys_color_changed).
    void sys_color_changed();

private:
    wxWebView *CreateWebView(wxWindow *parent);

    void refresh_ai_bar();
    void request_ai_probe();
    void on_ai_check(wxCommandEvent &evt);
    void on_ai_capture(wxCommandEvent &evt);
    void on_ai_probe_result(wxThreadEvent &evt);
    void on_ai_probe_timer(wxTimerEvent &evt);

    wxCheckBox   *m_ai_check       = nullptr;
    wxButton     *m_ai_capture_btn = nullptr;
    wxStaticText *m_ai_status      = nullptr;
    wxTimer       m_ai_probe_timer;
    Slic3r::ai::ProbeCache m_ai_verdict;
    std::string   m_ai_checked_host;         // print_host the stored verdict belongs to
    uint64_t      m_ai_request_generation = 0;
    bool          m_ai_probe_inflight     = false;
    std::shared_ptr<char> m_ai_alive;        // alive token shared with the worker callback
};

}
}     // namespace Slic3r::GUI
#endif // slic3r_PrinterWebView_hpp
