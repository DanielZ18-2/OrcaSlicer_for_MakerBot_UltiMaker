// MakerBot / UltiMaker Fork - Wi-Fi setup over USB for Birdwing printers.
// Flow: find the printer on USB -> handshake (retry while it boots) ->
// network_state -> wifi_scan -> wifi_connect(path, password) -> wait for an
// address -> check that the printer answers on that address (TCP 9999,
// handshake) -> hand the address to the Physical Printer dialog.
// The password is never logged and never stored. The copies this code
// holds (job, request, parameters) are wiped after use, as far as it goes:
// copies inside lambdas, the JSON library and the USB buffers stay in
// memory until it is reused.

#include "MakerbotUsbWifiDialog.hpp"
#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"

#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/choice.h>
#include <wx/listbox.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>

#include <boost/log/trivial.hpp>

#include <chrono>
#include <thread>

namespace Slic3r {
namespace GUI {

using nlohmann::json;

namespace {

constexpr int HANDSHAKE_WAIT_S   = 90;     // printer still booting
constexpr int CONNECT_TIMEOUT_MS = 180000; // kaiten: up to 120 s D-Bus connect, then waits for the state
constexpr int SHORT_CALL_MS      = 10000;  // network_state, wifi_enable, get_authorized
constexpr int IP_WAIT_S          = 30;

std::string json_str(const json& j, const char* key)
{
    if (!j.is_object())
        return {};
    auto it = j.find(key);
    return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string();
}

// Sleeps in small steps so a closed dialog ends the job quickly.
bool pause_while_alive(const std::shared_ptr<std::atomic<bool>>& alive, int ms)
{
    for (int t = 0; t < ms && *alive; t += 100)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    return *alive;
}

// Runs `ui` on the GUI thread if the dialog still exists. Jobs and the
// session's reader call this with their own copy of `alive`, never through
// the dialog object, which may already be gone when a detached job ends;
// at the end of the program wxTheApp may be gone as well.
void post_ui(const std::shared_ptr<std::atomic<bool>>& alive, std::function<void()> ui)
{
    if (!*alive || !wxTheApp)
        return;
    wxTheApp->CallAfter([alive, ui] {
        if (*alive)
            ui();
    });
}

// The session's errors are English, for the log. The kinds a user meets
// once the printer answered get a translated sentence; the technical rest
// (an operating system message) stays as it is. `timeout_ms` is the time
// limit of the call that failed.
wxString usb_error_text(const std::string& error, int timeout_ms)
{
    std::string detail;
    switch (kaiten_usb_error_kind(error, detail)) {
    case KaitenUsbErrorKind::NoAnswer:
        return wxString::Format(_L("The printer did not answer within %d seconds."), timeout_ms / 1000);
    case KaitenUsbErrorKind::WriteTimeout:
        return wxString::Format(_L("The printer did not answer within %d seconds."), KAITEN_USB_WRITE_TIMEOUT_MS / 1000);
    case KaitenUsbErrorKind::Disconnected:
        return _L("The USB connection to the printer was lost.");
    case KaitenUsbErrorKind::WriteFailed:
        return wxString::Format(_L("Sending to the printer over USB failed and the connection was closed (%s). "
                                   "Click \"Search\" to connect again."),
                                from_u8(detail));
    case KaitenUsbErrorKind::ReadFailing:
        return wxString::Format(_L("Reading from the printer over USB keeps failing (%s). Check the USB cable, "
                                   "then click \"Search\" again."),
                                from_u8(detail));
    case KaitenUsbErrorKind::Other:
        break;
    }
    return wxString::Format(_L("Error: %s"), from_u8(error));
}

} // namespace

MakerbotUsbWifiDialog::MakerbotUsbWifiDialog(wxWindow* parent)
    : wxDialog(parent, wxID_ANY, _L("MakerBot: Set up Wi-Fi via USB"), wxDefaultPosition, wxDefaultSize,
               wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
{
    SetFont(wxGetApp().normal_font());
    const int em = wxGetApp().em_unit();

    auto* intro = new wxStaticText(this, wxID_ANY,
        _L("Connect the printer with a USB cable to this computer: on the printer, use the USB port for "
           "computers, not the USB stick port. Switch the printer on, wait until it has started, then click "
           "\"Search\"."));
    intro->Wrap(56 * em);
    // Windows and macOS: built from the documentation and the original
    // software, but not yet run against a printer.
    wxStaticText* untested = nullptr;
    if (kaiten_usb_platform_supported() && !kaiten_usb_platform_tested()) {
        untested = new wxStaticText(this, wxID_ANY,
            _L("Wi-Fi setup via USB has not been tested on this operating system yet. If it does not work, "
               "connect the printer with a network cable instead."));
        untested->Wrap(56 * em);
    }

    auto* device_label = new wxStaticText(this, wxID_ANY, _L("Printer:"));
    m_device     = new wxChoice(this, wxID_ANY);
    m_btn_search = new wxButton(this, wxID_ANY, _L("Search"));

    m_status = new wxStaticText(this, wxID_ANY, wxEmptyString);
    m_commands = new wxTextCtrl(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(56 * em, 8 * em),
                                wxTE_MULTILINE | wxTE_READONLY | wxTE_DONTWRAP);
    m_commands->Hide();

    auto* nets_label = new wxStaticText(this, wxID_ANY, _L("Wi-Fi networks:"));
    m_networks = new wxListBox(this, wxID_ANY, wxDefaultPosition, wxSize(56 * em, 14 * em));

    auto* pw_label   = new wxStaticText(this, wxID_ANY, _L("Password:"));
    m_password       = new wxTextCtrl(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(30 * em, -1), wxTE_PASSWORD);
    m_password_plain = new wxTextCtrl(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(30 * em, -1));
    m_password_plain->Hide();
    m_show_password  = new wxCheckBox(this, wxID_ANY, _L("Show password"));

    m_btn_scan    = new wxButton(this, wxID_ANY, _L("Scan networks"));
    m_btn_enable  = new wxButton(this, wxID_ANY, _L("Switch Wi-Fi on"));
    m_btn_connect = new wxButton(this, wxID_ANY, _L("Connect"));
    m_btn_pair    = new wxButton(this, wxID_ANY, _L("Pair over USB"));
    m_btn_apply   = new wxButton(this, wxID_OK, _L("Use this IP address"));
    auto* close   = new wxButton(this, wxID_CANCEL, _L("Close"));
    m_btn_enable->Hide();
    m_btn_pair->SetToolTip(_L("Pairs Orca Slicer with this printer over the USB cable, without confirming on the "
                              "printer display. The pairing is saved together with the IP address."));
    m_btn_pair->Hide();

    auto* device_row = new wxBoxSizer(wxHORIZONTAL);
    device_row->Add(device_label, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, em / 2);
    device_row->Add(m_device, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, em / 2);
    device_row->Add(m_btn_search, 0, wxALIGN_CENTER_VERTICAL);

    auto* pw_row = new wxBoxSizer(wxHORIZONTAL);
    pw_row->Add(pw_label, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, em / 2);
    pw_row->Add(m_password, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, em / 2);
    pw_row->Add(m_password_plain, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, em / 2);
    pw_row->Add(m_show_password, 0, wxALIGN_CENTER_VERTICAL);

    auto* action_row = new wxBoxSizer(wxHORIZONTAL);
    action_row->Add(m_btn_scan, 0, wxRIGHT, em / 2);
    action_row->Add(m_btn_enable, 0, wxRIGHT, em / 2);
    action_row->Add(m_btn_connect, 0);

    auto* bottom_row = new wxBoxSizer(wxHORIZONTAL);
    bottom_row->Add(m_btn_pair, 0);
    bottom_row->AddStretchSpacer(1);
    bottom_row->Add(m_btn_apply, 0, wxRIGHT, em / 2);
    bottom_row->Add(close, 0);

    auto* main = new wxBoxSizer(wxVERTICAL);
    main->Add(intro, 0, wxALL | wxEXPAND, em);
    if (untested)
        main->Add(untested, 0, wxLEFT | wxRIGHT | wxBOTTOM | wxEXPAND, em);
    main->Add(device_row, 0, wxLEFT | wxRIGHT | wxEXPAND, em);
    main->Add(m_status, 0, wxALL | wxEXPAND, em);
    main->Add(m_commands, 0, wxLEFT | wxRIGHT | wxEXPAND, em);
    main->Add(nets_label, 0, wxLEFT | wxRIGHT | wxTOP, em);
    main->Add(m_networks, 1, wxLEFT | wxRIGHT | wxEXPAND, em);
    main->Add(pw_row, 0, wxALL | wxEXPAND, em);
    main->Add(action_row, 0, wxLEFT | wxRIGHT, em);
    main->Add(bottom_row, 0, wxALL | wxEXPAND, em);
    SetSizerAndFit(main);

    m_btn_search->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { search_devices(); });
    m_btn_pair->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { pair_over_usb(); });
    m_device->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) {
        const int sel = m_device->GetSelection();
        if (sel != wxNOT_FOUND)
            open_device(size_t(sel));
    });
    m_btn_scan->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { scan_networks(); });
    m_btn_enable->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { enable_wifi(); });
    m_btn_connect->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { connect_selected(); });
    m_networks->Bind(wxEVT_LISTBOX, [this](wxCommandEvent&) { update_buttons(); });
    m_networks->Bind(wxEVT_LISTBOX_DCLICK, [this](wxCommandEvent&) { m_password->SetFocus(); });
    m_show_password->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) {
        const bool show = m_show_password->GetValue();
        wxTextCtrl* from = show ? m_password : m_password_plain;
        wxTextCtrl* to   = show ? m_password_plain : m_password;
        to->ChangeValue(from->GetValue());
        from->ChangeValue(wxEmptyString);
        from->Hide();
        to->Show();
        Layout();
    });
    Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent& e) {
        clear_password();
        close_session();
        e.Skip();
    });

    wxGetApp().UpdateDlgDarkUI(this);
    update_buttons();
    search_devices();
}

