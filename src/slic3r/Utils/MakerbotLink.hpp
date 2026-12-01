
#ifndef slic3r_MakerbotLink_hpp_
#define slic3r_MakerbotLink_hpp_

// MakerBot / UltiMaker Fork - Orca Slicer 2.4
// Birdwing: raw SSL TCP port 12309 via Boost.Asio (handshake/token bootstrap)
//           PLUS raw plaintext TCP port 9999 (the actual command/telemetry
//           channel - confirmed via packet capture against a real Z18 with
//           MakerBot Desktop 4.10.1, 2026-06. handshake, authenticate,
//           get_system_information, set_z_adjusted_offset, calibrate_z_offset,
//           load_filament etc. all run on 9999, in plaintext, not over the
//           SSL connection.)
// Lava/Method: HTTP port 2222 via libcurl

#include "PrintHost.hpp"
#include "Http.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <nlohmann/json.hpp>
#include <string>
#include <functional>
#include <memory>
#include <optional>
#include <vector>
#include <wx/string.h>

namespace Slic3r {

// -- kaiten state and requests ------------------------------------------------
// What the device tab decides, kept apart from the GUI and the socket so a
// unit test can check it. Names as kaiten uses them, taken from MakerBot Print
// 4.10.1 (utils/printerDetails.js, makerbot-printer.js,
// actions/printerDetailsActions.js) and Desktop 3.10 (conveyor
// machine/birdwing.py).
namespace kaiten {

// One JSON-RPC call.
struct Request
{
    std::string    method;
    nlohmann::json params;
};

// The process get_system_information reports in current_process.
struct ProcessState
{
    bool                     active          = false; // current_process is set
    std::string              name;                    // e.g. "PrintProcess"
    std::string              step;                    // e.g. "printing", "completed"
    std::vector<std::string> methods;                 // process methods allowed now
    bool                     cancellable     = false;
    bool                     cancelled       = false;
    bool                     can_print_again = false;
    int                      error_code      = 0;     // current_process.error.code
    long long                error_id        = -1;    // current_process.error.error_id

