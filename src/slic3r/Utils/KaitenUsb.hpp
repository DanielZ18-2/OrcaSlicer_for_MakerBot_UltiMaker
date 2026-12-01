#ifndef slic3r_KaitenUsb_hpp_
#define slic3r_KaitenUsb_hpp_

// MakerBot / UltiMaker Fork - Wi-Fi setup over USB for Birdwing printers
// (Replicator 5th Gen, Mini, Mini+, Z18, Replicator+).
//
// The printer firmware loads one USB gadget, g_3dprinter (vendor 0x23C1,
// product = model id), with a single printer-class interface (07/01/02)
// and one bulk IN plus one bulk OUT endpoint. kaiten, the printer's
// server, reads that channel as /dev/g_3dprinter and speaks the same
// JSON-RPC 2.0 as on TCP port 9999 -- but the USB client starts at
// privilege level 2 and counts as secure, so wifi_scan / wifi_connect
// work without pairing or a button press (firmware 2.6.3: kaiten/server.py
// connect_usb, kaiten/dbus.py wifi_connect).
//
// Rules this code keeps, because the printer side is fragile (kaiten
// json_reader.py / jsonrpc.py / usb.py):
//   * kaiten frames messages by counting braces, no newline needed;
//   * every request is ASCII only (non-ASCII escaped as \uXXXX), small,
//     and never a multiple of 64 bytes long, so that it ends with a short
//     packet at full speed (64) and at high speed (512) alike;
//   * the host keeps reading all the time: kaiten pushes a
//     system_notification every 1.5 s and drops a USB client whose
//     messages cannot be written for 5 s;
//   * only an allow-list of methods is ever sent -- the USB channel also
//     offers factory calls (MAC address, keys, serial) that must never
//     be reached from Orca;
//   * passwords are never logged and never stored.

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace Slic3r {

// -- Framing ------------------------------------------------------------------
// Splits a byte stream into complete top-level JSON texts by counting braces
// and brackets outside of strings, like kaiten's own JsonReader. Whitespace
// between messages is dropped. After a "camera_frame" notification kaiten
// sends 16 header bytes plus raw pixel data; skip_camera_frame() makes the
// framer step over them (the first 4 header bytes, big endian, give the size
// of header + frame).
class KaitenJsonFramer
{
public:
    explicit KaitenJsonFramer(size_t max_message = 1u << 20);

    // Appends every completed message to `out`. Returns false when a message
    // grew beyond max_message; the framer then resets itself.
    bool feed(const char* data, size_t len, std::vector<std::string>& out);
    void reset();
    void skip_camera_frame();
    bool idle() const { return m_depth == 0 && m_buffer.empty() && m_raw_left == 0 && !m_raw_header; }

private:
    size_t      m_max;
    std::string m_buffer;
    int         m_depth { 0 };
    bool        m_in_string { false };
    bool        m_escaped { false };
    // raw skipping after camera_frame
    bool        m_raw_header { false };
    std::string m_raw_header_bytes;
    size_t      m_raw_left { 0 };
};

// -- Models ---------------------------------------------------------------------
static constexpr uint16_t KAITEN_USB_VID = 0x23C1;

// True for the product ids of the kaiten printers (5th generation and
// Method family) and for 0x000C..0x0FFF, which MakerBot Desktop already
// treated as "unknown Birdwing" (conveyor/machine/port/usb.py).
bool        kaiten_usb_is_kaiten_pid(uint16_t pid);
// Display name, e.g. "MakerBot Replicator Z18"; "" for unknown ids.
std::string kaiten_usb_model_name(uint16_t pid);
// Method / Method X: recognised, but Wi-Fi over USB is untested there.
bool        kaiten_usb_is_untested_pid(uint16_t pid);

// -- Devices --------------------------------------------------------------------
struct KaitenUsbDeviceInfo
{
    std::string   locator;          // Linux: sysfs name, e.g. "1-4.2"
    std::string   node;             // Linux: /dev/bus/usb/BBB/DDD; Windows: device
                                    // interface path (UTF-8)
    uint16_t      vid { 0 };
    uint16_t      pid { 0 };
    std::string   model;            // kaiten_usb_model_name(pid) or "USB 23C1:XXXX"
    std::string   serial_tail;      // last 4 characters of iSerial, for display only
    int           interface_number { -1 };
    int           interface_class { -1 };
    unsigned char ep_in  { 0 };     // bEndpointAddress, direction bit set
    unsigned char ep_out { 0 };
    int           max_packet_out { 0 }; // wMaxPacketSize of bulk OUT, 0 = unknown (64 is assumed)
    std::string   kernel_driver;    // Linux: bound kernel driver ("usblp", "" when none);
                                    // Windows: driver service ("winusb", "usbprint")
    bool          accessible { false }; // this user may open the node read/write
    bool          resolve_at_open { false }; // endpoints are looked up when opening
    bool          usable() const
    {
        return interface_number >= 0 && (resolve_at_open || (ep_in != 0 && ep_out != 0));
    }
};

// Enumerates kaiten printers on USB. Linux: reads sysfs (no root needed);
// the roots can be replaced for tests. Windows: SetupAPI; macOS: the IOKit
// registry (both ignore the roots). Other platforms: empty list.
std::vector<KaitenUsbDeviceInfo> kaiten_usb_enumerate(const std::string& sysfs_root = "",
                                                      const std::string& dev_root   = "");

// Whether this build has a USB transport for the current platform, and
// whether that transport was ever tried with a printer (Linux only so far).
bool kaiten_usb_platform_supported();
bool kaiten_usb_platform_tested();

// MakerBot's own USB service (MakerBot Print) holds the printer exclusively
// while it runs and touches a folder ".mbd-9153-<pid>-<serial>-<port>" every
// 2 s: in /tmp/makerbot-usb-daemon on macOS, in
// %LOCALAPPDATA%\Makerbot\makerbot-desktop on Windows. True if one of them
// is younger than 10 s. `dir` replaces the folder (tests). Never on Linux.
bool kaiten_usb_makerbot_service_active(const std::string& dir = "");

// The udev rule that lets the logged-in user open MakerBot USB devices
// (systemd "uaccess"; the file number must stay below 73), and the shell
// commands that install it. Shown to the user for copying, never run by Orca.
std::string kaiten_usb_udev_rule();
std::string kaiten_usb_udev_commands();
// Alternative: membership in group "lp" (all USB printers, needs re-login).
std::string kaiten_usb_group_commands();

// -- Transport --------------------------------------------------------------------
class KaitenUsbTransport
{
public:
    enum class OpenError { None, Permission, Busy, Gone, Other };

    virtual ~KaitenUsbTransport() = default;
    virtual bool open(std::string& error, OpenError& kind) = 0;
    // Sends all bytes or fails. A failure leaves the channel unusable,
    // unless the data fit into one USB packet (see max_packet_out()).
    virtual bool write(const std::string& data, int timeout_ms, std::string& error) = 0;
    // Waits up to timeout_ms and appends whatever arrived (maybe nothing).
    // Returns false only when the device is gone or the channel broke.
    virtual bool read(std::string& out, int timeout_ms, std::string& error) = 0;
    virtual void close() = 0;
    // The largest write that goes out as one USB packet. A packet is
    // accepted whole or not at all, so a failed write of at most this size
    // leaves nothing on the wire. 64 (full speed) when not known better.
    virtual size_t max_packet_out() const { return 64; }
};

// Native transport for the device (Linux: usbfs). nullptr when the
// platform has none.
std::unique_ptr<KaitenUsbTransport> kaiten_usb_make_transport(const KaitenUsbDeviceInfo& dev);

// Failed bulk reads in a row (status other than ok or "discarded"): a pipe
// that fails every resubmission ends the session instead of spinning in
// the reader. Used by the Linux transport.
class KaitenReadErrorBudget
{
public:
    explicit KaitenReadErrorBudget(int limit = 10) : m_limit(limit) {}
    // false once `limit` failures came in a row; a good read starts over.
    bool note(bool ok)
    {
        m_failures = ok ? 0 : m_failures + 1;
        return m_failures < m_limit;
    }
    int failures() const { return m_failures; }

private:
    int m_limit;
    int m_failures { 0 };
};

// -- Requests -------------------------------------------------------------------
// The only methods Orca sends over USB. Everything else is refused before
// it reaches the printer. wifi_forget must name a path (without one kaiten
// forgets the network it is connected to).
bool        kaiten_usb_method_allowed(const std::string& method, const nlohmann::json& params,
                                      std::string& why);
// JSON-RPC 2.0 request, ASCII only, padded with one space when its length
// is a multiple of 64 (a full last packet would not end the transfer).
std::string kaiten_usb_build_request(long long id, const std::string& method,
                                     const nlohmann::json& params);

// -- Results --------------------------------------------------------------------
struct KaitenNetworkState
{
    bool        valid { false };
    std::string state;      // "offline", "wifi", "ethernet"
    std::string wifi;       // "enabled", "disabled", "initializing", "borked"
    std::string ip;
    std::string name;       // SSID when state == "wifi"
    bool        tethering { false };
};
bool kaiten_parse_network_state(const nlohmann::json& result, KaitenNetworkState& out);

struct KaitenWifiNetwork
{
    std::string path;       // connman service path, the id for wifi_connect
    std::string name;       // SSID
    int         strength { 0 };
    std::string password;   // "none", "stored", "required"
};
// Drops hidden networks (empty name), merges equal names (keeps the
// strongest), sorts by strength.
std::vector<KaitenWifiNetwork> kaiten_parse_wifi_scan(const nlohmann::json& result);

// Error code of a JSON-RPC response, 0 when it carries a result.
int         kaiten_response_error_code(const nlohmann::json& response);
std::string kaiten_response_error_message(const nlohmann::json& response);

// Plausibility of a WPA passphrase: 8..63 printable ASCII or 64 hex digits.
// Other characters are allowed by Wi-Fi but rare; the caller only warns.
bool kaiten_wifi_password_plausible(const std::string& password);

// Overwrites the characters of a string before it is released.
void kaiten_wipe(std::string& s);

// -- Pairing over USB (B13) -------------------------------------------------------
// add_local_auth(username, local_secret) stores a (secret, code) pair on the
// printer and returns the code; the USB channel is "secure", so no button
// press is needed. MakerbotLink refreshes its token with such a pair through
// HTTPS (fcgi_reauthorize searches every account), so the result is stored
// exactly like the button pairing: "OrcaSlicer:<secret>:<code>".
// Secret and code are never logged.
static constexpr const char* KAITEN_PAIRING_USERNAME = "OrcaSlicer";

// "orca_" + 16 of [a-z0-9], as MakerbotLink makes it, from std::random_device.
std::string kaiten_make_client_secret();
bool        kaiten_client_secret_valid(const std::string& secret);
// kaiten's codes are 32 ASCII letters; accepted: 16..128 of [A-Za-z0-9].
bool        kaiten_local_code_plausible(const std::string& code);

// get_authorized, read-only: the pre-check before pairing is offered.
// Account names are personal data and are not kept.
struct KaitenAuthSummary
{
    bool valid { false };
    int  accounts { 0 };
    int  orca_local_auths { 0 }; // pairs of the account "OrcaSlicer"
};
bool kaiten_parse_authorized(const nlohmann::json& result, KaitenAuthSummary& out);

// At most one (secret, code) pair per dialog and printer: pairing the same
// printer again reuses it instead of adding one more pair to its account.
// The token is wiped by clear() and on destruction.
class KaitenPairingCache
{
public:
    KaitenPairingCache() = default;
    KaitenPairingCache(const KaitenPairingCache&)            = delete;
    KaitenPairingCache& operator=(const KaitenPairingCache&) = delete;
    ~KaitenPairingCache() { clear(); }

    bool has(const std::string& printer) const
    {
        return !printer.empty() && !m_token.empty() && printer == m_printer;
    }
    // Takes the token over; `token` is left empty. Without a printer id
    // nothing is kept: two printers without one could not be told apart.
    void store(const std::string& printer, std::string& token)
    {
        if (printer.empty()) {
            kaiten_wipe(token);
            return;
        }
        clear();
        m_printer = printer;
        m_token.swap(token);
    }
    // A copy for that printer, "" for any other.
    std::string token(const std::string& printer) const { return has(printer) ? m_token : std::string(); }
    void clear()
    {
        kaiten_wipe(m_token);
        m_printer.clear();
    }

private:
    std::string m_printer;
    std::string m_token;
};

// -- Errors ---------------------------------------------------------------------
// The session and the transports report errors as English text, which goes
// into the log unchanged. kaiten_usb_error_kind() recognises the kinds a
// user meets once the connection stood, so that the dialog can show a
// translated sentence; `detail` gets the technical rest (an operating
// system message), or "".
enum class KaitenUsbErrorKind
{
    Other,        // anything else: shown as it is
    NoAnswer,     // "timeout": no response within the call's time limit
    Disconnected, // "USB device disconnected"
    WriteTimeout, // "USB write timeout": the printer took no data in time
    WriteFailed,  // "USB write failed: ...": the session ended after a failed write
    ReadFailing   // "USB read keeps failing: ...": the session ended
};
KaitenUsbErrorKind kaiten_usb_error_kind(const std::string& error, std::string& detail);

// Time limit of one USB write of the session.
static constexpr int KAITEN_USB_WRITE_TIMEOUT_MS = 5000;

// -- Session --------------------------------------------------------------------
class KaitenUsbSession
{
public:
    using NotificationFn = std::function<void(const std::string& method, const nlohmann::json& params)>;
    using LogFn          = std::function<void(const std::string& line)>;

    explicit KaitenUsbSession(std::unique_ptr<KaitenUsbTransport> transport);
    ~KaitenUsbSession();

    KaitenUsbSession(const KaitenUsbSession&)            = delete;
    KaitenUsbSession& operator=(const KaitenUsbSession&) = delete;

    // Opens the transport and starts the reader thread.
    bool start(std::string& error, KaitenUsbTransport::OpenError& kind);
    void stop();
    bool alive() const { return m_alive; }

    // Sends one allowed request and waits for the response with its id.
    // true: a response arrived (it may carry "error"); false: refused,
    // timeout or broken channel (`error` says which).
    bool call(const std::string& method, const nlohmann::json& params,
              nlohmann::json& response, std::string& error, int timeout_ms);

    // Notifications (system_notification, network_state_change, ...) are
    // delivered on the reader thread.
    void set_notification_callback(NotificationFn fn);
    // Extra sink for the session's log lines (tests). Lines never carry
    // request parameters.
    void set_log_sink(LogFn fn);

    // Time of the last complete message from the printer (any kind).
    std::chrono::steady_clock::time_point last_message() const;
    size_t messages_received() const { return m_messages; }

private:
    void reader_loop();
    void dispatch(const std::string& text);
    void log(const std::string& line);
    void fail_all(const std::string& why);

    struct Pending
    {
        bool           done { false };
        nlohmann::json response;
    };

    std::unique_ptr<KaitenUsbTransport> m_transport;
    std::thread                         m_reader;
    std::atomic<bool>                   m_stop { false };
    std::atomic<bool>                   m_alive { false };
    std::atomic<size_t>                 m_messages { 0 };
    std::string                         m_broken_reason;

    mutable std::mutex                  m_mutex;      // guards m_pending, callbacks, time
    std::condition_variable             m_cv;
    std::map<long long, Pending>        m_pending;
    long long                           m_next_id;
    std::chrono::steady_clock::time_point m_last_message;
    NotificationFn                      m_notify;
    LogFn                               m_log_sink;

    std::mutex                          m_write_mutex;
    KaitenJsonFramer                    m_framer;
};

// How long a forced wifi_scan may take before the call gives up.
static constexpr int KAITEN_WIFI_SCAN_TIMEOUT_MS = 30000;

// Rescans (wifi_scan, forced) and looks for a network: by its service path,
// else by its name, because paths change when the printer restarts its
// radio; `path` is updated then. Failed: the call itself failed (USB, no
// answer), `error` says why. NotFound: the printer answered without it.
enum class KaitenScanResult { Found, NotFound, Failed };
KaitenScanResult kaiten_find_network(KaitenUsbSession& session, const std::string& name, std::string& path,
                                     std::string& error, int timeout_ms = KAITEN_WIFI_SCAN_TIMEOUT_MS);

// -- Network check ----------------------------------------------------------------
// Connects to host:9999 and asks for kaiten's handshake, which needs no
// login. Used to check that the printer answers at its new Wi-Fi address.
bool kaiten_tcp_handshake(const std::string& host, int timeout_ms,
                          nlohmann::json& result, std::string& error, int port = 9999);

} // namespace Slic3r

#endif // slic3r_KaitenUsb_hpp_