MakerbotUsbWifiDialog::~MakerbotUsbWifiDialog()
{
    *m_alive = false;
    close_session();
    m_pairing.clear();
    // A running job only holds its own copies (session, strings); it ends
    // on its own once the session is closed. Never block the GUI on it.
    if (m_worker.joinable())
        m_worker.detach();
}

void MakerbotUsbWifiDialog::run_job(std::function<void()> job)
{
    if (m_busy)
        return;
    m_busy = true;
    update_buttons();
    if (m_worker.joinable())
        m_worker.join(); // the previous job has finished: m_busy was false
    auto alive = m_alive;
    // Moved, not copied: the job may hold a password (connect_selected).
    m_worker = std::thread([this, alive, job = std::move(job)] {
        job();
        post_ui(alive, [this] {
            m_busy = false;
            update_buttons();
        });
    });
}

void MakerbotUsbWifiDialog::set_status(const wxString& text, bool error)
{
    m_status->SetLabel(text);
    m_status->SetForegroundColour(error ? wxColour(220, 60, 60) : GetForegroundColour());
    m_status->Wrap(56 * wxGetApp().em_unit());
    Layout();
    Fit();
}

void MakerbotUsbWifiDialog::show_commands(const wxString& commands)
{
    m_commands->ChangeValue(commands);
    m_commands->Show(!commands.IsEmpty());
    Layout();
    Fit();
}

