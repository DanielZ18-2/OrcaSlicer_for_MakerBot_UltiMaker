// What the MakerBot device tab decides from kaiten answers and which calls
// it sends, checked without a printer. Field and method names as MakerBot
// Print 4.10.1 and MakerBot Desktop 3.10 use them.
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <optional>
#include <string>
#include <vector>

#include <boost/asio.hpp>
#include <nlohmann/json.hpp>

#include "slic3r/Utils/MakerbotLink.hpp"

using namespace Slic3r;

namespace {

// get_system_information with the given current_process.
nlohmann::json info_with(const nlohmann::json &process) { return nlohmann::json{{"current_process", process}}; }

} // namespace

TEST_CASE("The MakerBot device tab offers what the printer's process allows", "[MakerbotLink]")
{
    SECTION("no process: preheat, unload and start") {
        const kaiten::Controls c = kaiten::controls_for(kaiten::parse_process(info_with(nullptr)));
        CHECK(c.idle);
        CHECK_FALSE(c.pause);
        CHECK_FALSE(c.cancel);
        CHECK_FALSE(c.acknowledge);
        CHECK_FALSE(c.print_again);
    }
    SECTION("printing: pause and cancel") {
        const kaiten::Controls c = kaiten::controls_for(kaiten::parse_process(info_with(
            {{"name", "PrintProcess"}, {"step", "printing"}, {"methods", {"suspend"}}, {"cancellable", true}})));
        CHECK(c.pause);
        CHECK_FALSE(c.resume);
        CHECK(c.cancel);
        CHECK_FALSE(c.idle);
        CHECK_FALSE(c.acknowledge);
    }
    SECTION("suspended: resume") {
        const kaiten::Controls c = kaiten::controls_for(kaiten::parse_process(info_with(
            {{"step", "suspended"}, {"methods", {"resume"}}})));
        CHECK(c.resume);
        CHECK_FALSE(c.pause);
        // A firmware without the cancellable field keeps the old behaviour.
        CHECK(c.cancel);
    }
    SECTION("finished: OK and print again") {
        const kaiten::Controls c = kaiten::controls_for(kaiten::parse_process(info_with(
            {{"step", "completed"}, {"methods", {"acknowledge_completed"}}, {"cancellable", false},
             {"can_print_again", true}})));
        CHECK(c.acknowledge);
        CHECK(c.print_again);
        CHECK_FALSE(c.cancel);
    }
    SECTION("failed: print again only after the failure is acknowledged") {
        const kaiten::Controls c = kaiten::controls_for(kaiten::parse_process(info_with(
            {{"step", "failed"}, {"methods", {"acknowledge_failure"}}, {"can_print_again", true}})));
        CHECK(c.acknowledge);
        CHECK_FALSE(c.print_again);
    }
    SECTION("error: OK, and the error is read") {
        const kaiten::ProcessState s = kaiten::parse_process(info_with(
            {{"step", "error"}, {"methods", {"acknowledge_error"}},
             {"error", {{"code", 81}, {"error_id", 12}, {"source", {{"type", "process"}}}}}}));
        CHECK(kaiten::controls_for(s).acknowledge);
        CHECK(s.error_code == 81);
        CHECK(s.error_id == 12);
    }
    SECTION("a cancelled process cannot be cancelled again") {
        CHECK_FALSE(kaiten::controls_for(kaiten::parse_process(info_with(
            {{"step", "cleaning_up"}, {"cancellable", true}, {"cancelled", true}}))).cancel);
    }
    SECTION("a firmware without a list of methods goes by the step") {
        CHECK(kaiten::controls_for(kaiten::parse_process(info_with({{"step", "printing"}}))).pause);
        CHECK(kaiten::controls_for(kaiten::parse_process(info_with({{"step", "suspended"}}))).resume);
    }
    SECTION("flags given as numbers") {
        const kaiten::ProcessState s = kaiten::parse_process(info_with(
            {{"step", "completed"}, {"cancellable", 0}, {"can_print_again", 1}}));
        CHECK_FALSE(s.cancellable);
        CHECK(s.can_print_again);
    }
}

