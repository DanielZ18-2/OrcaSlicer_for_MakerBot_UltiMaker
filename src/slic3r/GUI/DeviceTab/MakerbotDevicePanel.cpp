#include "MakerbotDevicePanel.hpp"
#include <wx/spinctrl.h>
#include <cmath>
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/AppConfig.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include <cstdio>
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/format.hpp"
#include "slic3r/Utils/PrintHost.hpp"
#include "slic3r/Utils/MakerbotLink.hpp"
#include "slic3r/GUI/Jobs/Job.hpp"
#include "slic3r/GUI/Jobs/Worker.hpp"
#include "slic3r/GUI/Jobs/PlaterWorker.hpp"
#include "slic3r/GUI/Jobs/BoostThreadWorker.hpp"
#include <map>
#include "libslic3r/PresetBundle.hpp"

#include <wx/msgdlg.h>
#include <wx/textdlg.h>
#include <functional>
#include <wx/graphics.h>
#include <wx/dcbuffer.h>
#include <wx/choicdlg.h>
#include <wx/numdlg.h>
#include <wx/filedlg.h>
#include <wx/utils.h>          // wxLaunchDefaultBrowser (Available-Firmware-Button)
#include <wx/log.h>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <fstream>
#include <cstdlib>

namespace Slic3r {
namespace GUI {

namespace {

// Number of configured extruders (nozzle-diameter array length) - used to
// distinguish single-/dual-extruder within the same product line, e.g. to
// tell "Replicator Single" from "Replicator Dual" /
// "Replicator 2X" on legacy printers without needing a dedicated category
// for it.
int extruder_count(const DynamicPrintConfig& config)
{
    if (const auto* opt = config.option<ConfigOptionFloats>("nozzle_diameter"))
        return std::max<int>(1, static_cast<int>(opt->values.size()));
    return 1;
}

// YUYV(YUV422) -> wxImage (RGB), then rotated 90 degrees counter-clockwise.
static wxImage yuyv_to_wximage_rot90ccw(const std::string& yuyv, int w, int h)
{
    auto clamp=[](int x){ return x<0?0:(x>255?255:x); };
    wxImage img(w, h);
    unsigned char* rgb = img.GetData();
    const unsigned char* d = reinterpret_cast<const unsigned char*>(yuyv.data());
    const size_t need = (size_t)w*h*2;
    if (yuyv.size() < need) return wxImage(); // invalid
    for (int i = 0; i < w*h; i += 2) {
        size_t b = (size_t)i*2;
        int Y0=d[b], U=d[b+1], Y1=d[b+2], V=d[b+3];
        for (int j=0;j<2;++j) {
            int Y = (j==0)?Y0:Y1;
            int C=Y-16, D=U-128, E=V-128;
            int R=clamp((298*C+409*E+128)>>8);
            int G=clamp((298*C-100*D-208*E+128)>>8);
            int B=clamp((298*C+516*D+128)>>8);
            int idx=(i+j)*3;
            rgb[idx]=R; rgb[idx+1]=G; rgb[idx+2]=B;
        }
    }
    // 90 degrees left (counter-clockwise): the sensor is mounted rotated.
    return img.Rotate90(false);
}

// Progress ring (doughnut): grey background ring + coloured arc from
// 12 o'clock clockwise + percent text centered. Value -1 = no print (empty).
class ProgressDonut : public wxPanel {
public:
    ProgressDonut(wxWindow* parent, const wxSize& size)
        : wxPanel(parent, wxID_ANY, wxDefaultPosition, size) {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        Bind(wxEVT_PAINT, &ProgressDonut::on_paint, this);
    }
    void set_progress(int p) {
        int np = (p < 0) ? -1 : (p > 100 ? 100 : p);
        if (np != m_progress) { m_progress = np; Refresh(); }
    }
private:
    int m_progress = -1;
    void on_paint(wxPaintEvent&) {
        wxAutoBufferedPaintDC dc(this);
        dc.SetBackground(wxBrush(GetBackgroundColour()));
        dc.Clear();
        wxGraphicsContext* gc = wxGraphicsContext::Create(dc);
        if (!gc) return;
        const wxSize sz = GetClientSize();
        const double W = sz.GetWidth(), H = sz.GetHeight();
        const double thickness = std::max(6.0, std::min(W, H) * 0.14);
        const double r = (std::min(W, H) - thickness) / 2.0 - 2.0;
        const double cx = W / 2.0, cy = H / 2.0;
        const double start = -M_PI / 2.0; // 12 o'clock

        // Background ring (grey)
        gc->SetPen(wxPen(wxColour(80, 80, 80), thickness));
        wxGraphicsPath bg = gc->CreatePath();
        bg.AddArc(cx, cy, r, start, start + 2 * M_PI, true);
        gc->StrokePath(bg);

        // Progress arc (accent colour) - only when progress >= 0
        if (m_progress >= 0 && m_progress <= 100) {
            const double frac = m_progress / 100.0;
            gc->SetPen(wxPen(wxColour(0, 179, 134), thickness)); // #00b386
            wxGraphicsPath fg = gc->CreatePath();
            fg.AddArc(cx, cy, r, start, start + 2 * M_PI * frac, true);
            gc->StrokePath(fg);
        }

        // Percent text centered
        wxString txt = (m_progress >= 0) ? wxString::Format("%d%%", m_progress)
                                         : wxString::FromUTF8("\xe2\x80\x93"); // en dash
        wxFont font = GetFont();
        font.SetPointSize(std::max(10, (int)(std::min(W, H) * 0.18)));
        font.SetWeight(wxFONTWEIGHT_BOLD);
        gc->SetFont(font, GetForegroundColour().IsOk() ? GetForegroundColour() : *wxWHITE);
        double tw = 0, th = 0;
        gc->GetTextExtent(txt, &tw, &th);
        gc->DrawText(txt, cx - tw / 2.0, cy - th / 2.0);

        delete gc;
    }
};

} // namespace

// -----------------------------------------------------------------------------------------
// Constructor: Initialize the main UI container and placeholder variables
// -----------------------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// KaitenTelemetryJob - step 1 of the GUI-freeze fix.
// process() runs on the worker thread and NEVER touches a wx widget -
// it only collects data into members. finalize() runs on the GUI thread (job
// contract) and applies the results via set_*/apply_* methods.
// m_active_config is read ONLY on the GUI thread (when creating the
// job in on_telemetry_tick) - process() receives a ready-made PrintHost,
// it never touches the config itself.
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Smart-extruder type names, extracted from tool_mappings.py (firmware Z18
// 2.6.3.736) and verified live against the real printer (2026-06-27,
// kaiten_machine_config_probe.py). toolheads.extruder[].tool_id from the
// normal telemetry indexes DIRECTLY into this - no second RPC stage
// needed (get_machine_config on this firmware only returns
// the same telemetry structure again, no dedicated mapping table).
// ---------------------------------------------------------------------------
static const std::map<int, std::string>& smart_extruder_names()
{
    static const std::map<int, std::string> table = {
        {1,   "Smart Extruder 11.0"},
        {2,   "Smart Extruder 11.1"},
        {3,   "Smart Extruder 11.2"},
        {4,   "Smart Extruder 11.3"},
        {5,   "Smart Extruder 12.0"},
        {6,   "Smart Extruder 12.5"},
        {7,   "Smart Extruder 12.1"},
        {8,   "Smart Extruder+"},
        {9,   "Smart Extruder 12.2"},
        {10,  "Smart Extruder 12.2.1"},
        {11,  "Smart Extruder 12.3"},
        {12,  "Smart Extruder 12.4"},
        {13,  "Smart Extruder 12.6"},
        {14,  "Tough Smart Extruder+"},
        {15,  "Smart Extruder+"},
        {16,  "Tough Smart Extruder+"},
        {17,  "Smart Extruder+"},
        {18,  "Tough Smart Extruder+"},
        {19,  "Smart Extruder+"},
        {20,  "Tough Smart Extruder+"},
        {21,  "Smart Extruder+"},
        {22,  "Tough Smart Extruder+"},
        {99,  "Experimental Extruder"}, // see warning at the top of the patch header
        {100, "Shiny Octo Parakeet"},
    };
    return table;
}

// tool_id -> value for the sidebar smart-extruder dropdown (see
// smart_extruder_sidebar_items_for_config() in Plater.cpp). Birdwing knows
// only these three values; anything else (e.g. older mk12 variants) returns
// "" - deliberately NO change instead of a wrong fallback.
static std::string birdwing_smart_extruder_config_value(int tool_id)
{
    switch (tool_id) {
        case 99: return "mk13_experimental";
        case 14: case 16: case 18: case 20: case 22: return "mk13_impla";
        case 8:  case 15: case 17: case 19: case 21:  return "mk13";
        default: return "";
    }
}

// Reads an integer option (e.g. filament temperature) from the full,
// merged config (printer+print+filament) - 0 if not set
// or the key does not exist (no heating instead of guessing).
static int filament_int_option_or_zero(const char* key, size_t index = 0)
{
    PresetBundle* bundle = wxGetApp().preset_bundle;
    if (!bundle) return 0;
    const DynamicPrintConfig& cfg = bundle->full_config();
    if (const auto* opt = cfg.option<ConfigOptionInts>(key)) {
        if (!opt->values.empty())
            return opt->values[index < opt->values.size() ? index : 0];
    }
    return 0;
}

class KaitenTelemetryJob : public Job {
public:
    KaitenTelemetryJob(MakerbotDevicePanel* panel,
                        std::unique_ptr<PrintHost> host,
                        std::shared_ptr<KaitenSession> session,
                        bool capability_already_checked,
                        bool dual = false,
                        bool reread_z_offset = false)
        : m_panel(panel), m_host(std::move(host)), m_session(std::move(session)),
          m_capability_checked_in(capability_already_checked), m_dual(dual),
          m_generation(panel ? panel->m_ui_generation : 0),
          m_reread_z_offset(reread_z_offset)
    {}

    void process(Ctl& /*ctl*/) override {
        auto* mb = dynamic_cast<MakerbotLink*>(m_host.get());
        if (!mb) { m_error = "Active printer is not a MakerbotLink host."; return; }

        if (!m_session || !m_session->is_open()) {
            std::string err;
            m_session = mb->open_kaiten_session(err);
            if (!m_session) { m_error = err; return; }
            m_capability_checked_in = false; // new session - capability check needed again
        }

        if (!m_capability_checked_in && m_dual) {
            nlohmann::json cs_resp; std::string cs_err;
            if (m_session->call("get_cloud_services_info", nlohmann::json::object(), cs_resp, cs_err))
                kaiten::read_cloud_settings(kaiten::result_of(cs_resp), m_settings);
            m_capability_checked_in  = true;
            m_capability_checked_out = true;
        }
        if (!m_capability_checked_in) {
            nlohmann::json zr_resp; std::string zr_err;
            if (m_session->call("get_available_z_offset_adjustment",
                                nlohmann::json::object(), zr_resp, zr_err)) {
                try { m_z_offset_max = zr_resp.at("result").get<double>(); }
                catch (...) { /* Default behalten */ }
            }
            read_z_offset_value();
            // The cloud settings change only from a client: read once per session.
            nlohmann::json cs_resp; std::string cs_err;
            if (m_session->call("get_cloud_services_info", nlohmann::json::object(), cs_resp, cs_err))
                kaiten::read_cloud_settings(cs_resp.contains("result") ? cs_resp["result"] : cs_resp, m_settings);
            m_capability_checked_in = true;  // fix: capability only once per session
            m_capability_checked_out = true;
        }

        // The panel asks again while the value is unknown and the printer idle.
        if (m_reread_z_offset && !m_dual && !m_z_offset_attempted)
            read_z_offset_value();

        nlohmann::json resp; std::string error;
        if (!m_session->call("get_system_information", nlohmann::json::object(), resp, error, 5)) {
            m_error = error; return;
        }

        try {
            const nlohmann::json* infop = nullptr;
            if (resp.contains("params") && resp["params"].is_object()
                && resp["params"].contains("info") && resp["params"]["info"].is_object())
                infop = &resp["params"]["info"];
            else if (resp.contains("result") && resp["result"].is_object())
                infop = &resp["result"];
            else
                throw std::runtime_error("no params.info or result in response");
            const auto& result = *infop;
            m_process = kaiten::parse_process(result);
            kaiten::read_settings(result, m_settings);
            if (m_dual) {
                // Method: a line per extruder, model and support.
                const std::vector<kaiten::Extruder> ex = kaiten::parse_extruders(result);
                const wxString names[2] = {_L("Extruder 1 (Model)"), _L("Extruder 2 (Support)")};
                for (size_t i = 0; i < 2; ++i) {
                    if (i >= ex.size()) {
                        m_extruder_lines[i] = names[i] + ": -";
                        continue;
                    }
                    const auto& tools = smart_extruder_names();
                    const auto  it    = tools.find(ex[i].tool_id);
                    wxString tool = it != tools.end() ? wxString::FromUTF8(it->second) :
                                    wxString::Format("Tool %d", ex[i].tool_id);
                    wxString line = names[i] + ": " + tool + wxString::Format(", %d \u00b0C, ", ex[i].current) +
                                    (ex[i].filament ? _L("Filament loaded") : _L("no filament"));
                    if (ex[i].preheating)
                        line += wxString::Format(_L(", heating to %d \u00b0C"), ex[i].target);
                    m_extruder_lines[i] = line;
                }
                if (!ex.empty())
                    m_temp_ext = ex[0].current;
            }

            // Firmware version: kaiten returns an OBJECT {major,minor,bugfix,build}
            // (server.py::get_server_info). The string "2.6.3.736" exists only in the
            // mDNS record. Handle both forms defensively.
            if (result.contains("firmware_version")) {
                const auto& fv = result["firmware_version"];
                if (fv.is_object()) {
                    char buf[64];
                    std::snprintf(buf, sizeof(buf), "%d.%d.%d.%d",
                                  fv.value("major", 0), fv.value("minor", 0),
                                  fv.value("bugfix", 0), fv.value("build", 0));
                    m_firmware_version = buf;
                } else if (fv.is_string()) {
                    m_firmware_version = fv.get<std::string>();
                }
            }

            m_status = "Connected";
            if (result.contains("current_process") && result["current_process"].is_object()) {
                const auto& proc = result["current_process"];
                if (proc.contains("step") && proc["step"].is_string())
                    m_status = proc["step"].get<std::string>();
                // 6a: proc["progress"] in heating steps (initial_heating/final_heating) is
                // the HEATING percent (printprocess.py:951,1044-1051), NOT the
                // print progress. m_status already holds the step string here (set
                // above). Fill only in the real print step, otherwise -1 -> donut shows "-".
                if (m_status == "printing" && proc.contains("progress") && proc["progress"].is_number())
                    m_progress = proc["progress"].get<int>();
                else
                    m_progress = -1;
                if (proc.contains("elapsed_time") && proc["elapsed_time"].is_number())
                    m_elapsed_s = proc["elapsed_time"].get<int>();
                int total_s = -1;
                if (proc.contains("time_estimation") && proc["time_estimation"].is_number())
                    total_s = (int)proc["time_estimation"].get<double>();
                else if (proc.contains("duration_s") && proc["duration_s"].is_number())
                    total_s = (int)proc["duration_s"].get<double>();
                if (total_s >= 0 && m_elapsed_s >= 0)
                    m_remaining_s = (total_s > m_elapsed_s) ? (total_s - m_elapsed_s) : 0;
            } else {
                m_status = "Idle";
            }

            if (result.contains("toolheads") && result["toolheads"].is_object()) {
                const auto& th = result["toolheads"];
                if (th.contains("extruder") && th["extruder"].is_array() && !th["extruder"].empty()) {
                    const auto& ex = th["extruder"][0];
                    if (ex.contains("current_temperature"))
                        m_temp_ext = ex["current_temperature"].get<int>();

                    bool fil = ex.value("filament_presence", false);
                    bool preheating = ex.value("preheating", false);
                    int tool_id = ex.value("tool_id", -1);
                    int tgt = ex.value("target_temperature", 0);

                    const auto& names = smart_extruder_names();
                    auto it = names.find(tool_id);
                    if (it != names.end())
                        m_extruder_type_text = it->second; // echter Firmware-Name (tool_mappings.py)
                    else {
                        m_extruder_type_text = _L("Unknown");
                        if (tool_id >= 0)
                            m_extruder_type_text += wxString::Format(" (Tool %d)", tool_id);
                    }

                    wxString st = fil ? _L("Filament loaded") : _L("no filament");
                    if (preheating)
                        st += wxString::Format(_L(", heating to %d \u00b0C"), tgt);
                    m_extruder_status_text = st;
                    m_has_extruder_label = true;
                    m_tool_id = tool_id;
                }
                if (th.contains("chamber") && th["chamber"].is_array() && !th["chamber"].empty()
                    && th["chamber"][0].contains("current_temperature"))
                    m_temp_chamber = th["chamber"][0]["current_temperature"].get<int>();
            }
            m_ok = true;
        } catch (const std::exception& e) {
            m_error = std::string("parse error (") + e.what() + ")";
        }
    }

    void finalize(bool canceled, std::exception_ptr& eptr) override {
        eptr = nullptr; // errors go through m_error, not through exceptions
        if (canceled || !m_panel) return;

        // The panel rebuilt its UI for a different printer while this job
        // was running. Every widget written to below has been destroyed by
        // now, so drop the result instead of reaching into freed memory.
        if (m_generation != m_panel->m_ui_generation) {
            BOOST_LOG_TRIVIAL(info) << "KaitenTelemetryJob: result dropped, "
                                       "the UI was rebuilt while the job ran.";
            return;
        }

        // Write the session back, even on error below - otherwise
        // a freshly opened session is lost on the next tick and we
        // reconnect on every tick.
        m_panel->set_kaiten_session(m_session);
        if (m_capability_checked_out) {
            m_panel->apply_capability_check();
            if (!m_dual) {
                m_panel->apply_z_offset_range(m_z_offset_max);
                m_panel->apply_z_offset_value(m_z_offset_value, m_z_offset_read);
            }
        } else if (m_z_offset_attempted && !m_dual) {
            m_panel->apply_z_offset_value(m_z_offset_value, m_z_offset_read);
        }

        if (!m_firmware_version.empty())
            m_panel->apply_firmware_version(m_firmware_version);

        if (!m_ok) {
            m_panel->set_telemetry_error(m_error);
            return;
        }

        if (m_dual)
            m_panel->set_extruder_lines(m_extruder_lines[0], m_extruder_lines[1]);
        else if (m_has_extruder_label) {
            m_panel->set_extruder_info(m_extruder_type_text, m_extruder_status_text);
            m_panel->m_current_toolhead_id = m_tool_id;
            // Prepare-tab preselection: preselect only, locks nothing. Writes
            // only on an actual change (see
            // Sidebar::set_detected_smart_extruder_type()).
            const std::string se_value = birdwing_smart_extruder_config_value(m_tool_id);
            if (!se_value.empty()) {
                if (Plater* plater = wxGetApp().plater())
                    plater->sidebar().set_detected_smart_extruder_type(0, se_value);
            }
        }
        m_panel->set_z_offset_controls_enabled(m_status == "Idle");
        m_panel->apply_process_state(m_process);
        m_panel->apply_settings(m_settings);
        m_panel->update_telemetry_ui(m_status, m_temp_ext, m_temp_chamber, m_progress, m_elapsed_s, m_remaining_s);
    }

private:
    MakerbotDevicePanel*            m_panel;
    std::unique_ptr<PrintHost>      m_host;
    std::shared_ptr<KaitenSession>  m_session;
    bool m_capability_checked_in;
    bool m_dual = false; // Method: two extruders, no Z offset (confirmed for Birdwing only)
    wxString m_extruder_lines[2];
    uint64_t m_generation           = 0;
    bool m_capability_checked_out   = false;
    double m_z_offset_max           = 2.0;
    double m_z_offset_value         = 0.0;
    bool m_z_offset_read            = false; // get_z_adjusted_offset answered with a number
    bool m_z_offset_attempted       = false; // this job asked for it
    bool m_reread_z_offset          = false; // the panel wants it again (value unknown, printer idle)

    // get_z_adjusted_offset. Until it answers with a number the panel keeps
    // the Z offset controls locked, so a 0.00 that is no printer value is
    // never offered. E6's scripts look for "reading the Z offset failed".
    // On the printer a larger value brings the nozzle closer to the plate.
    void read_z_offset_value() {
        m_z_offset_attempted = true;
        nlohmann::json zc_resp; std::string zc_err;
        m_z_offset_read = false;
        if (m_session->call("get_z_adjusted_offset", nlohmann::json::object(), zc_resp, zc_err)) {
            try { m_z_offset_value = zc_resp.at("result").get<double>(); m_z_offset_read = true; }
            catch (...) { zc_err = "the answer carries no number"; }
        }
        if (m_z_offset_read)
            BOOST_LOG_TRIVIAL(info) << "KaitenTelemetryJob: the printer reports a Z offset of "
                                    << m_z_offset_value << " mm";
        else
            BOOST_LOG_TRIVIAL(warning) << "KaitenTelemetryJob: reading the Z offset failed ("
                                       << zc_err << "), the controls stay locked until the printer"
                                          " reports its value";
    }
    bool m_ok                       = false;
    std::string m_error;
    std::string m_firmware_version;
    std::string m_status            = "Connected";
    kaiten::ProcessState m_process;
    kaiten::Settings     m_settings;
    int  m_temp_ext                 = -1;
    int  m_temp_chamber             = -1;
    int  m_progress                 = -1;
    int  m_elapsed_s                = -1;
    int  m_remaining_s              = -1;
    bool m_has_extruder_label       = false;
    wxString m_extruder_type_text;
    wxString m_extruder_status_text;
    int  m_tool_id                  = -1;
};

// ---------------------------------------------------------------------------
// KaitenCameraJob - step 2 of the GUI-freeze fix.
// Runs on the same m_kaiten_worker as KaitenTelemetryJob - the same
// sequential job queue closes the session-open race between the
// camera and telemetry path architecturally (see comment above).
// process() (worker thread) only builds the wxImage (pure pixel arithmetic,
// no native window involved) - the assignment to the wxStaticBitmap
// happens only in finalize() (GUI thread) via apply_camera_frame().
// ---------------------------------------------------------------------------
class KaitenCameraJob : public Job {
public:
    KaitenCameraJob(MakerbotDevicePanel* panel,
                     std::unique_ptr<PrintHost> host,
                     std::shared_ptr<KaitenSession> session)
        : m_panel(panel), m_generation(panel ? panel->m_ui_generation : 0), m_host(std::move(host)), m_session(std::move(session))
    {}

    void process(Ctl& /*ctl*/) override {
        auto* mb = dynamic_cast<MakerbotLink*>(m_host.get());
        if (!mb) return;

        // Breath-1b: the camera opens NO session of its own (passenger). Otherwise
        // a second authenticate -> printer resets -> reconnect storm.
        // If no session is open this frame is skipped; the
        // telemetry opens/holds the single session.
        if (!m_session || !m_session->is_open())
            return;

        int cw = 0, ch = 0; std::string yuyv, cam_err;
        if (mb->get_camera_frame(*m_session, cw, ch, yuyv, cam_err)) {
            m_image = yuyv_to_wximage_rot90ccw(yuyv, cw, ch);
        }
    }

    void finalize(bool canceled, std::exception_ptr& eptr) override {
        eptr = nullptr;
        if (canceled || !m_panel) return;
        // A job of the printer shown before the last UI rebuild: its session
        // belongs to that printer and must not come back to this panel.
        if (m_generation != m_panel->m_ui_generation) return;
        m_panel->set_kaiten_session(m_session);
        if (m_image.IsOk())
            m_panel->apply_camera_frame(m_image);
    }

private:
    MakerbotDevicePanel*           m_panel;
    uint64_t                       m_generation = 0; // UI generation at the start
    std::unique_ptr<PrintHost>     m_host;
    std::shared_ptr<KaitenSession> m_session;
    wxImage m_image;
};

// ---------------------------------------------------------------------------
// KaitenActionJob - step 3 of the kaiten-session race fix.
// Runs on the SAME m_kaiten_worker as telemetry/camera - closes
// the log-confirmed race (corrupt JSON, torn camera frames)
// architecturally, since all three job types share the same sequential queue.
// process() only makes the RPC call, finalize() (GUI thread) shows the
// success/error dialog - no wx widget access from process().
// ---------------------------------------------------------------------------
class KaitenActionJob : public Job {
public:
    KaitenActionJob(MakerbotDevicePanel* panel,
                     std::unique_ptr<PrintHost> host,
                     std::shared_ptr<KaitenSession> session,
                     std::string method,
                     nlohmann::json params,
                     int timeout_s,
                     wxString success_message,
                     std::function<void(const nlohmann::json&)> on_result = nullptr)
        : KaitenActionJob(panel, std::move(host), std::move(session),
                          std::vector<kaiten::Request>(1, kaiten::Request{std::move(method), std::move(params)}),
                          timeout_s, std::move(success_message), std::move(on_result))
    {}

    // Several calls in order over one session; the first that fails ends
    // the job. clear_plate_after answers the build plate question of the
    // print process that follows (print again, confirmed in Orca before).
    KaitenActionJob(MakerbotDevicePanel* panel,
                     std::unique_ptr<PrintHost> host,
                     std::shared_ptr<KaitenSession> session,
                     std::vector<kaiten::Request> requests,
                     int timeout_s,
                     wxString success_message,
                     std::function<void(const nlohmann::json&)> on_result = nullptr,
                     bool clear_plate_after = false)
        : m_panel(panel), m_generation(panel ? panel->m_ui_generation : 0), m_host(std::move(host)), m_session(std::move(session)),
          m_requests(std::move(requests)), m_timeout_s(timeout_s),
          m_success_message(std::move(success_message)),
          m_on_result(std::move(on_result)), m_clear_plate_after(clear_plate_after)
    {}

    // A rebuild of the device tab or Orca closing empties the queue
    // (BoostThreadWorker::cancel_all): a job dropped before it ran says so.
    ~KaitenActionJob() override
    {
        if (!m_ran)
            BOOST_LOG_TRIVIAL(info) << "MakerbotDevicePanel: " << label()
                                    << " dropped before it ran (device tab rebuilt or closed)";
    }

    // Reads: every answer goes to on_results, a call that fails leaves null.
    void set_on_results(std::function<void(const std::vector<nlohmann::json>&)> on_results)
    {
        m_on_results        = std::move(on_results);
        m_tolerate_failures = true;
    }

    // Called on the GUI thread when a call failed, before the error dialog.
    void set_on_error(std::function<void(const std::string&)> on_error) { m_on_error = std::move(on_error); }

    // The button behind the job: one log line when it is done or failed.
    void set_action(std::string action) { m_action = std::move(action); }

    // The calls come from the process the printer reports right before they
    // go out, not from the state the button was enabled for. Nothing to call
    // ends the job as done (empty_is_done) or as failed.
    void set_plan(std::function<std::vector<kaiten::Request>(const kaiten::ProcessState&)> plan, bool empty_is_done)
    {
        m_plan          = std::move(plan);
        m_empty_is_done = empty_is_done;
    }

    void process(Ctl& /*ctl*/) override {
        m_ran = true;
        auto* mb = dynamic_cast<MakerbotLink*>(m_host.get());
        if (!mb) { m_error = "Active printer is not a MakerbotLink host."; return; }

        if (!m_session || !m_session->is_open()) {
            std::string err;
            m_session = mb->open_kaiten_session(err);
            if (!m_session) { m_error = err; return; }
        }

        if (m_plan) {
            nlohmann::json info;
            m_method = "get_system_information";
            if (!m_session->call(m_method, nlohmann::json::object(), info, m_error, m_timeout_s))
                return;
            const kaiten::ProcessState state = kaiten::parse_process(kaiten::result_of(info));
            m_requests = m_plan(state);
            if (m_requests.empty()) {
                const std::string now = state.active ? "step '" + state.step + "'" : std::string("no process");
                m_ok = m_empty_is_done;
                if (m_ok)
                    m_calls.push_back("nothing left to do (" + now + ")");
                else {
                    m_not_offered = true;
                    m_error       = "the printer does not offer this now (" + now + ")";
                }
                return;
            }
        }

        for (const kaiten::Request& request : m_requests) {
            m_method = request.method;
            const nlohmann::json::const_iterator sub = request.params.is_object() ? request.params.find("method")
                                                                                     : request.params.end();
            m_calls.push_back(sub != request.params.end() && sub->is_string() ? m_method + " " + sub->get<std::string>()
                                                                               : m_method);
            m_ok     = m_session->call(request.method, request.params, m_response, m_error, m_timeout_s);
            m_responses.push_back(m_ok ? kaiten::result_of(m_response) : nlohmann::json());
            if (!m_ok && !m_tolerate_failures)
                return;
            if (!m_ok)
                BOOST_LOG_TRIVIAL(info) << "MakerbotDevicePanel: read '" << request.method << "' failed: " << m_error;
        }
        if (m_tolerate_failures)
            m_ok = true;
        if (m_ok && m_clear_plate_after)
            m_calls.push_back(mb->clear_build_plate(*m_session) ? "build plate cleared" : "build plate not cleared");
    }

    void finalize(bool canceled, std::exception_ptr& eptr) override {
        eptr = nullptr;
        if (canceled) {
            // No dialog then, the panel may be on its way out; the log says
            // how far the job came.
            BOOST_LOG_TRIVIAL(info) << "MakerbotDevicePanel: " << label() << " cancelled (device tab rebuilt or closed)"
                                    << (m_ok ? ", the printer had answered OK" : "");
            return;
        }
        if (!m_panel) return;
        // A job of the printer shown before the last UI rebuild: its session
        // belongs to that printer and must not come back to this panel.
        if (m_generation != m_panel->m_ui_generation) return;
        m_panel->set_kaiten_session(m_session);

        if (m_action.empty()) {
            BOOST_LOG_TRIVIAL(info) << "MakerbotDevicePanel: action '" << m_method
                << "' -> " << (m_ok ? "OK" : "FAILED: " + m_error);
        } else {
            // A button: the calls it made, or where it failed and why.
            std::string calls;
            for (const std::string& call : m_calls)
                calls += (calls.empty() ? "" : ", ") + call;
            if (m_ok)
                BOOST_LOG_TRIVIAL(info) << "MakerbotDevicePanel: button '" << m_action << "' -> OK: " << calls;
            else
                BOOST_LOG_TRIVIAL(info) << "MakerbotDevicePanel: button '" << m_action << "' -> FAILED"
                                        << (m_calls.empty() ? std::string() : " at " + m_calls.back()) << ": " << m_error;
        }

        if (m_ok) {
            if (m_on_results)
                m_on_results(m_responses);
            else if (m_on_result)
                m_on_result(m_response);
            else if (!m_success_message.empty())
                wxMessageDialog(m_panel, m_success_message, _L("Print"), wxOK | wxICON_INFORMATION).ShowModal();
        } else {
            if (m_on_error)
                m_on_error(m_error);
            // Nothing offered: the log keeps the reason with the step, the
            // user reads that nothing was sent.
            wxMessageDialog(m_panel,
                            m_not_offered ? _L("The printer no longer offers this step. Nothing was sent.") :
                                            wxString::Format(_L("Command failed: %s"), m_error.c_str()),
                            _L("Error"), wxOK | wxICON_ERROR).ShowModal();
        }
    }

private:
    // The button or the first call, for the log.
    std::string label() const
    {
        if (!m_action.empty())
            return "button '" + m_action + "'";
        return "action '" + (m_requests.empty() ? m_method : m_requests.front().method) + "'";
    }

    MakerbotDevicePanel*           m_panel;
    uint64_t                       m_generation = 0; // UI generation at the start
    std::unique_ptr<PrintHost>     m_host;
    std::shared_ptr<KaitenSession> m_session;
    std::atomic<bool>              m_ran{false}; // process() started
    std::vector<kaiten::Request> m_requests;
    std::vector<nlohmann::json> m_responses; // the result of each call, null where one failed
    std::function<void(const std::vector<nlohmann::json>&)> m_on_results;
    bool m_tolerate_failures = false;
    std::string m_method; // the call that ran last, for the log
    std::string m_action; // the button, if a button started the job
    std::vector<std::string> m_calls; // the calls made, for the log of a button
    std::function<std::vector<kaiten::Request>(const kaiten::ProcessState&)> m_plan;
    bool m_empty_is_done = false;
    bool m_not_offered = false; // the plan found nothing the printer offers: nothing was sent
    int m_timeout_s;
    wxString m_success_message;
    std::function<void(const nlohmann::json&)> m_on_result;
    std::function<void(const std::string&)> m_on_error;
    bool m_clear_plate_after = false;
    bool m_ok = false;
    std::string m_error;
    nlohmann::json m_response;
};

// Copies the printer logs into a file, as MakerBot Print 4.10.1 does
// (actions/copyBotLogs.js): zip_logs, wait until the ZipLogsProcess is
// gone, then fetch bot_logs.zip over the session. Zipping keeps the
// printer busy; MakerBot Print ignores its timeouts meanwhile.
class KaitenLogsJob : public Job {
public:
    KaitenLogsJob(MakerbotDevicePanel* panel, std::unique_ptr<PrintHost> host,
                  std::shared_ptr<KaitenSession> session, std::string target)
        : m_panel(panel), m_generation(panel ? panel->m_ui_generation : 0), m_host(std::move(host)), m_session(std::move(session)), m_target(std::move(target))
    {}

    ~KaitenLogsJob() override
    {
        if (!m_ran)
            BOOST_LOG_TRIVIAL(info) << "MakerbotDevicePanel: copying the printer logs dropped before it ran (device tab "
                                       "rebuilt or closed)";
    }

    void process(Ctl& ctl) override {
        m_ran = true;
        auto* mb = dynamic_cast<MakerbotLink*>(m_host.get());
        if (!mb) { m_error = "Active printer is not a MakerbotLink host."; return; }
        if (!m_session || !m_session->is_open()) {
            m_session = mb->open_kaiten_session(m_error);
            if (!m_session) return;
        }
        // Each step can take minutes: let the reads end when the job is
        // cancelled (printer switch, Orca closing) and leave no half transfer.
        m_session->set_cancel_check([&ctl] { return ctl.was_canceled(); });
        struct ResetCheck
        {
            KaitenSession& session;
            ~ResetCheck() { session.set_cancel_check(nullptr); }
        } reset_check{*m_session};
        auto stopped = [this, &ctl] {
            if (!ctl.was_canceled())
                return false;
            m_session->close();
            m_error = "Cancelled";
            return true;
        };
        const kaiten::Request zip = kaiten::zip_logs_request();
        nlohmann::json response;
        if (!m_session->call(zip.method, zip.params, response, m_error, 120) || stopped())
            return;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(180);
        while (std::chrono::steady_clock::now() < deadline && !stopped()) {
            nlohmann::json si;
            std::string    e;
            if (m_session->call("get_system_information", nlohmann::json::object(), si, e, 10) &&
                kaiten::parse_process(kaiten::result_of(si)).name != "ZipLogsProcess")
                break;
            for (int i = 0; i < 5 && !ctl.was_canceled(); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        std::string data;
        if (stopped() || !m_session->download("bot_logs.zip", data, m_error)) {
            stopped();
            return;
        }
        boost::nowide::ofstream out(m_target, std::ios::binary | std::ios::trunc);
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
        out.close();
        if (!out) { m_error = "Could not write " + m_target; return; }
        m_ok = true;
        BOOST_LOG_TRIVIAL(info) << "MakerbotDevicePanel: printer logs saved to " << m_target << " (" << data.size()
                                << " bytes)";
    }

    void finalize(bool canceled, std::exception_ptr& eptr) override {
        eptr = nullptr;
        if (canceled) {
            BOOST_LOG_TRIVIAL(info) << "MakerbotDevicePanel: copying the printer logs cancelled (device tab rebuilt or "
                                       "closed): "
                                    << (m_ok ? "saved to " + m_target : m_error);
            return;
        }
        if (!m_panel) return;
        // A job of the printer shown before the last UI rebuild: its session
        // belongs to that printer and must not come back to this panel.
        if (m_generation != m_panel->m_ui_generation) return;
        m_panel->set_kaiten_session(m_session);
        if (m_ok)
            wxMessageDialog(m_panel, wxString::Format(_L("The printer logs were saved to\n%s"), wxString::FromUTF8(m_target)),
                            _L("Copy Logs"), wxOK | wxICON_INFORMATION).ShowModal();
        else {
            BOOST_LOG_TRIVIAL(info) << "MakerbotDevicePanel: copying the printer logs failed: " << m_error;
            wxMessageDialog(m_panel, wxString::Format(_L("Copying the printer logs failed: %s"), wxString::FromUTF8(m_error)),
                            _L("Copy Logs"), wxOK | wxICON_ERROR).ShowModal();
        }
    }

private:
    MakerbotDevicePanel*           m_panel;
    uint64_t                       m_generation = 0; // UI generation at the start
    std::unique_ptr<PrintHost>     m_host;
    std::shared_ptr<KaitenSession> m_session;
    std::string                    m_target;
    std::string                    m_error;
    bool                           m_ok = false;
    std::atomic<bool>              m_ran{false}; // process() started
};

// Dedicated job for the full print start (print -> put). Unlike
// KaitenActionJob (a single RPC), this one calls the multi-stage
// kaiten_print_and_upload flow with upload progress.
class KaitenPrintJob : public Job {
public:
    KaitenPrintJob(MakerbotDevicePanel* panel,
                   std::unique_ptr<PrintHost> host,
                   std::shared_ptr<KaitenSession> session,
                   std::string local_path)
        : m_panel(panel), m_generation(panel ? panel->m_ui_generation : 0), m_host(std::move(host)), m_session(std::move(session)),
          m_local_path(std::move(local_path))
    {}

    ~KaitenPrintJob() override
    {
        if (!m_ran)
            BOOST_LOG_TRIVIAL(info) << "MakerbotDevicePanel: print+upload dropped before it ran (device tab rebuilt or "
                                       "closed)";
    }

    void process(Ctl& /*ctl*/) override {
        m_ran = true;
        auto* mb = dynamic_cast<MakerbotLink*>(m_host.get());
        if (!mb) { m_error = "Active printer is not a MakerbotLink host."; return; }
        if (!m_session || !m_session->is_open()) {
            std::string err;
            m_session = mb->open_kaiten_session(err);
            if (!m_session) { m_error = err; return; }
        }
        // Upload progress is deliberately NOT mirrored to the GUI here
        // (worker thread). A progress display could be added later via
        // an event; for the first working
        // state the donut/status from telemetry is enough.
        PrintHost::ProgressFn noop = [](Http::Progress, bool&) {};
        m_ok = mb->kaiten_print_and_upload(*m_session, m_local_path, noop, m_error);
    }

    void finalize(bool canceled, std::exception_ptr& eptr) override {
        eptr = nullptr;
        if (canceled) {
            // The upload does not stop on a cancel: the print may have started.
            BOOST_LOG_TRIVIAL(info) << "MakerbotDevicePanel: print+upload -> " << (m_ok ? "OK" : "FAILED: " + m_error)
                                    << " (device tab rebuilt or closed, no message shown)";
            return;
        }
        if (!m_panel) return;
        // A job of the printer shown before the last UI rebuild: its session
        // belongs to that printer and must not come back to this panel.
        if (m_generation != m_panel->m_ui_generation) return;
        m_panel->set_kaiten_session(m_session);
        BOOST_LOG_TRIVIAL(info) << "MakerbotDevicePanel: print+upload -> "
            << (m_ok ? "OK" : "FAILED: " + m_error);
        if (m_ok) {
            wxMessageDialog(m_panel, _L("Print started."), _L("Print"),
                wxOK | wxICON_INFORMATION).ShowModal();
        } else {
            wxMessageDialog(m_panel,
                wxString::Format(_L("Could not start print: %s"), m_error.c_str()),
                _L("Error"), wxOK | wxICON_ERROR).ShowModal();
        }
    }

private:
    MakerbotDevicePanel*           m_panel;
    uint64_t                       m_generation = 0; // UI generation at the start
    std::unique_ptr<PrintHost>     m_host;
    std::shared_ptr<KaitenSession> m_session;
    std::string                    m_local_path;
    bool                           m_ok = false;
    std::string                    m_error;
    std::atomic<bool>              m_ran{false}; // process() started
};

MakerbotDevicePanel::MakerbotDevicePanel(wxWindow* parent)
    : wxPanel(parent, wxID_ANY), m_active_config(nullptr)
{
    m_main_sizer = new wxBoxSizer(wxVERTICAL);

    // Initialize a default placeholder image for the camera before the stream connects
    m_raw_camera_frame = wxImage(FromDIP(640), FromDIP(480), true);
    m_raw_camera_frame.InitAlpha();

    this->SetSizer(m_main_sizer);

    // Bind the telemetry timer to the tick event handler
    // P5c: explicit IDs for both timers (see comment in the .hpp) -
    // otherwise the generic wxEVT_TIMER bind (wxID_ANY) would also catch the
    // route camera-tick events to on_telemetry_tick instead of on_camera_tick.
    m_telemetry_timer.SetOwner(this, ID_TELEMETRY_TIMER);
    this->Bind(wxEVT_TIMER, &MakerbotDevicePanel::on_telemetry_tick, this, ID_TELEMETRY_TIMER);
    m_camera_timer.SetOwner(this, ID_CAMERA_TIMER);
    this->Bind(wxEVT_TIMER, &MakerbotDevicePanel::on_camera_tick, this, ID_CAMERA_TIMER);
    m_z_offset_send_timer.SetOwner(this, ID_Z_OFFSET_TIMER);
    m_z_offset_slider_state = std::make_unique<kaiten::ZOffsetSlider>();
    this->Bind(wxEVT_TIMER, &MakerbotDevicePanel::on_z_offset_timer, this, ID_Z_OFFSET_TIMER);
}

MakerbotDevicePanel::~MakerbotDevicePanel() {
    m_z_offset_send_timer.Stop();
    stop_telemetry_polling();
}

// -----------------------------------------------------------------------------------------
// Opens the persistent plaintext kaiten session (port 9999) on demand.
// Relevant only for Birdwing - Lava/Method and UltiMaker use different
// protocols (HTTP/REST) and are not wired in here.
// -----------------------------------------------------------------------------------------
bool MakerbotDevicePanel::ensure_kaiten_session(std::string& error) {
    if (m_kaiten_session && m_kaiten_session->is_open())
        return true;
    if (!m_active_config) { error = "No active printer configuration."; return false; }

    std::unique_ptr<PrintHost> host(PrintHost::get_print_host(const_cast<DynamicPrintConfig*>(m_active_config)));
    auto* mb = dynamic_cast<MakerbotLink*>(host.get());
    if (!mb) { error = "Active printer is not a MakerbotLink host."; return false; }

    m_kaiten_session = mb->open_kaiten_session(error);
    m_capability_checked = false; // new session - capability check needed again
    return m_kaiten_session != nullptr;
}

// -----------------------------------------------------------------------------------------
// Category mapping: determines which of the four product lines is active.
// -----------------------------------------------------------------------------------------
MBDeviceCategory MakerbotDevicePanel::category_for_config(const DynamicPrintConfig& config)
{
    const auto* opt = config.option<ConfigOptionEnum<GCodeFlavor>>("gcode_flavor");
    const GCodeFlavor gcf = opt ? opt->value : gcfMakerBotLegacy;

    switch (gcf) {
        case gcfMakerBotBirdwing: return MBDeviceCategory::Birdwing;
        case gcfMakerBotLava:     return MBDeviceCategory::Lava;
        case gcfGriffin:
        case gcfCheetah:        return MBDeviceCategory::UltiMaker;
        case gcfMakerBotLegacy:
        default:                  return MBDeviceCategory::Legacy;
    }
}

// -----------------------------------------------------------------------------------------
// Core UI builder: assembles the UI only from the sections that
// actually make sense for the active category.
// -----------------------------------------------------------------------------------------
void MakerbotDevicePanel::update_ui_for_printer(const DynamicPrintConfig& config) {
    // Guard against re-entry: a nested rebuild would destroy the widget
    // tree the outer call is still working on.
    if (m_rebuilding_ui) {
        BOOST_LOG_TRIVIAL(warning) << "MakerbotDevicePanel: nested "
                                      "update_ui_for_printer() ignored.";
        return;
    }
    m_rebuilding_ui = true;
    struct RebuildGuard {
        bool& flag;
        ~RebuildGuard() { flag = false; }
    } rebuild_guard{m_rebuilding_ui};

    // Invalidates every result a background job is about to deliver.
    ++m_ui_generation;

    m_active_config = &config;
    m_category = category_for_config(config);
    {
        // The same rule MakerbotLink pairs and connects by.
        GCodeFlavor flavor = gcfMakerBotBirdwing;
        if (const ConfigOption* opt = config.option("gcode_flavor"))
            flavor = static_cast<GCodeFlavor>(opt->getInt());
        std::string bot_type;
        if (const auto* opt = config.option<ConfigOptionString>("makerbot_bot_type"))
            bot_type = opt->value;
        m_kaiten_method = m_category == MBDeviceCategory::Lava &&
                          kaiten::channel_for(flavor, bot_type) == kaiten::Channel::Method;
        m_sketch        = bot_type.rfind("sketch", 0) == 0;
    }

    // A pending Z offset send belongs to the slider destroyed below and to
    // the printer shown so far: drop it, and the value read from that printer.
    m_z_offset_send_timer.Stop();
    m_z_offset_known    = false;
    m_z_offset_slider_state->load(0); // the new slider starts at 0
    m_z_offset_failures = 0;
    m_z_offset_last_read = {};

    // Clear existing UI elements to prevent stacking during printer switch
    m_main_sizer->Clear(true);
    m_col_left = nullptr;   // belong to the just-cleared sizer tree
    m_col_right = nullptr;
    m_camera_bitmap = nullptr;
    m_zoom_slider = nullptr;
    m_z_offset_slider = nullptr;
    m_z_offset_text = nullptr;
    m_z_offset_hint = nullptr;
    m_z_offset_typed = false;
    m_z_offset_marked = false;
    m_btn_pause = m_btn_resume = m_btn_cancel = nullptr;
    m_btn_preheat = nullptr;
    m_btn_rename = nullptr;
    m_btn_unload_fil = nullptr;
    m_btn_start_print = nullptr;
    m_progress_donut = nullptr;
    // Clear(true) destroyed these as well. Leaving the pointers set makes
    // every null check in update_telemetry_ui() and set_extruder_info()
    // pass, and turns the next SetLabel() into a call through a freed
    // vtable - the segfault this patch is about.
    m_extruder_info_sizer        = nullptr;
    m_lbl_extruder_1             = nullptr;
    m_lbl_extruder_type          = nullptr;
    m_lbl_extruder_2             = nullptr;
    m_lbl_telemetry_temp         = nullptr;
    m_lbl_telemetry_temp_chamber = nullptr;
    m_lbl_telemetry_status       = nullptr;
    m_lbl_telemetry_progress     = nullptr;
    m_lbl_time_remaining         = nullptr;
    m_btn_acknowledge            = nullptr;
    m_btn_print_again            = nullptr;
    m_lbl_process_error          = nullptr;
    m_chk_sound                  = nullptr;
    m_chk_slip                   = nullptr;
    m_chk_analytics              = nullptr;
    m_chk_reflector              = nullptr;
    m_btn_info                   = nullptr;
    m_btn_logs                   = nullptr;

    // An open session belongs to the PREVIOUS printer - otherwise we would
    // silently keep talking to the old host after a printer switch
    // sprechen.
    // Closing it here, on the GUI thread, raced a job still reading from it:
    // cancel the jobs and drop our reference. The session closes with its
    // last owner; a late job of the old printer finds a new UI generation
    // and keeps its session to itself.
    if (m_kaiten_worker)
        m_kaiten_worker->cancel_all();
    m_kaiten_session.reset();
    m_capability_checked = false;
    m_process.reset();

    // A Lava printer without the kaiten path (Sketch family, Method XL) gets
    // the static page with a note on how its file gets to it.
    const bool is_networked = m_category != MBDeviceCategory::Legacy &&
                              (m_category != MBDeviceCategory::Lava || m_kaiten_method);

    // Network printer families: two-column layout.
    //   LEFT  = camera (large), RIGHT = status + Z-offset + control.
    if (is_networked) {
        wxBoxSizer* columns = new wxBoxSizer(wxHORIZONTAL);
        m_col_left  = new wxBoxSizer(wxVERTICAL);
        m_col_right = new wxBoxSizer(wxVERTICAL);
        // linke Spalte etwas breiter (Kamera), rechte schmaler (Infos/Buttons)
        columns->Add(m_col_left,  3, wxEXPAND | wxRIGHT, FromDIP(5));
        columns->Add(m_col_right, 2, wxEXPAND, 0);
        m_main_sizer->Add(columns, 1, wxEXPAND | wxALL, FromDIP(5));

        build_camera_section();                  // -> m_col_left
        build_extruder_and_telemetry_section();  // -> m_col_right
        if (m_category != MBDeviceCategory::Lava)
            build_z_offset_section();            // -> m_col_right (confirmed for Birdwing)
        build_hardware_controls_section();       // -> m_col_right
    } else {
        // Legacy (Cupcake...Replicator 2X): no network, no camera,
        // no RPC - only static info (firmware flashing removed until a firmware repo exists).
        build_legacy_static_info_section();
    }

    // Refresh UI Layout hierarchy to display the updated nodes
    this->Layout();

    // Live polling only makes sense for networked printers.
    if (is_networked)
        start_telemetry_polling();
    else
        stop_telemetry_polling();
}

// -----------------------------------------------------------------------------------------
// 1. WEBCAM & DIGITAL ZOOM (Birdwing/Lava/UltiMaker)
// -----------------------------------------------------------------------------------------
void MakerbotDevicePanel::build_camera_section() {
    wxStaticBoxSizer* camera_sizer = new wxStaticBoxSizer(wxVERTICAL, this, _L("Live Camera"));
    m_camera_bitmap = new wxStaticBitmap(this, wxID_ANY, wxBitmap(m_raw_camera_frame));
    camera_sizer->Add(m_camera_bitmap, 1, wxEXPAND | wxALL, FromDIP(5));

    wxBoxSizer* zoom_sizer = new wxBoxSizer(wxHORIZONTAL);
    wxStaticText* zoom_lbl = new wxStaticText(this, wxID_ANY, _L("Digital Zoom:"));
    m_zoom_slider = new wxSlider(this, wxID_ANY, 100, 100, 300, wxDefaultPosition, wxDefaultSize, wxSL_HORIZONTAL);
    wxStaticBitmap* zoom_icon = new wxStaticBitmap(this, wxID_ANY, create_scaled_bitmap("settings", this, 16)); // (3)
    zoom_sizer->Add(zoom_icon, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(4));
    zoom_sizer->Add(zoom_lbl, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(5));
    zoom_sizer->Add(m_zoom_slider, 1, wxEXPAND | wxALL, FromDIP(5));
    camera_sizer->Add(zoom_sizer, 0, wxEXPAND | wxALL, FromDIP(2));

    // Into the left column (P5a). Falls back to m_main_sizer if (legacy etc.)
    // no column layout is active.
    (m_col_left ? m_col_left : m_main_sizer)->Add(camera_sizer, 1, wxEXPAND | wxALL, FromDIP(5));

    m_zoom_slider->Bind(wxEVT_SLIDER, &MakerbotDevicePanel::on_zoom_changed, this);
}

// -----------------------------------------------------------------------------------------
// 2. GLOBAL Z-OFFSET (Birdwing/Lava/UltiMaker)
// -----------------------------------------------------------------------------------------
void MakerbotDevicePanel::build_z_offset_section() {
    wxStaticBoxSizer* z_offset_sizer = new wxStaticBoxSizer(wxVERTICAL, this, _L("Global Z-Offset Calibration"));

    // (5a) Icon + slider + value field in one row
    wxBoxSizer* z_row = new wxBoxSizer(wxHORIZONTAL);
    wxStaticBitmap* z_icon = new wxStaticBitmap(this, wxID_ANY, create_scaled_bitmap("param_extruder_clearance", this, 20));
    // Slider values range from -200 to 200, representing -2.00 mm to +2.00 mm
    m_z_offset_slider = new wxSlider(this, wxID_ANY, 0, -200, 200, wxDefaultPosition, wxDefaultSize, wxSL_HORIZONTAL);
    m_z_offset_text = new wxTextCtrl(this, wxID_ANY, "0.00", wxDefaultPosition, wxSize(FromDIP(60), -1), wxTE_PROCESS_ENTER | wxTE_RIGHT);
    m_z_offset_text->SetToolTip(_L("You can also type the Z-offset value directly here.")); // (5d)
    wxStaticText* z_unit = new wxStaticText(this, wxID_ANY, "mm");
    z_row->Add(z_icon, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(6));
    z_row->Add(m_z_offset_slider, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(10));
    z_row->Add(m_z_offset_text, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(2));
    z_row->Add(z_unit, 0, wxALIGN_CENTER_VERTICAL, FromDIP(5));
    z_offset_sizer->Add(z_row, 0, wxEXPAND | wxALL, FromDIP(2));

    // (5b) Endwert-Labels + Null-Markierung, RESPONSIV: gleiche Spalten-Struktur wie
    // z_row (icon spacer | slider area prop 1 | value+unit spacer). The three
    // Labels split the slider range into thirds -> "0" always sits over the center,
    // unabhaengig von Aufloesung/DPI.
    wxBoxSizer* z_scale = new wxBoxSizer(wxHORIZONTAL);
    z_scale->AddSpacer(FromDIP(20) + FromDIP(6));                 // Icon-Breite + Abstand (wie z_row)
    wxBoxSizer* z_ticks = new wxBoxSizer(wxHORIZONTAL);
    z_ticks->Add(new wxStaticText(this, wxID_ANY, "-2.0"), 1, wxALIGN_LEFT);
    z_ticks->Add(new wxStaticText(this, wxID_ANY, "0", wxDefaultPosition, wxDefaultSize, wxALIGN_CENTRE_HORIZONTAL), 1, wxALIGN_CENTRE_HORIZONTAL);
    z_ticks->Add(new wxStaticText(this, wxID_ANY, "+2.0", wxDefaultPosition, wxDefaultSize, wxALIGN_RIGHT), 1, wxALIGN_RIGHT);
    z_scale->Add(z_ticks, 1, wxEXPAND | wxRIGHT, FromDIP(10));    // prop 1, aligned with the slider
    z_scale->AddSpacer(FromDIP(60) + FromDIP(2) + FromDIP(24) + FromDIP(5)); // value field + unit + margins
    z_offset_sizer->Add(z_scale, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(2));

    // Under the scale of the slider: why a typed value was not sent. Hidden
    // while there is nothing to say.
    m_z_offset_hint = new wxStaticText(this, wxID_ANY, wxEmptyString);
    m_z_offset_hint->Hide();
    z_offset_sizer->Add(m_z_offset_hint, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(2));

    // (5c) Direction hint directly below the slider
    wxStaticText* z_dir = new wxStaticText(this, wxID_ANY,
        _L("Positive = less distance between nozzle and build plate; negative = more distance."));
    z_dir->Wrap(FromDIP(340));
    z_offset_sizer->Add(z_dir, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(2));

    (m_col_right ? m_col_right : m_main_sizer)->Add(z_offset_sizer, 0, wxEXPAND | wxALL, FromDIP(5));

    // Warning (MakerBot convention): a too-positive Z-offset can damage bed/extruder.
    wxStaticText* z_offset_warn = new wxStaticText(this, wxID_ANY,
        _L("Caution: the Z-offset can only be adjusted while the printer is powered on and connected, and not during a print.\n"
           "Incorrect values (too small a gap between nozzle and build plate) can damage the printer!"));
    z_offset_warn->SetForegroundColour(wxColour(200, 60, 60));
    z_offset_warn->Wrap(FromDIP(340));
    (m_col_right ? m_col_right : m_main_sizer)->Add(z_offset_warn, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(5));

    // --- Z-Offset-Eingabe (Neuverdrahtung) -------------------------------
    // The send timer is a member, bound once in the constructor. The field
    // takes a decimal point or a decimal comma. Nothing typed is dropped
    // without a word: Enter sends a value, anything else stays in the field
    // with a note under the slider. Every input and every send is logged.
    const auto invalid_note = [this] {
        return wxString::Format(_L("Not a valid Z offset: enter a number from %s to %s mm, with a point or a comma."),
                                wxString::Format("%.2f", -m_z_offset_max_mm), wxString::Format("%.2f", m_z_offset_max_mm));
    };
    m_z_offset_slider->Bind(wxEVT_SLIDER, [this](wxCommandEvent&){
        if (!m_z_offset_slider || !m_z_offset_text) return;
        // An event that keeps the value, such as the one wxGTK sends when the
        // thumb is released, leaves the field alone and sends nothing again.
        if (!m_z_offset_slider_state->move(m_z_offset_slider->GetValue()))
            return;
        if (m_z_offset_typed)
            BOOST_LOG_TRIVIAL(info) << "MakerbotDevicePanel: Z offset input '"
                                    << m_z_offset_text->GetValue().ToUTF8().data() << "' replaced by the slider";
        m_z_offset_typed = false;
        set_z_offset_hint(wxEmptyString, false);
        m_z_offset_text->ChangeValue(wxString::Format("%.2f",
            m_z_offset_slider->GetValue() / 100.0));
        m_z_offset_move_generation = m_ui_generation;
        m_z_offset_send_timer.StartOnce(600);
    });
    m_z_offset_text->Bind(wxEVT_SET_FOCUS, [this](wxFocusEvent& e){
        // What is typed replaces the value instead of going into it.
        CallAfter([this] {
            if (m_z_offset_text)
                m_z_offset_text->SelectAll();
        });
        e.Skip();
    });
    m_z_offset_text->Bind(wxEVT_TEXT, [this](wxCommandEvent&){
        m_z_offset_typed = true;
        set_z_offset_hint(_L("Not sent yet: press Enter to send the value to the printer."), false);
    });
    m_z_offset_text->Bind(wxEVT_TEXT_ENTER, [this, invalid_note](wxCommandEvent&){
        if (!m_z_offset_slider || !m_z_offset_text) return;
        const std::string           text = m_z_offset_text->GetValue().ToUTF8().data();
        const std::optional<double> v    = kaiten::parse_z_offset(text, m_z_offset_max_mm);
        if (!v) {
            BOOST_LOG_TRIVIAL(info) << "MakerbotDevicePanel: Z offset input '" << text << "' rejected: not a value from "
                                    << -m_z_offset_max_mm << " to " << m_z_offset_max_mm << " mm";
            set_z_offset_hint(invalid_note(), true);
            return;
        }
        // Without the printer's own value there is no base to change.
        if (!m_z_offset_known) {
            BOOST_LOG_TRIVIAL(info) << "MakerbotDevicePanel: Z offset input '" << text
                                    << "' not sent: the printer has not reported its Z offset";
            set_z_offset_hint(_L("Not sent: the printer has not reported its Z offset yet."), true);
            return;
        }
        const int ticks = (int)std::lround(*v * 100.0);
        BOOST_LOG_TRIVIAL(info) << "MakerbotDevicePanel: Z offset input '" << text << "' -> " << ticks / 100.0 << " mm";
        m_z_offset_slider->SetValue(ticks);
        m_z_offset_slider_state->load(ticks);
        m_z_offset_text->ChangeValue(wxString::Format("%.2f", ticks / 100.0));
        m_z_offset_send_timer.Stop();
        m_z_offset_typed = false;
        set_z_offset_hint(wxEmptyString, false);
        sync_z_offset_to_hardware(ticks / 100.0);
    });
    m_z_offset_text->Bind(wxEVT_KILL_FOCUS, [this, invalid_note](wxFocusEvent& e){
        // A typed value stays in the field until Enter sends it.
        if (m_z_offset_text && m_z_offset_typed) {
            const std::string text = m_z_offset_text->GetValue().ToUTF8().data();
            BOOST_LOG_TRIVIAL(info) << "MakerbotDevicePanel: Z offset input '" << text << "' left without Enter, not sent";
            if (!kaiten::parse_z_offset(text, m_z_offset_max_mm))
                set_z_offset_hint(invalid_note(), true);
        }
        e.Skip();
    });
    // Locked to the eye as well until the printer has reported its value.
    set_z_offset_controls_enabled(false);
}

// -----------------------------------------------------------------------------------------
// 3. EXTRUDER INFO & TELEMETRY (Birdwing/Lava/UltiMaker - Legacy has its own
//    static section, see build_legacy_static_info_section())
// -----------------------------------------------------------------------------------------
void MakerbotDevicePanel::build_extruder_and_telemetry_section() {
    m_extruder_info_sizer = new wxStaticBoxSizer(wxVERTICAL, this, _L("Printer Status & Hardware"));

    // Parameter/value table instead of composed sentences (Daniel,
    // 2026-06-27): fixed parameter label on the left, ONLY the value on the right
    // changes - easier to read than a label whose complete
    // text is recomposed on every update.
    wxFlexGridSizer* grid = new wxFlexGridSizer(2, FromDIP(2), FromDIP(10));
    grid->AddGrowableCol(1);

    auto add_row = [this, grid](const wxString& param_label, wxStaticText** value_out, const wxString& initial_value) {
        wxStaticText* param = new wxStaticText(this, wxID_ANY, param_label);
        wxFont f = param->GetFont(); f.MakeBold(); param->SetFont(f);
        wxStaticText* value = new wxStaticText(this, wxID_ANY, initial_value);
        grid->Add(param, 0, wxALIGN_LEFT | wxALIGN_CENTER_VERTICAL);
        grid->Add(value, 0, wxALIGN_LEFT | wxALIGN_CENTER_VERTICAL);
        *value_out = value;
    };

    // Dual extrusion (Lava/Method, UltiMaker S-line) vs. single smart
    // extruder (Birdwing/Z18). The dual branch deliberately does NOT rely on the table
    // switched - the protocol for it is not confirmed yet.
    if (m_category == MBDeviceCategory::Lava || m_category == MBDeviceCategory::UltiMaker) {
        m_lbl_extruder_1 = new wxStaticText(this, wxID_ANY, _L("Extruder 1 (Model): Syncing..."));
        m_lbl_extruder_2 = new wxStaticText(this, wxID_ANY, _L("Extruder 2 (Support): Syncing..."));
        m_extruder_info_sizer->Add(m_lbl_extruder_1, 0, wxALL, FromDIP(2));
        m_extruder_info_sizer->Add(m_lbl_extruder_2, 0, wxALL, FromDIP(2));
    } else {
        add_row(_L("Smart Extruder Type installed:"), &m_lbl_extruder_type, _L("Syncing..."));
        add_row(_L("Smart Extruder status:"), &m_lbl_extruder_1, _L("Syncing..."));
    }

    add_row(_L("Current Nozzle temperature:"), &m_lbl_telemetry_temp, _L("-- \u00b0C"));
    add_row(_L("Current Printer Chamber temperature:"), &m_lbl_telemetry_temp_chamber, _L("-- \u00b0C"));
    add_row(_L("Current printer operation status:"), &m_lbl_telemetry_status, _L("Connecting..."));

    m_extruder_info_sizer->Add(grid, 0, wxEXPAND | wxALL, FromDIP(2));

    m_lbl_telemetry_progress = nullptr; // no longer shown as text

    wxStaticText* donut_heading = new wxStaticText(this, wxID_ANY, _L("Current progress"));
    wxFont hf = donut_heading->GetFont(); hf.MakeBold(); donut_heading->SetFont(hf);
    m_extruder_info_sizer->Add(donut_heading, 0, wxALIGN_CENTER_HORIZONTAL | wxTOP, FromDIP(8));

    // Progress as a doughnut ring (replaces the former progress text line).
    ProgressDonut* donut = new ProgressDonut(this, wxSize(FromDIP(110), FromDIP(110)));
    m_progress_donut = donut;
    m_extruder_info_sizer->Add(donut, 0, wxALIGN_CENTER_HORIZONTAL);
    m_lbl_time_remaining = new wxStaticText(this, wxID_ANY, "", wxDefaultPosition, wxDefaultSize, wxALIGN_CENTER_HORIZONTAL);
    m_extruder_info_sizer->Add(m_lbl_time_remaining, 0, wxALIGN_CENTER_HORIZONTAL | wxBOTTOM, FromDIP(8));

    (m_col_right ? m_col_right : m_main_sizer)->Add(m_extruder_info_sizer, 0, wxEXPAND | wxALL, FromDIP(5));
}

// -----------------------------------------------------------------------------------------
// 4. HARDWARE CONTROL (Birdwing/Lava/UltiMaker)
//    The buttons exist but deliberately trigger no real commands
//    yet: the kaiten/REST command names for Z-offset push, filament
//    load/unload are not confirmed yet (see execute_printer_action()).
//    Sending blindly guessed RPC calls to real hardware is riskier
//    than only showing telemetry wrong, hence deliberately conservative here.
// -----------------------------------------------------------------------------------------
void MakerbotDevicePanel::build_hardware_controls_section() {
    // Framed "control" card (mockup spec). Order by
    // usage frequency (Daniel, 2026-06-28): print control on top,
    // material below, calibration isolated at the very bottom.
    wxStaticBoxSizer* control_box = new wxStaticBoxSizer(wxVERTICAL, this, _L("Control"));

    // Print control: most common actions. Verified against Birdwing
    // firmware 2.6.3.736: suspend and resume are process methods
    // (printprocess.py, process_method decorators listing the steps they
    // accept), cancel is an RPC method of its own (kaitenstub.hh). No
    // capability precheck like in the reference; we send directly and
    // show the firmware error if currently unsupported.
    wxBoxSizer* primary_sizer = new wxBoxSizer(wxHORIZONTAL);
    m_btn_pause  = new wxButton(this, wxID_ANY, _L("Pause"));
    m_btn_resume = new wxButton(this, wxID_ANY, _L("Resume"));
    m_btn_cancel = new wxButton(this, wxID_ANY, _L("Cancel"));
    primary_sizer->Add(m_btn_pause, 1, wxRIGHT, FromDIP(5));
    primary_sizer->Add(m_btn_resume, 1, wxRIGHT, FromDIP(5));
    primary_sizer->Add(m_btn_cancel, 1, 0);
    control_box->Add(primary_sizer, 0, wxEXPAND | wxALL, FromDIP(5));

    // After an error, a failed or a finished print the printer waits for an
    // answer. "OK" gives it (the acknowledge_* process method, then
    // acknowledged with the error id), "Print Again" repeats the last job.
    // Both only when the printer offers them (current_process.methods,
    // can_print_again), as in MakerBot Print 4.10.1.
    wxBoxSizer* finish_sizer = new wxBoxSizer(wxHORIZONTAL);
    m_btn_acknowledge = new wxButton(this, wxID_ANY, _L("OK"));
    m_btn_print_again = new wxButton(this, wxID_ANY, _L("Print Again"));
    m_btn_acknowledge->SetToolTip(_L("Confirms an error or the end of the print, "
        "as the button on the printer does."));
    m_btn_acknowledge->Enable(false);
    m_btn_print_again->Enable(false);
    finish_sizer->Add(m_btn_acknowledge, 1, wxRIGHT, FromDIP(5));
    finish_sizer->Add(m_btn_print_again, 1, 0);
    control_box->Add(finish_sizer, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(5));
    m_lbl_process_error = new wxStaticText(this, wxID_ANY, "");
    m_lbl_process_error->SetForegroundColour(wxColour(208, 27, 27));
    m_lbl_process_error->Hide();
    control_box->Add(m_lbl_process_error, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(5));

    // Material: preheat + unload filament in one row. "Load"
    // only makes sense at the printer itself (Daniel's decision).
    wxBoxSizer* material_sizer = new wxBoxSizer(wxHORIZONTAL);
    m_btn_preheat = new wxButton(this, wxID_ANY, _L("Preheat"));
    m_btn_unload_fil = new wxButton(this, wxID_ANY, _L("Unload Filament"));
    m_btn_preheat->SetToolTip(_L("Uses nozzle and chamber/bed temperature from "
        "the active filament profile (Filament Settings). Heats the chamber "
        "(Z18) or bed (other Birdwing models) too, so it doesn't need to "
        "heat up later at print start."));
    material_sizer->Add(m_btn_preheat, 1, wxRIGHT, FromDIP(5));
    material_sizer->Add(m_btn_unload_fil, 1, 0);
    control_box->Add(material_sizer, 0, wxEXPAND | wxALL, FromDIP(5));

    // Device: management functions, used less often than material/control,
    // but not as rare as calibration - hence just above it.
    wxStaticText* device_heading = new wxStaticText(this, wxID_ANY, _L("DEVICE"));
    wxFont device_heading_font = device_heading->GetFont();
    device_heading_font.MakeBold();
    device_heading->SetFont(device_heading_font);
    control_box->Add(device_heading, 0, wxLEFT | wxTOP, FromDIP(5));

    wxBoxSizer* device_sizer = new wxBoxSizer(wxHORIZONTAL);
    m_btn_rename = new wxButton(this, wxID_ANY, _L("Rename"));
    device_sizer->Add(m_btn_rename, 1, wxRIGHT, FromDIP(5));
    m_btn_info = new wxButton(this, wxID_ANY, _L("Printer Info"));
    device_sizer->Add(m_btn_info, 1, wxRIGHT, FromDIP(5));
    m_btn_logs = new wxButton(this, wxID_ANY, _L("Copy Logs"));
    m_btn_logs->SetToolTip(_L("Saves the printer's log files as a zip file, "
        "for an error report."));
    device_sizer->Add(m_btn_logs, 1, 0);
    control_box->Add(device_sizer, 0, wxEXPAND | wxALL, FromDIP(5));

    // Printer settings as MakerBot Print shows them (utilities/
    // notifications.js), plus the cloud relay of MakerBot Desktop. A box is
    // enabled once the printer reported its value.
    m_chk_sound     = new wxCheckBox(this, wxID_ANY, _L("Sound"));
    m_chk_slip      = new wxCheckBox(this, wxID_ANY, _L("Filament slip detection"));
    // MakerBot has switched off its cloud services for the Birdwing
    // printers: usage data and the cloud relay stay for the Method family
    // only. Without a box, apply_settings() leaves the values alone.
    const bool cloud = m_category == MBDeviceCategory::Lava;
    m_chk_analytics = cloud ? new wxCheckBox(this, wxID_ANY, _L("Send usage data to MakerBot")) : nullptr;
    m_chk_reflector = cloud ? new wxCheckBox(this, wxID_ANY, _L("Remote access through the MakerBot cloud")) : nullptr;
    m_chk_slip->SetToolTip(_L("The printer pauses when the filament stops moving. "
        "Turn it off only for a material that triggers it by mistake."));
    if (m_chk_reflector)
        m_chk_reflector->SetToolTip(_L("Lets MakerBot's servers relay connections to this "
            "printer from outside your network."));
    for (wxCheckBox* box : {m_chk_sound, m_chk_slip, m_chk_analytics, m_chk_reflector}) {
        if (!box)
            continue;
        box->Enable(false);
        control_box->Add(box, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(5));
    }
    m_chk_sound->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent& e) { send_setting(kaiten::sound_request(e.IsChecked())); });
    m_chk_slip->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent& e) { send_setting(kaiten::filament_slip_request(e.IsChecked())); });
    if (m_chk_analytics)
        m_chk_analytics->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent& e) { send_setting(kaiten::analytics_request(e.IsChecked())); });
    if (m_chk_reflector)
        m_chk_reflector->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent& e) { send_setting(kaiten::reflector_request(e.IsChecked())); });

    (m_col_right ? m_col_right : m_main_sizer)->Add(control_box, 0, wxEXPAND | wxALL, FromDIP(5));

    // "Start print" deliberately stays outside the control card -
    // eigene Zeile, optisch hervorgehoben (voller Breite, Akzentfarbe).
    m_btn_start_print = new wxButton(this, wxID_ANY, _L("Start Print"));
    m_btn_start_print->SetBackgroundColour(wxColour(0, 179, 134)); // #00b386, P5c-Akzent (wie Donut)
    m_btn_start_print->SetForegroundColour(*wxWHITE);
    (m_col_right ? m_col_right : m_main_sizer)->Add(m_btn_start_print, 0, wxEXPAND | wxALL, FromDIP(5));


    m_btn_pause->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { execute_printer_action("pause"); });
    m_btn_resume->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { execute_printer_action("resume"); });
    m_btn_cancel->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { execute_printer_action("cancel"); });
    m_btn_acknowledge->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { execute_printer_action("acknowledge"); });
    m_btn_print_again->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { execute_printer_action("print_again"); });
    m_btn_rename->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        wxTextEntryDialog dlg(this, _L("New printer name:"), _L("Rename Printer"), wxEmptyString);
        if (dlg.ShowModal() == wxID_OK) {
            wxString new_name = dlg.GetValue();
            new_name.Trim(true).Trim(false);
            if (!new_name.IsEmpty()) {
                m_pending_rename_name = new_name.ToStdString();
                execute_printer_action("rename");
            }
        }
    });
    m_btn_preheat->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { execute_printer_action("preheat"); });
    m_btn_info->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { execute_printer_action("info"); });
    m_btn_logs->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { execute_printer_action("copy_logs"); });
    m_btn_unload_fil->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { execute_printer_action("unload_filament"); });
    m_btn_start_print->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { execute_printer_action("start_print"); });
}



