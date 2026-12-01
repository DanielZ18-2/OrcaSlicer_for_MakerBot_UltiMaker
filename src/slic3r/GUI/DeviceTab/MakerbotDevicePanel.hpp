#ifndef slic3r_MakerbotDevicePanel_hpp_
#define slic3r_MakerbotDevicePanel_hpp_

#include <wx/panel.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/statbmp.h>
#include <wx/slider.h>
#include <wx/textctrl.h>
#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/timer.h>
#include <wx/image.h>
#include <chrono>
#include <memory>
#include <cstdint>

namespace Slic3r {

class DynamicPrintConfig;
class KaitenSession;
namespace kaiten { struct ProcessState; struct Settings; struct Request; class ZOffsetSlider; }

namespace GUI {

class Worker;             // Jobs/Worker.hpp - offloads kaiten calls from the GUI thread
class KaitenTelemetryJob; // defined in MakerbotDevicePanel.cpp, needs friend access
class KaitenCameraJob;    // ditto - for the camera tick (step 2)
class KaitenLogsJob;      // copies the printer logs into a file

// Which of the four supported MakerBot/UltiMaker printer families is
// currently active - determines which UI sections make sense at all:
//   Legacy     Cupcake...Replicator 2X: USB/serial only, no network,
//              no camera, no RPC. Needs avrdude firmware flash.
//   Birdwing   Z18 & co: SSL/kaiten RPC, smart extruder, camera.
//   Lava       Method/Sketch: HTTP-RPC, dual extrusion (model/support), camera.
//   UltiMaker  S-line/Cura family: REST-API, usually dual extrusion.
enum class MBDeviceCategory { Legacy, Birdwing, Lava, UltiMaker };

class MakerbotDevicePanel : public wxPanel {
private:
    // --- UI Layout Containers ---
    wxBoxSizer* m_main_sizer;
    wxBoxSizer* m_col_left  = nullptr;  // left column (camera)
    wxBoxSizer* m_col_right = nullptr;  // right column (status/Z-offset/control)
    wxStaticBoxSizer* m_extruder_info_sizer = nullptr;

    // --- Webcam & digital zoom (Birdwing/Lava/UltiMaker only) ---
    wxStaticBitmap* m_camera_bitmap   = nullptr;
    wxSlider*       m_zoom_slider     = nullptr;
    wxImage         m_raw_camera_frame;

    // --- Global Z-offset calibration (Birdwing/Lava/UltiMaker only) ---
    wxSlider*   m_z_offset_slider = nullptr;
    double      m_z_offset_max_mm = 2.0; // from get_available_z_offset_adjustment
    // Debounced send of a slider move: a member with a fixed id, bound once
    // in the constructor and stopped before each rebuild. A timer created per
    // rebuild outlived its slider and could send the next printer's start
    // value (0.00 mm).
    static const int ID_Z_OFFSET_TIMER = wxID_HIGHEST + 103;
    wxTimer     m_z_offset_send_timer;
    bool        m_z_offset_known = false;          // the printer's value was read since the rebuild
    std::unique_ptr<kaiten::ZOffsetSlider> m_z_offset_slider_state; // its last value, a move waiting to be sent
    uint64_t    m_z_offset_move_generation = 0;    // UI generation of that move
    std::chrono::steady_clock::time_point m_z_offset_last_read{}; // end of the last read
    int         m_z_offset_failures = 0;           // reads in a row without a value
    wxTextCtrl* m_z_offset_text   = nullptr;
    // Why a typed value was not sent, under the slider; empty and hidden otherwise.
    wxStaticText* m_z_offset_hint = nullptr;
    bool        m_z_offset_typed = false;          // the field holds a value typed but not sent
    bool        m_z_offset_marked = false;         // the field carries the mark of such a value
    wxColour    m_z_offset_field_bg, m_z_offset_field_fg; // its own colours, kept while marked