TEST_CASE("OK answers the step the printer waits for and then the error", "[MakerbotLink]")
{
    SECTION("an error") {
        const std::vector<kaiten::Request> r = kaiten::acknowledge_requests(kaiten::parse_process(info_with(
            {{"step", "error"}, {"methods", {"acknowledge_error"}}, {"error", {{"code", 81}, {"error_id", 12}}}})));
        REQUIRE(r.size() == 2);
        CHECK(r[0].method == "process_method");
        CHECK(r[0].params == nlohmann::json({{"method", "acknowledge_error"}, {"params", nlohmann::json::object()}}));
        CHECK(r[1].method == "acknowledged");
        CHECK(r[1].params == nlohmann::json({{"error_id", 12}}));
    }
    SECTION("a finished print") {
        const std::vector<kaiten::Request> r = kaiten::acknowledge_requests(kaiten::parse_process(info_with(
            {{"step", "completed"}, {"methods", {"suspend", "acknowledge_completed"}}})));
        REQUIRE(r.size() == 1);
        CHECK(r[0].params.at("method") == "acknowledge_completed");
    }
    SECTION("nothing to answer") {
        CHECK(kaiten::acknowledge_requests(kaiten::parse_process(info_with({{"step", "printing"}}))).empty());
    }
}

TEST_CASE("Print again acknowledges the finished job first", "[MakerbotLink]")
{
    SECTION("completed") {
        const std::vector<kaiten::Request> r = kaiten::print_again_requests(kaiten::parse_process(info_with(
            {{"step", "completed"}, {"methods", {"acknowledge_completed"}}, {"can_print_again", true}})));
        REQUIRE(r.size() == 2);
        CHECK(r[0].params.at("method") == "acknowledge_completed");
        CHECK(r[1].method == "print_again");
        CHECK(r[1].params == nlohmann::json::object());
    }
    SECTION("already acknowledged") {
        const std::vector<kaiten::Request> r = kaiten::print_again_requests(kaiten::parse_process(info_with(
            {{"step", "completed"}, {"can_print_again", true}})));
        REQUIRE(r.size() == 1);
        CHECK(r[0].method == "print_again");
    }
}

TEST_CASE("The printer settings are read and sent as MakerBot Print does", "[MakerbotLink]")
{
    kaiten::Settings s;
    kaiten::read_settings({{"sound", true}, {"disabled_errors", {"filament_slip"}}}, s);
    kaiten::read_cloud_settings({{"num_authorized", 1}, {"analytics_enabled", false}, {"reflector_enabled", 1}}, s);
    CHECK(s.has_sound);
    CHECK(s.sound);
    CHECK(s.has_slip);
    CHECK_FALSE(s.slip_detection);
    CHECK(s.has_analytics);
    CHECK_FALSE(s.analytics);
    CHECK(s.has_reflector);
    CHECK(s.reflector);

    kaiten::Settings none;
    kaiten::read_settings({{"machine_name", "Z18"}}, none);
    CHECK_FALSE(none.has_sound);
    CHECK_FALSE(none.has_slip);

    CHECK(kaiten::sound_request(false).method == "toggle_sound");
    CHECK(kaiten::sound_request(false).params == nlohmann::json({{"state", false}}));
    const kaiten::Request slip = kaiten::filament_slip_request(true);
    CHECK(slip.method == "set_toolhead_error_visibility");
    CHECK(slip.params == nlohmann::json({{"error", "filament_slip"}, {"ignored", false}}));
    CHECK(kaiten::analytics_request(true).params == nlohmann::json({{"enabled", true}}));
    CHECK(kaiten::reflector_request(false).method == "set_reflector_enabled");
}

