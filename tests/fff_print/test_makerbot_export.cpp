#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <boost/filesystem/operations.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include "libslic3r/Format/MakerBotExport.hpp"
#include "libslic3r/Format/MakerBotToolpath.hpp"
#include "libslic3r/Exception.hpp"
#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/LocalesUtils.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"

#include "test_helpers.hpp"
#include "test_utils.hpp"

#include <algorithm>
#include <iterator>
#include <limits>
#include <map>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

namespace {

// A 20 mm cube at 0.4 mm per layer is 50 layers. The first layer prints at
// 220 C on a 65 C plate, the others at 225 C on 60 C. None of these is a value
// the export falls back to, so each one read back from the archive names the
// setting it came from.
DynamicPrintConfig makerbot_config(std::initializer_list<ConfigBase::SetDeserializeItem> items)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        {"printable_area", "0x0,200x0,200x200,0x200"},
        {"layer_height", 0.4},
        {"initial_layer_print_height", 0.4},
        {"nozzle_temperature_initial_layer", "220"},
        {"nozzle_temperature", "225"},
        {"curr_bed_type", "High Temp Plate"},
        {"hot_plate_temp_initial_layer", "65"},
        {"hot_plate_temp", "60"},
    });
    config.set_deserialize_strict(items);
    return config;
}

// Slices the cube, in the middle of the 200 x 200 mm plate, into gcode_path
// and packs it the way the export does (BackgroundSlicingProcess): the
// archive takes the place of the G-code.
std::string pack_sliced_cube(const DynamicPrintConfig &config, const std::string &gcode_path)
{
    TriangleMesh cube = Test::cube(20);
    cube.translate(90, 90, 0);
    Print print;
    Model model;
    Test::init_print(std::vector<TriangleMesh>{cube}, print, model, config, nullptr, /*arrange=*/false);
    print.process();
    print.export_gcode(gcode_path, nullptr, nullptr);
    return MakerBotExport::pack_to_archive(gcode_path, print.config());
}

nlohmann::json meta_json(const std::map<std::string, std::string> &entries)
{
    REQUIRE(entries.count("meta.json") == 1);
    return nlohmann::json::parse(entries.at("meta.json"));
}

} // namespace

TEST_CASE("The MakerBot flavors name the file type their export writes", "[MakerBotExport]")
{
    CHECK(MakerBotExport::get_archive_extension(gcfMakerBotBirdwing) == ".makerbot");
    CHECK(MakerBotExport::get_archive_extension(gcfMakerBotLava) == ".makerbot");
    // Legacy machines take .x3g, written by GPXExport from the plain G-code.
    CHECK(MakerBotExport::get_archive_extension(gcfMakerBotLegacy) == ".gcode");
}

TEST_CASE("A Birdwing print becomes a .makerbot archive with a toolpath and its metadata", "[MakerBotExport]")
{
    ScopedTemporaryDir dir;
    const std::string gcode_path = (dir.path() / "cube.gcode").string();
    const std::string archive    = pack_sliced_cube(makerbot_config({
        {"gcode_flavor", "makerbot_birdwing"},
        {"makerbot_bot_type", "z18_6"},
        {"support_multi_bed_types", "1"},
    }), gcode_path);

    REQUIRE(archive == (dir.path() / "cube.makerbot").string());
    CHECK_FALSE(boost::filesystem::exists(gcode_path));
    const std::map<std::string, std::string> entries = Test::zip_entries(archive);
    REQUIRE(entries.count("print.jsontoolpath") == 1);

    const nlohmann::json meta = meta_json(entries);
    CHECK(meta.at("version").get<std::string>() == "1.2.0");
    CHECK(meta.at("bot_type").get<std::string>() == "z18_6");
    // The print temperature, as MakerBot Print writes it, not the first layer's.
    CHECK(meta.at("extruder_temperature").get<int>() == 225);
    // The temperature of the plate curr_bed_type names, for the layers after the first.
    CHECK(meta.at("platform_temperature").get<int>() == 60);
    CHECK(meta.at("num_z_layers").get<int>() == 50);
    // One extruder, one filament: the toolpath changes no toolhead.
    CHECK(meta.at("num_tool_changes").get<int>() == 0);
    // The G-code has its origin in the corner of the plate, the printer in the
    // middle: the cube in the middle of the plate lies around 0, 0.
    const nlohmann::json &box = meta.at("bounding_box");
    CHECK_THAT(box.at("x_min").get<double>() + box.at("x_max").get<double>(), WithinAbs(0., 1.));
    CHECK_THAT(box.at("y_min").get<double>() + box.at("y_max").get<double>(), WithinAbs(0., 1.));

    const nlohmann::json toolpath = nlohmann::json::parse(entries.at("print.jsontoolpath"));
    REQUIRE(toolpath.is_array());
    CHECK(meta.at("total_commands").get<size_t>() == toolpath.size());
    size_t           moves = 0;
    std::vector<int> temperatures;
    for (const nlohmann::json &entry : toolpath) {
        const nlohmann::json &command  = entry.at("command");
        const std::string     function = command.value("function", std::string());
        if (function == "move")
            ++moves;
        else if (function == "set_toolhead_temperature")
            temperatures.push_back(command.at("parameters").at("temperature").get<int>());
    }
    CHECK(moves > 0);
    // The first layer heats to its temperature, the layers after it to theirs.
    REQUIRE_FALSE(temperatures.empty());
    CHECK(temperatures.front() == 220);
    CHECK(std::find(temperatures.begin(), temperatures.end(), 225) != temperatures.end());
}

// bot_type tells the printer which machine the file is for. replicator_b,
// not the fallback z18_6, shows that it comes from the profile. MakerBot
// Print 4 and later write metadata the Birdwing printers no longer show
// correctly on their own screen; the fields below are what makes the print
// show up there.
TEST_CASE("The Birdwing metadata names the printer type and keeps the fields its screen shows", "[MakerBotExport]")
{
    ScopedTemporaryDir dir;
    const std::string archive = pack_sliced_cube(makerbot_config({
        {"gcode_flavor", "makerbot_birdwing"},
        {"makerbot_bot_type", "replicator_b"},
        {"printer_model", "MakerBot Replicator+"},
    }), (dir.path() / "cube.gcode").string());

    const nlohmann::json meta = meta_json(Test::zip_entries(archive));
    CHECK(meta.at("bot_type").get<std::string>() == "replicator_b");
    for (const char *key : {"printer_settings", "name", "uses_raft", "num_tool_changes",
                            "extrusion_distance_a_mm", "extrusion_mass_a_grams"}) {
        INFO("meta.json key " << key);
        CHECK(meta.contains(key));
    }
    CHECK(meta.at("name").get<std::string>() == "cube");
}

TEST_CASE("The platform temperature in the metadata is the one of the plate the print uses", "[MakerBotExport]")
{
    const auto [plate, expected] = GENERATE(table<std::string, int>({
        {"Cool Plate", 35},
        {"Engineering Plate", 45},
        {"High Temp Plate", 60},
        {"Textured PEI Plate", 70},
        {"Textured Cool Plate", 40},
        {"Supertack Plate", 50},
    }));
    DYNAMIC_SECTION("curr_bed_type " << plate) {
        ScopedTemporaryDir dir;
        const std::string archive = pack_sliced_cube(makerbot_config({
            {"gcode_flavor", "makerbot_birdwing"},
            {"makerbot_bot_type", "z18_6"},
            {"cool_plate_temp", "35"},
            {"eng_plate_temp", "45"},
            {"hot_plate_temp", "60"},
            {"textured_plate_temp", "70"},
            {"textured_cool_plate_temp", "40"},
            {"supertack_plate_temp", "50"},
            {"curr_bed_type", plate},
            {"support_multi_bed_types", "1"},
        }), (dir.path() / "cube.gcode").string());

        CHECK(meta_json(Test::zip_entries(archive)).at("platform_temperature").get<int>() == expected);
    }
}