// -----------------------------------------------------------------------------------------
// 6. STATIC INFO SECTION (legacy ONLY)
//    Cupcake...Replicator 2X talk in this architecture exclusively
//    over USB/serial with Sailfish/MightyBoard firmware - there is no
//    RPC/REST channel for live status. Instead of faked telemetry
//    we show here only what is actually known from the active configuration
//    is known (model name, extruder count).
// -----------------------------------------------------------------------------------------
void MakerbotDevicePanel::build_legacy_static_info_section() {
    wxStaticBoxSizer* info_sizer = new wxStaticBoxSizer(wxVERTICAL, this, _L("Printer Info"));

    std::string model = "MakerBot Legacy";
    if (m_active_config) {
        if (const auto* opt = m_active_config->option<ConfigOptionString>("printer_model"))
            if (!opt->value.empty())
                model = opt->value;
    }
    const int extruders = m_active_config ? extruder_count(*m_active_config) : 1;

    auto* lbl_model = new wxStaticText(this, wxID_ANY,
        wxString::Format(_L("Model: %s"), model.c_str()));
    auto* lbl_ext = new wxStaticText(this, wxID_ANY,
        wxString::Format(_L("Extruders: %d"), extruders));
    wxString note = _L("This printer connects via USB/serial only. Live status, camera and\n"
           "remote control are not available for this generation - use your\n"
           "printer's own display panel.");
    if (m_category == MBDeviceCategory::Lava)
        note = m_sketch ? _L("MakerBot Sketch printers take prints from MakerBot's cloud or from a USB stick, "
                             "not from Orca over the network. Export the .makerbot file and copy it to a USB stick.")
                        : _L("Orca cannot send prints to this printer over the network yet. Export the "
                             ".makerbot file and copy it to a USB stick for the printer.");
    auto* lbl_note = new wxStaticText(this, wxID_ANY, note);
    lbl_note->Wrap(FromDIP(480));

    info_sizer->Add(lbl_model, 0, wxALL, FromDIP(2));
    info_sizer->Add(lbl_ext, 0, wxALL, FromDIP(2));
    info_sizer->Add(lbl_note, 0, wxALL | wxTOP, FromDIP(6));

    m_main_sizer->Add(info_sizer, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM | wxTOP, FromDIP(10));
}