TEST_CASE("The printer info is read from three answers", "[MakerbotLink]")
{
    const nlohmann::json info = {{"machine_name", "Werkstatt"}, {"machine_type", "z18_6"}, {"ip", "192.0.2.7"},
                                 {"firmware_version", {{"major", 2}, {"minor", 6}, {"bugfix", 3}, {"build", 736}}}};
    const nlohmann::json usage   = {{"extrusion_distance_mm", 125000.0}, {"extrusion_mass_g", 372.5}, {"extrusion_time_s", 36000}};
    const nlohmann::json network = {{"state", "wifi"}};
    const kaiten::PrinterInfo p = kaiten::parse_printer_info(info, usage, network);
    CHECK(p.name == "Werkstatt");
    CHECK(p.type == "z18_6");
    CHECK(p.firmware == "2.6.3.736");
    CHECK(p.ip == "192.0.2.7");
    CHECK(p.connection == "wifi");
    CHECK(p.has_usage);
    CHECK(p.mass_g == 372.5);

    // A read that failed leaves its fields empty.
    const kaiten::PrinterInfo q = kaiten::parse_printer_info(info, nlohmann::json(), nlohmann::json());
    CHECK_FALSE(q.has_usage);
    CHECK(q.connection.empty());
    CHECK(kaiten::firmware_text("2.6.3.736") == "2.6.3.736");
    CHECK(kaiten::result_of({{"result", {{"a", 1}}}, {"id", 3}}) == nlohmann::json({{"a", 1}}));
}

TEST_CASE("The printer logs come as MakerBot Print fetches them", "[MakerbotLink]")
{
    CHECK(kaiten::zip_logs_request().method == "zip_logs");
    CHECK(kaiten::zip_logs_request().params == nlohmann::json({{"zip_path", "/home/bot_logs.zip"}}));
    const kaiten::Request init = kaiten::get_init_request("bot_logs.zip", "AAAB", 131072);
    CHECK(init.method == "get_init");
    CHECK(init.params == nlohmann::json({{"file_path", "bot_logs.zip"}, {"file_id", "AAAB"}, {"block_size", 131072}, {"do_raw", true}}));

    SECTION("a block, by name") {
        const kaiten::TransferRequest t = kaiten::parse_transfer_request(
            {{"jsonrpc", "2.0"}, {"method", "get_raw"}, {"params", {{"id", "AAAB"}, {"length", 4096}}}, {"id", 17}});
        CHECK(t.kind == kaiten::TransferRequest::Kind::Raw);
        CHECK(t.file_id == "AAAB");
        CHECK(t.length == 4096);
        CHECK(t.id == 17);
    }
    SECTION("the end, by position") {
        const kaiten::TransferRequest t = kaiten::parse_transfer_request(
            {{"jsonrpc", "2.0"}, {"method", "get_term"}, {"params", {"AAAB", 3421780262LL}}, {"id", 18}});
        CHECK(t.kind == kaiten::TransferRequest::Kind::Term);
        CHECK(t.crc == 3421780262ULL);
    }
    SECTION("anything else") {
        CHECK(kaiten::parse_transfer_request({{"method", "system_notification"}, {"params", {{"info", {}}}}}).kind ==
              kaiten::TransferRequest::Kind::None);
        CHECK(kaiten::parse_transfer_request({{"method", "get_raw"}}).kind == kaiten::TransferRequest::Kind::None);
    }
    // CRC-32 of "123456789" is 0xCBF43926 = 3421780262.
    CHECK(kaiten::crc_matches("123456789", 3421780262ULL));
    CHECK_FALSE(kaiten::crc_matches("123456780", 3421780262ULL));
}

TEST_CASE("Unloading heats the nozzle to the material's temperature", "[MakerbotLink]")
{
    const kaiten::Request r = kaiten::unload_request(1, 240);
    CHECK(r.method == "unload_filament");
    CHECK(r.params == nlohmann::json({{"tool_index", 1}, {"temperature_settings", 240}}));
    CHECK(kaiten::unload_request(0, 0).params == nlohmann::json({{"tool_index", 0}}));
}