    // --- Telemetry & extruder information (all families, content varies) ---
    wxStaticText* m_lbl_extruder_1        = nullptr; // value field: "Smart Extruder status"
    wxStaticText* m_lbl_extruder_type     = nullptr; // value field: "Smart Extruder Type installed"
    wxStaticText* m_lbl_extruder_2        = nullptr;
    wxStaticText* m_lbl_telemetry_temp    = nullptr; // value field: "Current Nozzle temperature"
    wxStaticText* m_lbl_telemetry_temp_chamber = nullptr; // value field: "Current Printer Chamber temperature"
    wxStaticText* m_lbl_telemetry_status  = nullptr; // value field: "Current printer operation status" (no prefix anymore)
    wxStaticText* m_lbl_telemetry_progress= nullptr;
    wxStaticText* m_lbl_time_remaining    = nullptr; // remaining time under the donut
    wxPanel*      m_progress_donut       = nullptr; // ProgressDonut* (Cast in .cpp)

    // --- Hardware controls (Birdwing/Lava/UltiMaker only) ---
    wxButton* m_btn_pause       = nullptr;
    wxButton* m_btn_resume      = nullptr;
    wxButton* m_btn_cancel      = nullptr;
    wxButton* m_btn_rename      = nullptr;
    wxButton* m_btn_info        = nullptr;
    wxButton* m_btn_logs        = nullptr;
    std::string m_pending_rename_name; // short-lived scratch buffer for "rename"
    wxButton* m_btn_preheat     = nullptr;
    wxButton* m_btn_unload_fil  = nullptr;
    wxButton* m_btn_start_print = nullptr;
    wxButton* m_btn_acknowledge = nullptr; // "OK" after an error or the end of a print
    wxButton* m_btn_print_again = nullptr;
    wxStaticText* m_lbl_process_error = nullptr;
    // The last current_process from telemetry: what "OK" and "Print Again" send.
    std::unique_ptr<kaiten::ProcessState> m_process;
    // Printer settings: each box shows what the printer reports and sends a change at once.
    wxCheckBox* m_chk_sound     = nullptr;
    wxCheckBox* m_chk_slip      = nullptr;
    wxCheckBox* m_chk_analytics = nullptr;
    wxCheckBox* m_chk_reflector = nullptr;

    // --- Background Tasks & State ---
    // P5c: explicit timer IDs so the wxEVT_TIMER bind routes both timers
    // (telemetry 2s, camera 1s) cleanly to different handlers
    // instead of both to the same one (wxID_ANY would be a wildcard match
    // that would also catch the other timer's events).
    static const int ID_TELEMETRY_TIMER = wxID_HIGHEST + 101;
    static const int ID_CAMERA_TIMER    = wxID_HIGHEST + 102;
    wxTimer m_telemetry_timer;
    wxTimer m_camera_timer; // P5c: own 1s tick just for the camera image
    const DynamicPrintConfig* m_active_config;
    MBDeviceCategory m_category = MBDeviceCategory::Legacy;
    // A Method or Method X: Lava, but on the kaiten path like a Birdwing
    // (MakerbotLink kaiten::Channel::Method). Not tested on a printer.
    bool m_kaiten_method = false;
    bool m_sketch        = false; // Sketch family: prints via the MakerBot cloud or a USB stick

    // Raised on every UI rebuild. A background job records the value it
    // started with and drops its result in finalize() once the value has
    // moved on, because every widget it would write to is gone by then.
    uint64_t m_ui_generation = 0;

    // A rebuild must never run inside another rebuild: the outer call still
    // holds pointers into the widget tree the inner one would destroy.
    bool m_rebuilding_ui = false;

    // Persistent plaintext kaiten session (port 9999, Birdwing only - see
    // MakerbotLink.hpp/.cpp). Opened lazily on the first telemetry tick,
    // closed in stop_telemetry_polling()/destructor.
    std::shared_ptr<KaitenSession> m_kaiten_session;
    std::string m_firmware_version;          // last reported firmware version
    bool m_capability_checked = false;      // reset whenever a new session opens