void MakerbotUsbWifiDialog::update_buttons()
{
    const bool open = m_session && m_session->alive();
    m_btn_search->Enable(!m_busy);
    m_device->Enable(!m_busy && m_devices.size() > 1);
    m_btn_scan->Enable(!m_busy && open && !m_wifi_off);
    m_btn_enable->Show(m_wifi_off);
    m_btn_enable->Enable(!m_busy && open);
    m_btn_connect->Enable(!m_busy && open && m_networks->GetSelection() != wxNOT_FOUND);
    m_btn_apply->Enable(!m_busy && !m_result_ip.empty());
    m_btn_pair->Show(m_pair_offered);
    m_btn_pair->Enable(!m_busy && open);
    Layout();
}

std::string MakerbotUsbWifiDialog::take_pairing()
{
    // Only the pairing of the printer whose address selected_ip() is.
    std::string token = m_pairing.token(m_iserial);
    m_pairing.clear();
    return token;
}

void MakerbotUsbWifiDialog::show_paired()
{
    if (m_result_ip.empty() && m_state.valid && !m_state.ip.empty())
        m_result_ip = m_state.ip; // the printer's own address, reported over this cable
    set_status(m_result_ip.empty() ?
                   _L("Paired over USB. Connect the printer to a network: the pairing is saved together "
                      "with its IP address.") :
                   _L("Paired over USB. Click \"Use this IP address\" to save the address and the pairing."));
    update_buttons();
}

