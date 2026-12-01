// MakerBot / UltiMaker Fork - Wi-Fi setup over USB (Birdwing).
// The printer side is simulated: FakeKaiten answers like kaiten 2.6.3
// (json.dumps style, notifications in between, stale answers, raw camera
// data) and cuts its output into arbitrary pieces.

#include <catch2/catch_all.hpp>

#include "slic3r/Utils/KaitenUsb.hpp"
#include "slic3r/Utils/KaitenUsbPlatform.hpp"

#include <boost/asio.hpp>
#include <boost/filesystem.hpp>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <string>
#include <random>
#include <thread>
#include <vector>

#if defined(__linux__)
#  include <unistd.h>
#endif

using namespace Slic3r;
using nlohmann::json;

namespace {

const char* const GOOD_PASSWORD = "Richtig-Passwort-\xc3\xa4\xc3\xb6"; // with umlauts
const char* const NET_PATH      = "/net/connman/service/wifi_0011_436166e9_managed_psk";
const char* const PAIR_CODE     = "QwErTyUiOpAsDfGhJkLzXcVbNmQwErTy"; // made up, 32 letters like kaiten's

// kaiten answers with Python's json.dumps: ", " and ": " separators.
std::string kaiten_dump(const json& j)
{
    std::string s = j.dump(-1, ' ', true);
    std::string out;
    bool in_str = false, esc = false;
    for (char c : s) {
        out.push_back(c);
        if (in_str) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') in_str = false;
            continue;
        }
        if (c == '"') in_str = true;
        else if (c == ',' || c == ':') out.push_back(' ');
    }
    return out;
}

class FakeKaiten : public KaitenUsbTransport
{
public:
    size_t chunk { 0 };          // 0: hand out everything at once
    bool   answer { true };      // false: swallow requests (timeout tests)
    bool   gone { false };       // read() reports a vanished device
    bool   noise { true };       // notifications, stale answers, camera data
    bool   write_fails { false }; // write() fails like a USB timeout
    int    fail_next_writes { 0 }; // so many writes fail, then they work
    size_t packet { 512 };         // max_packet_out()

    std::vector<std::string> raw_requests;

    bool open(std::string&, OpenError& kind) override { kind = OpenError::None; return true; }
    void close() override {}
    size_t max_packet_out() const override { return packet; }

    bool write(const std::string& data, int, std::string& error) override
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (write_fails || fail_next_writes > 0) {
            if (fail_next_writes > 0)
                --fail_next_writes;
            error = "fake: write timeout";
            return false;
        }
        raw_requests.push_back(data);
        const json req = json::parse(data, nullptr, false);
        if (req.is_discarded()) {
            error = "fake: unparsable request";
            return false;
        }
        if (!answer)
            return true;
        if (noise) {
            push(json{{"jsonrpc", "2.0"}, {"method", "system_notification"},
                      {"params", {{"info", {{"ip", ""}, {"machine_type", "moose"}, {"current_process", nullptr}}}}}});
            push(json{{"jsonrpc", "2.0"}, {"result", true}, {"id", 7}}); // stale, from an earlier session
            // a camera frame: notification, 16 header bytes, raw data full of JSON-looking bytes
            push(json{{"jsonrpc", "2.0"}, {"method", "camera_frame"}, {"params", {{"width", 2}, {"height", 1}}}});
            const std::string raw = "{\"x\": [}\"\\";
            const size_t total = 16 + raw.size();
            std::string header(16, '\0');
            header[0] = char((total >> 24) & 0xff);
            header[1] = char((total >> 16) & 0xff);
            header[2] = char((total >> 8) & 0xff);
            header[3] = char(total & 0xff);
            m_out += header + raw;
        }
        const long long id = req["id"].get<long long>();
        const std::string method = req["method"].get<std::string>();
        const json& params = req["params"];
        if (method == "handshake") {
            reply(id, json{{"machine_type", "moose"}, {"machine_name", "Testdrucker"}, {"vid", 9153}, {"pid", 6},
                           {"iserial", "23C10006000000000042"}, {"ip", ""}, {"api_version", "1.0.0"},
                           {"firmware_version", {{"major", 2}, {"minor", 6}, {"bugfix", 3}, {"build", 736}}}});
        } else if (method == "network_state") {
            reply(id, json{{"state", "offline"}, {"wifi", "enabled"}, {"tethering", false}, {"tether_name", ""}});
        } else if (method == "wifi_scan") {
            reply(id, json::array({
                json{{"path", NET_PATH}, {"name", "Caf\xc3\xa9"}, {"strength", 40}, {"password", "required"}},
                json{{"path", "/net/connman/service/wifi_0011_hidden_managed_psk"}, {"name", ""}, {"strength", 90}, {"password", "required"}},
                json{{"path", "/net/connman/service/wifi_0011_4f66666e_managed_none"}, {"name", "Offen"}, {"strength", 70}, {"password", "none"}},
                json{{"path", "/net/connman/service/wifi_0022_436166e9_managed_psk"}, {"name", "Caf\xc3\xa9"}, {"strength", 75}, {"password", "required"}},
            }));
        } else if (method == "wifi_connect") {
            const std::string pw = params.is_array() && params.size() > 1 && params[1].is_string() ? params[1].get<std::string>() : "";
            if (pw == GOOD_PASSWORD)
                reply(id, json{{"state", "wifi"}, {"ip", "192.0.2.55"}, {"name", "Caf\xc3\xa9"}, {"static", false}});
            else
                push_error(id, 52, "invalid wifi password");
        } else if (method == "ping") {
            reply(id, true);
        } else if (method == "get_authorized") {
            reply(id, json::array({ json{{"username", "OrcaSlicer"}, {"makerbot_account", false}, {"local_auth_count", 1}},
                                    json{{"username", "jemand@example.org"}, {"makerbot_account", true}, {"local_auth_count", 0}} }));
        } else if (method == "add_local_auth") {
            if (params.is_array() && params.size() == 2 && params[0] == "OrcaSlicer" && params[1].is_string())
                reply(id, std::string(PAIR_CODE));
            else
                push_error(id, -32602, "invalid params");
        } else {
            push_error(id, -32601, "method not found");
        }
        m_cv.notify_all();
        return true;
    }

    bool read(std::string& out, int timeout_ms, std::string& error) override
    {
        std::unique_lock<std::mutex> lk(m_mutex);
        m_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return !m_out.empty() || gone; });
        if (gone) {
            error = "USB device disconnected";
            return false;
        }
        const size_t n = chunk == 0 ? m_out.size() : std::min(chunk, m_out.size());
        out.append(m_out, 0, n);
        m_out.erase(0, n);
        return true;
    }

    void vanish()
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        gone = true;
        m_cv.notify_all();
    }

    void reappear()
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        gone = false;
        m_out.clear();
    }