// A printer without a heated platform has support_multi_bed_types = 0 in its
// profile. The plate choice is hidden then, and curr_bed_type is whatever the
// project had: the platform temperature must be 0 whatever plate it names.
TEST_CASE("A MakerBot without a heated platform gets platform temperature 0", "[MakerBotExport]")
{
    const auto [flavor, bot_type, model] = GENERATE(table<std::string, std::string, std::string>({
        {"makerbot_birdwing", "z18_6", "MakerBot Replicator Z18"},
        {"makerbot_lava", "lava_f", "MakerBot Method X"},
    }));
    DYNAMIC_SECTION(model) {
        ScopedTemporaryDir dir;
        const std::string archive = pack_sliced_cube(makerbot_config({
            {"gcode_flavor", flavor},
            {"makerbot_bot_type", bot_type},
            {"printer_model", model},
            {"support_multi_bed_types", "0"},
            {"curr_bed_type", "High Temp Plate"},
            {"hot_plate_temp", "100"},
        }), (dir.path() / "cube.gcode").string());

        CHECK(meta_json(Test::zip_entries(archive)).at("platform_temperature").get<int>() == 0);
    }
}

TEST_CASE("A Method print becomes a .makerbot archive with a toolpath", "[MakerBotExport]")
{
    ScopedTemporaryDir dir;
    const std::string archive = pack_sliced_cube(makerbot_config({
        {"gcode_flavor", "makerbot_lava"},
        {"makerbot_bot_type", "lava_f"},
        {"printer_model", "MakerBot Method X"},
    }), (dir.path() / "cube.gcode").string());

    REQUIRE(archive == (dir.path() / "cube.makerbot").string());
    const std::map<std::string, std::string> entries = Test::zip_entries(archive);
    CHECK(entries.count("print.jsontoolpath") == 1);
    CHECK(entries.count("print.gcode") == 0);
    const nlohmann::json meta = meta_json(entries);
    CHECK(meta.at("version").get<std::string>() == "3.0.0");
    CHECK(meta.at("bot_type").get<std::string>() == "lava_f");
    CHECK(meta.at("extruder_temperature").get<int>() == 225);
}

// Acceleration reaches a Method only through accel_overrides, with one set of
// roles per extruder. A setting with a value for each extruder lands in the
// roles of that extruder: the settings block lists the values in the order of
// print_extruder_id. Without a variant of its own the second extruder takes
// the first value, as every extruder did before.
TEST_CASE("Each extruder of a Method gets its own accelerations", "[MakerBotExport]")
{
    const auto [ids, second] = GENERATE(table<std::string, double>({
        {"1,2", 300.},
        {"1,1", 500.},
    }));
    DYNAMIC_SECTION("print_extruder_id " << ids) {
        ScopedTemporaryDir dir;
        const std::string gcode_path = (dir.path() / "cube.gcode").string();
        TriangleMesh cube = Test::cube(20);
        cube.translate(90, 90, 0);
        Print print;
        Model model;
        Test::init_print(std::vector<TriangleMesh>{cube}, print, model, makerbot_config({
            {"gcode_flavor", "makerbot_lava"},
            {"makerbot_bot_type", "lava_f"},
            {"printer_model", "MakerBot Method X"},
        }), nullptr, /*arrange=*/false);
        print.process();
        print.export_gcode(gcode_path, nullptr, nullptr);
        // The lines of a two-extruder Method X, which a one-extruder slice
        // cannot write; the export reads the last line of each setting.
        {
            boost::nowide::ofstream f(gcode_path, std::ios::app);
            f << "; outer_wall_acceleration = 500,300\n"
              << "; print_extruder_id = " << ids << "\n";
        }
        PrintConfig two_tools = print.config();
        two_tools.set_deserialize_strict("smart_extruder_type", "mk14_hot;mk14_hot_s");
        const std::string archive = MakerBotExport::pack_to_archive(gcode_path, two_tools);

        const nlohmann::json bead = meta_json(Test::zip_entries(archive)).at("accel_overrides").at("bead_mode");
        CHECK_THAT(bead.at("WALL_OUTER_0").at("rate_mm_per_s_sq").at("x").get<double>(), WithinAbs(500., 1e-9));
        CHECK_THAT(bead.at("WALL_OUTER_1").at("rate_mm_per_s_sq").at("x").get<double>(), WithinAbs(second, 1e-9));
    }
}

TEST_CASE("A Sketch print carries its G-code in the .makerbot archive", "[MakerBotExport]")
{
    ScopedTemporaryDir dir;
    const std::string archive = pack_sliced_cube(makerbot_config({
        {"gcode_flavor", "makerbot_lava"},
        {"makerbot_bot_type", "sketch"},
        {"printer_model", "MakerBot Sketch"},
    }), (dir.path() / "cube.gcode").string());

    const std::map<std::string, std::string> entries = Test::zip_entries(archive);
    REQUIRE(entries.count("print.gcode") == 1);
    CHECK(entries.count("print.jsontoolpath") == 0);
    const nlohmann::json meta = meta_json(entries);
    CHECK(meta.at("version").get<std::string>() == "3.0.0");
    CHECK(meta.at("bot_type").get<std::string>() == "sketch");

    // The Sketch runs print.gcode as it is, with its origin in the middle of
    // the plate: the cube in the middle of the plate lies around 0, 0.
    // Relative E: a positive E on a move in X or Y extrudes.
    double      min_x = 1e9, max_x = -1e9, min_y = 1e9, max_y = -1e9;
    GCodeReader reader;
    reader.parse_buffer(entries.at("print.gcode"), [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        if (line.cmd_is("G1") && line.has_e() && line.e() > 0.f && (line.has_x() || line.has_y())) {
            min_x = std::min(min_x, double(line.new_X(self)));
            max_x = std::max(max_x, double(line.new_X(self)));
            min_y = std::min(min_y, double(line.new_Y(self)));
            max_y = std::max(max_y, double(line.new_Y(self)));
        }
    });
    REQUIRE(max_x > min_x);
    CHECK_THAT(min_x + max_x, WithinAbs(0., 1.));
    CHECK_THAT(min_y + max_y, WithinAbs(0., 1.));
}

// The export dialog saves the G-code under the name of the archive; packing
// it in place must not delete the archive it has just written.
TEST_CASE("A G-code saved under the .makerbot name becomes the archive in place", "[MakerBotExport]")
{
    ScopedTemporaryDir dir;
    const std::string path    = (dir.path() / "cube.makerbot").string();
    const std::string archive = pack_sliced_cube(makerbot_config({
        {"gcode_flavor", "makerbot_birdwing"},
        {"makerbot_bot_type", "z18_6"},
    }), path);

    REQUIRE(archive == path);
    const std::map<std::string, std::string> entries = Test::zip_entries(path);
    CHECK(entries.count("meta.json") == 1);
    CHECK(entries.count("print.jsontoolpath") == 1);
    CHECK_FALSE(boost::filesystem::exists(path + ".tmp_gcode_for_pack"));
}

// The G-code export pins its numeric locale to "C". Packing runs after it in
// the numeric locale of the calling thread -- in the GUI the user's, often
// with a decimal comma.
TEST_CASE("A .makerbot archive packed in a locale with a decimal comma is the same", "[MakerBotExport]")
{
    {
        CommaNumericLocale probe;
        CNumericLocalesSetter restore;
        if (! probe.apply())
            SKIP("no locale with a comma decimal separator is installed");
    }
    const DynamicPrintConfig config = makerbot_config({
        {"gcode_flavor", "makerbot_birdwing"},
        {"makerbot_bot_type", "z18_6"},
    });
    ScopedTemporaryDir dir;
    boost::filesystem::create_directories(dir.path() / "point");
    boost::filesystem::create_directories(dir.path() / "comma");
    const std::map<std::string, std::string> point =
        Test::zip_entries(pack_sliced_cube(config, (dir.path() / "point" / "cube.gcode").string()));

    CommaNumericLocale comma;
    CNumericLocalesSetter restore;
    REQUIRE(comma.apply());
    const std::map<std::string, std::string> in_comma_locale =
        Test::zip_entries(pack_sliced_cube(config, (dir.path() / "comma" / "cube.gcode").string()));

    for (const char *name : {"meta.json", "print.jsontoolpath"}) {
        INFO("archive entry " << name);
        REQUIRE(point.count(name) == 1);
        REQUIRE(in_comma_locale.count(name) == 1);
        const std::string &expected = point.at(name);
        CHECK(in_comma_locale.at(name).size() == expected.size());
        CHECK(Test::common_prefix_length(expected, in_comma_locale.at(name)) == expected.size());
    }
}