void MakerbotUsbWifiDialog::pair_over_usb()
{
    if (m_busy || !m_session || !m_session->alive() || !m_pair_offered)
        return;
    const std::string printer = m_iserial;
    if (m_pairing.has(printer)) {
        show_paired(); // a second click: no second pair on the printer
        return;
    }
    set_status(_L("Pairing over USB..."));
    auto alive   = m_alive;
    auto session = m_session;
    run_job([this, alive, session, printer] {
        // add_local_auth adds one more (secret, code) pair to the printer's
        // account "OrcaSlicer"; earlier pairs and the button pairing stay valid.
        std::string secret = kaiten_make_client_secret();
        json        params = json::array({ KAITEN_PAIRING_USERNAME, secret });
        json        resp;
        std::string err;
        const bool  answered = session->call("add_local_auth", params, resp, err, 15000);
        kaiten_wipe(params[1].get_ref<std::string&>());
        std::string code;
        if (answered && resp.contains("result") && resp["result"].is_string()) {
            code = resp["result"].get<std::string>();
            kaiten_wipe(resp["result"].get_ref<std::string&>());
        }
        if (!kaiten_local_code_plausible(code)) {
            kaiten_wipe(secret);
            kaiten_wipe(code);
            const std::string why = !answered ? err :
                                    kaiten_response_error_code(resp) != 0 ? kaiten_response_error_message(resp) :
                                                                            std::string("unexpected answer");
            post_ui(alive, [this, why] {
                set_status(wxString::Format(_L("Pairing over USB did not work (%s). Nothing was changed; pairing over "
                                               "the network with a confirmation on the printer works as before."),
                                            from_u8(why)), true);
            });
            return;
        }
        auto token = std::make_shared<std::string>(secret + ":" + code);
        kaiten_wipe(secret);
        kaiten_wipe(code);
        post_ui(alive, [this, token, printer] {
            m_pairing.store(printer, *token);
            show_paired();
        });
    });
}

void MakerbotUsbWifiDialog::close_session()
{
    // The pairing stays for this dialog (one pair per printer); take_pairing()
    // hands it out only for the printer it belongs to.
    m_pair_offered = false;
    if (m_session) {
        m_session->stop(); // wakes a waiting call; the USB interface goes back to the system
        m_session.reset();
    }
}

std::string MakerbotUsbWifiDialog::password_value() const
{
    const wxTextCtrl* ctrl = m_show_password->GetValue() ? m_password_plain : m_password;
    return into_u8(ctrl->GetValue());
}

void MakerbotUsbWifiDialog::clear_password()
{
    m_password->ChangeValue(wxEmptyString);
    m_password_plain->ChangeValue(wxEmptyString);
}

wxString MakerbotUsbWifiDialog::state_text(const KaitenNetworkState& st) const
{
    if (st.state == "wifi")
        return wxString::Format(_L("Currently connected to Wi-Fi \"%s\", IP address %s."),
                                from_u8(st.name), from_u8(st.ip));
    if (st.state == "ethernet")
        return wxString::Format(_L("Currently connected by network cable, IP address %s."), from_u8(st.ip));
    return _L("Currently not connected to any network.");
}

wxString MakerbotUsbWifiDialog::error_text(const json& response) const
{
    // Codes: kaiten/dbus.py (50-56, 99) and kaiten/jsonrpc.py (-32xxx).
    switch (kaiten_response_error_code(response)) {
    case 50:
    case 99: return _L("The list of Wi-Fi networks changed in the meantime. Please scan again.");
    case 51: return _L("This network needs a password.");
    case 52: return _L("The password is wrong.");
    case 53:
    case 54: return _L("The printer cannot find this network.");
    case 55: return wxString::Format(_L("Wi-Fi error: %s"), from_u8(kaiten_response_error_message(response)));
    case 56: return _L("The printer is in Wi-Fi setup by phone (it shows its own hotspot). Cancel the Wi-Fi setup on the printer display, then click \"Search\" again.");
    default: return wxString::Format(_L("Error: %s"), from_u8(kaiten_response_error_message(response)));
    }
}

void MakerbotUsbWifiDialog::search_devices()
{
    if (m_busy)
        return;
    close_session();
    m_found.clear();
    m_networks->Clear();
    m_device->Clear();
    m_result_ip.clear();
    m_wifi_off = false;
    show_commands(wxEmptyString);

    if (!kaiten_usb_platform_supported()) {
        set_status(_L("Wi-Fi setup via USB is not available on this system yet. Connect the printer with a "
                      "network cable, or set up Wi-Fi under Linux."), true);
        m_devices.clear();
        update_buttons();
        return;
    }
    m_devices = kaiten_usb_enumerate();
    for (const KaitenUsbDeviceInfo& d : m_devices) {
        wxString label = from_u8(d.model);
        if (!d.serial_tail.empty())
            label += " (..." + from_u8(d.serial_tail) + ")";
        m_device->Append(label);
    }
    if (m_devices.empty()) {
        set_status(_L("No MakerBot printer found on USB. Check that the printer is switched on and has finished "
                      "starting, that the cable is in the printer's USB port for computers, and that it is plugged "
                      "into this computer directly rather than into a dock or hub."), true);
        update_buttons();
        return;
    }
    // Prefer a printer this user may open.
    size_t pick = 0;
    for (size_t i = 0; i < m_devices.size(); ++i)
        if (m_devices[i].accessible && m_devices[i].usable()) {
            pick = i;
            break;
        }
    m_device->SetSelection(int(pick));
    open_device(pick);
}