private:
    void push(const json& j) { m_out += kaiten_dump(j); }
    void reply(long long id, const json& result) { push(json{{"jsonrpc", "2.0"}, {"result", result}, {"id", id}}); }
    void push_error(long long id, int code, const std::string& msg)
    {
        push(json{{"jsonrpc", "2.0"}, {"error", {{"code", code}, {"message", msg}}}, {"id", id}});
    }

    std::mutex              m_mutex;
    std::condition_variable m_cv;
    std::string             m_out;
};

struct SessionRig
{
    // the session goes first on destruction: its stop() still logs
    std::vector<std::string> log;
    std::vector<std::string> notifications;
    std::mutex               mutex;
    FakeKaiten*              fake { nullptr };
    std::unique_ptr<KaitenUsbSession> session;

    ~SessionRig() { session.reset(); }

    explicit SessionRig(size_t chunk)
    {
        auto f = std::make_unique<FakeKaiten>();
        f->chunk = chunk;
        fake     = f.get();
        session  = std::make_unique<KaitenUsbSession>(std::move(f));
        session->set_log_sink([this](const std::string& l) { std::lock_guard<std::mutex> lk(mutex); log.push_back(l); });
        session->set_notification_callback([this](const std::string& m, const json&) {
            std::lock_guard<std::mutex> lk(mutex);
            notifications.push_back(m);
        });
        std::string err;
        KaitenUsbTransport::OpenError kind;
        REQUIRE(session->start(err, kind));
    }
};

} // namespace

TEST_CASE("kaiten framing survives every split point", "[KaitenUsb]")
{
    const std::string a = "{\"jsonrpc\": \"2.0\", \"result\": {\"name\": \"a}b{c\\\"d\", \"l\": [1, {\"x\": []}]}, \"id\": 5}";
    const std::string b = "{\"jsonrpc\": \"2.0\", \"method\": \"system_notification\", \"params\": {\"info\": {}}}";
    const std::string stream = a + "\n" + b + " [1, 2]";
    for (size_t cut = 0; cut <= stream.size(); ++cut) {
        KaitenJsonFramer f;
        std::vector<std::string> out;
        REQUIRE(f.feed(stream.data(), cut, out));
        REQUIRE(f.feed(stream.data() + cut, stream.size() - cut, out));
        REQUIRE(out.size() == 3);
        CHECK(out[0] == a);
        CHECK(out[1] == b);
        CHECK(out[2] == "[1, 2]");
        CHECK(f.idle());
    }
}

TEST_CASE("kaiten framing steps over raw camera data and limits sizes", "[KaitenUsb]")
{
    const std::string note = "{\"jsonrpc\": \"2.0\", \"method\": \"camera_frame\", \"params\": {}}";
    const std::string raw  = "{{{\"\"\\";
    std::string header(16, '\0');
    header[3] = char(16 + raw.size());
    const std::string next = "{\"id\": 1, \"result\": 2, \"jsonrpc\": \"2.0\"}";
    const std::string stream = note + header + raw + next;
    for (size_t step : { size_t(1), size_t(3), size_t(17), stream.size() }) {
        KaitenJsonFramer f;
        std::vector<std::string> out;
        for (size_t i = 0; i < stream.size(); i += step)
            REQUIRE(f.feed(stream.data() + i, std::min(step, stream.size() - i), out));
        REQUIRE(out.size() == 2);
        CHECK(out[1] == next);
    }
    KaitenJsonFramer small(64);
    std::vector<std::string> out;
    const std::string big = "{\"k\": \"" + std::string(100, 'x') + "\"}";
    CHECK_FALSE(small.feed(big.data(), big.size(), out));
    CHECK(out.empty());
    REQUIRE(small.feed(next.data(), next.size(), out));
    CHECK(out.size() == 1);
}