// A Z hop raises Z above the layer and comes back down. The layer sections of
// the toolpath must follow the layers, not the highest Z seen so far: with the
// hop counted as a layer, the first section read 0 -> 0.6 and the next two
// layers vanished.
TEST_CASE("A Z hop does not count as a layer in the Birdwing toolpath", "[MakerBotExport]")
{
    ScopedTemporaryDir dir;
    const std::string gcode_path = (dir.path() / "hop.gcode").string();
    {
        boost::nowide::ofstream out(gcode_path);
        out << ";TYPE:Custom\nG90\nM83\nG1 Z.2 F600\n"
               ";LAYER_CHANGE\n;Z:0.2\n;TYPE:Outer wall\n"
               "G1 X100 Y100 F3000\nG1 X110 Y100 E.5 F1200\n"
               "G1 E-.8 F1800\nG1 Z.6 F180\nG1 X120 Y110 F6000\nG1 Z.2 F180\n"
               "G1 E.8 F1800\nG1 X130 Y110 E.5 F1200\n"
               ";LAYER_CHANGE\n;Z:0.4\nG1 Z.4 F600\nG1 X140 Y110 E.5 F1200\n"
               ";LAYER_CHANGE\n;Z:0.6\nG1 Z.6 F600\nG1 X150 Y110 E.5 F1200\n";
    }
    std::string error;
    const std::string json = gcode_to_birdwing_jsontoolpath(gcode_path, BirdwingBuildVolume{}, 0.2, error);
    REQUIRE(error.empty());
    REQUIRE_FALSE(json.empty());

    std::vector<std::string> comments;
    for (const nlohmann::json &entry : nlohmann::json::parse(json)) {
        const nlohmann::json &command = entry.at("command");
        if (command.value("function", std::string()) == "comment")
            comments.push_back(command.at("parameters").value("comment", std::string()));
    }
    std::vector<std::string> sections, uppers;
    for (const std::string &c : comments) {
        if (c.rfind("Layer Section", 0) == 0)
            sections.push_back(c);
        else if (c.rfind("Upper Position", 0) == 0)
            uppers.push_back(c);
    }
    REQUIRE(sections.size() == 3);
    REQUIRE(uppers.size() == 3);
    CHECK(uppers[0] == "Upper Position  0.2");
    CHECK(uppers[1] == "Upper Position  0.4");
    CHECK(uppers[2] == "Upper Position  0.6");
}

// After a Z hop Orca keeps the nozzle at the lifted height over the whole
// travel and lowers it only at the target (2.5.2, #16933: XY first, then Z).
// The Birdwing toolpath carries no Z-only move down outside the start and end
// blocks, so the descent arrives with the restart that follows, in place.
// The nozzle must not sink on the way, the layer must print at its height and
// the hop must not add a layer.
TEST_CASE("A lifted travel comes down at its target in the Birdwing toolpath", "[MakerBotExport]")
{
    ScopedTemporaryDir dir;
    const std::string gcode_path = (dir.path() / "lifted.gcode").string();
    {
        boost::nowide::ofstream out(gcode_path);
        out << ";TYPE:Custom\nG90\nM83\nG1 Z.2 F600\nG1 E2 F300\n"
               ";LAYER_CHANGE\n;Z:0.2\n;TYPE:Outer wall\n"
               "G1 X100 Y100 F3000\nG1 X110 Y100 E.5 F1200\n"
               "G1 E-.8 F3000\n"
               "G1 X112 Y102 Z.6 F9000\nG1 X120 Y110\nG1 X125 Y110\n"
               "G1 Z.2 F180\nG1 E.8 F1800\nG1 X130 Y110 E.5 F1200\n";
    }
    std::string error;
    const std::string json = gcode_to_birdwing_jsontoolpath(gcode_path, BirdwingBuildVolume{}, 0.2, error);
    REQUIRE(error.empty());
    REQUIRE_FALSE(json.empty());

    struct Move
    {
        std::string tag;
        double      x, y, z, a;
    };
    std::vector<Move> moves;
    int               sections = 0;
    for (const nlohmann::json &entry : nlohmann::json::parse(json)) {
        const nlohmann::json &command  = entry.at("command");
        const std::string     function = command.value("function", std::string());
        const nlohmann::json &p        = command.at("parameters");
        if (function == "comment" && p.value("comment", std::string()).rfind("Layer Section", 0) == 0)
            ++sections;
        if (function != "move")
            continue;
        const nlohmann::json &tags = command.at("tags");
        moves.push_back({tags.empty() ? std::string() : tags.front().get<std::string>(), p.at("x").get<double>(),
                         p.at("y").get<double>(), p.at("z").get<double>(), p.at("a").get<double>()});
    }
    CHECK(sections == 1);

    const auto retract = std::find_if(moves.begin(), moves.end(), [](const Move &m) { return m.tag == "Retract"; });
    REQUIRE(retract != moves.end());
    const auto restart = std::find_if(retract, moves.end(), [](const Move &m) { return m.tag == "Restart"; });
    REQUIRE(restart != moves.end());
    // The slope up, the travel and its last leg, all at the lifted height.
    REQUIRE(restart - retract == 4);
    for (auto m = retract + 1; m != restart; ++m) {
        CHECK(m->tag == "Travel Move");
        CHECK_THAT(m->z, WithinAbs(0.6, 1e-6));
    }
    // Down where the travel ended, not on the way there.
    const Move &last_travel = *(restart - 1);
    CHECK_THAT(restart->x, WithinAbs(last_travel.x, 1e-6));
    CHECK_THAT(restart->y, WithinAbs(last_travel.y, 1e-6));
    CHECK_THAT(restart->z, WithinAbs(0.2, 1e-6));
    CHECK_THAT(restart->a, WithinAbs(0.8, 1e-6));
    for (const Move &m : moves)
        if (m.a > 0 && m.tag != "Restart")
            CHECK_THAT(m.z, WithinAbs(0.2, 1e-6));
}

// Between the objects of a sequential print Orca lifts with Z-only moves and
// travels after. The Birdwing toolpath lifts where the nozzle is: folded into
// the travel, the lift became a ramp that left the part just printed at its
// top height.
TEST_CASE("A lift goes straight up before the travel in the Birdwing toolpath", "[MakerBotExport]")
{
    ScopedTemporaryDir dir;
    const std::string gcode_path = (dir.path() / "lift.gcode").string();
    {
        boost::nowide::ofstream out(gcode_path);
        out << ";TYPE:Custom\nG90\nM83\nG1 Z.2 F600\nG1 E2 F300\n"
               ";LAYER_CHANGE\n;Z:0.2\n;TYPE:Outer wall\n"
               "G1 X100 Y100 F3000\nG1 X110 Y100 E.5 F1200\n"
               "G1 E-.5 F3000\n"
               "G1 Z1.2 F180\nG1 Z1.6 F180\nG1 X40 Y40 Z1.6 F9000\n"
               "G1 X42 Y40 Z.2 F9000\nG1 E.5 F1800\nG1 X52 Y40 E.5 F1200\n";
    }
    std::string error;
    const std::string json = gcode_to_birdwing_jsontoolpath(gcode_path, BirdwingBuildVolume{}, 0.2, error);
    REQUIRE(error.empty());
    REQUIRE_FALSE(json.empty());

    struct Move
    {
        std::string tag;
        double      x, y, z;
    };
    std::vector<Move> moves;
    for (const nlohmann::json &entry : nlohmann::json::parse(json)) {
        const nlohmann::json &command = entry.at("command");
        if (command.value("function", std::string()) != "move")
            continue;
        const nlohmann::json &p    = command.at("parameters");
        const nlohmann::json &tags = command.at("tags");
        moves.push_back({tags.empty() ? std::string() : tags.front().get<std::string>(), p.at("x").get<double>(),
                         p.at("y").get<double>(), p.at("z").get<double>()});
    }
    const auto retract = std::find_if(moves.begin(), moves.end(), [](const Move &m) { return m.tag == "Retract"; });
    REQUIRE(retract != moves.end());
    REQUIRE(moves.end() - retract > 3);
    // Up in two steps where the extrusion ended, then across at the top.
    const double up[] = {1.2, 1.6};
    for (int i = 0; i < 2; ++i) {
        const Move &m = *(retract + 1 + i);
        CHECK(m.tag == "Travel Move");
        CHECK_THAT(m.x, WithinAbs(retract->x, 1e-6));
        CHECK_THAT(m.y, WithinAbs(retract->y, 1e-6));
        CHECK_THAT(m.z, WithinAbs(up[i], 1e-6));
    }
    const Move &across = *(retract + 3);
    CHECK(across.tag == "Travel Move");
    CHECK_THAT(across.x, WithinAbs(retract->x - 70., 1e-6));
    CHECK_THAT(across.y, WithinAbs(retract->y - 60., 1e-6));
    CHECK_THAT(across.z, WithinAbs(1.6, 1e-6));
}