void MakerbotUsbWifiDialog::on_open_failed(KaitenUsbTransport::OpenError kind, const std::string& error)
{
    using E = KaitenUsbTransport::OpenError;
    if (kind == E::Permission) {
#ifdef _WIN32
        // No user permissions for USB devices on Windows: the driver decides.
        set_status(wxString::Format(_L("Windows has not loaded a usable driver for this printer (driver: %s). "
                                       "Unplug the USB cable, wait 10 seconds and plug it in again. If a different "
                                       "driver was installed for the printer, for example with Zadig, remove it in "
                                       "the Device Manager so that Windows can load WinUSB."),
                                    from_u8(error)), true);
#elif defined(__APPLE__)
        set_status(wxString::Format(_L("macOS does not allow access to the printer over USB (%s)."), from_u8(error)),
                   true);
#else
        set_status(_L("The printer was found, but this user may not access it. Run these commands once in a "
                      "terminal (your password is needed), then unplug and reconnect the USB cable and click "
                      "\"Search\" again. Instead, adding yourself to the group \"lp\" also works after logging "
                      "in again (last line)."), true);
        show_commands(from_u8(kaiten_usb_udev_commands() + "\n# " + kaiten_usb_group_commands()));
#endif
    } else if (kind == E::Busy) {
        if (kaiten_usb_makerbot_service_active())
            set_status(_L("MakerBot's USB service is using the printer. Quit MakerBot Print and its USB service, "
                          "unplug the USB cable and plug it in again, then click \"Search\" again."), true);
        else
            set_status(_L("The printer is in use by another program, for example the printing system. Wait a moment "
                          "and click \"Search\" again."), true);
    } else if (kind == E::Gone) {
        set_status(_L("The USB connection to the printer was lost."), true);
    } else {
        set_status(wxString::Format(_L("Error: %s"), from_u8(error)), true);
    }
    update_buttons();
}