TEST_CASE("USB requests are ASCII only and never a multiple of 64 bytes", "[KaitenUsb]")
{
    const std::string req = kaiten_usb_build_request(12, "wifi_connect",
                                                     json::array({ NET_PATH, std::string(GOOD_PASSWORD) + "\xe2\x82\xac\xf0\x9f\x98\x80" }));
    for (unsigned char c : req)
        REQUIRE(c < 0x80);
    CHECK_THAT(req, Catch::Matchers::ContainsSubstring("\\u00e4"));
    CHECK_THAT(req, Catch::Matchers::ContainsSubstring("\\ud83d\\ude00"));
    const json back = json::parse(req);
    CHECK(back["params"][1].get<std::string>() == std::string(GOOD_PASSWORD) + "\xe2\x82\xac\xf0\x9f\x98\x80");

    // every length that lands exactly on 64, 128, ... 512 bytes gets one space
    int hits = 0;
    for (size_t n = 0; n < 600; ++n) {
        const json params = json::array({ std::string(n, 'a') });
        const std::string plain = json{{"jsonrpc", "2.0"}, {"method", "ping"}, {"id", 1}, {"params", params}}.dump(-1, ' ', true);
        const std::string r     = kaiten_usb_build_request(1, "ping", params);
        CHECK(r.size() % 64 != 0);
        if (plain.size() % 64 == 0) {
            CHECK(r.size() == plain.size() + 1);
            CHECK(r.back() == ' ');
            CHECK_FALSE(json::parse(r, nullptr, false).is_discarded());
            ++hits;
        }
    }
    CHECK(hits >= 8); // 64 .. 512 at least

    // the fixed requests of the dialog, over the whole id range of a session
    const std::string secret = kaiten_make_client_secret();
    const std::vector<std::pair<std::string, json>> fixed = {
        { "handshake", json::object() },     { "ping", json::object() },
        { "network_state", json::object() }, { "wifi_scan", json::array({ true }) },
        { "wifi_enable", json::object() },   { "get_authorized", json::object() },
        { "add_local_auth", json::array({ KAITEN_PAIRING_USERNAME, secret }) },
        { "wifi_forget", json::array({ NET_PATH }) },
    };
    for (long long id : { 100000LL, 123456LL, 899999LL, 900000LL, 999999LL, 1000000LL, 9999999LL })
        for (const auto& m : fixed)
            CHECK(kaiten_usb_build_request(id, m.first, m.second).size() % 64 != 0);
    // wifi_enable used to be exactly 64 bytes with a six-digit id
    CHECK(kaiten_usb_build_request(123456, "wifi_enable", json::object()).size() == 65);
}

TEST_CASE("only the Wi-Fi allow-list goes out over USB", "[KaitenUsb]")
{
    std::string why;
    for (const char* m : { "handshake", "ping", "network_state", "wifi_scan", "wifi_enable" })
        CHECK(kaiten_usb_method_allowed(m, json::object(), why));
    CHECK(kaiten_usb_method_allowed("wifi_connect", json::array({ NET_PATH, "x" }), why));
    CHECK(kaiten_usb_method_allowed("wifi_forget", json{{"path", NET_PATH}}, why));
    for (const char* m : { "update_mac_address", "set_keys", "record_serial_dict", "get_unique_identifiers",
                           "wifi_reset", "wifi_disconnect", "wifi_disable", "set_static_ipv4", "add_local_auth",
                           "load_filament", "print", "birdwing_list", "connman_get_services" })
        CHECK_FALSE(kaiten_usb_method_allowed(m, json::object(), why));
    CHECK_FALSE(kaiten_usb_method_allowed("wifi_forget", json::object(), why));   // would forget the current network
    CHECK_FALSE(kaiten_usb_method_allowed("wifi_forget", json::array({ "" }), why));
    CHECK_FALSE(kaiten_usb_method_allowed("wifi_connect", json::array(), why));
    CHECK_FALSE(kaiten_usb_method_allowed("network_state", json("x"), why));

    SessionRig rig(0);
    json resp;
    std::string err;
    CHECK_FALSE(rig.session->call("set_keys", json{{"ssl_key", "x"}}, resp, err, 1000));
    CHECK_FALSE(rig.session->call("wifi_forget", json::array(), resp, err, 1000));
    CHECK(rig.fake->raw_requests.empty()); // refused before the printer sees anything
}

TEST_CASE("a Wi-Fi setup runs through the simulated printer", "[KaitenUsb]")
{
    for (size_t chunk : { size_t(0), size_t(1), size_t(7), size_t(512) }) {
        SessionRig rig(chunk);
        json resp;
        std::string err;

        REQUIRE(rig.session->call("handshake", json::object(), resp, err, 5000));
        CHECK(resp["result"]["machine_type"] == "moose");

        REQUIRE(rig.session->call("network_state", json::object(), resp, err, 5000));
        KaitenNetworkState st;
        REQUIRE(kaiten_parse_network_state(resp["result"], st));
        CHECK(st.state == "offline");
        CHECK(st.wifi == "enabled");
        CHECK_FALSE(st.tethering);

        REQUIRE(rig.session->call("wifi_scan", json::array({ true }), resp, err, 5000));
        const auto nets = kaiten_parse_wifi_scan(resp["result"]);
        REQUIRE(nets.size() == 2);                    // hidden dropped, two "Cafe" merged
        CHECK(nets[0].name == "Caf\xc3\xa9");
        CHECK(nets[0].strength == 75);                // the stronger one survives
        CHECK(nets[1].password == "none");

        REQUIRE(rig.session->call("wifi_connect", json::array({ NET_PATH, "falsch-falsch" }), resp, err, 5000));
        CHECK(kaiten_response_error_code(resp) == 52);

        REQUIRE(rig.session->call("wifi_connect", json::array({ NET_PATH, GOOD_PASSWORD }), resp, err, 5000));
        CHECK(kaiten_response_error_code(resp) == 0);
        CHECK(resp["result"]["ip"] == "192.0.2.55");

        // every request reached the printer in one piece, ASCII only
        for (const std::string& r : rig.fake->raw_requests) {
            CHECK(r.size() % 64 != 0); // ends with a short packet at 64 and at 512 bytes
            for (unsigned char c : r)
                CHECK(c < 0x80);
        }
        std::lock_guard<std::mutex> lk(rig.mutex);
        CHECK(std::count(rig.notifications.begin(), rig.notifications.end(), "system_notification") >= 5);
        CHECK(rig.session->messages_received() >= 15);
    }
}