// Orca writes a lift with travel_speed_z, and without it with the travel
// speed: 250 or 400 mm/s in the Method profiles. On its own in the toolpath
// a Z move runs at most at the Z limit of the machine, machine_max_speed_z in
// the settings block, and at 3 mm/s, the lowest Z limit of the MakerBot
// printers, when the G-code carries none. That holds in the start code too:
// its "G1 Z.2 F600" (10 mm/s) runs at 3 mm/s on a Z18 and at 10 mm/s on a
// Method.
TEST_CASE("A lift runs at most at the Z limit in the Birdwing toolpath", "[MakerBotExport]")
{
    const auto [settings, limit] = GENERATE(table<std::string, double>({
        {"; machine_max_speed_z = 3,3\n", 3.},   // Replicator Z18
        {"; machine_max_speed_z = 10,10\n", 10.}, // Method
        {"", 3.},
    }));
    DYNAMIC_SECTION("Z limit " << limit << " mm/s" << (settings.empty() ? ", none in the G-code" : "")) {
        ScopedTemporaryDir dir;
        const std::string  gcode_path = (dir.path() / "lift.gcode").string();
        {
            boost::nowide::ofstream out(gcode_path);
            out << ";TYPE:Custom\nG90\nM83\nG1 Z.2 F600\nG1 E2 F300\n"
                   ";LAYER_CHANGE\n;Z:0.2\n;TYPE:Outer wall\n"
                   "G1 X100 Y100 F3000\nG1 X110 Y100 E.5 F1200\n"
                   "G1 E-.5 F3000\n"
                   "G1 Z1.2 F15000\nG1 Z1.6 F60\nG1 X40 Y40 F15000\n"
                   "G1 X42 Y40 Z.2 F9000\nG1 E.5 F1800\nG1 X52 Y40 E.5 F1200\n"
                << settings;
        }
        std::string       error;
        const std::string json = gcode_to_birdwing_jsontoolpath(gcode_path, BirdwingBuildVolume{}, 0.2, error);
        REQUIRE(error.empty());

        // Height and feedrate of the Z move of the start code, the first move,
        // and of the moves up after the retraction.
        std::vector<std::pair<double, double>> start, lifts;
        bool                                   retracted = false;
        for (const nlohmann::json &entry : nlohmann::json::parse(json)) {
            const nlohmann::json &command = entry.at("command");
            if (command.value("function", std::string()) != "move")
                continue;
            const nlohmann::json &tags = command.at("tags");
            const std::string     tag  = tags.empty() ? std::string() : tags.front().get<std::string>();
            const std::pair<double, double> move(command.at("parameters").at("z").get<double>(),
                                                 command.at("parameters").at("feedrate").get<double>());
            if (tag == "Retract")
                retracted = true;
            else if (!retracted && tag == "Travel Move" && start.empty())
                start.push_back(move);
            else if (retracted && tag == "Travel Move" && lifts.size() < 2)
                lifts.push_back(move);
        }
        REQUIRE(start.size() == 1);
        CHECK_THAT(start[0].first, WithinAbs(0.2, 1e-6));
        CHECK_THAT(start[0].second, WithinAbs(std::min(10., limit), 1e-9)); // F600, F180 on the Z18
        REQUIRE(lifts.size() == 2);
        CHECK_THAT(lifts[0].first, WithinAbs(1.2, 1e-6));
        CHECK_THAT(lifts[0].second, WithinAbs(limit, 1e-9)); // F15000 = 250 mm/s
        CHECK_THAT(lifts[1].first, WithinAbs(1.6, 1e-6));
        CHECK_THAT(lifts[1].second, WithinAbs(1., 1e-9));    // F60 = 1 mm/s, below the limit
    }
}

namespace {

// The end of a move and whether it extruded.
struct PathPoint
{
    double x, y, z;
    bool   extrudes;
};

// The moves of a G-code as written: absolute XYZ, E relative or absolute.
std::vector<PathPoint> gcode_path_points(const std::string &gcode)
{
    std::vector<PathPoint> out;
    std::istringstream     lines(gcode);
    std::string            line;
    bool                   relative = false;
    double                 x = 0., y = 0., z = 0., e = 0.;
    while (std::getline(lines, line)) {
        if (line.rfind("M83", 0) == 0)
            relative = true;
        else if (line.rfind("M82", 0) == 0)
            relative = false;
        const bool g92 = line.rfind("G92 ", 0) == 0;
        if (line.rfind("G1 ", 0) != 0 && line.rfind("G0 ", 0) != 0 && !g92)
            continue;
        std::istringstream words(line.substr(0, line.find(';')));
        std::string        word;
        words >> word; // the command
        double nx = x, ny = y, nz = z, ev = 0.;
        bool   has_e = false;
        while (words >> word) {
            if (word.size() < 2)
                continue;
            const double v = std::stod(word.substr(1));
            switch (word[0]) {
            case 'X': nx = v; break;
            case 'Y': ny = v; break;
            case 'Z': nz = v; break;
            case 'E': ev = v; has_e = true; break;
            default: break;
            }
        }
        if (g92) {
            if (has_e)
                e = ev;
            continue;
        }
        const double de = has_e ? (relative ? ev : ev - e) : 0.;
        if (has_e)
            e = relative ? e + ev : ev;
        if (nx != x || ny != y || nz != z)
            out.push_back({nx, ny, nz, de > 1e-9});
        x = nx;
        y = ny;
        z = nz;
    }
    return out;
}

// The moves of a Birdwing toolpath. A restart extrudes in place.
std::vector<PathPoint> toolpath_points(const std::string &json)
{
    std::vector<PathPoint> out;
    for (const nlohmann::json &entry : nlohmann::json::parse(json)) {
        const nlohmann::json &command = entry.at("command");
        if (command.value("function", std::string()) != "move")
            continue;
        const nlohmann::json &p    = command.at("parameters");
        const nlohmann::json &tags = command.at("tags");
        const std::string     tag  = tags.empty() ? std::string() : tags.front().get<std::string>();
        out.push_back({p.at("x").get<double>(), p.at("y").get<double>(), p.at("z").get<double>(),
                       p.at("a").get<double>() > 1e-9 && tag != "Restart"});
    }
    return out;
}

// The objects of a sequential print, each the box of its extrusions, and the
// lowest clearance a move without extrusion keeps over the top of an object
// printed before the one it comes from, 3 mm around the object included.
struct SequentialClearance
{
    size_t objects = 0;
    double lowest  = std::numeric_limits<double>::max();
};

// Each object of a sequential print starts again with its first layer: an
// extrusion more than half a layer below the top of the object printed last
// begins the next one. All objects here are more than one layer high, and
// the sequential prints extrude nothing outside their objects (no skirt,
// brim or prime line); what is extruded before the first object at its
// height counts to that object.
SequentialClearance sequential_clearance(const std::vector<PathPoint> &path, double layer_height)
{
    struct Box
    {
        double x0, y0, x1, y1, top;
    };
    const double        margin = 3.;
    std::vector<Box>    boxes;
    SequentialClearance out;
    for (size_t i = 1; i < path.size(); ++i) {
        const PathPoint &p = path[i - 1];
        const PathPoint &q = path[i];
        if (q.extrudes) {
            if (boxes.empty() || q.z < boxes.back().top - 0.5 * layer_height)
                boxes.push_back({q.x, q.y, q.x, q.y, q.z});
            Box &b = boxes.back();
            b.x0   = std::min({b.x0, p.x, q.x});
            b.y0   = std::min({b.y0, p.y, q.y});
            b.x1   = std::max({b.x1, p.x, q.x});
            b.y1   = std::max({b.y1, p.y, q.y});
            b.top  = std::max(b.top, q.z);
            continue;
        }
        for (size_t j = 0; j + 1 < boxes.size(); ++j) {
            const Box   &b  = boxes[j];
            const double dx = q.x - p.x, dy = q.y - p.y;
            double       t0 = 0., t1 = 1.;
            bool         hit = true;
            for (const auto &[pp, qq] : {std::pair<double, double>{-dx, p.x - (b.x0 - margin)},
                                         std::pair<double, double>{dx, b.x1 + margin - p.x},
                                         std::pair<double, double>{-dy, p.y - (b.y0 - margin)},
                                         std::pair<double, double>{dy, b.y1 + margin - p.y}}) {
                if (std::abs(pp) < 1e-12) {
                    if (qq < 0.)
                        hit = false;
                } else if (pp < 0.)
                    t0 = std::max(t0, qq / pp);
                else
                    t1 = std::min(t1, qq / pp);
            }
            if (!hit || t0 > t1)
                continue;
            // Straight moves: the lowest point over the box is at one end of the part above it.
            const double z0 = p.z + (q.z - p.z) * t0;
            const double z1 = p.z + (q.z - p.z) * t1;
            out.lowest      = std::min(out.lowest, std::min(z0, z1) - b.top);
        }
    }
    out.objects = boxes.size();
    return out;
}

} // namespace