void MakerbotUsbWifiDialog::open_device(size_t index)
{
    if (m_busy || index >= m_devices.size())
        return;
    close_session();
    m_found.clear();
    m_networks->Clear();
    m_result_ip.clear();
    m_wifi_off = false;
    show_commands(wxEmptyString);
    const KaitenUsbDeviceInfo dev = m_devices[index];
    if (!dev.usable()) {
        set_status(_L("This USB device does not offer the expected printer connection."), true);
        update_buttons();
        return;
    }
    if (!dev.accessible) {
        on_open_failed(KaitenUsbTransport::OpenError::Permission, dev.kernel_driver);
        return;
    }
    set_status(kaiten_usb_is_untested_pid(dev.pid)
                   ? _L("Connecting to the printer over USB... This printer model has not been tested with Wi-Fi setup via USB.")
                   : _L("Connecting to the printer over USB..."));

    auto alive = m_alive;
    run_job([this, alive, dev] {
        auto session = std::make_shared<KaitenUsbSession>(kaiten_usb_make_transport(dev));
        // Seen in system_notification: the printer runs its phone setup or first-run setup.
        auto last_process = std::make_shared<std::string>();
        session->set_notification_callback([this, alive, last_process](const std::string& method, const json& params) {
            if (method != "system_notification" || !params.is_object() || !params.contains("info"))
                return;
            const json& info = params["info"];
            std::string proc;
            if (info.is_object() && info.contains("current_process") && info["current_process"].is_object())
                proc = json_str(info["current_process"], "name");
            if (proc == *last_process)
                return;
            *last_process = proc;
            if (proc == "WifiSetupProcess" || proc == "SetupProcess")
                post_ui(alive, [this] {
                    set_status(_L("The printer is in Wi-Fi setup by phone (it shows its own hotspot). Cancel the Wi-Fi setup on the printer display, then click \"Search\" again."), true);
                });
        });
        std::string err;
        KaitenUsbTransport::OpenError kind;
        if (!session->start(err, kind)) {
            post_ui(alive, [this, kind, err] { on_open_failed(kind, err); });
            return;
        }
        json resp;
        bool ok = false;
        for (int waited = 0; waited <= HANDSHAKE_WAIT_S && *alive; waited += 3) {
            if (session->call("handshake", json::object(), resp, err, 3000) && resp.contains("result")) {
                ok = true;
                break;
            }
            if (!session->alive())
                break;
            post_ui(alive, [this, waited] {
                set_status(wxString::Format(_L("The printer does not answer yet (it may still be starting). Waiting... %d s"), waited));
            });
        }
        if (!ok) {
            session->stop();
            post_ui(alive, [this] {
                set_status(_L("The printer does not answer over USB. Switch it off and on again, wait until it has "
                              "started, then click \"Search\" again."), true);
            });
            return;
        }
        const json info = resp["result"];
        const std::string iserial = json_str(info, "iserial");
        const std::string name    = json_str(info, "machine_name");
        // Wi-Fi may still be starting on the printer (D-Bus not ready yet).
        KaitenNetworkState st;
        for (int waited = 0; waited <= 60 && *alive; waited += 2) {
            if (session->call("network_state", json::object(), resp, err, SHORT_CALL_MS) && resp.contains("result") &&
                kaiten_parse_network_state(resp["result"], st) && st.wifi != "initializing")
                break;
            if (!session->alive() || !pause_while_alive(alive, 2000))
                break;
        }
        // B13 pre-check, read-only: pairing over USB is offered only when the
        // printer answers get_authorized on this channel. Verified by step T6
        // of the Z18_1 setup package; until then a failure changes nothing.
        KaitenAuthSummary auth;
        const bool can_pair = session->alive() && session->call("get_authorized", json::object(), resp, err, SHORT_CALL_MS) &&
                              resp.contains("result") && kaiten_parse_authorized(resp["result"], auth);
        post_ui(alive, [this, session, iserial, name, st, can_pair] {
            m_session      = session;
            m_iserial      = iserial;
            m_state        = st;
            m_pair_offered = can_pair && !iserial.empty(); // the pair is kept per printer
            m_current_path.clear();
            wxString text = name.empty() ? wxString() : wxString::Format(_L("Printer \"%s\" answers over USB."), from_u8(name)) + "\n";
            if (!st.valid) {
                set_status(text + _L("The printer did not report its network state."), true);
            } else if (st.tethering) {
                set_status(text + _L("The printer is in Wi-Fi setup by phone (it shows its own hotspot). Cancel the Wi-Fi setup on the printer display, then click \"Search\" again."), true);
            } else if (st.wifi == "borked") {
                set_status(text + _L("The printer reports a fault of its Wi-Fi hardware."), true);
            } else if (st.wifi == "disabled") {
                m_wifi_off = true;
                set_status(text + state_text(st) + "\n" + _L("Wi-Fi is switched off on the printer."));
            } else if (st.wifi == "initializing") {
                set_status(text + _L("Wi-Fi is still starting on the printer. Click \"Scan networks\" in a moment."));
            } else {
                set_status(text + state_text(st));
                wxTheApp->CallAfter([this, alive = m_alive] {
                    if (*alive)
                        scan_networks();
                });
            }
            update_buttons();
        });
    });
}

void MakerbotUsbWifiDialog::enable_wifi()
{
    auto session = m_session;
    if (!session)
        return;
    set_status(_L("Switching Wi-Fi on..."));
    auto alive = m_alive;
    run_job([this, alive, session] {
        json resp;
        std::string err;
        bool on = false;
        if (session->call("wifi_enable", json::object(), resp, err, SHORT_CALL_MS) && kaiten_response_error_code(resp) == 0) {
            KaitenNetworkState st;
            for (int waited = 0; waited <= 30 && *alive; waited += 2) {
                if (session->call("network_state", json::object(), resp, err, SHORT_CALL_MS) && resp.contains("result") &&
                    kaiten_parse_network_state(resp["result"], st) && st.wifi == "enabled") {
                    on = true;
                    break;
                }
                if (!pause_while_alive(alive, 2000))
                    break;
            }
        }
        post_ui(alive, [this, on, err] {
            if (on) {
                m_wifi_off = false;
                set_status(_L("Wi-Fi is switched on."));
                wxTheApp->CallAfter([this, alive = m_alive] {
                    if (*alive)
                        scan_networks();
                });
            } else {
                set_status(usb_error_text(err.empty() ? std::string("wifi_enable") : err, SHORT_CALL_MS), true);
            }
            update_buttons();
        });
    });
}