TEST_CASE("the handshake fits into one full-speed packet", "[KaitenUsb]")
{
    // The retry loop while the printer starts (N1) keeps its session after
    // a write timeout only for requests of one packet. Windows and macOS
    // report no packet size, 64 is assumed there: the handshake must fit,
    // over the whole id range of a session (start 100000..900000).
    for (long long id : { 100000LL, 900000LL, 999999LL, 1000000LL, 9999999LL })
        CHECK(kaiten_usb_build_request(id, "handshake", json::object()).size() <= 64);
    CHECK(kaiten_usb_build_request(999999, "handshake", json::object()).size() == 62); // 2 bytes to spare
}

TEST_CASE("the Wi-Fi password never reaches the log", "[KaitenUsb][Security]")
{
    SessionRig rig(3);
    json resp;
    std::string err;
    REQUIRE(rig.session->call("wifi_connect", json::array({ NET_PATH, GOOD_PASSWORD }), resp, err, 5000));
    rig.fake->answer = false;
    CHECK_FALSE(rig.session->call("wifi_connect", json::array({ NET_PATH, GOOD_PASSWORD }), resp, err, 300));
    CHECK(err == "timeout");
    rig.session->stop();
    std::lock_guard<std::mutex> lk(rig.mutex);
    REQUIRE_FALSE(rig.log.empty());
    for (const std::string& line : rig.log) {
        CHECK(line.find("Richtig") == std::string::npos);
        CHECK(line.find("Passwort") == std::string::npos);
        CHECK(line.find("connman") == std::string::npos); // no parameters at all
    }
}

TEST_CASE("timeouts and a vanished device end a call", "[KaitenUsb]")
{
    SessionRig rig(0);
    json resp;
    std::string err;
    rig.fake->answer = false;
    const auto t0 = std::chrono::steady_clock::now();
    CHECK_FALSE(rig.session->call("ping", json::object(), resp, err, 300));
    CHECK(err == "timeout");
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(3));

    std::thread killer([&] { std::this_thread::sleep_for(std::chrono::milliseconds(100)); rig.fake->vanish(); });
    CHECK_FALSE(rig.session->call("ping", json::object(), resp, err, 5000));
    killer.join();
    CHECK(err == "USB device disconnected");
    CHECK_FALSE(rig.session->alive());
    CHECK_FALSE(rig.session->call("ping", json::object(), resp, err, 100));
}

TEST_CASE("a failed write longer than one packet ends the session", "[KaitenUsb]")
{
    SessionRig  rig(0);
    json        resp;
    std::string err;
    REQUIRE(rig.session->call("ping", json::object(), resp, err, 5000));
    rig.fake->packet      = 16; // the request is longer than one packet
    rig.fake->write_fails = true;
    CHECK_FALSE(rig.session->call("ping", json::object(), resp, err, 5000));
    CHECK(err == "fake: write timeout");
    CHECK_FALSE(rig.session->alive());
    rig.fake->write_fails = false;
    const size_t sent = rig.fake->raw_requests.size();
    CHECK_FALSE(rig.session->call("network_state", json::object(), resp, err, 1000));
    CHECK(err.find("USB write failed") != std::string::npos);
    CHECK(rig.fake->raw_requests.size() == sent); // nothing more goes out
}

TEST_CASE("a write timeout of one packet keeps the session", "[KaitenUsb]")
{
    SessionRig  rig(0);
    json        resp;
    std::string err;
    // The printer is still starting and does not read: the first handshake
    // runs into the write timeout, the second one is answered.
    rig.fake->fail_next_writes = 1;
    CHECK_FALSE(rig.session->call("handshake", json::object(), resp, err, 3000));
    CHECK(err == "fake: write timeout");
    CHECK(rig.session->alive()); // one packet: nothing of it is on the wire
    REQUIRE(rig.session->call("handshake", json::object(), resp, err, 3000));
    CHECK(resp["result"]["machine_type"] == "moose");
    CHECK(rig.fake->raw_requests.size() == 1);
}

TEST_CASE("a failed rescan is a USB error and not a missing network", "[KaitenUsb]")
{
    SessionRig  rig(0);
    std::string err;
    std::string path = NET_PATH;
    CHECK(kaiten_find_network(*rig.session, "Caf\xc3\xa9", path, err) == KaitenScanResult::Found);
    CHECK(path.rfind("/net/connman/service/wifi_", 0) == 0);
    std::string gone = "/net/connman/service/wifi_0033_6e6f7065_managed_psk";
    CHECK(kaiten_find_network(*rig.session, "Nirgendwo", gone, err) == KaitenScanResult::NotFound);
    // a write timeout of one packet: the session stays (N1), the scan failed
    rig.fake->fail_next_writes = 1;
    std::string again = NET_PATH;
    CHECK(kaiten_find_network(*rig.session, "Caf\xc3\xa9", again, err) == KaitenScanResult::Failed);
    CHECK(err == "fake: write timeout");
    CHECK(rig.session->alive());
    CHECK(kaiten_find_network(*rig.session, "Caf\xc3\xa9", again, err) == KaitenScanResult::Found);
}