// -----------------------------------------------------------------------------------------
// Digital Zoom Handler: Crops and rescales the raw camera frame dynamically
// -----------------------------------------------------------------------------------------
void MakerbotDevicePanel::on_zoom_changed(wxCommandEvent& event) {
    if (!m_raw_camera_frame.IsOk() || !m_camera_bitmap || !m_zoom_slider) return;

    int orig_w = m_raw_camera_frame.GetWidth();
    int orig_h = m_raw_camera_frame.GetHeight();
    double zoom_factor = m_zoom_slider->GetValue() / 100.0;

    int crop_w = static_cast<int>(orig_w / zoom_factor);
    int crop_h = static_cast<int>(orig_h / zoom_factor);
    int x_offset = (orig_w - crop_w) / 2;
    int y_offset = (orig_h - crop_h) / 2;

    wxImage zoomed_img = m_raw_camera_frame.GetSubImage(wxRect(x_offset, y_offset, crop_w, crop_h));
    zoomed_img.Rescale(orig_w, orig_h, wxIMAGE_QUALITY_HIGH);

    m_camera_bitmap->SetBitmap(wxBitmap(zoomed_img));
    m_camera_bitmap->Refresh();
}

// -----------------------------------------------------------------------------------------
// Z-Offset Synchronization Handlers
// -----------------------------------------------------------------------------------------
void MakerbotDevicePanel::sync_z_offset_to_hardware(double offset_mm) {
    if (m_category != MBDeviceCategory::Birdwing) {
        // set_z_adjusted_offset is confirmed only for Birdwing/Z18 (capture
        // from 2026-06). For Lava/UltiMaker deliberately no guessed call.
        BOOST_LOG_TRIVIAL(info) << "MakerbotDevicePanel: Z-Offset control not confirmed for this printer family, not sent.";
        return;
    }
    // Serialize over the SAME worker as telemetry/camera/actions.
    // A direct call on the shared m_kaiten_session from the UI thread caused
    // a data race with the running poll/camera job -> connection reset.
    if (!m_kaiten_worker)
        m_kaiten_worker = std::make_unique<BoostThreadWorker>(nullptr, "kaiten_telemetry_worker");
    std::unique_ptr<PrintHost> host(PrintHost::get_print_host(const_cast<DynamicPrintConfig*>(m_active_config)));
    if (!dynamic_cast<MakerbotLink*>(host.get())) return;
    const nlohmann::json params = {{"offset", offset_mm}};
    // Taken: the field shows the value the printer reads back. Failed: the
    // value is read again, the controls wait for it.
    auto job = std::make_shared<KaitenActionJob>(this, std::move(host), m_kaiten_session,
                                                  "set_z_adjusted_offset", params, 10,
                                                  std::string(), [this, offset_mm](const nlohmann::json&) {
                                                      read_back_z_offset(offset_mm);
                                                  });
    job->set_on_error([this](const std::string&) {
        BOOST_LOG_TRIVIAL(info) << "MakerbotDevicePanel: Z offset not confirmed, reading it again";
        apply_z_offset_value(0.0, false);
        set_z_offset_hint(_L("The printer did not confirm the value. Its Z offset is read again."), true);
    });
    m_kaiten_worker->push(job);
    BOOST_LOG_TRIVIAL(info) << "MakerbotDevicePanel: Z-Offset " << offset_mm << "mm ueber Worker eingereiht";
}