void MakerbotUsbWifiDialog::show_networks(const std::vector<KaitenWifiNetwork>& nets)
{
    m_found = nets;
    m_networks->Clear();
    for (const KaitenWifiNetwork& n : nets) {
        const wxString security = n.password == "none"   ? _L("open") :
                                  n.password == "stored" ? _L("password stored on the printer") :
                                                           _L("password required");
        m_networks->Append(wxString::Format(_L("%s - signal %d %% - %s"), from_u8(n.name), n.strength, security));
    }
    if (!nets.empty())
        m_networks->SetSelection(0);
}

void MakerbotUsbWifiDialog::scan_networks()
{
    auto session = m_session;
    if (!session || m_busy)
        return;
    set_status(_L("Searching for Wi-Fi networks..."));
    auto alive = m_alive;
    run_job([this, alive, session] {
        json resp;
        std::string err;
        int code = -1;
        for (int attempt = 0; attempt < 3 && *alive; ++attempt) {
            if (!session->call("wifi_scan", json::array({ true }), resp, err, KAITEN_WIFI_SCAN_TIMEOUT_MS))
                break;
            code = kaiten_response_error_code(resp);
            if (code != 99) // 99: D-Bus not ready yet, or the radio is being switched
                break;
            if (!pause_while_alive(alive, 3000))
                return;
        }
        std::vector<KaitenWifiNetwork> nets;
        if (code == 0)
            nets = kaiten_parse_wifi_scan(resp["result"]);
        KaitenNetworkState st;
        if (code == 0 && session->call("network_state", json::object(), resp, err, SHORT_CALL_MS) && resp.contains("result"))
            kaiten_parse_network_state(resp["result"], st);
        const json scan_resp = resp;
        post_ui(alive, [this, nets, code, err, st, scan_resp] {
            if (code == 0) {
                show_networks(nets);
                if (st.valid)
                    m_state = st;
                m_current_path.clear();
                if (m_state.state == "wifi")
                    for (const KaitenWifiNetwork& n : nets)
                        if (n.name == m_state.name)
                            m_current_path = n.path;
                set_status(nets.empty() ? _L("No Wi-Fi networks found. Click \"Scan networks\" to try again.")
                                        : state_text(m_state) + "\n" +
                                              wxString::Format(_L("%d Wi-Fi networks found. Select one, enter its password and click \"Connect\"."),
                                                               int(nets.size())));
            } else if (code == -32603) {
                // kaiten refuses to scan while it runs its own hotspot
                set_status(_L("The printer is in Wi-Fi setup by phone (it shows its own hotspot). Cancel the Wi-Fi setup on the printer display, then click \"Search\" again."), true);
            } else if (code > 0 || code < -1) {
                set_status(error_text(scan_resp), true);
            } else {
                set_status(usb_error_text(err, KAITEN_WIFI_SCAN_TIMEOUT_MS), true);
            }
            update_buttons();
        });
    });
}