TEST_CASE("session errors are sorted into kinds for the dialog", "[KaitenUsb]")
{
    std::string detail;
    CHECK(kaiten_usb_error_kind("timeout", detail) == KaitenUsbErrorKind::NoAnswer);
    CHECK(detail.empty());
    CHECK(kaiten_usb_error_kind("USB device disconnected", detail) == KaitenUsbErrorKind::Disconnected);
    CHECK(kaiten_usb_error_kind("USB write timeout", detail) == KaitenUsbErrorKind::WriteTimeout);
    CHECK(kaiten_usb_error_kind("USB write failed: USB write timeout", detail) == KaitenUsbErrorKind::WriteFailed);
    CHECK(detail == "USB write timeout");
    CHECK(kaiten_usb_error_kind("USB read keeps failing: Protocol error", detail) == KaitenUsbErrorKind::ReadFailing);
    CHECK(detail == "Protocol error");
    CHECK(kaiten_usb_error_kind("USB write: Broken pipe", detail) == KaitenUsbErrorKind::Other);
    CHECK(detail.empty());
    CHECK(kaiten_usb_error_kind("USB write failed", detail) == KaitenUsbErrorKind::Other);
    CHECK(kaiten_usb_error_kind("", detail) == KaitenUsbErrorKind::Other);

    // the texts the session itself makes
    SessionRig  rig(0);
    json        resp;
    std::string err;
    rig.fake->answer = false;
    CHECK_FALSE(rig.session->call("ping", json::object(), resp, err, 300));
    CHECK(kaiten_usb_error_kind(err, detail) == KaitenUsbErrorKind::NoAnswer);
    rig.fake->answer      = true;
    rig.fake->packet      = 16; // the request is longer than one packet: the session ends
    rig.fake->write_fails = true;
    CHECK_FALSE(rig.session->call("ping", json::object(), resp, err, 1000));
    CHECK_FALSE(rig.session->alive());
    CHECK_FALSE(rig.session->call("ping", json::object(), resp, err, 1000));
    CHECK(kaiten_usb_error_kind(err, detail) == KaitenUsbErrorKind::WriteFailed);
    CHECK(detail == "fake: write timeout");
}

TEST_CASE("kaiten results and errors are read defensively", "[KaitenUsb]")
{
    KaitenNetworkState st;
    CHECK_FALSE(kaiten_parse_network_state(json::array(), st));
    CHECK_FALSE(kaiten_parse_network_state(json{{"wifi", "enabled"}}, st));
    REQUIRE(kaiten_parse_network_state(json{{"state", "ethernet"}, {"ip", "192.0.2.9"}, {"wifi", "enabled"},
                                            {"service_hash", "eth"}, {"tethering", false}}, st));
    CHECK(st.ip == "192.0.2.9");
    CHECK(kaiten_parse_wifi_scan(json::object()).empty());
    CHECK(kaiten_response_error_code(json{{"jsonrpc", "2.0"}, {"result", nullptr}, {"id", 1}}) == 0);
    const json e55 = json{{"error", {{"code", 55}, {"message", "wifi error"}, {"data", {"connect-failed"}}}}};
    CHECK(kaiten_response_error_code(e55) == 55);
    CHECK_THAT(kaiten_response_error_message(e55), Catch::Matchers::ContainsSubstring("connect-failed"));
    CHECK(kaiten_response_error_code(json{{"error", "odd"}}) == -1);

    CHECK(kaiten_wifi_password_plausible("12345678"));
    CHECK(kaiten_wifi_password_plausible(std::string(64, 'a')));
    CHECK_FALSE(kaiten_wifi_password_plausible(std::string(64, 'x')));
    CHECK_FALSE(kaiten_wifi_password_plausible("1234567"));
    CHECK_FALSE(kaiten_wifi_password_plausible(GOOD_PASSWORD)); // umlauts: allowed, but only with a warning

    std::string secret = "geheim";
    kaiten_wipe(secret);
    CHECK(secret.empty());
}