void MakerbotDevicePanel::read_back_z_offset(double sent_mm) {
    if (!m_kaiten_worker || !m_active_config)
        return;
    std::unique_ptr<PrintHost> host(PrintHost::get_print_host(const_cast<DynamicPrintConfig*>(m_active_config)));
    if (!dynamic_cast<MakerbotLink*>(host.get())) return;
    const auto not_confirmed = [this] {
        BOOST_LOG_TRIVIAL(info) << "MakerbotDevicePanel: Z offset not confirmed, reading it again";
        apply_z_offset_value(0.0, false);
        set_z_offset_hint(_L("The printer did not confirm the value. Its Z offset is read again."), true);
    };
    auto job = std::make_shared<KaitenActionJob>(this, std::move(host), m_kaiten_session,
                                                  "get_z_adjusted_offset", nlohmann::json::object(), 10,
                                                  std::string(), [this, sent_mm, not_confirmed](const nlohmann::json& response) {
        const nlohmann::json& result = kaiten::result_of(response);
        if (!result.is_number()) {
            not_confirmed();
            return;
        }
        const double value = result.get<double>();
        BOOST_LOG_TRIVIAL(info) << "MakerbotDevicePanel: Z offset confirmed by the printer: " << value
                                << " mm (sent " << sent_mm << " mm)";
        apply_z_offset_value(value, true);
        if (std::abs(value - sent_mm) > 0.005 && !m_z_offset_typed)
            set_z_offset_hint(wxString::Format(_L("The printer took %s mm."), wxString::Format("%.2f", value)), false);
    });
    job->set_on_error([not_confirmed](const std::string&) { not_confirmed(); });
    m_kaiten_worker->push(job);
}