// The clearance check tells the objects of a sequential print apart by the
// first layer each one starts with. A single cube is one object, however far
// apart its extrusions lie, and its travels pass nothing printed before it.
TEST_CASE("A single cube is one object to the clearance check of sequential prints", "[MakerBotExport]")
{
    const DynamicPrintConfig config = makerbot_config({{"gcode_flavor", "makerbot_birdwing"}});
    TriangleMesh             cube   = Test::cube(20);
    cube.translate(90, 90, 0);
    Print print;
    Model model;
    Test::init_print(std::vector<TriangleMesh>{cube}, print, model, config, nullptr, /*arrange=*/false);
    const std::string gcode = Test::gcode(print);
    REQUIRE_FALSE(gcode.empty());

    const double              layer_height = config.opt_float("layer_height");
    const SequentialClearance written      = sequential_clearance(gcode_path_points(gcode), layer_height);
    CHECK(written.objects == 1);
    CHECK(written.lowest == std::numeric_limits<double>::max());

    ScopedTemporaryDir dir;
    const std::string  gcode_path = (dir.path() / "cube.gcode").string();
    {
        boost::nowide::ofstream out(gcode_path);
        out << gcode;
    }
    std::string       error;
    const std::string json = gcode_to_birdwing_jsontoolpath(gcode_path, BirdwingBuildVolume{}, layer_height, error);
    REQUIRE(error.empty());
    const SequentialClearance runs = sequential_clearance(toolpath_points(json), layer_height);
    CHECK(runs.objects == 1);
    CHECK(runs.lowest == std::numeric_limits<double>::max());
}

// The Z offset test prints every patch at its own height, each a sequential
// object, and on a Z18 the nozzle tore printed patches off on the way to the
// next one. Between the patches it has to clear everything printed by at
// least 1 mm: in the G-code and in the toolpath the printer runs. The second
// patch is left of the first and the third right of it, so the travel to the
// third crosses the first.
TEST_CASE("Between the patches of the Z offset test the nozzle clears what is printed by 1 mm", "[MakerBotExport]")
{
    const DynamicPrintConfig config = makerbot_config({
        {"gcode_flavor", "makerbot_birdwing"},
        {"printable_area", "0x0,300x0,300x305,0x305"},
        {"layer_height", 0.2},
        {"initial_layer_print_height", 0.2},
        {"print_sequence", "by object"},
        {"gcode_label_objects", 1},
        {"extruder_clearance_radius", 10},
        {"z_hop", "0.4"},
        {"z_hop_types", "Slope Lift"},
        {"retraction_length", "0.5"},
        {"retraction_minimum_travel", "2"},
        {"wipe", "1"},
        {"wipe_distance", "3"},
        {"wall_loops", 1},
        {"top_shell_layers", 1},
        {"bottom_shell_layers", 1},
        {"sparse_infill_density", "0%"},
        {"skirt_loops", 0},
        {"brim_type", "no_brim"},
        {"enable_prime_tower", 0},
    });
    Model        model;
    const double xs[] = {100., 40., 160.};
    for (int i = 0; i < 3; ++i) {
        ModelObject *object = model.add_object();
        object->name        = "z_offset_tile_" + std::to_string(3 - i);
        object->add_volume(make_cube(20., 20., 0.6));
        object->add_instance();
        object->instances.front()->set_offset(Vec3d(xs[i], 140., 0.));
        object->ensure_on_bed();
    }
    Print print;
    for (ModelObject *object : model.objects)
        print.auto_assign_extruders(object);
    print.apply(model, config);
    print.validate();
    print.set_status_silent();
    Calib_Params params;
    params.mode  = CalibMode::Calib_Z_offset;
    params.start = 0.14;
    params.end   = 0.26;
    params.step  = 0.06;
    print.set_calib_params(params);
    const std::string gcode = Test::gcode(print);
    REQUIRE_FALSE(gcode.empty());

    const SequentialClearance written = sequential_clearance(gcode_path_points(gcode), config.opt_float("layer_height"));
    CHECK(written.objects >= 3);
    REQUIRE(written.lowest < std::numeric_limits<double>::max()); // the travel does cross the first patch
    CHECK(written.lowest >= 1. - 1e-6);

    ScopedTemporaryDir dir;
    const std::string  gcode_path = (dir.path() / "zoff.gcode").string();
    {
        boost::nowide::ofstream out(gcode_path);
        out << gcode;
    }
    std::string       error;
    const std::string json = gcode_to_birdwing_jsontoolpath(gcode_path, BirdwingBuildVolume{}, 0.2, error);
    REQUIRE(error.empty());
    const SequentialClearance runs = sequential_clearance(toolpath_points(json), config.opt_float("layer_height"));
    CHECK(runs.objects >= 3);
    REQUIRE(runs.lowest < std::numeric_limits<double>::max());
    CHECK(runs.lowest >= 1. - 1e-6);
}