TEST_CASE("Method and Method X take the kaiten path, other Lava printers none", "[MakerbotLink]")
{
    CHECK(kaiten::channel_for(gcfMakerBotLava, "fire_e") == kaiten::Channel::Method);
    CHECK(kaiten::channel_for(gcfMakerBotLava, "lava_f") == kaiten::Channel::Method);
    // No evidenced network path: the Method XL and the Sketch family.
    CHECK(kaiten::channel_for(gcfMakerBotLava, "magma_10") == kaiten::Channel::None);
    CHECK(kaiten::channel_for(gcfMakerBotLava, "sketch") == kaiten::Channel::None);
    CHECK(kaiten::channel_for(gcfMakerBotLegacy, "") == kaiten::Channel::None);
    // Birdwing, and any profile without the flavor, stay on the Birdwing path.
    CHECK(kaiten::channel_for(gcfMakerBotBirdwing, "z18_6") == kaiten::Channel::Birdwing);
    CHECK(kaiten::channel_for(gcfMarlinLegacy, "") == kaiten::Channel::Birdwing);
}

TEST_CASE("A Method is paired with authorize and logs in with reauthorize", "[MakerbotLink]")
{
    const kaiten::Request hello = kaiten::handshake_request("OrcaSlicer");
    CHECK(hello.method == "handshake");
    CHECK(hello.params.at("username") == "OrcaSlicer");

    const kaiten::Request ask = kaiten::authorize_request("OrcaSlicer", "orca_secret", true);
    CHECK(ask.method == "authorize");
    CHECK(ask.params == nlohmann::json({{"username", "OrcaSlicer"}, {"local_secret", "orca_secret"}, {"chamber_blink", true}}));
    CHECK_FALSE(kaiten::authorize_request("OrcaSlicer", "orca_secret", false).params.contains("chamber_blink"));

    const kaiten::Request login = kaiten::reauthorize_request("OrcaSlicer", "orca_secret", "c0de");
    CHECK(login.method == "reauthorize");
    CHECK(login.params == nlohmann::json({{"username", "OrcaSlicer"}, {"local_secret", "orca_secret"}, {"local_code", "c0de"}}));

    CHECK(kaiten::local_code_from("c0de") == "c0de");
    CHECK(kaiten::local_code_from({{"local_code", "c0de"}}) == "c0de");
    CHECK(kaiten::local_code_from({{"code", "c0de"}}) == "c0de");
    CHECK(kaiten::local_code_from({{"answer", "accepted"}}).empty());

    std::string type;
    CHECK(kaiten::handshake_allows_method({{"machine_type", "lava_f"}}, type));
    CHECK_FALSE(kaiten::handshake_allows_method({{"machine_type", "z18_6"}}, type));
    CHECK(type == "z18_6");
    CHECK(kaiten::handshake_allows_method({{"api_version", "1.0"}}, type));
}

TEST_CASE("Both extruders of a Method are read", "[MakerbotLink]")
{
    const nlohmann::json info = {{"toolheads", {{"extruder", {
        {{"tool_id", 99}, {"current_temperature", 215}, {"target_temperature", 215}, {"filament_presence", true}},
        {{"tool_id", 98}, {"current_temperature", 41.6}, {"target_temperature", 0}, {"filament_presence", false},
         {"preheating", false}}}}}}};
    const std::vector<kaiten::Extruder> ex = kaiten::parse_extruders(info);
    REQUIRE(ex.size() == 2);
    CHECK(ex[0].tool_id == 99);
    CHECK(ex[0].current == 215);
    CHECK(ex[0].filament);
    CHECK(ex[1].current == 41);
    CHECK_FALSE(ex[1].filament);
    CHECK(kaiten::parse_extruders({{"machine_name", "M"}}).empty());
}

TEST_CASE("A log download stops at its limit", "[MakerbotLink]")
{
    const size_t limit = size_t(256) << 20;
    CHECK(kaiten::transfer_fits(0, 131072, limit));
    CHECK(kaiten::transfer_fits(limit - 10, 10, limit));
    CHECK_FALSE(kaiten::transfer_fits(limit - 10, 11, limit));
    CHECK_FALSE(kaiten::transfer_fits(limit + 1, 0, limit));
    CHECK_FALSE(kaiten::transfer_fits(0, -1, limit));
}