void MakerbotDevicePanel::set_z_offset_hint(const wxString& text, bool error) {
    if (m_z_offset_text && error != m_z_offset_marked) {
        // Marked while the field holds a value that was not sent: dark text
        // on light red, readable in a dark theme too. Unmarked, the field
        // gets back the colours it had, those of the theme.
        if (error) {
            m_z_offset_field_bg = m_z_offset_text->GetBackgroundColour();
            m_z_offset_field_fg = m_z_offset_text->GetForegroundColour();
        }
        m_z_offset_text->SetBackgroundColour(error ? wxColour(255, 214, 214) : m_z_offset_field_bg);
        m_z_offset_text->SetForegroundColour(error ? *wxBLACK : m_z_offset_field_fg);
        m_z_offset_text->Refresh();
        m_z_offset_marked = error;
    }
    if (!m_z_offset_hint)
        return;
    // The red of the Z offset warning of this panel, lighter on a dark background.
    const wxColour error_colour = wxGetApp().dark_mode() ? wxColour(255, 120, 120) : wxColour(200, 60, 60);
    m_z_offset_hint->SetForegroundColour(error ? error_colour : GetForegroundColour());
    m_z_offset_hint->SetLabel(text);
    m_z_offset_hint->Wrap(FromDIP(340));
    m_z_offset_hint->Show(!text.empty());
    Layout();
}

