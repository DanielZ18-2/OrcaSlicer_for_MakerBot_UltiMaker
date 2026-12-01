#include <catch2/catch_test_macros.hpp>

#include "libslic3r/Format/ForeignPresets.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/miniz_extension.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

using namespace Slic3r;
using LeftOut = ForeignPreset::LeftOut;

namespace {

std::string value_of(const ForeignPreset &preset, const std::string &key)
{
    const auto it = preset.values.find(key);
    return it == preset.values.end() ? std::string("<none>") : it->second.value;
}

bool left_out(const ForeignPreset &preset, const std::string &key, LeftOut why)
{
    return std::find(preset.left_out.begin(), preset.left_out.end(), std::make_pair(key, why)) != preset.left_out.end();
}

// As CuraProfileWriter writes them: the global container without a
// position, one container per extruder with one.
const char *CURA_GLOBAL = "[general]\n"
                          "version = 4\n"
                          "name = Fine Detail\n"
                          "definition = ultimaker_s5\n"
                          "\n"
                          "[metadata]\n"
                          "type = quality_changes\n"
                          "quality_type = normal\n"
                          "setting_version = 22\n"
                          "\n"
                          "[values]\n"
                          "adhesion_type = brim\n"
                          "layer_height = 0.1\n"
                          "support_enable = True\n"
                          "\n";

const char *CURA_EXTRUDER_0 = "[general]\n"
                              "version = 4\n"
                              "name = Fine Detail\n"
                              "definition = ultimaker_s5\n"
                              "\n"
                              "[metadata]\n"
                              "type = quality_changes\n"
                              "position = 0\n"
                              "\n"
                              "[values]\n"
                              "infill_pattern = gyroid\n"
                              "infill_sparse_density = 15\n"
                              "material_print_temperature = 205\n"
                              "speed_print = 50\n"
                              "speed_travel = =speed_print * 3\n"
                              "speed_wall_0 = 25\n"
                              "support_angle = 60\n"
                              "top_bottom_thickness = 0.8\n"
                              "wall_line_count = 3\n"
                              "wall_thickness = 1.2\n"
                              "\n";

const char *CURA_EXTRUDER_1 = "[general]\n"
                              "version = 4\n"
                              "name = Fine Detail\n"
                              "definition = ultimaker_s5\n"
                              "\n"
                              "[metadata]\n"
                              "type = quality_changes\n"
                              "position = 1\n"
                              "\n"
                              "[values]\n"
                              "infill_sparse_density = 15\n"
                              "support_infill_rate = 10\n"
                              "\n";

const char *CURA_MATERIAL =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<fdmmaterial xmlns=\"http://www.ultimaker.com/material\" xmlns:cura=\"http://www.ultimaker.com/cura\" version=\"1.3\">\n"
    "  <metadata>\n"
    "    <name><brand>Generic</brand><material>PLA</material><color>Generic</color></name>\n"
    "    <color_code>#ffc924</color_code>\n"
    "  </metadata>\n"
    "  <properties><density>1.24</density><diameter>2.85</diameter></properties>\n"
    "  <settings>\n"
    "    <!-- every machine -->\n"
    "    <setting key=\"print temperature\">200</setting>\n"
    "    <setting key=\"heated bed temperature\">60</setting>\n"
    "    <setting key=\"print cooling\">100</setting>\n"
    "    <setting key=\"anti ooze retract position\">-4</setting>\n"
    "    <machine>\n"
    "      <machine_identifier manufacturer=\"Ultimaker B.V.\" product=\"Ultimaker S5\" />\n"
    "      <setting key=\"print cooling\">80</setting>\n"
    "      <hotend id=\"BB 0.4\"><setting key=\"hardware compatible\">no</setting></hotend>\n"
    "      <hotend id=\"AA 0.4\"><setting key=\"print temperature\">210</setting></hotend>\n"
    "      <hotend id=\"AA 0.8\"><setting key=\"print temperature\">220</setting></hotend>\n"
    "    </machine>\n"
    "    <machine>\n"
    "      <machine_identifier manufacturer=\"Ultimaker B.V.\" product=\"Ultimaker 3\" />\n"
    "      <setting key=\"retraction amount\">6.5</setting>\n"
    "    </machine>\n"
    "  </settings>\n"
    "</fdmmaterial>\n";

// As MakerBot Print 4.x exports a preset (printSettingsStore.onWritePreset).
const char *MAKERBOT_PRESET = R"({
    "version": "4.10.1",
    "name": "Draft Plus",
    "settings": {
        "layerHeight": 0.3,
        "modelShellProfiles>extent>numberOfShells": 3,
        "modelFillProfiles>sparse>density": 0.15,
        "roofSolidThickness": 0.9,
        "supportAngle": 65,
        "extruderProfiles>0>extrusionProfiles>outlines>feedrate": 40,
        "extruderProfiles>0>temperature": 215,
        "extruderProfiles>1>temperature": 215,
        "supportType": "none",
        "doSmartZipper": true
    }
})";