void MakerbotUsbWifiDialog::connect_selected()
{
    auto session = m_session;
    const int sel = m_networks->GetSelection();
    if (!session || m_busy || sel == wxNOT_FOUND || size_t(sel) >= m_found.size())
        return;
    const KaitenWifiNetwork net = m_found[size_t(sel)];
    std::string password = password_value();
    if (net.password == "required" && password.empty()) {
        set_status(_L("This network needs a password."), true);
        m_password->SetFocus();
        return;
    }
    if (!password.empty() && (password.size() < 8 || password.size() > 64)) {
        kaiten_wipe(password);
        set_status(_L("A Wi-Fi password has 8 to 63 characters."), true);
        return;
    }
    m_result_ip.clear();
    set_status(wxString::Format(_L("Connecting the printer to \"%s\"... This can take up to 3 minutes."), from_u8(net.name)));

    const std::string iserial      = m_iserial;
    const std::string current_path = m_current_path;
    const bool        cable        = m_state.state == "ethernet";
    auto alive = m_alive;
    run_job([this, alive, session, net, password, iserial, current_path, cable]() mutable {
        json resp;
        std::string err;
        // Rescan first: kaiten's reconnector switches the radio off and on
        // while the printer is offline, and service paths come and go. A
        // failed call is a USB error, not a network the printer cannot see.
        KaitenScanResult scan = KaitenScanResult::Found;
        std::string      scan_error;
        auto find_path = [&](std::string& path) -> bool {
            scan = kaiten_find_network(*session, net.name, path, scan_error);
            return scan == KaitenScanResult::Found;
        };
        auto report_scan_failure = [&] {
            const std::string why = scan_error;
            post_ui(alive, [this, why] { set_status(usb_error_text(why, KAITEN_WIFI_SCAN_TIMEOUT_MS), true); });
        };
        std::string path = net.path;
        if (!find_path(path)) {
            kaiten_wipe(password);
            if (scan == KaitenScanResult::Failed)
                report_scan_failure();
            else
                post_ui(alive, [this] { set_status(_L("The printer cannot see this network right now. Bring the printer closer to the router or scan again."), true); });
            return;
        }
        bool answered = false;
        int  code     = -1;
        for (int attempt = 0; attempt < 3 && *alive; ++attempt) {
            json params = password.empty() ? json::array({ path }) : json::array({ path, password });
            answered = session->call("wifi_connect", params, resp, err, CONNECT_TIMEOUT_MS);
            if (params.size() > 1)
                kaiten_wipe(params[1].get_ref<std::string&>());
            code = answered ? kaiten_response_error_code(resp) : -1;
            if (!answered || (code != 50 && code != 99))
                break;
            if (!pause_while_alive(alive, 5000) || !find_path(path))
                break;
        }
        kaiten_wipe(password);
        if (scan == KaitenScanResult::Failed) {
            report_scan_failure();
            return;
        }
        if (!answered) {
            post_ui(alive, [this, err] { set_status(usb_error_text(err, CONNECT_TIMEOUT_MS), true); });
            return;
        }
        if (code != 0) {
            bool forgot = false;
            if (code == 52 && path != current_path) {
                // A wrong password stays stored on the printer; forget only this network.
                json r2;
                std::string e2;
                forgot = session->call("wifi_forget", json::array({ path }), r2, e2, 15000) && kaiten_response_error_code(r2) == 0;
            }
            const json failed = resp;
            post_ui(alive, [this, failed, forgot] {
                set_status(error_text(failed) + (forgot ? wxString("\n") + _L("The printer has forgotten the wrong password. Enter the right one and click \"Connect\" again.") : wxString()), true);
            });
            return;
        }
        // Address: from the answer, else wait for network_state.
        KaitenNetworkState st;
        std::string ip = (kaiten_parse_network_state(resp["result"], st) && st.state == "wifi") ? st.ip : std::string();
        for (int waited = 0; ip.empty() && waited < IP_WAIT_S && *alive; waited += 2) {
            if (!pause_while_alive(alive, 2000))
                return;
            if (session->call("network_state", json::object(), resp, err, SHORT_CALL_MS) && resp.contains("result") &&
                kaiten_parse_network_state(resp["result"], st) && st.state == "wifi")
                ip = st.ip;
        }
        if (ip.empty()) {
            post_ui(alive, [this] { set_status(_L("The printer joined the network but has no IP address yet. Click \"Scan networks\" to look again."), true); });
            return;
        }
        post_ui(alive, [this, ip] { set_status(wxString::Format(_L("Checking whether the printer can be reached at %s..."), from_u8(ip))); });
        json hs;
        bool reached = false;
        for (int i = 0; i < 3 && *alive; ++i) {
            if (kaiten_tcp_handshake(ip, 5000, hs, err)) {
                reached = true;
                break;
            }
            if (!pause_while_alive(alive, 2000))
                break;
        }
        const bool same = reached && (iserial.empty() || json_str(hs, "iserial") == iserial);
        post_ui(alive, [this, ip, reached, same, net, cable] {
            m_result_ip = ip;
            wxString text = wxString::Format(_L("Connected to \"%s\". IP address: %s"), from_u8(net.name), from_u8(ip)) + "\n";
            if (reached && same)
                text += wxString::Format(_L("The printer answers at %s."), from_u8(ip));
            else if (reached)
                text += wxString::Format(_L("Another device answers at %s. Check the address before using it."), from_u8(ip));
            else
                text += wxString::Format(_L("This computer cannot reach the printer at %s. Is the computer in the same network?"), from_u8(ip));
            if (cable)
                text += "\n" + _L("The network cable is still plugged in. Unplug it so that the printer uses Wi-Fi.");
            set_status(text, !reached);
            clear_password();
            update_buttons();
        });
    });
    kaiten_wipe(password); // the job holds its own copy
}

} // namespace GUI
} // namespace Slic3r