    // tool_id from the last telemetry (toolheads.extruder[0].tool_id),
    // a direct key into the smart-extruder name table. Not yet
    // coupled to the prepare-tab preselection - the widget for it is still
    // missing. -1 = no telemetry received yet.
    int m_current_toolhead_id = -1;

    // Step 1 of the GUI-freeze fix: telemetry kaiten calls now run
    // on their own worker thread instead of synchronously in the timer tick. Declared AFTER
    // m_kaiten_session so the worker is torn down BEFORE the
    // session (reverse declaration order) - no
    // running job may write to it after the session is destroyed.
    // The camera tick (P5c) stays synchronous for now - follows as the next step.
    std::unique_ptr<Worker> m_kaiten_worker;
    friend class KaitenTelemetryJob;
    friend class KaitenCameraJob;
    friend class KaitenActionJob;
    friend class KaitenPrintJob;
    friend class KaitenLogsJob;

    // --- Event Handlers ---
    void on_zoom_changed(wxCommandEvent& event);
    void on_telemetry_tick(wxTimerEvent& event);
    void on_camera_tick(wxTimerEvent& event); // P5c: own camera tick (1s)
    void on_z_offset_timer(wxTimerEvent& event); // debounced Z offset send

    // --- Helper Methods ---
    static MBDeviceCategory category_for_config(const DynamicPrintConfig& config);
    bool ensure_kaiten_session(std::string& error); // lazily opens m_kaiten_session
    void sync_z_offset_to_hardware(double offset_mm);
    void read_back_z_offset(double sent_mm); // shows the value the printer took
    void set_z_offset_hint(const wxString& text, bool error); // error: the field is marked too
    void execute_printer_action(const std::string& action_id);
    void start_print_with_confirmation(); // print->put after build-plate confirmation
    void update_telemetry_ui(const std::string& status, int temp_ext, int temp_bed, int progress, int elapsed_s, int remaining_s);

    // Write accessors for KaitenTelemetryJob::finalize() (runs on the
    // GUI thread) - the job itself never touches a wx widget directly.
    void set_kaiten_session(std::shared_ptr<KaitenSession> session);
    void apply_capability_check();
    void apply_z_offset_range(double max_mm); // slider limit per model (B1)
    // Mirror the firmware value into the UI; read = false: the printer did not
    // tell it, and the controls stay off instead of offering 0.00 as its value.
    void apply_z_offset_value(double value_mm, bool read = true);
    void apply_firmware_version(const std::string& version); // cache version + report change
    void set_telemetry_error(const std::string& error);
    void set_extruder_info(const wxString& type_text, const wxString& status_text);
    void set_extruder_lines(const wxString& first, const wxString& second); // two extruders
    bool uses_kaiten() const; // Birdwing, Method, Method X
    void set_z_offset_controls_enabled(bool enabled);
    void apply_process_state(const kaiten::ProcessState& state); // buttons, error line
    void apply_settings(const kaiten::Settings& settings);
    void send_setting(const kaiten::Request& request);
    void apply_camera_frame(const wxImage& img); // for KaitenCameraJob::finalize()

    // UI builder methods - one per section, each called only when the
    // active category actually supports it.
    void build_camera_section();
    void build_z_offset_section();
    void build_extruder_and_telemetry_section();
    void build_hardware_controls_section();
    void build_legacy_static_info_section();

public:
    MakerbotDevicePanel(wxWindow* parent);
    ~MakerbotDevicePanel() override;

    // Rebuilds the UI dynamically based on the selected printer's category
    void update_ui_for_printer(const DynamicPrintConfig& config);

    // Manage background network requests for live data (no-op for Legacy:
    // Cupcake...Replicator 2X have no network connection in this architecture)
    void start_telemetry_polling();
    void stop_telemetry_polling();
};

} // namespace GUI
} // namespace Slic3r

#endif // slic3r_MakerbotDevicePanel_hpp_