boost::filesystem::path temp_folder()
{
    const boost::filesystem::path folder = boost::filesystem::temp_directory_path() /
                                           boost::filesystem::unique_path("foreign-presets-%%%%-%%%%");
    boost::filesystem::create_directories(folder);
    return folder;
}

} // namespace

TEST_CASE("Foreign preset files are told by their extension", "[ForeignPresets]")
{
    CHECK(foreign_format_of("/a/Fine.curaprofile") == ForeignFormat::CuraProfile);
    CHECK(foreign_format_of("C:\\m\\generic_pla.xml.fdm_material") == ForeignFormat::CuraMaterial);
    CHECK(foreign_format_of("Draft.PRINTMODE") == ForeignFormat::MakerBotPrint);
    CHECK(foreign_format_of("preset.json") == ForeignFormat::None);
}

TEST_CASE("A Cura profile maps onto Orca's process settings", "[ForeignPresets]")
{
    ForeignPreset preset;
    std::string   error;
    REQUIRE(cura_profile_from_containers({CURA_GLOBAL, CURA_EXTRUDER_0, CURA_EXTRUDER_1}, preset, error));
    CHECK(preset.name == "Fine Detail");
    CHECK(preset.machine == "ultimaker_s5");
    CHECK(preset.kind == ForeignPreset::Kind::Process);

    // Taken: the same meaning, the value unchanged, with the setting it comes from.
    CHECK(value_of(preset, "layer_height") == "0.1");
    CHECK(preset.values.at("layer_height").from == "layer_height");
    CHECK(!preset.values.at("layer_height").converted);
    CHECK(value_of(preset, "enable_support") == "1");
    CHECK(value_of(preset, "sparse_infill_density") == "15%");
    CHECK(value_of(preset, "sparse_infill_pattern") == "gyroid");
    CHECK(value_of(preset, "wall_loops") == "3");
    CHECK(value_of(preset, "outer_wall_speed") == "25");
    // What Cura makes of top_bottom_thickness depends on the printer
    // (Method: top 1.5 times it): left out, the thicknesses stay unset.
    CHECK(value_of(preset, "top_shell_thickness") == "<none>");
    CHECK(value_of(preset, "bottom_shell_thickness") == "<none>");
    CHECK(left_out(preset, "top_bottom_thickness", LeftOut::Derived));

    // Converted: Cura's 60 degrees from the vertical are 30 from the horizontal.
    CHECK(value_of(preset, "support_threshold_angle") == "30");
    CHECK(preset.values.at("support_threshold_angle").converted);
    // A brim and no skirt
    CHECK(value_of(preset, "brim_type") == "outer_only");
    CHECK(value_of(preset, "skirt_loops") == "0");
    CHECK(preset.values.at("brim_type").converted);

    // Not worked out the way Cura would for some printer: speed_print and
    // wall_thickness set nothing.
    CHECK(left_out(preset, "speed_print", LeftOut::Derived));
    CHECK(left_out(preset, "wall_thickness", LeftOut::Derived));
    CHECK(value_of(preset, "sparse_infill_speed") == "<none>");
    CHECK(value_of(preset, "inner_wall_speed") == "<none>");
    CHECK(left_out(preset, "speed_travel", LeftOut::Formula));
    CHECK(value_of(preset, "travel_speed") == "<none>");
    CHECK(left_out(preset, "material_print_temperature", LeftOut::Material));
    // The second extruder's own setting is reported, the one it shares is not.
    CHECK(left_out(preset, "support_infill_rate", LeftOut::OtherExtruder));
    CHECK(!left_out(preset, "infill_sparse_density", LeftOut::OtherExtruder));
}