// Reads the local .makerbot path from the pending file, shows a
// build-plate confirmation dialog WITH live camera image and, on
// confirmation, starts the correct print->put flow (KaitenPrintJob).
void MakerbotDevicePanel::start_print_with_confirmation() {
    if (!uses_kaiten()) return;

    // read pending file (now contains the LOCAL path).
    std::string host;
    if (const auto* opt = m_active_config->option<ConfigOptionString>("print_host"))
        host = opt->value;
    const std::string pending = MakerbotLink::pending_print_file(host);

    std::string local_path;
    { boost::nowide::ifstream pf(pending); if (pf) std::getline(pf, local_path); }
    if (local_path.empty()) {
        wxMessageDialog(this,
            _L("No sliced file found for this printer yet.\n\n"
               "Slice a model and use \"Print\" first, then start the print here."),
            _L("Nothing to print"), wxOK | wxICON_INFORMATION).ShowModal();
        return;
    }

    // confirmation dialog WITH live camera image (Daniel's wish). Shows the
    // last received camera frame large, so the user can check the free
    // Bauplatte direkt im Dialog sieht.
    wxDialog dlg(this, wxID_ANY, _L("Check Build Plate"),
                 wxDefaultPosition, wxDefaultSize,
                 wxDEFAULT_DIALOG_STYLE);
    wxBoxSizer* sizer = new wxBoxSizer(wxVERTICAL);

    if (m_raw_camera_frame.IsOk()) {
        // Auf vernuenftige Dialoggroesse skalieren (max. 480 breit).
        wxImage img = m_raw_camera_frame.Copy();
        int w = img.GetWidth(), h = img.GetHeight();
        const int max_w = FromDIP(640); // (2) double size in the clearance dialog
        if (w > max_w && w > 0) {
            int new_h = (int)((double)h * max_w / w);
            img = img.Scale(max_w, new_h, wxIMAGE_QUALITY_HIGH);
        }
        wxStaticBitmap* cam = new wxStaticBitmap(&dlg, wxID_ANY, wxBitmap(img));
        sizer->Add(cam, 0, wxALIGN_CENTER | wxALL, FromDIP(10));
    }

    wxStaticText* warn = new wxStaticText(&dlg, wxID_ANY,
        _L("Make sure the build plate is completely empty.\n\n"
           "WARNING: If any object or residual material is still on the plate, "
           "the print head can be damaged or the print will fail."));
    warn->Wrap(FromDIP(460));
    sizer->Add(warn, 0, wxALL, FromDIP(10));

    wxBoxSizer* btns = new wxBoxSizer(wxHORIZONTAL);
    wxButton* ok = new wxButton(&dlg, wxID_OK, _L("Build plate is clear - Start Print"));
    wxButton* cancel = new wxButton(&dlg, wxID_CANCEL, _L("Cancel"));
    btns->Add(ok, 0, wxRIGHT, FromDIP(5));
    btns->Add(cancel, 0, 0);
    sizer->Add(btns, 0, wxALIGN_CENTER | wxALL, FromDIP(10));

    dlg.SetSizerAndFit(sizer);
    if (dlg.ShowModal() != wxID_OK)
        return;

    // Start the correct print->put flow on the worker.
    if (!m_kaiten_worker)
        m_kaiten_worker = std::make_unique<BoostThreadWorker>(nullptr, "kaiten_telemetry_worker");
    std::unique_ptr<PrintHost> host_obj(PrintHost::get_print_host(const_cast<DynamicPrintConfig*>(m_active_config)));
    if (!dynamic_cast<MakerbotLink*>(host_obj.get())) return;
    auto job = std::make_shared<KaitenPrintJob>(this, std::move(host_obj),
                                                m_kaiten_session, local_path);
    m_kaiten_worker->push(std::move(job));
}

// === MakerBot/UltiMaker Fork ===
// Preheat dialog. The button used to send the active filament profile's
// nozzle temperature without asking - 255 C for ABS is wrong when PLA is
// in the extruder, and the user only found out at the machine.
//
// Prefilled from the active filament profile, every heater switchable.
// An unchecked heater is sent as 0, which is what preheatprocess.py
// expects: it pads the list with zeros to [tool_0, tool_1, platform,
// chamber] anyway.
class MakerbotPreheatDialog : public wxDialog
{
public:
    MakerbotPreheatDialog(wxWindow* parent,
                          int nozzle_default,
                          int chamber_default,
                          bool second_nozzle,
                          bool chamber_available)
        : wxDialog(parent, wxID_ANY, _L("Preheat"),
                   wxDefaultPosition, wxDefaultSize,
                   wxDEFAULT_DIALOG_STYLE)
    {
        wxBoxSizer* main = new wxBoxSizer(wxVERTICAL);
        main->Add(new wxStaticText(this, wxID_ANY,
                      _L("Choose what to heat and to which temperature.")),
                  0, wxALL, FromDIP(10));

        wxFlexGridSizer* grid = new wxFlexGridSizer(3, FromDIP(8), FromDIP(8));

        m_use_nozzle0 = new wxCheckBox(this, wxID_ANY,
                            second_nozzle ? _L("Nozzle 1") : _L("Nozzle"));
        m_use_nozzle0->SetValue(true);
        m_nozzle0 = new wxSpinCtrl(this, wxID_ANY, wxEmptyString,
                        wxDefaultPosition, wxDefaultSize, wxSP_ARROW_KEYS,
                        0, 300, nozzle_default > 0 ? nozzle_default : 215);
        grid->Add(m_use_nozzle0, 0, wxALIGN_CENTER_VERTICAL);
        grid->Add(m_nozzle0, 0, wxALIGN_CENTER_VERTICAL);
        grid->Add(new wxStaticText(this, wxID_ANY, wxString::FromUTF8("\xc2\xb0""C")),
                  0, wxALIGN_CENTER_VERTICAL);

        if (second_nozzle) {
            m_use_nozzle1 = new wxCheckBox(this, wxID_ANY, _L("Nozzle 2"));
            m_use_nozzle1->SetValue(false);
            m_nozzle1 = new wxSpinCtrl(this, wxID_ANY, wxEmptyString,
                            wxDefaultPosition, wxDefaultSize, wxSP_ARROW_KEYS,
                            0, 300, nozzle_default > 0 ? nozzle_default : 215);
            grid->Add(m_use_nozzle1, 0, wxALIGN_CENTER_VERTICAL);
            grid->Add(m_nozzle1, 0, wxALIGN_CENTER_VERTICAL);
            grid->Add(new wxStaticText(this, wxID_ANY, wxString::FromUTF8("\xc2\xb0""C")),
                      0, wxALIGN_CENTER_VERTICAL);
        }

        if (chamber_available) {
            m_use_chamber = new wxCheckBox(this, wxID_ANY, _L("Chamber"));
            m_use_chamber->SetValue(chamber_default > 0);
            m_chamber = new wxSpinCtrl(this, wxID_ANY, wxEmptyString,
                            wxDefaultPosition, wxDefaultSize, wxSP_ARROW_KEYS,
                            // 70 C ceiling: the Z18 reaches about 65 C under good conditions and
                            // the Method range sits in the same order. A limit no machine can
                            // reach only invites a target that never arrives.
                            0, 70, chamber_default > 0 ? chamber_default : 50);
            grid->Add(m_use_chamber, 0, wxALIGN_CENTER_VERTICAL);
            grid->Add(m_chamber, 0, wxALIGN_CENTER_VERTICAL);
            grid->Add(new wxStaticText(this, wxID_ANY, wxString::FromUTF8("\xc2\xb0""C")),
                      0, wxALIGN_CENTER_VERTICAL);
        }

        main->Add(grid, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(10));

        main->Add(new wxStaticText(this, wxID_ANY,
                      _L("Values come from the active filament profile. "
                         "The printer does not wait for the target.")),
                  0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(10));

        wxSizer* buttons = CreateButtonSizer(wxOK | wxCANCEL);
        if (buttons)
            main->Add(buttons, 0, wxALL | wxALIGN_RIGHT, FromDIP(10));

        SetSizerAndFit(main);
        CentreOnParent();
    }

