// What the MakerBot device tab decides from kaiten answers and which calls
// it sends, checked without a printer. Field and method names as MakerBot
// Print 4.10.1 and MakerBot Desktop 3.10 use them.
#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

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
