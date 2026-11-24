#ifndef slic3r_MakerbotUsbWifiDialog_hpp_
#define slic3r_MakerbotUsbWifiDialog_hpp_

// MakerBot / UltiMaker Fork - put a Birdwing printer (Replicator 5th Gen,
// Mini, Mini+, Z18, Replicator+) on Wi-Fi over its USB cable. Opened from
// the Physical Printer dialog (host type MakerBot). Every printer call
// runs on a worker thread; results come back through CallAfter.
//
// Usage:
//   MakerbotUsbWifiDialog dlg(parent);
//   if (dlg.ShowModal() == wxID_OK)
//       use(dlg.selected_ip());

#include <wx/dialog.h>

#include "slic3r/Utils/KaitenUsb.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

class wxButton;
class wxCheckBox;
class wxChoice;
class wxListBox;
class wxStaticText;
class wxTextCtrl;

namespace Slic3r {
namespace GUI {

class MakerbotUsbWifiDialog : public wxDialog
{
public:
    explicit MakerbotUsbWifiDialog(wxWindow* parent);
    ~MakerbotUsbWifiDialog() override;

    // Wi-Fi address of the printer after a successful connection, else "".
    std::string selected_ip() const { return m_result_ip; }
    // B13: "<client_secret>:<code>" after a pairing over USB, else "". It
    // belongs to the printer of selected_ip(); the caller stores it like the
    // button pairing ("OrcaSlicer:" in front). The dialog forgets it.
    std::string take_pairing();

private:
    void search_devices();
    void open_device(size_t index);
    void scan_networks();
    void connect_selected();
    void enable_wifi();
    void pair_over_usb();
    void show_paired();
    void close_session();

    void run_job(std::function<void()> job); // one printer job at a time
    void set_status(const wxString& text, bool error = false);
    void show_commands(const wxString& commands);
    void update_buttons();
    void show_networks(const std::vector<KaitenWifiNetwork>& nets);
    void on_open_failed(KaitenUsbTransport::OpenError kind, const std::string& error);
    wxString state_text(const KaitenNetworkState& st) const;
    wxString error_text(const nlohmann::json& response) const;
    std::string password_value() const;
    void clear_password();

    wxChoice*     m_device         { nullptr };
    wxButton*     m_btn_search     { nullptr };
    wxStaticText* m_status         { nullptr };
    wxTextCtrl*   m_commands       { nullptr };
    wxListBox*    m_networks       { nullptr };
    wxTextCtrl*   m_password       { nullptr };
    wxTextCtrl*   m_password_plain { nullptr };
    wxCheckBox*   m_show_password  { nullptr };
    wxButton*     m_btn_scan       { nullptr };
    wxButton*     m_btn_enable     { nullptr };
    wxButton*     m_btn_connect    { nullptr };
    wxButton*     m_btn_pair       { nullptr };
    wxButton*     m_btn_apply      { nullptr };

    std::vector<KaitenUsbDeviceInfo>  m_devices;
    std::vector<KaitenWifiNetwork>    m_found;
    std::shared_ptr<KaitenUsbSession> m_session;
    std::string                       m_iserial;      // to recognise the printer on the network
    std::string                       m_current_path; // the network it is on now: never forgotten
    KaitenNetworkState                m_state;
    std::string                       m_result_ip;
    bool                              m_busy { false };
    bool                              m_wifi_off { false };
    bool                              m_pair_offered { false }; // get_authorized answered (B13)
    KaitenPairingCache                m_pairing;                // secret, never logged or shown
    std::thread                       m_worker;
    std::shared_ptr<std::atomic<bool>> m_alive { std::make_shared<std::atomic<bool>>(true) };
};

} // namespace GUI
} // namespace Slic3r

#endif // slic3r_MakerbotUsbWifiDialog_hpp_