TEST_CASE("A Cura infill pattern without one counterpart is left out", "[ForeignPresets]")
{
    for (const char *pattern : {"lines", "cubicsubdiv"}) {
        const std::string container = std::string("[general]\nname = P\n[values]\ninfill_pattern = ") + pattern + "\n";
        ForeignPreset     preset;
        std::string       error;
        REQUIRE(cura_profile_from_containers({container}, preset, error));
        CHECK(value_of(preset, "sparse_infill_pattern") == "<none>");
        CHECK(left_out(preset, "infill_pattern", LeftOut::Ambiguous));
    }
}

TEST_CASE("A Cura profile is read from its zip archive and from plain text", "[ForeignPresets]")
{
    const boost::filesystem::path folder = temp_folder();

    const std::string zipped = (folder / "Fine Detail.curaprofile").string();
    REQUIRE(mz_zip_add_mem_to_archive_file_in_place(zipped.c_str(), "Fine+Detail_global", CURA_GLOBAL, std::strlen(CURA_GLOBAL),
                                                    nullptr, 0, MZ_DEFAULT_COMPRESSION));
    REQUIRE(mz_zip_add_mem_to_archive_file_in_place(zipped.c_str(), "Fine+Detail_extruder_0", CURA_EXTRUDER_0,
                                                    std::strlen(CURA_EXTRUDER_0), nullptr, 0, MZ_DEFAULT_COMPRESSION));
    ForeignPreset preset;
    std::string   error;
    REQUIRE(read_cura_profile(zipped, preset, error));
    CHECK(preset.name == "Fine Detail");
    CHECK(value_of(preset, "sparse_infill_pattern") == "gyroid");

    const std::string plain = (folder / "Old.curaprofile").string();
    {
        boost::nowide::ofstream out(plain);
        out << CURA_GLOBAL;
    }
    REQUIRE(read_cura_profile(plain, preset, error));
    CHECK(value_of(preset, "layer_height") == "0.1");

    const std::string junk = (folder / "Junk.curaprofile").string();
    {
        boost::nowide::ofstream out(junk);
        out << "not a profile";
    }
    CHECK(!read_cura_profile(junk, preset, error));

    // All entries together stay within what a profile can be.
    const std::string big = (folder / "Big.curaprofile").string();
    const std::string filler(size_t(5) << 20, ' ');
    REQUIRE(mz_zip_add_mem_to_archive_file_in_place(big.c_str(), "first", filler.data(), filler.size(), nullptr, 0,
                                                    MZ_DEFAULT_COMPRESSION));
    REQUIRE(mz_zip_add_mem_to_archive_file_in_place(big.c_str(), "second", filler.data(), filler.size(), nullptr, 0,
                                                    MZ_DEFAULT_COMPRESSION));
    CHECK(!read_cura_profile(big, preset, error));

    boost::filesystem::remove_all(folder);
}