// On a Replicator Z18 the order of the Z offset test keeps every travel off
// the patches printed before it (tests/libslic3r/test_calib.cpp). On a
// narrower bed the row can reach past the groups on the right, and the travel
// between them crosses the end of the row. Sliced as Plater lays the test
// out, every travel over a patch printed before has to clear it by 1 mm on
// each bed: in the G-code and, where the printer gets one, in the toolpath.
// Where the travel runs over the last tile of the row (Method, Sketch), the
// test also requires the crossing, so that it cannot pass on a layout without
// one. Wherever the patch it leaves ends its last layer, the travel passes
// at most about 0.3 mm (Method) or 0.7 mm (Sketch) from the extrusions of
// that tile, well inside the 3 mm the check reaches around it. On the Sketch
// Sprint it passes about 2.5 to 7.5 mm beside them, and the crossing is not
// required there. The orientation mark prints last, its first layer at the
// height of the lowest tile, tile 1.
TEST_CASE("On each MakerBot bed the travels of the Z offset test clear the patches by 1 mm", "[MakerBotExport]")
{
    const auto [printer, flavor, area, width, depth, toolpath, crosses] =
        GENERATE(table<std::string, std::string, std::string, double, double, bool, bool>({
            {"Replicator Z18", "makerbot_birdwing", "0x0,300x0,300x305,0x305", 300., 305., true, false},
            {"Method, Method X, Method X CF", "makerbot_lava", "0x0,152x0,152x190,0x190", 152., 190., true, true},
            {"Sketch", "makerbot_lava", "0x0,150x0,150x150,0x150", 150., 150., false, true},
            {"Sketch Sprint", "makerbot_lava", "0x0,221.5x0,221.5x221.5,0x221.5", 221.5, 221.5, false, false},
        }));
    DYNAMIC_SECTION(printer) {
        const DynamicPrintConfig config = makerbot_config({
            {"gcode_flavor", flavor},
            {"printable_area", area},
            {"layer_height", 0.2},
            {"initial_layer_print_height", 0.2},
            {"print_sequence", "by object"},
            {"gcode_label_objects", 1},
            {"extruder_clearance_radius", 10},
            {"z_hop", "0.4"},
            {"z_hop_types", "Slope Lift"},
            {"retraction_length", "0.5"},
            {"retraction_minimum_travel", "2"},
            {"wipe", "1"},
            {"wipe_distance", "3"},
            {"wall_loops", 1},
            {"top_shell_layers", 1},
            {"bottom_shell_layers", 1},
            {"sparse_infill_density", "0%"},
            {"skirt_loops", 0},
            {"brim_type", "no_brim"},
            {"enable_prime_tower", 0},
        });
        Calib_Params params;
        params.mode             = CalibMode::Calib_Z_offset;
        params.start            = 0.14;
        params.end              = 0.26;
        params.step             = 0.02;
        params.z_offset_corners = true;
        const ZOffsetPlan plan = z_offset_plan(Vec2d(0., 0.), Vec2d(width, depth), 0., params);
        REQUIRE(plan.n > 0);
        CAPTURE(plan.n, plan.corners);
        // Without the corner groups the test would check the row alone.
        REQUIRE(plan.corners);

        // The objects as Plater::calib_z_offset() creates them, the
        // orientation mark last.
        Model              model;
        const TriangleMesh tile = make_cube(plan.tile, plan.tile, plan.tile_h);
        for (const ZOffsetPatch &patch : plan.patches) {
            ModelObject *object = model.add_object();
            object->name        = patch.name;
            object->add_volume(tile);
            object->add_volume(patch.flag);
            object->add_instance();
            object->instances.front()->set_offset(Vec3d(patch.pos.x(), patch.pos.y(), 0.));
            object->ensure_on_bed();
        }
        REQUIRE_FALSE(plan.mark.empty());
        {
            ModelObject *object = model.add_object();
            object->name        = z_offset_mark_name;
            object->add_volume(plan.mark);
            object->add_instance();
            object->instances.front()->set_offset(Vec3d(plan.mark_pos.x(), plan.mark_pos.y(), 0.));
            object->ensure_on_bed();
        }
        Print print;
        for (ModelObject *object : model.objects)
            print.auto_assign_extruders(object);
        print.apply(model, config);
        print.validate();
        print.set_status_silent();
        print.set_calib_params(plan.run);
        const std::string gcode = Test::gcode(print);
        REQUIRE_FALSE(gcode.empty());

        // The mark prints last, its first layer at the height of the lowest
        // tile, tile 1: it sticks best there.
        const size_t mark_label = gcode.find("; printing object " + std::string(z_offset_mark_name));
        REQUIRE(mark_label != std::string::npos);
        CHECK(gcode.rfind("; printing object z_offset_tile_") < mark_label);
        CHECK(gcode.rfind("; printing object " + std::string(z_offset_corner_prefix)) < mark_label);
        const std::vector<PathPoint> path   = gcode_path_points(gcode);
        const size_t                 before = gcode_path_points(gcode.substr(0, mark_label)).size();
        REQUIRE(before <= path.size());
        const auto mark_first = std::find_if(path.begin() + before, path.end(), [](const PathPoint &p) { return p.extrudes; });
        REQUIRE(mark_first != path.end());
        const size_t tile_1_label = gcode.find("; printing object z_offset_tile_1 ");
        REQUIRE(tile_1_label != std::string::npos);
        const size_t tile_1_before = gcode_path_points(gcode.substr(0, tile_1_label)).size();
        REQUIRE(tile_1_before <= path.size());
        const auto tile_1_first = std::find_if(path.begin() + tile_1_before, path.end(), [](const PathPoint& p) { return p.extrudes; });
        REQUIRE(tile_1_first != path.end());
        CHECK_THAT(mark_first->z, WithinAbs(tile_1_first->z, 1e-3));
        CHECK_THAT(mark_first->z, WithinAbs(plan.run.start, 1e-3));
        CHECK_THAT(mark_first->z, WithinAbs(z_offset_mark_height(plan.run), 1e-3));

        // Without a crossing the lowest clearance stays at its maximum.
        const SequentialClearance written = sequential_clearance(path, config.opt_float("layer_height"));
        CHECK(written.objects >= plan.patches.size() + 1);
        if (crosses)
            CHECK(written.lowest < std::numeric_limits<double>::max());
        CHECK(written.lowest >= 1. - 1e-6);
        if (toolpath) {
            ScopedTemporaryDir dir;
            const std::string  gcode_path = (dir.path() / "zoff.gcode").string();
            {
                boost::nowide::ofstream out(gcode_path);
                out << gcode;
            }
            BirdwingBuildVolume volume;
            volume.x = width;
            volume.y = depth;
            std::string       error;
            const std::string json =
                gcode_to_birdwing_jsontoolpath(gcode_path, volume, 0.2, error, nullptr, flavor == "makerbot_lava");
            REQUIRE(error.empty());
            const SequentialClearance runs = sequential_clearance(toolpath_points(json), config.opt_float("layer_height"));
            CHECK(runs.objects >= plan.patches.size() + 1);
            if (crosses)
                CHECK(runs.lowest < std::numeric_limits<double>::max());
            CHECK(runs.lowest >= 1. - 1e-6);
        }
    }
}

// A printer with one extruder cannot change to a second one. The export
// stops with a message, as for arcs, and leaves the G-code in place; the
// Method has two extruders and goes on.
TEST_CASE("A change to T1 stops the export for a MakerBot with one extruder", "[MakerBotExport]")
{
    const auto [flavor, bot_type, refused] = GENERATE(table<std::string, std::string, bool>({
        {"makerbot_birdwing", "z18_6", true},
        {"makerbot_lava", "sketch", true},
        {"makerbot_lava", "lava_f", false},
    }));
    DYNAMIC_SECTION(bot_type) {
        ScopedTemporaryDir dir;
        const std::string gcode_path = (dir.path() / "two.gcode").string();
        {
            boost::nowide::ofstream out(gcode_path);
            out << ";TYPE:Custom\nG90\nM83\nT0\nG1 Z.2 F600\nG1 E2 F300\n"
                   ";LAYER_CHANGE\n;Z:0.2\n;TYPE:Outer wall\n"
                   "G1 X100 Y100 F3000\nG1 X110 Y100 E.5 F1200\n"
                   "; T1 in a comment is no change\nT1\nG1 X120 Y100 F3000\nG1 X130 Y100 E.5 F1200\n";
        }
        CHECK(gcode_highest_tool(gcode_path) == 1);
        DynamicPrintConfig dynamic = DynamicPrintConfig::full_print_config();
        dynamic.set_deserialize_strict({
            {"printable_area", "0x0,200x0,200x200,0x200"},
            {"gcode_flavor", flavor},
            {"makerbot_bot_type", bot_type},
        });
        PrintConfig config;
        config.apply(dynamic, true);
        if (refused) {
            CHECK_THROWS_AS(MakerBotExport::pack_to_archive(gcode_path, config), Slic3r::ExportError);
            CHECK(boost::filesystem::exists(gcode_path));
        } else {
            CHECK_NOTHROW(MakerBotExport::pack_to_archive(gcode_path, config));
        }
    }
}