    int nozzle0() const {
        return (m_use_nozzle0 && m_use_nozzle0->GetValue() && m_nozzle0)
               ? m_nozzle0->GetValue() : 0;
    }
    int nozzle1() const {
        return (m_use_nozzle1 && m_use_nozzle1->GetValue() && m_nozzle1)
               ? m_nozzle1->GetValue() : 0;
    }
    int chamber() const {
        return (m_use_chamber && m_use_chamber->GetValue() && m_chamber)
               ? m_chamber->GetValue() : 0;
    }
    bool nothing_selected() const {
        return nozzle0() == 0 && nozzle1() == 0 && chamber() == 0;
    }

private:
    wxCheckBox* m_use_nozzle0{nullptr};
    wxCheckBox* m_use_nozzle1{nullptr};
    wxCheckBox* m_use_chamber{nullptr};
    wxSpinCtrl* m_nozzle0{nullptr};
    wxSpinCtrl* m_nozzle1{nullptr};
    wxSpinCtrl* m_chamber{nullptr};
};
// === Ende MakerBot/UltiMaker Fork ===

void MakerbotDevicePanel::execute_printer_action(const std::string& action_id) {
    if (!uses_kaiten()) {
        wxMessageDialog(this,
            _L("This control has only been confirmed for Birdwing (Z18/Replicator+) "
               "printers so far. No command was sent."),
            _L("Not available for this printer"), wxOK | wxICON_INFORMATION).ShowModal();
        return;
    }

    std::string method;
    nlohmann::json params = nlohmann::json::object();
    int timeout_s = 5;
    wxString success_message; // empty = no success message
    std::function<void(const nlohmann::json&)> on_result; // set = show result instead of a fixed message
    std::vector<kaiten::Request> requests; // set = these calls in order instead of method/params
    std::function<void(const std::vector<nlohmann::json>&)> on_results; // set = reads, every answer
    bool clear_plate_after = false;
    const kaiten::ProcessState process = m_process ? *m_process : kaiten::ProcessState{};

    if (action_id == "start_print") {
        // Dedicated multi-stage flow (camera dialog + print->put) - not
        // expressible via the generic KaitenActionJob.
        start_print_with_confirmation();
        return;
    } else if (action_id == "pause") {
        requests = kaiten::process_action_requests(action_id, process);
        if (requests.empty())
            return;
        success_message = _L("Pause command sent to the printer.");
    } else if (action_id == "resume") {
        requests = kaiten::process_action_requests(action_id, process);
        if (requests.empty())
            return;
        success_message = _L("Resume command sent to the printer.");
    } else if (action_id == "cancel") {
        // Destructive -> confirm before sending.
        if (wxMessageDialog(this, _L("Cancel the current print? This cannot be undone."),
                _L("Cancel Print"), wxYES_NO | wxICON_WARNING).ShowModal() != wxID_YES)
            return;
        // The exposed RPC method is "cancel" (kaitenstub.hh). What the
        // firmware calls cancel_process is MachineManager._cancel_process,
        // internal by its leading underscore and never reachable over RPC.
        method = "cancel";
        success_message = _L("Cancel command sent to the printer.");
    } else if (action_id == "copy_logs") {
        wxFileDialog dlg(this, _L("Save the printer logs"), wxEmptyString, "makerbot_logs.zip",
                         "ZIP (*.zip)|*.zip", wxFD_SAVE | wxFD_OVERWRITE_PROMPT);
        if (dlg.ShowModal() != wxID_OK)
            return;
        if (!m_kaiten_worker)
            m_kaiten_worker = std::make_unique<BoostThreadWorker>(nullptr, "kaiten_telemetry_worker");
        std::unique_ptr<PrintHost> logs_host(PrintHost::get_print_host(const_cast<DynamicPrintConfig*>(m_active_config)));
        if (!dynamic_cast<MakerbotLink*>(logs_host.get()))
            return;
        m_kaiten_worker->push(std::make_shared<KaitenLogsJob>(this, std::move(logs_host), m_kaiten_session,
                                                              dlg.GetPath().ToUTF8().data()));
        return;
    } else if (action_id == "info") {
        // Read only: what MakerBot Print shows about a printer. The serial
        // numbers in the answers are not shown and not logged.
        requests = {{"get_system_information", nlohmann::json::object()},
                    {"get_tool_usage_stats", nlohmann::json::object()},
                    {"network_state", nlohmann::json::object()}};
        on_results = [this](const std::vector<nlohmann::json>& r) {
            const nlohmann::json none;
            const kaiten::PrinterInfo p = kaiten::parse_printer_info(r.size() > 0 ? r[0] : none,
                                                                     r.size() > 1 ? r[1] : none,
                                                                     r.size() > 2 ? r[2] : none);
            auto line = [](const wxString& label, const std::string& value) {
                return label + ": " + (value.empty() ? wxString("-") : wxString::FromUTF8(value)) + "\n";
            };
            wxString text = line(_L("Name"), p.name) + line(_L("Type"), p.type) +
                            line(_L("Firmware"), p.firmware) + line(_L("IP address"), p.ip) +
                            line(_L("Connection"), p.connection);
            if (p.has_usage)
                text += wxString::Format(_L("Extruder: %.1f m of filament, %.0f g, %.1f h printing"),
                                         p.distance_mm / 1000., p.mass_g, p.time_s / 3600.);
            wxMessageDialog(this, text, _L("Printer Info"), wxOK | wxICON_INFORMATION).ShowModal();
        };
    } else if (action_id == "acknowledge") {
        // The state the button was enabled for; the telemetry shows the result.
        requests = kaiten::acknowledge_requests(process);
        if (requests.empty())
            return;
    } else if (action_id == "print_again") {
        if (wxMessageDialog(this, _L("Print the last job again?\nMake sure the build plate is empty."),
                _L("Print Again"), wxYES_NO | wxICON_QUESTION).ShowModal() != wxID_YES)
            return;
        // The finished or failed job is acknowledged first, as MakerBot Print
        // does; the plate question of the new job is answered with the
        // confirmation above.
        requests          = kaiten::print_again_requests(process);
        clear_plate_after = true;
        timeout_s         = 10;
        success_message   = _L("The printer prints the last job again.");
    } else if (action_id == "rename") {
        method = "change_machine_name";
        params["machine_name"] = m_pending_rename_name;
    } else if (action_id == "preheat") {
        // Verified against Birdwing firmware 2.6.3.736:
        //   kaitenstub.hh          preheat takes temperature_settings and nothing
        //                          else - a second parameter is answered with
        //                          "invalid params".
        //   preheatprocess.py:20   "Pymachine expects [tool_0, tool_1, platform,
        //                          chamber]", padded with zeros to length 4.
        //   machine_manager.py     only runnable while no process is running.
        // Platform stays 0: no kaiten machine in this fork has a heated build
        // plate - Birdwing and Lava heat the chamber instead.
        const int nozzle_default  = filament_int_option_or_zero("nozzle_temperature");
        const int chamber_default = filament_int_option_or_zero("chamber_temperature");

        // Two extruders? Ask for both nozzles.
        size_t extruder_count = 1;
        if (PresetBundle* pb = wxGetApp().preset_bundle) {
            if (const auto* nd = pb->full_config().option<ConfigOptionFloats>("nozzle_diameter"))
                extruder_count = nd->values.empty() ? 1 : nd->values.size();
        }

        MakerbotPreheatDialog dlg(this, nozzle_default, chamber_default,
                                  extruder_count > 1, chamber_default > 0);
        if (dlg.ShowModal() != wxID_OK)
            return;
        if (dlg.nothing_selected()) {
            wxMessageDialog(this, _L("No heater selected."), _L("Preheat"),
                            wxOK | wxICON_INFORMATION).ShowModal();
            return;
        }

        method = "preheat";
        params["temperature_settings"] = {dlg.nozzle0(), dlg.nozzle1(), 0, dlg.chamber()};
    } else if (action_id == "unload_filament") {
        // RPC confirmed by source-code analysis (conveyor 3.10.1,
        // birdwing.py:2084-2096). The nozzle heats to the temperature of
        // the material first: the one of the filament profile, which the
        // user can change here; 215 C when the profile has none.
        int tool = 0;
        if (m_category == MBDeviceCategory::Lava) {
            wxArrayString extruders;
            extruders.Add(_L("Extruder 1 (Model)"));
            extruders.Add(_L("Extruder 2 (Support)"));
            tool = wxGetSingleChoiceIndex(_L("Unload which extruder?"), _L("Unload Filament"), extruders, this);
            if (tool < 0)
                return;
        }
        int temperature = filament_int_option_or_zero("nozzle_temperature", size_t(tool));
        if (temperature <= 0)
            temperature = 215;
        const long chosen = wxGetNumberFromUser(_L("The nozzle heats up to this temperature, "
                                                   "then the printer pulls the filament out."),
                                                _L("Temperature (\u00b0C):"), _L("Unload Filament"),
                                                temperature, 150, 300, this);
        if (chosen < 0)
            return;
        const kaiten::Request unload = kaiten::unload_request(tool, int(chosen));
        method          = unload.method;
        params          = unload.params;
        timeout_s       = 10;
        success_message = _L("Unloading started. Follow the steps on the printer.");
    } else {
        BOOST_LOG_TRIVIAL(warning) << "MakerbotDevicePanel: unknown action_id '" << action_id << "'";
        return;
    }

    // Step 3: over the SAME worker as telemetry/camera - closes
    // the log-confirmed race on m_kaiten_session.
    if (!m_kaiten_worker)
        m_kaiten_worker = std::make_unique<BoostThreadWorker>(nullptr, "kaiten_telemetry_worker");

    std::unique_ptr<PrintHost> host(PrintHost::get_print_host(const_cast<DynamicPrintConfig*>(m_active_config)));
    if (!dynamic_cast<MakerbotLink*>(host.get())) return;

    std::shared_ptr<KaitenActionJob> job;
    if (requests.empty())
        job = std::make_shared<KaitenActionJob>(this, std::move(host), m_kaiten_session,
                                                method, params, timeout_s, success_message, on_result);
    else
        job = std::make_shared<KaitenActionJob>(this, std::move(host), m_kaiten_session, std::move(requests),
                                                timeout_s, success_message, on_result, clear_plate_after);
    if (on_results)
        job->set_on_results(std::move(on_results));
    // The buttons log one line each. Those that run a process method read
    // the process again first, so that a step answered on the printer in
    // the meantime is not answered a second time.
    if (action_id == "pause" || action_id == "resume" || action_id == "cancel" || action_id == "acknowledge" ||
        action_id == "print_again")
        job->set_action(action_id);
    if (action_id == "pause" || action_id == "resume" || action_id == "acknowledge" || action_id == "print_again")
        job->set_plan([action_id](const kaiten::ProcessState& s) { return kaiten::process_action_requests(action_id, s); },
                      action_id == "acknowledge");
    m_kaiten_worker->push(job);
}



// -----------------------------------------------------------------------------------------
// Telemetry & MJPEG polling logic (only Birdwing/Lava/UltiMaker)
// -----------------------------------------------------------------------------------------
void MakerbotDevicePanel::start_telemetry_polling() {
    if (!m_telemetry_timer.IsRunning()) {
        m_telemetry_timer.Start(2000);
        BOOST_LOG_TRIVIAL(info) << "MakerBot/UltiMaker Telemetry polling routine started.";
    }
    if (!m_camera_timer.IsRunning()) {
        m_camera_timer.Start(1000); // P5c: schnellerer, von Telemetrie entkoppelter Tick
        BOOST_LOG_TRIVIAL(info) << "MakerBot/UltiMaker Camera polling routine started.";
    }
}

void MakerbotDevicePanel::stop_telemetry_polling() {
    if (m_telemetry_timer.IsRunning()) {
        m_telemetry_timer.Stop();
        BOOST_LOG_TRIVIAL(info) << "MakerBot/UltiMaker Telemetry polling routine stopped.";
    }
    if (m_camera_timer.IsRunning()) {
        m_camera_timer.Stop();
        BOOST_LOG_TRIVIAL(info) << "MakerBot/UltiMaker Camera polling routine stopped.";
    }
    if (m_kaiten_worker) {
        // Let the worker stop BEFORE we drop our own reference to the
        // session below. No explicit close() here anymore:
        // if a job is still running, its own shared_ptr copy keeps the
        // session alive until it finishes; the KaitenSession destructor
        // calls close() automatically on THE thread that holds the last
        // reference - never at the same time as a still
        // running call() on the worker thread.
        //
        // No wait_for_idle(): it pumps the worker's pending messages on the
        // GUI thread, so a telemetry result from the previous printer lands
        // in a UI that is being torn down - the segfault in
        // update_telemetry_ui(). Nothing is lost by not waiting; a late
        // result is dropped by the generation check in finalize().
        m_kaiten_worker->cancel_all();
    }
    m_kaiten_session.reset();
}

void MakerbotDevicePanel::set_kaiten_session(std::shared_ptr<KaitenSession> session) {
    if (session != m_kaiten_session)
        m_z_offset_failures = 0; // a new session starts the waits for the Z offset afresh
    m_kaiten_session = std::move(session);
}

void MakerbotDevicePanel::apply_capability_check() {
    m_capability_checked = true;
}

void MakerbotDevicePanel::apply_z_offset_range(double max_mm) {
    // sanity-check the limit (models: 0.4 / 0.8 / 4.0). Fallback 2.0.
    m_z_offset_max_mm = std::max(2.0, (max_mm > 0.0 && max_mm < 50.0) ? max_mm : 2.0);
    const int lim = (int)(m_z_offset_max_mm * 100.0 + 0.5);
    if (m_z_offset_slider) {
        m_z_offset_slider->SetRange(-lim, lim);
        if (m_z_offset_slider->GetValue() >  lim) m_z_offset_slider->SetValue(lim);
        if (m_z_offset_slider->GetValue() < -lim) m_z_offset_slider->SetValue(-lim);
    }
    if (m_z_offset_text && !m_z_offset_typed)
        m_z_offset_text->ChangeValue(wxString::Format("%.2f",
            m_z_offset_slider ? m_z_offset_slider->GetValue() / 100.0 : 0.0));
}