TEST_CASE("A Cura material takes the block of the printer and of its nozzle", "[ForeignPresets]")
{
    ForeignPreset preset;
    std::string   error;
    REQUIRE(cura_material_from_xml(CURA_MATERIAL, "UltiMaker S5", 0.4, preset, error));
    CHECK(preset.kind == ForeignPreset::Kind::Filament);
    CHECK(preset.name == "Generic PLA");
    CHECK(preset.material == "PLA");
    CHECK(preset.for_printer);
    CHECK(preset.machine == "UltiMaker S5 / AA 0.4");
    CHECK(preset.diameter == 2.85);
    CHECK(value_of(preset, "default_filament_colour") == "#FFC924");
    CHECK(value_of(preset, "filament_vendor") == "Generic");
    // The AA 0.4 hotend beats the machine, the machine beats the file;
    // the BB 0.4 core is not compatible and is passed over.
    CHECK(value_of(preset, "nozzle_temperature") == "210");
    CHECK(value_of(preset, "fan_min_speed") == "80");
    // Copies a printer definition changes stay out, named by both settings.
    CHECK(value_of(preset, "nozzle_temperature_initial_layer") == "<none>");
    CHECK(left_out(preset, "print temperature -> nozzle_temperature_initial_layer", LeftOut::Derived));
    CHECK(value_of(preset, "fan_max_speed") == "<none>");
    CHECK(left_out(preset, "print cooling -> fan_max_speed", LeftOut::Derived));
    REQUIRE(preset.bed_temperature);
    CHECK(*preset.bed_temperature == 60.);
    CHECK(left_out(preset, "anti ooze retract position", LeftOut::NoCounterpart));
    // The UM3 block does not apply here and is not reported.
    CHECK(value_of(preset, "filament_retraction_length") == "<none>");
    CHECK(!left_out(preset, "retraction amount", LeftOut::NoCounterpart));

    REQUIRE(cura_material_from_xml(CURA_MATERIAL, "MakerBot Method X", 0.4, preset, error));
    CHECK(!preset.for_printer);
    CHECK(value_of(preset, "nozzle_temperature") == "200");
    CHECK(value_of(preset, "fan_min_speed") == "100");

    // Cura names the former MakerBot printers after UltiMaker.
    std::string sketch = CURA_MATERIAL;
    sketch.replace(sketch.find("Ultimaker 3"), std::strlen("Ultimaker 3"), "UltiMaker Sketch");
    REQUIRE(cura_material_from_xml(sketch, "MakerBot Sketch", 0.4, preset, error));
    CHECK(preset.for_printer);
    CHECK(value_of(preset, "filament_retraction_length") == "6.5");

    CHECK(!cura_material_from_xml("<material/>", "", 0.4, preset, error));
}

TEST_CASE("A MakerBot Print preset maps onto Orca's process settings", "[ForeignPresets]")
{
    ForeignPreset preset;
    std::string   error;
    REQUIRE(makerbot_print_preset_from_json(MAKERBOT_PRESET, preset, error));
    CHECK(preset.name == "Draft Plus");
    CHECK(value_of(preset, "layer_height") == "0.3");
    CHECK(value_of(preset, "wall_loops") == "3");
    CHECK(value_of(preset, "sparse_infill_density") == "15%");
    CHECK(value_of(preset, "top_shell_thickness") == "0.9");
    CHECK(value_of(preset, "outer_wall_speed") == "40");
    CHECK(value_of(preset, "enable_support") == "0");
    CHECK(preset.values.at("enable_support").converted);
    CHECK(preset.values.at("sparse_infill_density").converted);
    // Measured from the horizontal, as Orca's threshold.
    CHECK(value_of(preset, "support_threshold_angle") == "65");
    CHECK(!preset.values.at("support_threshold_angle").converted);
    CHECK(left_out(preset, "extruderProfiles>0>temperature", LeftOut::Material));
    CHECK(left_out(preset, "extruderProfiles>1>temperature", LeftOut::OtherExtruder));
    CHECK(left_out(preset, "doSmartZipper", LeftOut::NoCounterpart));

    // No guessing: a support type of unknown meaning and a density that is
    // no fraction stay out; a truth value switches support.
    REQUIRE(makerbot_print_preset_from_json(R"({"name": "Draft/Fast: 0.3*", "settings": {
        "supportType": "modelBreakaway", "modelFillProfiles>sparse>density": 15}})",
                                            preset, error));
    CHECK(preset.name == "Draft_Fast_ 0.3_");
    CHECK(value_of(preset, "enable_support") == "<none>");
    CHECK(left_out(preset, "supportType", LeftOut::Ambiguous));
    CHECK(left_out(preset, "modelFillProfiles>sparse>density", LeftOut::BadValue));
    REQUIRE(makerbot_print_preset_from_json(R"({"name": "On", "settings": {"supportType": true}})", preset, error));
    CHECK(value_of(preset, "enable_support") == "1");

    CHECK(!makerbot_print_preset_from_json("{\"name\": \"x\"}", preset, error));
    CHECK(!makerbot_print_preset_from_json("not json", preset, error));
}