    bool has_method(const std::string& method) const;
};

// info: the object get_system_information returns.
ProcessState parse_process(const nlohmann::json& info);

// What the device tab offers in a state.
struct Controls
{
    bool pause       = false;
    bool resume      = false;
    bool cancel      = false;
    bool acknowledge = false; // "OK" for an error, a failed or a finished job
    bool print_again = false;
    bool idle        = false; // preheat, unload and start print
};
Controls controls_for(const ProcessState& state);

// The calls behind "OK": the process method the printer waits for, then
// acknowledged(error_id) if the state carries an error. Empty if the printer
// waits for nothing.
std::vector<Request> acknowledge_requests(const ProcessState& state);

// The calls behind "Print again": the finished or failed job is acknowledged
// first, as MakerBot Print does, then print_again.
std::vector<Request> print_again_requests(const ProcessState& state);

// The calls behind a button that runs a process method - "pause", "resume",
// "acknowledge" or "print_again" - for the process the printer reports just
// before they go out. Empty when it does not offer the step then, for
// instance after the same step was answered on the printer itself.
std::vector<Request> process_action_requests(const std::string& action, const ProcessState& state);

// The text of a JSON-RPC error object as kaiten sends it: the message and,
// for an exception the printer did not catch, its name and arguments
// (conveyor jsonrpc.py: code -32000, "uncaught exception", data {name, args}).
std::string rpc_error_text(const nlohmann::json& error);

// Printer settings as MakerBot Print shows them (MB-support-plugin
// utilities/notifications.js) and the cloud relay MakerBot Desktop sets
// (conveyor machine/birdwing.py). has_* says whether the printer reported
// the value at all.
struct Settings
{
    bool has_sound     = false, sound          = false;
    bool has_slip      = false, slip_detection = false; // filament_slip not in disabled_errors
    bool has_analytics = false, analytics      = false;
    bool has_reflector = false, reflector      = false;
};
// From get_system_information: sound, disabled_errors.
void read_settings(const nlohmann::json& info, Settings& settings);
// From get_cloud_services_info: analytics_enabled, reflector_enabled.
void read_cloud_settings(const nlohmann::json& cloud, Settings& settings);
Request sound_request(bool on);
Request filament_slip_request(bool detect);
Request analytics_request(bool on);
Request reflector_request(bool on);

// The result of an answer: kaiten wraps it as {"result": ...}.
const nlohmann::json& result_of(const nlohmann::json& response);

// kaiten sends firmware_version as {major, minor, bugfix, build}, the mDNS
// record as text. Empty if neither.
std::string firmware_text(const nlohmann::json& firmware_version);

// What the device tab shows as printer info, from get_system_information,
// get_tool_usage_stats and network_state (results, not envelopes; a null
// one leaves its fields empty).
struct PrinterInfo
{
    std::string name, type, firmware, ip, connection;
    bool        has_usage   = false;
    double      distance_mm = 0., mass_g = 0., time_s = 0.;
};
PrinterInfo parse_printer_info(const nlohmann::json& info, const nlohmann::json& usage,
                               const nlohmann::json& network);

// Copying the printer logs as MakerBot Print 4.10.1 does (actions/
// copyBotLogs.js): zip_logs writes /home/bot_logs.zip, then the file comes
// over the session. The printer sends it in get_raw requests, each followed
// by its bytes, and ends with get_term and the CRC32 (conveyor
// machine/birdwing.py answers both with true).
Request zip_logs_request();
Request get_init_request(const std::string& file_path, const std::string& file_id, int block_size);
struct TransferRequest
{
    enum class Kind { None, Raw, Term };
    Kind               kind   = Kind::None;
    std::string        file_id;
    long long          length = 0; // get_raw: the bytes that follow the message
    unsigned long long crc    = 0; // get_term
    nlohmann::json     id;         // JSON-RPC id to answer
};
// A message from the printer during a download; kind None for anything else.
TransferRequest parse_transfer_request(const nlohmann::json& message);
bool crc_matches(const std::string& data, unsigned long long crc);
// Whether a block of `block` bytes still fits after `received`, within `limit`
// for the whole file. A negative block never fits.
bool transfer_fits(size_t received, long long block, size_t limit);

// The Z offset field of the device tab: a number of millimetres with a
// decimal point or a decimal comma, a sign and spaces around it allowed.
// Empty for anything else and for a value beyond +-limit, the range the
// printer reports.
std::optional<double> parse_z_offset(const std::string& text, double limit);

// The Z offset slider of the device tab between two sends, in hundredths of
// a millimetre. A slider event that keeps the last value starts no new wait
// for a send: wxGTK sends one more event with the same value when the thumb
// is released, and that sent the value a second time. A change does, back
// to an earlier value too, so no input is swallowed. What Enter sends from
// the field does not pass through here and is always sent.
class ZOffsetSlider
{
public:
    // The slider was set to `ticks` from the printer's value or from the
    // field; nothing waits for a send.
    void load(int ticks)
    {
        m_position = ticks;
        m_moved    = false;
    }
    // The slider reports `ticks`: true when the wait for a send starts anew.
    bool move(int ticks)
    {
        if (ticks == m_position)
            return false;
        m_position = ticks;
        m_moved    = true;
        return true;
    }
    // The wait ran out: the value to send, once for each move.
    std::optional<int> rest()
    {
        if (!m_moved)
            return std::nullopt;
        m_moved = false;
        return m_position;
    }

private:
    int  m_position = 0;
    bool m_moved    = false;
};

// unload_filament heats the nozzle to temperature first (conveyor
// machine/birdwing.py: tool_index, temperature_settings). Without a
// temperature (0 or less) the printer's own one applies.
Request unload_request(int tool_index, int temperature);

// Which network path a printer profile takes. Method and Method X pair and
// talk over kaiten on port 9999: MakerBot Print 4.10.1 connects every
// networked printer as tcp:<ip>:9999 (printerConnectionUtil.js) and pairs
// with Authorize/Reauthorize (croissant). The Method XL (magma_10) and the
// Sketch family have no evidenced network path, Legacy printers no network.
// Anything else keeps the Birdwing path.
enum class Channel { Birdwing, Method, None };
Channel channel_for(GCodeFlavor flavor, const std::string& bot_type);

// Pairing a Method (croissant 4.10.1 methods.h: Handshake, Authorize,
// Reauthorize). Wire names in snake_case, as for every croissant call whose
// wire name is known (tool_index, transfer_wait, error_id, zip_path).
Request handshake_request(const std::string& username);
Request authorize_request(const std::string& username, const std::string& local_secret, bool chamber_blink);
Request reauthorize_request(const std::string& username, const std::string& local_secret,
                            const std::string& local_code);
// The code a Method hands out after the confirmation on its display: the
// answer itself as text, or local_code (code) in an object. Empty if none.
std::string local_code_from(const nlohmann::json& result);
// False only when a handshake answer names a printer type that is not a
// Method or Method X; type gets the name.
bool handshake_allows_method(const nlohmann::json& result, std::string& type);

// One entry of toolheads.extruder in get_system_information.
struct Extruder
{
    int  tool_id    = -1;
    int  current    = -1; // current_temperature
    int  target     = 0;  // target_temperature
    bool filament   = false;
    bool preheating = false;
};
std::vector<Extruder> parse_extruders(const nlohmann::json& info);

} // namespace kaiten

// Persistent plaintext kaiten session on port 9999. Opened once (e.g. when
// the Device tab becomes visible for a Birdwing printer) and reused for
// every subsequent telemetry poll / control call, instead of reconnecting
// per call like birdwing_rpc() does for the SSL channel.
class KaitenSession
{
public:
    KaitenSession();
    ~KaitenSession();