// A Method has two extruders. A job for a third one, as a project file with
// more filaments can bring, stops the export: the toolpath would write the
// moves of T2 as travels, and the object would print as air.
TEST_CASE("A change to T2 stops the export for a Method", "[MakerBotExport]")
{
    ScopedTemporaryDir dir;
    const std::string  gcode_path = (dir.path() / "three.gcode").string();
    {
        boost::nowide::ofstream out(gcode_path);
        out << ";TYPE:Custom\nG90\nM83\nT0\nG1 Z.2 F600\nG1 E2 F300\n"
               ";LAYER_CHANGE\n;Z:0.2\n;TYPE:Outer wall\n"
               "G1 X100 Y100 F3000\nG1 X110 Y100 E.5 F1200\n"
               "T1\nG1 X120 Y100 F3000\nG1 X130 Y100 E.5 F1200\n"
               "T2\nG1 X140 Y100 F3000\nG1 X150 Y100 E.5 F1200\n";
    }
    CHECK(gcode_highest_tool(gcode_path) == 2);
    DynamicPrintConfig dynamic = DynamicPrintConfig::full_print_config();
    dynamic.set_deserialize_strict({
        {"printable_area", "0x0,200x0,200x200,0x200"},
        {"gcode_flavor", "makerbot_lava"},
        {"makerbot_bot_type", "lava_f"},
    });
    PrintConfig config;
    config.apply(dynamic, true);
    std::string message;
    try {
        MakerBotExport::pack_to_archive(gcode_path, config);
    } catch (const Slic3r::ExportError &e) {
        message = e.what();
    }
    CHECK(message.find("T2") != std::string::npos);
    CHECK(boost::filesystem::exists(gcode_path));
}

// Arcs stop a MakerBot export, and the reason reaches the user as an
// ExportError instead of the log alone. Without translations the text is
// the English one.
TEST_CASE("Arcs stop the MakerBot export with a message the user sees", "[MakerBotExport]")
{
    const auto [flavor, bot_type] = GENERATE(table<std::string, std::string>({
        {"makerbot_birdwing", "z18_6"},
        {"makerbot_lava", "lava_f"},
    }));
    DYNAMIC_SECTION(bot_type) {
        ScopedTemporaryDir dir;
        const std::string gcode_path = (dir.path() / "arc.gcode").string();
        {
            boost::nowide::ofstream out(gcode_path);
            out << ";TYPE:Custom\nG90\nM83\nG1 Z.2 F600\nG1 E2 F300\n"
                   ";LAYER_CHANGE\n;Z:0.2\n;TYPE:Outer wall\n"
                   "G1 X100 Y100 F3000\nG2 X110 Y110 I5 J5 E.8 F1200\n";
        }
        DynamicPrintConfig dynamic = DynamicPrintConfig::full_print_config();
        dynamic.set_deserialize_strict({
            {"printable_area", "0x0,200x0,200x200,0x200"},
            {"gcode_flavor", flavor},
            {"makerbot_bot_type", bot_type},
        });
        PrintConfig config;
        config.apply(dynamic, true);
        std::string message;
        try {
            MakerBotExport::pack_to_archive(gcode_path, config);
        } catch (const Slic3r::ExportError &e) {
            message = e.what();
        }
        CHECK(message.find("The MakerBot file was not written") != std::string::npos);
        CHECK(message.find("Arc fitting") != std::string::npos);
        CHECK(boost::filesystem::exists(gcode_path));
        CHECK_FALSE(boost::filesystem::exists(dir.path() / "arc.makerbot"));
    }
}

// A G-code must not stay under the name of the archive it could not become.
TEST_CASE("The G-code of an aborted MakerBot export moves to a free .gcode name", "[MakerBotExport]")
{
    ScopedTemporaryDir dir;
    auto write = [](const boost::filesystem::path &p, const std::string &text) {
        boost::nowide::ofstream out(p.string());
        out << text;
    };
    auto read = [](const boost::filesystem::path &p) {
        boost::nowide::ifstream in(p.string());
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    };
    SECTION("a free name") {
        write(dir.path() / "part.makerbot", "G1 X1\n");
        const std::string kept = MakerBotExport::set_gcode_aside((dir.path() / "part.makerbot").string(),
                                                                 (dir.path() / "part.makerbot").string());
        CHECK(kept == (dir.path() / "part.gcode").string());
        CHECK_FALSE(boost::filesystem::exists(dir.path() / "part.makerbot"));
        CHECK(read(dir.path() / "part.gcode") == "G1 X1\n");
    }
    SECTION("never over an existing file") {
        write(dir.path() / "part.gcode", "old\n");
        write(dir.path() / "part-1.gcode", "older\n");
        write(dir.path() / "part.x3g", "G1 X2\n");
        const std::string kept = MakerBotExport::set_gcode_aside((dir.path() / "part.x3g").string(),
                                                                 (dir.path() / "part.x3g").string());
        CHECK(kept == (dir.path() / "part-2.gcode").string());
        CHECK(read(dir.path() / "part.gcode") == "old\n");
        CHECK(read(dir.path() / "part-1.gcode") == "older\n");
        CHECK(read(dir.path() / "part-2.gcode") == "G1 X2\n");
    }
    SECTION("an export to the .makerbot name names where the G-code went") {
        const boost::filesystem::path target = dir.path() / "arc.makerbot";
        write(target, ";TYPE:Custom\nG90\nM83\nG1 Z.2 F600\n;LAYER_CHANGE\n;Z:0.2\n;TYPE:Outer wall\n"
                      "G1 X100 Y100 F3000\nG2 X110 Y110 I5 J5 E.8 F1200\n");
        DynamicPrintConfig dynamic = DynamicPrintConfig::full_print_config();
        dynamic.set_deserialize_strict({{"printable_area", "0x0,200x0,200x200,0x200"},
                                        {"gcode_flavor", "makerbot_birdwing"},
                                        {"makerbot_bot_type", "z18_6"}});
        PrintConfig config;
        config.apply(dynamic, true);
        std::string message;
        try {
            MakerBotExport::pack_to_archive(target.string(), config);
        } catch (const Slic3r::ExportError &e) {
            message = e.what();
        }
        CHECK(message.find((dir.path() / "arc.gcode").string()) != std::string::npos);
        CHECK_FALSE(boost::filesystem::exists(target));
        CHECK(boost::filesystem::exists(dir.path() / "arc.gcode"));
    }
}

namespace {

// The comments of the layer sections of a Birdwing toolpath, in order.
struct LayerSections
{
    std::vector<std::string> sections, lowers, uppers, thicknesses;
};

LayerSections layer_sections(const std::string &json)
{
    LayerSections out;
    for (const nlohmann::json &entry : nlohmann::json::parse(json)) {
        const nlohmann::json &command = entry.at("command");
        if (command.value("function", std::string()) != "comment")
            continue;
        const std::string comment = command.at("parameters").value("comment", std::string());
        if (comment.rfind("Layer Section", 0) == 0)
            out.sections.push_back(comment);
        else if (comment.rfind("Lower Position", 0) == 0)
            out.lowers.push_back(comment);
        else if (comment.rfind("Upper Position", 0) == 0)
            out.uppers.push_back(comment);
        else if (comment.rfind("Thickness", 0) == 0)
            out.thicknesses.push_back(comment);
    }
    return out;
}

} // namespace