TEST_CASE("a broken session can be started again", "[KaitenUsb]")
{
    SessionRig  rig(0);
    json        resp;
    std::string err;
    KaitenUsbTransport::OpenError kind;
    rig.fake->vanish(); // the reader ends on its own
    for (int i = 0; i < 50 && rig.session->alive(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    REQUIRE_FALSE(rig.session->alive());
    rig.fake->reappear();
    REQUIRE(rig.session->start(err, kind)); // no std::terminate on the old reader
    CHECK(rig.session->call("ping", json::object(), resp, err, 5000));

    rig.fake->packet      = 16; // longer than one packet: the session ends
    rig.fake->write_fails = true; // the reader still runs
    CHECK_FALSE(rig.session->call("ping", json::object(), resp, err, 5000));
    CHECK_FALSE(rig.session->alive());
    rig.fake->write_fails = false;
    REQUIRE(rig.session->start(err, kind));
    CHECK(rig.session->call("ping", json::object(), resp, err, 5000));
}

TEST_CASE("the network check asks kaiten's handshake", "[KaitenUsb]")
{
    namespace asio = boost::asio;
    using tcp = asio::ip::tcp;
    asio::io_context io;
    tcp::acceptor acceptor(io, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
    const int port = acceptor.local_endpoint().port();
    std::thread printer([&] {
        tcp::socket s(io);
        acceptor.accept(s);
        char buf[512];
        boost::system::error_code ec;
        const size_t n = s.read_some(asio::buffer(buf), ec); // the request, in one piece
        const json req = json::parse(std::string(buf, n), nullptr, false);
        const long long id = req.is_object() && req.contains("id") ? req["id"].get<long long>() : -1;
        const std::string answer = kaiten_dump(json{{"jsonrpc", "2.0"}, {"result",
            {{"machine_type", "moose"}, {"iserial", "23C10006000000000042"}, {"vid", 9153}}}, {"id", id}});
        const std::string note = kaiten_dump(json{{"jsonrpc", "2.0"}, {"method", "state_notification"}, {"params", {}}});
        asio::write(s, asio::buffer(note + answer.substr(0, 10)), ec);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        asio::write(s, asio::buffer(answer.substr(10)), ec);
    });
    json result;
    std::string err;
    REQUIRE(kaiten_tcp_handshake("127.0.0.1", 3000, result, err, port));
    printer.join();
    CHECK(result["machine_type"] == "moose");

    // nobody listening: a quick, clean failure
    tcp::acceptor closed(io, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
    const int dead_port = closed.local_endpoint().port();
    closed.close();
    CHECK_FALSE(kaiten_tcp_handshake("127.0.0.1", 2000, result, err, dead_port));
    CHECK_FALSE(err.empty());
}

TEST_CASE("a USB pipe that keeps failing ends the session", "[KaitenUsb]")
{
    KaitenReadErrorBudget budget(3);
    CHECK(budget.note(false));
    CHECK(budget.note(false));
    CHECK(budget.note(true)); // a good read starts over
    CHECK(budget.failures() == 0);
    CHECK(budget.note(false));
    CHECK(budget.note(false));
    CHECK_FALSE(budget.note(false));
    CHECK(budget.failures() == 3);
    KaitenReadErrorBudget standard;
    int resubmitted = 0;
    while (standard.note(false))
        ++resubmitted;
    CHECK(resubmitted == 9); // the Linux transport gives up at the 10th failure in a row
}

TEST_CASE("model table and udev rule", "[KaitenUsb]")
{
    CHECK(kaiten_usb_model_name(0x0006) == "MakerBot Replicator Z18");
    CHECK(kaiten_usb_is_kaiten_pid(0x0004));
    CHECK(kaiten_usb_is_kaiten_pid(0x000B));
    CHECK(kaiten_usb_is_kaiten_pid(0x0123)); // unknown Birdwing range
    CHECK_FALSE(kaiten_usb_is_kaiten_pid(0xB017)); // Replicator 2X (serial, no kaiten)
    CHECK_FALSE(kaiten_usb_is_kaiten_pid(0x0002)); // Digitizer
    CHECK_FALSE(kaiten_usb_is_untested_pid(0x0006));
    CHECK(kaiten_usb_is_untested_pid(0x000F));
    CHECK_THAT(kaiten_usb_udev_rule(), Catch::Matchers::ContainsSubstring("TAG+=\"uaccess\""));
    CHECK_THAT(kaiten_usb_udev_commands(), Catch::Matchers::ContainsSubstring("/etc/udev/rules.d/71-makerbot-birdwing.rules"));
}

#if defined(__linux__)
TEST_CASE("Birdwing printers are found in sysfs", "[KaitenUsb]")
{
    namespace bfs = boost::filesystem;
    std::random_device rd;
    const bfs::path base = bfs::temp_directory_path() / ("kaiten-usb-" + std::to_string(rd()) + "-" + std::to_string(rd()));
    const bfs::path sys = base / "sys", dev = base / "dev";
    auto put = [](const bfs::path& p, const std::string& text) {
        bfs::create_directories(p.parent_path());
        std::ofstream(p.string()) << text << "\n";
    };
    // the Z18, with usblp bound
    put(sys / "1-4" / "idVendor", "23c1");
    put(sys / "1-4" / "idProduct", "0006");
    put(sys / "1-4" / "busnum", "1");
    put(sys / "1-4" / "devnum", "9");
    put(sys / "1-4" / "serial", "23C10006000000000042");
    put(sys / "1-4:1.0" / "bInterfaceNumber", "00");
    put(sys / "1-4:1.0" / "bInterfaceClass", "07");
    put(sys / "1-4:1.0" / "ep_01" / "type", "Bulk");
    put(sys / "1-4:1.0" / "ep_01" / "direction", "out");
    put(sys / "1-4:1.0" / "ep_01" / "bEndpointAddress", "01");
    put(sys / "1-4:1.0" / "ep_01" / "wMaxPacketSize", "0200");
    put(sys / "1-4:1.0" / "ep_82" / "type", "Bulk");
    put(sys / "1-4:1.0" / "ep_82" / "direction", "in");
    put(sys / "1-4:1.0" / "ep_82" / "bEndpointAddress", "82");
    bfs::create_directories(base / "drivers" / "usblp");
    bfs::create_symlink(base / "drivers" / "usblp", sys / "1-4:1.0" / "driver");
    put(dev / "001" / "009", "");
    // not ours: a Replicator 2X, another vendor, a root hub
    put(sys / "1-5" / "idVendor", "23c1");
    put(sys / "1-5" / "idProduct", "b017");
    put(sys / "1-6" / "idVendor", "046d");
    put(sys / "1-6" / "idProduct", "c52b");
    put(sys / "usb1" / "idVendor", "1d6b");
    // a Mini+ at full speed (USB 1.1 hub): wMaxPacketSize 64, and a
    // Replicator+ whose sysfs gives no wMaxPacketSize at all
    for (const char* name : { "1-7", "1-8" }) {
        const std::string n = name;
        put(sys / n / "idVendor", "23c1");
        put(sys / n / "idProduct", n == "1-7" ? "0008" : "000b");
        put(sys / n / "busnum", "1");
        put(sys / n / "devnum", n == "1-7" ? "10" : "11");
        put(sys / (n + ":1.0") / "bInterfaceNumber", "00");
        put(sys / (n + ":1.0") / "bInterfaceClass", "07");
        put(sys / (n + ":1.0") / "ep_01" / "type", "Bulk");
        put(sys / (n + ":1.0") / "ep_01" / "direction", "out");
        put(sys / (n + ":1.0") / "ep_01" / "bEndpointAddress", "01");
        if (n == "1-7")
            put(sys / (n + ":1.0") / "ep_01" / "wMaxPacketSize", "0040");
        put(sys / (n + ":1.0") / "ep_82" / "type", "Bulk");
        put(sys / (n + ":1.0") / "ep_82" / "direction", "in");
        put(sys / (n + ":1.0") / "ep_82" / "bEndpointAddress", "82");
    }

    const auto found = kaiten_usb_enumerate(sys.string(), dev.string());
    REQUIRE(found.size() == 3);
    const KaitenUsbDeviceInfo& d = found[0];
    CHECK(d.locator == "1-4");
    CHECK(d.pid == 0x0006);
    CHECK(d.model == "MakerBot Replicator Z18");
    CHECK(d.node == (dev / "001" / "009").string());
    CHECK(d.interface_number == 0);
    CHECK(d.interface_class == 7);
    CHECK(d.ep_in == 0x82);
    CHECK(d.ep_out == 0x01);
    CHECK(d.max_packet_out == 512);
    CHECK(d.kernel_driver == "usblp");
    CHECK(d.serial_tail == "0042");
    CHECK(d.usable());
    CHECK(d.accessible == (::access(d.node.c_str(), R_OK | W_OK) == 0));
    CHECK(kaiten_usb_make_transport(d)->max_packet_out() == 512);
    // the value really comes from sysfs, and "unknown" means 64
    CHECK(found[1].locator == "1-7");
    CHECK(found[1].max_packet_out == 64);
    CHECK(kaiten_usb_make_transport(found[1])->max_packet_out() == 64);
    CHECK(found[2].locator == "1-8");
    CHECK(found[2].max_packet_out == 0);
    CHECK(kaiten_usb_make_transport(found[2])->max_packet_out() == 64);
    bfs::remove_all(base);
}
#endif

TEST_CASE("KaitenUsb: Windows device paths", "[KaitenUsb]")
{
    using Slic3r::kaiten_usb_native::parse_windows_path;
    uint16_t    pid = 0;
    std::string tail;
    // Made-up instance ids, not of a real printer.
    CHECK(parse_windows_path("\\\\?\\usb#vid_23c1&pid_0006#23c100aa11bb#{a5dcbf10-6530-11d2-901f-00c04fb951ed}", pid, tail));
    CHECK(pid == 0x0006);
    CHECK(tail == "11BB");
    CHECK(parse_windows_path("\\\\?\\USB#VID_23C1&PID_000B#23C100AA22CC#{28D78FAD-5A12-11D1-AE5B-0000F803A8C2}", pid, tail));
    CHECK(pid == 0x000B);
    CHECK(tail == "22CC");
    CHECK(parse_windows_path("\\\\?\\usb#vid_23c1&pid_0004#5&1a2b3c4d&0&2#{a5dcbf10-6530-11d2-901f-00c04fb951ed}", pid, tail));
    CHECK(pid == 0x0004);
    CHECK(tail.empty());
    CHECK(parse_windows_path("\\\\?\\usb#vid_23c1&pid_000e&mi_00#7&abc&0&0000#{a5dcbf10-6530-11d2-901f-00c04fb951ed}", pid, tail));
    CHECK(pid == 0x000E);
    CHECK_FALSE(parse_windows_path("\\\\?\\usb#vid_1234&pid_0006#23c100aa11bb#{x}", pid, tail));
    CHECK_FALSE(parse_windows_path("\\\\?\\usb#vid_23c1&pid_00zz#23c100aa11bb#{x}", pid, tail));
    CHECK_FALSE(parse_windows_path("\\\\?\\usb#vid_23c1&pid_00061#a#{x}", pid, tail));
    CHECK_FALSE(parse_windows_path("\\\\?\\usb#vid_23c1&pid_000", pid, tail));
    CHECK_FALSE(parse_windows_path("", pid, tail));
}

TEST_CASE("pairing over USB: read-only pre-check before add_local_auth", "[KaitenUsb][Security]")
{
    std::string       why;
    const std::string secret = kaiten_make_client_secret();
    CHECK(kaiten_client_secret_valid(secret));
    CHECK(secret != kaiten_make_client_secret());
    CHECK_FALSE(kaiten_client_secret_valid("orca_ABCDEFGHIJKLMNOP"));
    CHECK_FALSE(kaiten_client_secret_valid("orca_abc"));
    CHECK_FALSE(kaiten_client_secret_valid("xxxx_abcdefghijklmnop"));

    CHECK(kaiten_usb_method_allowed("get_authorized", json::object(), why));
    CHECK(kaiten_usb_method_allowed("add_local_auth", json::array({ "OrcaSlicer", secret }), why));
    CHECK(kaiten_usb_method_allowed("add_local_auth", json{{"username", "OrcaSlicer"}, {"local_secret", secret}}, why));
    CHECK_FALSE(kaiten_usb_method_allowed("add_local_auth", json::array({ "jemand", secret }), why));
    CHECK_FALSE(kaiten_usb_method_allowed("add_local_auth", json::array({ "OrcaSlicer", "kurz" }), why));
    CHECK_FALSE(kaiten_usb_method_allowed("add_local_auth", json::array({ "OrcaSlicer", secret, "x" }), why));
    CHECK_FALSE(kaiten_usb_method_allowed("add_local_auth", json::array({ "OrcaSlicer" }), why));
    for (const char* m : { "authorize", "reauthorize", "fcgi_reauthorize", "add_makerbot_account", "deauthorize",
                           "clear_authorized" })
        CHECK_FALSE(kaiten_usb_method_allowed(m, json::object(), why));

    CHECK(kaiten_local_code_plausible(PAIR_CODE));
    CHECK_FALSE(kaiten_local_code_plausible("kurz"));
    CHECK_FALSE(kaiten_local_code_plausible(std::string(32, '%')));

    KaitenAuthSummary none;
    CHECK_FALSE(kaiten_parse_authorized(json::object(), none));
    CHECK_FALSE(none.valid);

    SessionRig  rig(5);
    json        resp;
    std::string err;
    REQUIRE(rig.session->call("get_authorized", json::object(), resp, err, 5000));
    KaitenAuthSummary auth;
    REQUIRE(kaiten_parse_authorized(resp["result"], auth));
    CHECK(auth.valid);
    CHECK(auth.accounts == 2);
    CHECK(auth.orca_local_auths == 1);
    REQUIRE(rig.session->call("add_local_auth", json::array({ KAITEN_PAIRING_USERNAME, secret }), resp, err, 5000));
    REQUIRE(resp["result"].is_string());
    CHECK(kaiten_local_code_plausible(resp["result"].get<std::string>()));
    // refused before the printer sees it
    const size_t sent = rig.fake->raw_requests.size();
    CHECK_FALSE(rig.session->call("add_local_auth", json::array({ "jemand", secret }), resp, err, 1000));
    CHECK(rig.fake->raw_requests.size() == sent);
    rig.session->stop();
    std::lock_guard<std::mutex> lk(rig.mutex);
    REQUIRE_FALSE(rig.log.empty());
    for (const std::string& line : rig.log) {
        CHECK(line.find(secret) == std::string::npos);
        CHECK(line.find(PAIR_CODE) == std::string::npos);
        CHECK(line.find("jemand") == std::string::npos);
    }
}

TEST_CASE("one pairing per printer and dialog", "[KaitenUsb][Security]")
{
    KaitenPairingCache cache;
    CHECK_FALSE(cache.has("A"));
    std::string token = "orca_abcdefghijklmnop:QwErTyUiOpAsDfGhJkLzXcVbNmQwErTy"; // made up
    cache.store("A", token);
    CHECK(token.empty()); // taken over, no copy left with the caller
    CHECK(cache.has("A"));
    CHECK_FALSE(cache.has("B"));
    CHECK(cache.token("B").empty()); // never handed out for another printer
    CHECK(cache.token("A") == "orca_abcdefghijklmnop:QwErTyUiOpAsDfGhJkLzXcVbNmQwErTy");
    cache.clear();
    CHECK_FALSE(cache.has("A"));
    CHECK(cache.token("A").empty());

    // A printer without a serial number: nothing kept, nothing handed out.
    std::string orphan = "orca_abcdefghijklmnop:AsDfGhJkLzXcVbNmQwErTyUiOpAsDfGh"; // made up
    cache.store("", orphan);
    CHECK(orphan.empty());
    CHECK_FALSE(cache.has(""));
    CHECK(cache.token("").empty());
    std::string kept = "orca_abcdefghijklmnop:QwErTyUiOpAsDfGhJkLzXcVbNmQwErTy";
    cache.store("A", kept);
    cache.store("", orphan); // leaves the pair of A alone
    CHECK(cache.has("A"));
}

TEST_CASE("MakerBot's USB service is recognised by its signal folder", "[KaitenUsb]")
{
    namespace bfs = boost::filesystem;
    std::random_device rd;
    const bfs::path dir = bfs::temp_directory_path() / ("kaiten-mbd-" + std::to_string(rd()) + "-" + std::to_string(rd()));
    CHECK_FALSE(kaiten_usb_makerbot_service_active(dir.string())); // no folder at all
    bfs::create_directories(dir);
    CHECK_FALSE(kaiten_usb_makerbot_service_active(dir.string()));
    bfs::create_directories(dir / "something-else");
    CHECK_FALSE(kaiten_usb_makerbot_service_active(dir.string()));
    const bfs::path signal = dir / ".mbd-9153-6-23C10006000000000042-50123"; // made-up serial
    bfs::create_directories(signal);
    CHECK(kaiten_usb_makerbot_service_active(dir.string()));
    bfs::last_write_time(signal, std::time(nullptr) - 60); // the service died a minute ago
    CHECK_FALSE(kaiten_usb_makerbot_service_active(dir.string()));
    bfs::remove_all(dir);
#if defined(__linux__)
    CHECK_FALSE(kaiten_usb_makerbot_service_active()); // MakerBot's software never ran on Linux
#endif
}