    // Connects to host:9999, sends handshake, then authenticate with the
    // given access_token. Returns false with `error` set on any failure.
    bool open(const std::string& host, const std::string& access_token, std::string& error);

    // Connects to host:9999 without logging in, for pairing a Method.
    bool connect(const std::string& host, std::string& error);

    // Connects and logs in with a stored Method pairing (reauthorize).
    bool open_method(const std::string& host, const std::string& username, const std::string& local_secret,
                     const std::string& local_code, std::string& error);

    bool call(const std::string& method, const nlohmann::json& params,
              nlohmann::json& out, std::string& error, int timeout_s = 5,
              const std::string* extra_raw = nullptr);

    // Fetches a single camera frame: sends request_camera_frame, reads the
    // camera_frame notification + 16-byte header + YUYV pixel data.
    // yuyv_out receives the raw YUYV(YUV422) bytes (width*height*2).
    bool fetch_camera_frame(int& width, int& height, std::string& yuyv_out,
                            std::string& error, int timeout_s = 8);

    // Fetches file_path from the printer into data (get_init, then the
    // printer's get_raw and get_term requests). False on error or a CRC
    // mismatch; the session is closed when the transfer broke off.
    // Stops with an error once the file would grow beyond max_bytes.
    bool download(const std::string& file_path, std::string& data, std::string& error, int timeout_s = 180,
                  size_t max_bytes = size_t(256) << 20);

    // Asked while call() and download() wait for the printer: true ends the
    // read with "Cancelled". A job sets it for its run, so a printer switch
    // or Orca closing does not wait minutes for an answer.
    void set_cancel_check(std::function<bool()> cancelled);

    bool is_open() const;
    void close();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

class MakerbotLink : public PrintHost
{
public:
    explicit MakerbotLink(DynamicPrintConfig* config);
    ~MakerbotLink() override = default;

    const char* get_name() const override { return "MakerBot"; }

    bool      test(wxString& curl_info)               const override;
    wxString  get_test_ok_msg()                        const override;
    wxString  get_test_failed_msg(wxString& msg)       const override;
    bool      upload(PrintHostUpload upload_data,
                     ProgressFn prg_fn,
                     ErrorFn    err_fn,
                     InfoFn     info_fn)               const override;

    bool                       has_auto_discovery()        const override { return true;  }
    bool                       can_test()                  const override { return true;  }
    PrintHostPostUploadActions get_post_upload_actions()   const override
        { return PrintHostPostUploadActions(); }
    std::string                get_host()                  const override { return m_host; }

    static constexpr int SSL_PORT_BIRDWING    = 12309;
    static constexpr int LAVA_PORT            = 2222;
    // Confirmed via packet capture (see header comment) - NOT documented
    // anywhere officially, but this is what MakerBot Desktop 4.10.1 actually
    // connects to for every kaiten command/telemetry RPC.
    static constexpr int KAITEN_PLAINTEXT_PORT = 9999;

    bool is_birdwing() const { return m_is_birdwing; }
    kaiten::Channel channel() const { return m_channel; }