// The z_offset of the printer profile lowers every layer: -0.2, as on the
// Replicator Z18, prints the first layer at Z 0 and puts the plate at -0.2.
// The toolpath counts the first layer from there, so its first section spans
// that layer and no layer goes missing. The prime line of the start G-code,
// at 0.24 above the plate, comes out at 0.04.
TEST_CASE("A print lowered by the z_offset of its profile keeps its first layer in the Birdwing toolpath", "[MakerBotExport]")
{
    ScopedTemporaryDir dir;
    const std::string  gcode_path = (dir.path() / "lowered.gcode").string();
    {
        boost::nowide::ofstream out(gcode_path);
        out << ";TYPE:Custom\nG90\nM83\nG1 X260 Y7.5 Z4.8 F9000\nG1 Z.04 F600\nG1 E5 F200\n"
               "G1 X50 Y7.5 E18 F1000\nG1 E-.5 F1500\nG1 Z1.8 F600\nG1 X150 Y152.5 F9000\nG1 Z0 F600\n"
               "G1 E.5 F1200\n"
               ";LAYER_CHANGE\n;Z:0.2\n;TYPE:Outer wall\n"
               "G1 X100 Y100 F3000\nG1 X110 Y100 E.5 F1200\n"
               ";LAYER_CHANGE\n;Z:0.4\nG1 Z.2 F600\nG1 X120 Y100 E.5 F1200\n"
               "; z_offset = -0.2\n";
    }
    std::string       error;
    const std::string json = gcode_to_birdwing_jsontoolpath(gcode_path, BirdwingBuildVolume{}, 0.2, error);
    REQUIRE(error.empty());
    REQUIRE_FALSE(json.empty());

    // Two layers of 0.2 mm, the first from the plate at -0.2 up to 0.
    const LayerSections layers = layer_sections(json);
    REQUIRE(layers.sections.size() == 2);
    REQUIRE(layers.lowers.size() == 2);
    REQUIRE(layers.uppers.size() == 2);
    REQUIRE(layers.thicknesses.size() == 2);
    CHECK(layers.lowers[0] == "Lower Position  -0.2");
    CHECK(layers.uppers[0] == "Upper Position  0");
    CHECK(layers.thicknesses[0] == "Thickness       0.2");
    CHECK(layers.uppers[1] == "Upper Position  0.2");

    const std::vector<PathPoint> moves = toolpath_points(json);
    const auto prime = std::find_if(moves.begin(), moves.end(), [](const PathPoint &p) { return p.extrudes; });
    REQUIRE(prime != moves.end());
    CHECK_THAT(prime->z, WithinAbs(0.04, 1e-9));
}

// MakerBot Print prints the Replicator Z18 0.2 mm lower than its layer
// heights (bedZOffset -0.2 in its configuration for the z18_6); the firmware
// adds nothing of its own. The Z18 profiles do the same with z_offset -0.2,
// the start G-code included: the prime line at 0.24 and the first layer at
// its height both come out 0.2 mm lower, in the G-code and in the toolpath.
// A 20 mm cube at 0.2 mm per layer is 100 layers, the first from the plate.
TEST_CASE("A Replicator Z18 prints its prime line and first layer 0.2 mm lower, as MakerBot Print does", "[MakerBotExport]")
{
    const std::string preset = std::string(PROFILES_DIR) +
                               "/MakerBot/machine/Birdwing/MakerBot Replicator Z18 0.4 nozzle.json";
    if (!boost::filesystem::exists(preset))
        SKIP("shipped profile not present in this checkout: " << preset);
    DynamicPrintConfig                 shipped;
    ConfigSubstitutionContext          substitutions{ForwardCompatibilitySubstitutionRule::Enable};
    std::map<std::string, std::string> key_values;
    std::string                        reason;
    shipped.load_from_json(preset, substitutions, false, key_values, reason);
    INFO("profile: " << preset << (reason.empty() ? "" : ("  load reason: " + reason)));
    REQUIRE(shipped.has("machine_start_gcode"));
    REQUIRE(shipped.has("z_offset"));
    const double z_offset = shipped.opt_float("z_offset");
    CHECK_THAT(z_offset, WithinAbs(-0.2, 1e-9));

    DynamicPrintConfig config = makerbot_config({
        {"gcode_flavor", "makerbot_birdwing"},
        {"makerbot_bot_type", "z18_6"},
        {"printable_area", "0x0,300x0,300x305,0x305"},
        {"layer_height", 0.2},
        {"initial_layer_print_height", 0.2},
    });
    config.set_key_value("z_offset", new ConfigOptionFloat(z_offset));
    config.set_key_value("machine_start_gcode", new ConfigOptionString(shipped.opt_string("machine_start_gcode")));

    ScopedTemporaryDir dir;
    const std::string  gcode_path = (dir.path() / "cube.gcode").string();
    TriangleMesh       cube       = Test::cube(20);
    cube.translate(140, 142.5, 0);
    Print print;
    Model model;
    Test::init_print(std::vector<TriangleMesh>{cube}, print, model, config, nullptr, /*arrange=*/false);
    print.process();
    print.export_gcode(gcode_path, nullptr, nullptr);
    std::string gcode;
    {
        boost::nowide::ifstream in(gcode_path);
        gcode.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    REQUIRE_FALSE(gcode.empty());

    // The first extrusion is the prime line, the lowest after it the first layer.
    const auto prime_and_first_layer = [](const std::vector<PathPoint> &path) {
        const auto prime = std::find_if(path.begin(), path.end(), [](const PathPoint &p) { return p.extrudes; });
        double     lowest = std::numeric_limits<double>::max();
        if (prime != path.end())
            for (auto p = prime + 1; p != path.end(); ++p)
                if (p->extrudes)
                    lowest = std::min(lowest, p->z);
        return std::make_pair(prime == path.end() ? std::numeric_limits<double>::max() : prime->z, lowest);
    };
    const auto [gcode_prime, gcode_first] = prime_and_first_layer(gcode_path_points(gcode));
    CHECK_THAT(gcode_prime, WithinAbs(0.24 + z_offset, 1e-6));
    CHECK_THAT(gcode_first, WithinAbs(0.2 + z_offset, 1e-6));

    const std::string archive = MakerBotExport::pack_to_archive(gcode_path, print.config());
    REQUIRE_FALSE(archive.empty());
    const std::map<std::string, std::string> entries = Test::zip_entries(archive);
    REQUIRE(entries.count("print.jsontoolpath") == 1);
    const std::string &json = entries.at("print.jsontoolpath");
    const auto [toolpath_prime, toolpath_first] = prime_and_first_layer(toolpath_points(json));
    CHECK_THAT(toolpath_prime, WithinAbs(0.24 + z_offset, 1e-6));
    CHECK_THAT(toolpath_first, WithinAbs(0.2 + z_offset, 1e-6));

    const LayerSections layers = layer_sections(json);
    CHECK(layers.sections.size() == 100);
    REQUIRE_FALSE(layers.thicknesses.empty());
    CHECK(layers.thicknesses.front() == "Thickness       0.2");
}

// A Replicator Z18 prints with z_offset -0.2, as MakerBot Print does: a first
// layer of h comes out at Z h - 0.2. Below 0.2 that is below the plate, and
// what the Birdwing firmware does with a Z below 0 is not known. So no shipped
// Z18 process starts with a first layer thinner than the offset its printer
// takes off: the plate stays the floor of every Z18 toolpath.
TEST_CASE("No shipped Replicator Z18 process puts its first layer below the plate", "[MakerBotExport]")
{
    const boost::filesystem::path profiles  = boost::filesystem::path(PROFILES_DIR) / "MakerBot";
    const boost::filesystem::path processes = profiles / "process" / "Birdwing";
    if (!boost::filesystem::exists(processes))
        SKIP("shipped profiles not present in this checkout: " << processes.string());
    const auto load = [](const boost::filesystem::path& path) {
        DynamicPrintConfig config;
        ConfigSubstitutionContext substitutions{ForwardCompatibilitySubstitutionRule::Enable};
        std::map<std::string, std::string> key_values;
        std::string reason;
        config.load_from_json(path.string(), substitutions, false, key_values, reason);
        return config;
    };
    int checked = 0;
    for (const boost::filesystem::directory_entry& entry : boost::filesystem::directory_iterator(processes)) {
        if (entry.path().extension() != ".json")
            continue;
        const DynamicPrintConfig process = load(entry.path());
        const auto* printers             = process.option<ConfigOptionStrings>("compatible_printers");
        if (printers == nullptr || !process.has("initial_layer_print_height"))
            continue;
        for (const std::string& printer : printers->values) {
            if (printer.find("Replicator Z18") == std::string::npos)
                continue;
            CAPTURE(entry.path().filename().string(), printer);
            const boost::filesystem::path machine = profiles / "machine" / "Birdwing" / (printer + ".json");
            REQUIRE(boost::filesystem::exists(machine));
            const DynamicPrintConfig printer_config = load(machine);
            REQUIRE(printer_config.has("z_offset"));
            const double first_layer_z = process.opt_float("initial_layer_print_height") + printer_config.opt_float("z_offset");
            CHECK(first_layer_z >= -1e-9);
            ++checked;
        }
    }
    // A moved folder must not let the check pass on nothing.
    CHECK(checked > 0);
}