// The Z offset field of the device tab takes what a user types in either
// number format, and nothing it would have to guess at.
TEST_CASE("The Z offset field takes a decimal point or a decimal comma", "[MakerbotLink]")
{
    const auto value = [](const char *text) { return kaiten::parse_z_offset(text, 2.); };

    SECTION("a point, a comma, a sign and spaces") {
        REQUIRE(value("0.44"));
        CHECK(*value("0.44") == 0.44);
        REQUIRE(value("0,44"));
        CHECK(*value("0,44") == 0.44);
        REQUIRE(value(" -0,2 "));
        CHECK(*value(" -0,2 ") == -0.2);
        REQUIRE(value("+1"));
        CHECK(*value("+1") == 1.);
        REQUIRE(value(",5"));
        CHECK(*value(",5") == 0.5);
        REQUIRE(value("-2"));
        CHECK(*value("-2") == -2.);
    }
    SECTION("text typed into the value, not over it") {
        CHECK_FALSE(value("0.200.44"));
        CHECK_FALSE(value("0,20,44"));
        CHECK_FALSE(value("0.2 0"));
    }
    SECTION("no number") {
        CHECK_FALSE(value(""));
        CHECK_FALSE(value("  "));
        CHECK_FALSE(value("-"));
        CHECK_FALSE(value("."));
        CHECK_FALSE(value("abc"));
        CHECK_FALSE(value("1e1"));
        CHECK_FALSE(value("0.4 mm"));
    }
    SECTION("beyond the range the printer reports") {
        CHECK_FALSE(value("2.01"));
        CHECK_FALSE(value("-3"));
        REQUIRE(kaiten::parse_z_offset("3", 4.));
        CHECK(*kaiten::parse_z_offset("3", 4.) == 3.);
    }
}

// The slider of the Z offset: wxGTK sends one more slider event with the same
// value when the thumb is released, and a value was sent twice.
TEST_CASE("Releasing the Z offset slider after it rested sends nothing more", "[MakerbotLink]")
{
    kaiten::ZOffsetSlider slider;
    slider.load(0);
    CHECK(slider.move(-5));
    CHECK(slider.move(-10));
    REQUIRE(slider.rest() == std::optional<int>(-10));
    CHECK_FALSE(slider.move(-10)); // the release
    CHECK_FALSE(slider.rest().has_value());
}

TEST_CASE("Moving the Z offset slider away and back sends the value again", "[MakerbotLink]")
{
    kaiten::ZOffsetSlider slider;
    slider.load(0);
    CHECK(slider.move(-10));
    REQUIRE(slider.rest() == std::optional<int>(-10));
    CHECK(slider.move(-12));
    CHECK(slider.move(-10));
    CHECK(slider.rest() == std::optional<int>(-10));
}

TEST_CASE("A click on the Z offset slider without a move sends nothing", "[MakerbotLink]")
{
    kaiten::ZOffsetSlider slider;
    slider.load(-10);
    CHECK_FALSE(slider.move(-10));
    CHECK_FALSE(slider.rest().has_value());
}

TEST_CASE("A Z offset loaded from the printer is not sent", "[MakerbotLink]")
{
    kaiten::ZOffsetSlider slider;
    CHECK(slider.move(-5));
    slider.load(-10); // the printer's value arrives before the wait ran out
    CHECK_FALSE(slider.rest().has_value());
}

TEST_CASE("Each value the Z offset slider rests on is sent once", "[MakerbotLink]")
{
    kaiten::ZOffsetSlider slider;
    slider.load(0);
    CHECK(slider.move(-5));
    CHECK(slider.rest() == std::optional<int>(-5));
    CHECK(slider.move(-10));
    CHECK(slider.rest() == std::optional<int>(-10));
    CHECK_FALSE(slider.rest().has_value());
}