    // The name Orca pairs under, on the printer's list of authorized clients.
    static constexpr const char* PAIRING_USERNAME = "OrcaSlicer";

    // The note that names the .makerbot waiting, after "Print", for the
    // start in the Device tab, one per printer. host may be print_host as
    // typed: "http://", "https://" and a port do not change the note.
    // The note lives in makerbot_pending in the data folder, the copy in
    // a folder of its printer next to it.
    static std::string pending_print_file(const std::string& host);

    // Birdwing authorize result
    enum class BirdwingAuthResult { Success, Timeout, ConnectionFailed };

    // Perform handshake + authorize (blocks for up to timeout_s seconds).
    // On Success, error_or_token contains the one_time_token.
    // Called from BirdwingHandshakeDialog background thread.
    BirdwingAuthResult birdwing_authorize(std::string& error_or_token,
                                           int          timeout_s = 120) const;

    // Low-level raw SSL RPC (Birdwing only) - opens new connection each call
    bool birdwing_rpc(const std::string&    method,
                      const nlohmann::json& params,
                      nlohmann::json&       out,
                      std::string&          error,
                      int                   timeout_s = 10) const;

    // Opens a persistent plaintext kaiten session on port 9999 using this
    // printer's stored access_token (from printhost_password). Caller keeps
    // the returned session alive for the duration of repeated polling/control
    // calls (e.g. while the Device tab is visible) and closes it when done.
    // Returns nullptr with `error` set on failure.
    std::shared_ptr<KaitenSession> open_kaiten_session(std::string& error) const;

    // Fetches a single camera frame (YUYV) over an open session.
    bool get_camera_frame(KaitenSession& session, int& width, int& height,
                          std::string& yuyv_out, std::string& error) const;

    // COMPLETE correct print-start flow in ONE step, exactly like the
    // official MakerBot Print software (print_job_helper.js):
    //   1. print  {filepath: <basename>, transfer_wait: true}
    //   2. put    local_path -> "/current_thing/<basename>"
    // Exactly in this order. The Device tab calls this after the
    // build-plate confirmation. local_path is the finished .makerbot file.
    bool kaiten_print_and_upload(KaitenSession& session,
                                 const std::string& local_path,
                                 ProgressFn prg_fn, std::string& error) const;

    // Waits (up to timeout_s) until the print process asks for the build
    // plate and answers build_plate_cleared over the same session. Called
    // after the user confirmed an empty plate in Orca. False: the printer
    // did not ask in time or refused; it then waits for its own knob.
    bool clear_build_plate(KaitenSession& session, int timeout_s = 15) const;

private:
    std::string m_host;
    std::string m_access_token;   // old format (only if no refresh possible)
    std::string m_client_id;
    std::string m_client_secret;  // for token refresh on reconnection
    std::string m_birdwing_code;  // for token refresh on reconnection
    bool        m_is_birdwing { false };
    kaiten::Channel m_channel { kaiten::Channel::Birdwing };
    std::string     m_bot_type; // makerbot_bot_type of the profile, for messages
    int         m_port        { LAVA_PORT };

    // Pairing a Method over kaiten 9999: handshake (read), authorize, which
    // the printer answers after the confirmation on its display, then a
    // reauthorize on a new session to prove the pairing holds.
    BirdwingAuthResult method_authorize(std::string& error_or_secret, int timeout_s) const;

    // Fetches a fresh one-time access_token over HTTPS:443 (reconnection)
    bool refresh_access_token(std::string& token_out, std::string& error) const;

    // Birdwing file upload over Kaiten (put_init/put_raw/put_term) on an
    // already open + authenticated session. remote_path e.g.
    // "/home/current_thing/<name>.makerbot". Verified against a real Z18.
    bool kaiten_upload_file(KaitenSession& session,
                            const std::string& local_path,
                            const std::string& remote_path,
                            ProgressFn prg_fn, std::string& error) const;
    // Starts printing the already uploaded file.
    bool kaiten_print(KaitenSession& session,
                      const std::string& remote_path,
                      bool new_flow, std::string& error) const;


    // HTTP RPC for Lava/Method
    bool lava_rpc(const std::string&    method,
                  const nlohmann::json& params,
                  nlohmann::json&       out,
                  std::string&          error) const;
};

} // namespace Slic3r
#endif // slic3r_MakerbotLink_hpp_