TEST_CASE("A foreign preset becomes a document Import Configs reads", "[ForeignPresets]")
{
    const DynamicPrintConfig base = DynamicPrintConfig::full_print_config();

    ForeignPreset preset;
    std::string   error;
    REQUIRE(makerbot_print_preset_from_json(MAKERBOT_PRESET, preset, error));
    preset.take("sparse_infill_pattern", "no such pattern", "modelFillProfiles>sparse>pattern");
    preset.take("no_such_orca_key", "1", "someSetting");

    const nlohmann::json doc = nlohmann::json::parse(
        foreign_preset_json(preset, base, "Draft Plus (MakerBot Print) @Printer", "Base process", "Printer", ""));
    CHECK(doc["name"] == "Draft Plus (MakerBot Print) @Printer");
    CHECK(doc["inherits"] == "Base process");
    CHECK(doc["print_settings_id"] == "Draft Plus (MakerBot Print) @Printer");
    CHECK(doc["compatible_printers"] == nlohmann::json::array({"Printer"}));
    CHECK(doc["layer_height"] == "0.3");
    CHECK(doc["sparse_infill_density"] == "15%");
    // A vector keeps the base's length.
    const auto *speeds = base.option<ConfigOptionFloatsNullable>("outer_wall_speed");
    REQUIRE(speeds != nullptr);
    REQUIRE(doc["outer_wall_speed"].is_array());
    CHECK(doc["outer_wall_speed"].size() == std::max<size_t>(1, speeds->values.size()));
    CHECK(doc["outer_wall_speed"][0] == "40");
    // A thickness sets no layer count; Orca adds layers up to it itself.
    CHECK(doc["top_shell_thickness"] == "0.9");
    CHECK(!doc.contains("top_shell_layers"));
    CHECK(!doc.contains("sparse_infill_pattern"));
    CHECK(left_out(preset, "modelFillProfiles>sparse>pattern", LeftOut::BadValue));
    CHECK(!doc.contains("no_such_orca_key"));
    CHECK(left_out(preset, "someSetting", LeftOut::NoCounterpart));

    ForeignPreset material;
    REQUIRE(cura_material_from_xml(CURA_MATERIAL, "", 0.4, material, error));
    const nlohmann::json filament = nlohmann::json::parse(
        foreign_preset_json(material, base, "Generic PLA (Cura)", "Generic PLA @System", "", "printer_filament_diameter == 2.85"));
    CHECK(filament["filament_settings_id"] == nlohmann::json::array({"Generic PLA (Cura)"}));
    CHECK(filament["compatible_printers"].empty());
    CHECK(filament["compatible_printers_condition"] == "printer_filament_diameter == 2.85");
    CHECK(filament["nozzle_temperature"][0] == "200");
    // The heated bed temperature lands in the plate temperatures.
    size_t plates = 0;
    for (auto it = filament.begin(); it != filament.end(); ++it)
        if (it.key().size() > 11 && it.key().find("_plate_temp") != std::string::npos) {
            ++plates;
            CHECK(it.value()[0] == "60");
            CHECK(material.values.at(it.key()).converted);
        }
    CHECK(plates > 0);
}