// The buttons that run a process method read the process again just before
// the call and send only a method the printer offers then.
TEST_CASE("A process button sends only what the printer offers at that moment", "[MakerbotLink]")
{
    const auto state = [](const nlohmann::json &process) { return kaiten::parse_process(info_with(process)); };

    SECTION("OK after the step was answered on the printer: nothing") {
        CHECK(kaiten::process_action_requests("acknowledge", state(nullptr)).empty());
        CHECK(kaiten::process_action_requests("acknowledge", state({{"step", "cleaning_up"}, {"cancelled", true}})).empty());
    }
    SECTION("OK on a finished job") {
        const std::vector<kaiten::Request> r =
            kaiten::process_action_requests("acknowledge", state({{"step", "completed"}, {"methods", {"acknowledge_completed"}}}));
        REQUIRE(r.size() == 1);
        CHECK(r[0].params.at("method") == "acknowledge_completed");
    }
    SECTION("pause and resume only in their steps") {
        const std::vector<kaiten::Request> pause =
            kaiten::process_action_requests("pause", state({{"step", "printing"}, {"methods", {"suspend"}}}));
        REQUIRE(pause.size() == 1);
        CHECK(pause[0].params.at("method") == "suspend");
        CHECK(kaiten::process_action_requests("pause", state({{"step", "suspended"}, {"methods", {"resume"}}})).empty());
        const std::vector<kaiten::Request> resume =
            kaiten::process_action_requests("resume", state({{"step", "suspended"}, {"methods", {"resume"}}}));
        REQUIRE(resume.size() == 1);
        CHECK(resume[0].params.at("method") == "resume");
    }
    SECTION("print again only for a job that offers it") {
        CHECK(kaiten::process_action_requests(
                  "print_again", state({{"step", "completed"}, {"methods", {"acknowledge_completed"}}, {"can_print_again", true}}))
                  .size() == 2);
        CHECK(kaiten::process_action_requests("print_again", state(nullptr)).empty());
    }
    SECTION("cancel is no process method") {
        CHECK(kaiten::process_action_requests("cancel", state({{"step", "printing"}, {"cancellable", true}})).empty());
    }
}

// conveyor jsonrpc.py answers an exception it did not catch with code -32000,
// "uncaught exception" and the exception's name and arguments.
TEST_CASE("An exception the printer did not catch is reported with its name", "[MakerbotLink]")
{
    const nlohmann::json uncaught = {{"code", -32000},
                                     {"message", "uncaught exception"},
                                     {"data", {{"name", "AttributeError"}, {"args", {"'NoneType' object has no attribute 'step'"}}}}};
    CHECK(kaiten::rpc_error_text(uncaught) ==
          "uncaught exception (AttributeError: [\"'NoneType' object has no attribute 'step'\"])");
    CHECK(kaiten::rpc_error_text({{"code", -32601}, {"message", "method not found"}}) == "method not found");
    CHECK(kaiten::rpc_error_text(nlohmann::json("broken")) == "RPC error");
    CHECK(kaiten::rpc_error_text({{"code", 1}, {"message", 5}}) == "RPC error");
}

// A job sets a cancel check on the session, and a call that waits for an
// answer ends with "Cancelled" soon after the check says so, not when its
// time is up. The printer is a socket listening on port 9999 that never
// answers; the system completes the connection without an accept.
TEST_CASE("A kaiten call ends soon after its job is cancelled", "[MakerbotLink]")
{
    namespace asio = boost::asio;
    asio::io_context          io;
    asio::ip::tcp::acceptor   printer(io);
    boost::system::error_code ec;
    printer.open(asio::ip::tcp::v4(), ec);
    if (!ec)
        printer.bind(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"),
                                             static_cast<unsigned short>(MakerbotLink::KAITEN_PLAINTEXT_PORT)),
                     ec);
    if (!ec)
        printer.listen(1, ec);
    if (ec)
        SKIP("port 9999 is not free here: " << ec.message());

    KaitenSession session;
    std::string   error;
    REQUIRE(session.connect("127.0.0.1", error));
    const auto start = std::chrono::steady_clock::now();
    session.set_cancel_check([start] { return std::chrono::steady_clock::now() - start > std::chrono::milliseconds(300); });
    nlohmann::json out;
    CHECK_FALSE(session.call("get_system_information", nlohmann::json::object(), out, error, 30));
    CHECK(error == "Cancelled");
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(5));
}