void MakerbotDevicePanel::on_z_offset_timer(wxTimerEvent&) {
    // Send only a move the user made on this printer's slider since its value
    // was loaded from the printer - never a start value - and each move once.
    if (!m_z_offset_slider || !m_z_offset_known || m_z_offset_move_generation != m_ui_generation)
        return;
    if (const std::optional<int> ticks = m_z_offset_slider_state->rest())
        sync_z_offset_to_hardware(*ticks / 100.0);
}

void MakerbotDevicePanel::apply_z_offset_value(double value_mm, bool read) {
    // The end of a read: the next one waits from here, longer after failures.
    m_z_offset_last_read = std::chrono::steady_clock::now();
    m_z_offset_failures  = read ? 0 : m_z_offset_failures + 1;
    m_z_offset_known = read;
    if (!read) {
        // A move waiting to be sent is dropped, as with a value read.
        if (m_z_offset_slider)
            m_z_offset_slider_state->load(m_z_offset_slider->GetValue());
        set_z_offset_controls_enabled(false);
        return;
    }
    const int ticks = (int)std::lround(value_mm * 100.0);
    if (m_z_offset_slider) {
        int t = ticks;
        const int lim = (int)std::lround(m_z_offset_max_mm * 100.0);
        if (t >  lim) t =  lim;
        if (t < -lim) t = -lim;
        m_z_offset_slider->SetValue(t);
        m_z_offset_slider_state->load(t);
    }
    if (!m_z_offset_text)
        return;
    if (m_z_offset_typed) {
        // The typed value stays until Enter sends it or the slider moves.
        BOOST_LOG_TRIVIAL(info) << "MakerbotDevicePanel: the printer reports " << ticks / 100.0
                                << " mm; the field keeps the typed '" << m_z_offset_text->GetValue().ToUTF8().data() << "'";
        return;
    }
    m_z_offset_text->ChangeValue(wxString::Format("%.2f", ticks / 100.0));
    set_z_offset_hint(wxEmptyString, false);
}

// ---------------------------------------------------------------------------
// Cache the firmware version per DEVICE (print_host) in AppConfig - not in the preset:
// PhysicalPrinter has a key whitelist, and a preset can be shared by
// several devices. Notify once on change.
// ---------------------------------------------------------------------------
void MakerbotDevicePanel::apply_firmware_version(const std::string& version)
{
    if (version.empty())
        return;
    if (version == m_firmware_version)
        return;                       // already handled in this session
    m_firmware_version = version;

    std::string host;
    if (m_active_config) {
        if (const auto* opt = m_active_config->option<ConfigOptionString>("print_host"))
            host = opt->value;
    }
    if (host.empty())
        return;

    AppConfig* cfg = wxGetApp().app_config;
    if (!cfg)
        return;
    const std::string previous = cfg->get("makerbot_firmware", host);
    if (!previous.empty() && previous != version) {
        const std::string msg = "MakerBot " + host + ": firmware changed from "
                              + previous + " to " + version + ".";
        if (auto* pl = wxGetApp().plater())
            if (auto* nm = pl->get_notification_manager())
                nm->push_notification(msg);
    }
    if (previous != version)
        cfg->set("makerbot_firmware", host, version);
}

void MakerbotDevicePanel::set_telemetry_error(const std::string& error) {
    if (m_lbl_telemetry_status)
        m_lbl_telemetry_status->SetLabel(wxString::Format(_L("Status: %s"), error.c_str()));
}

bool MakerbotDevicePanel::uses_kaiten() const {
    return m_category == MBDeviceCategory::Birdwing || m_kaiten_method;
}

void MakerbotDevicePanel::set_extruder_lines(const wxString& first, const wxString& second) {
    if (m_lbl_extruder_1) m_lbl_extruder_1->SetLabel(first);
    if (m_lbl_extruder_2) m_lbl_extruder_2->SetLabel(second);
}

void MakerbotDevicePanel::set_extruder_info(const wxString& type_text, const wxString& status_text) {
    if (m_lbl_extruder_type) {
        m_lbl_extruder_type->SetLabel(type_text);
        m_lbl_extruder_type->Refresh();
    }
    if (m_lbl_extruder_1) {
        m_lbl_extruder_1->SetLabel(status_text);
        m_lbl_extruder_1->Refresh();
    }
}

void MakerbotDevicePanel::apply_process_state(const kaiten::ProcessState& state) {
    // What the printer allows in its current process (step, methods,
    // cancellable, can_print_again, error), the fields MakerBot Print reads
    // (utils/printerDetails.js). The decision is kaiten::controls_for().
    if (!m_process)
        m_process = std::make_unique<kaiten::ProcessState>();
    *m_process = state;
    const kaiten::Controls c = kaiten::controls_for(state);
    if (m_btn_pause)       m_btn_pause->Enable(c.pause);
    if (m_btn_resume)      m_btn_resume->Enable(c.resume);
    if (m_btn_cancel)      m_btn_cancel->Enable(c.cancel);
    if (m_btn_acknowledge) m_btn_acknowledge->Enable(c.acknowledge);
    if (m_btn_print_again) m_btn_print_again->Enable(c.print_again);
    if (m_btn_preheat)     m_btn_preheat->Enable(c.idle);
    if (m_btn_unload_fil)  m_btn_unload_fil->Enable(c.idle);
    if (m_btn_start_print) m_btn_start_print->Enable(c.idle);
    if (m_lbl_process_error) {
        const bool show = state.error_code != 0;
        if (show)
            m_lbl_process_error->SetLabel(wxString::Format(
                _L("Printer error %d. Check the printer's display, then press OK."), state.error_code));
        if (show != m_lbl_process_error->IsShown()) {
            m_lbl_process_error->Show(show);
            Layout();
        }
    }
}

void MakerbotDevicePanel::apply_settings(const kaiten::Settings& s) {
    auto show = [](wxCheckBox* box, bool has, bool value) {
        if (!box || !has)
            return;
        box->Enable(true);
        if (box->GetValue() != value)
            box->SetValue(value);
    };
    show(m_chk_sound, s.has_sound, s.sound);
    show(m_chk_slip, s.has_slip, s.slip_detection);
    show(m_chk_analytics, s.has_analytics, s.analytics);
    show(m_chk_reflector, s.has_reflector, s.reflector);
}

void MakerbotDevicePanel::send_setting(const kaiten::Request& request) {
    if (!m_active_config || !uses_kaiten())
        return;
    if (!m_kaiten_worker)
        m_kaiten_worker = std::make_unique<BoostThreadWorker>(nullptr, "kaiten_telemetry_worker");
    std::unique_ptr<PrintHost> host(PrintHost::get_print_host(const_cast<DynamicPrintConfig*>(m_active_config)));
    if (!dynamic_cast<MakerbotLink*>(host.get()))
        return;
    // No message on success: the next telemetry shows the new state.
    m_kaiten_worker->push(std::make_shared<KaitenActionJob>(this, std::move(host), m_kaiten_session,
        std::vector<kaiten::Request>(1, request), 5, wxString()));
}

void MakerbotDevicePanel::set_z_offset_controls_enabled(bool enabled) {
    enabled = enabled && m_z_offset_known; // no controls without the printer's value
    if (m_z_offset_slider) m_z_offset_slider->Enable(enabled);
    if (m_z_offset_text)   m_z_offset_text->Enable(enabled);
}

void MakerbotDevicePanel::on_telemetry_tick(wxTimerEvent& event) {
    if (!m_active_config || m_category == MBDeviceCategory::Legacy) return;

    if (!uses_kaiten()) {
        // Lava/Method (HTTP) and UltiMaker (REST): no confirmed schema -
        // no capture for these families yet.
        if (m_lbl_telemetry_status)
            m_lbl_telemetry_status->SetLabel(_L("Status: Live telemetry not yet implemented for this printer family"));
        return;
    }

    // Step 1 of the GUI-freeze fix: from here on no network call on
    // the GUI thread. Only construct the PrintHost (no network, fast) and
    // push a job onto the worker - which does the actual kaiten
    // call and returns the result via finalize() (GUI thread).
    // Follow-up fix: plain BoostThreadWorker instead of PlaterWorker<BoostThreadWorker>
    // - PlaterWorker wraps every job in a CursorSetterRAII wrapper
    // (hourglass cursor), right for one-off Plater jobs, but with
    // per-second polling a constantly flickering "loading" cursor.
    // we therefore call process_events() ourselves here instead of
    // automatically via wxEVT_IDLE/PAINT.
    if (!m_kaiten_worker)
        m_kaiten_worker = std::make_unique<BoostThreadWorker>(nullptr, "kaiten_telemetry_worker");
    m_kaiten_worker->process_events();

    if (!m_kaiten_worker->is_idle())
        return; // previous tick still running (printer responds slowly) - skip this tick

    std::unique_ptr<PrintHost> host(PrintHost::get_print_host(const_cast<DynamicPrintConfig*>(m_active_config)));
    if (!dynamic_cast<MakerbotLink*>(host.get()))
        return; // should not happen due to the category check above

    // A Z offset the printer did not report yet is asked for again while the
    // printer is idle. The wait counts from the end of the last read and grows
    // with each failure - 5 s, 30 s, then 60 s - so a printer that never
    // answers does not stall the telemetry. The is_idle() check above keeps
    // it to one read at a time.
    bool reread_z = false;
    if (m_category == MBDeviceCategory::Birdwing && m_capability_checked && !m_z_offset_known &&
        m_z_offset_slider && m_process && !m_process->active) {
        const std::chrono::seconds wait = m_z_offset_failures <= 1 ? std::chrono::seconds(5) :
                                          m_z_offset_failures == 2 ? std::chrono::seconds(30) :
                                                                     std::chrono::seconds(60);
        reread_z = std::chrono::steady_clock::now() - m_z_offset_last_read >= wait;
    }
    auto job = std::make_shared<KaitenTelemetryJob>(this, std::move(host), m_kaiten_session, m_capability_checked,
                                                    m_category == MBDeviceCategory::Lava, reread_z);
    m_kaiten_worker->push(job);
}

void MakerbotDevicePanel::apply_camera_frame(const wxImage& img) {
    if (!img.IsOk()) return;
    // (1)/(2) Scale the live image to double size (one spot -> applies to
    // both live and zoom path, since both use m_raw_camera_frame).
    if (img.GetWidth() > 0 && img.GetHeight() > 0) {
        wxImage scaled = img.Copy();
        scaled.Rescale(img.GetWidth() * 2, img.GetHeight() * 2, wxIMAGE_QUALITY_HIGH);
        m_raw_camera_frame = scaled;
    } else {
        m_raw_camera_frame = img;
    }
    // Apply zoom (like on_zoom_changed), otherwise show 1:1. Zoom state
    // is read fresh here (GUI thread, at apply time) instead of
    // being passed at job start - avoids a 1s-stale zoom value.
    if (m_zoom_slider && m_zoom_slider->GetValue() > 100) {
        wxCommandEvent dummy;
        on_zoom_changed(dummy);
    } else if (m_camera_bitmap) {
        m_camera_bitmap->SetBitmap(wxBitmap(m_raw_camera_frame));
        m_camera_bitmap->Refresh();
    }
}

void MakerbotDevicePanel::on_camera_tick(wxTimerEvent& event) {
    // P5c: own 1s tick, decoupled from the 2s telemetry.
    // Step 2 of the GUI-freeze fix: no more network call on the
    // GUI thread - push a job onto the SAME worker as telemetry,
    // so the two can never open a session at the same time.
    if (!m_active_config || m_category != MBDeviceCategory::Birdwing) return;
    if (!m_camera_bitmap) return;

    if (!m_kaiten_worker)
        m_kaiten_worker = std::make_unique<BoostThreadWorker>(nullptr, "kaiten_telemetry_worker");
    m_kaiten_worker->process_events();

    if (!m_kaiten_worker->is_idle())
        return; // telemetry or previous camera job still running - skip this tick

    std::unique_ptr<PrintHost> host(PrintHost::get_print_host(const_cast<DynamicPrintConfig*>(m_active_config)));
    if (!dynamic_cast<MakerbotLink*>(host.get()))
        return;

    auto job = std::make_shared<KaitenCameraJob>(this, std::move(host), m_kaiten_session);
    m_kaiten_worker->push(job);
}

static wxString mb_fmt_hms(int s) {
    if (s < 0) return wxString();
    int h = s / 3600, m = (s % 3600) / 60, sec = s % 60;
    if (h > 0) return wxString::Format("%d:%02d:%02d", h, m, sec);
    return wxString::Format("%02d:%02d", m, sec);
}

void MakerbotDevicePanel::update_telemetry_ui(const std::string& status, int temp_ext, int temp_bed, int progress, int elapsed_s, int remaining_s) {
    if (m_lbl_telemetry_temp) {
        if (temp_ext >= 0)
            m_lbl_telemetry_temp->SetLabel(wxString::Format(_L("%d \u00b0C"), temp_ext));
        else
            m_lbl_telemetry_temp->SetLabel(_L("-- \u00b0C"));
        m_lbl_telemetry_temp->Refresh();
    }
    if (m_lbl_telemetry_temp_chamber) {
        if (temp_bed >= 0)
            m_lbl_telemetry_temp_chamber->SetLabel(wxString::Format(_L("%d \u00b0C"), temp_bed));
        else
            m_lbl_telemetry_temp_chamber->SetLabel(_L("-- \u00b0C"));
        m_lbl_telemetry_temp_chamber->Refresh();
    }
    if (m_lbl_telemetry_status) {
        m_lbl_telemetry_status->SetLabel(wxString::Format(_L("Status: %s"), status.c_str()));
        m_lbl_telemetry_status->Refresh();
    }
    if (m_progress_donut) {
        static_cast<ProgressDonut*>(m_progress_donut)->set_progress(progress);
    }
    if (m_lbl_telemetry_progress) {
        if (progress >= 0)
            m_lbl_telemetry_progress->SetLabel(wxString::Format(_L("Progress: %d%%"), progress));
        else
            m_lbl_telemetry_progress->SetLabel(_L("Progress: --"));
        m_lbl_telemetry_progress->Refresh();
    }
    if (m_lbl_time_remaining) {
        wxString t;
        if (remaining_s >= 0)      t = wxString::Format(_L("Remaining: %s"), mb_fmt_hms(remaining_s));
        else if (elapsed_s >= 0)   t = wxString::Format(_L("Elapsed: %s"), mb_fmt_hms(elapsed_s));
        m_lbl_time_remaining->SetLabel(t);
        m_lbl_time_remaining->Refresh();
    }
}

} // namespace GUI
} // namespace Slic3r
