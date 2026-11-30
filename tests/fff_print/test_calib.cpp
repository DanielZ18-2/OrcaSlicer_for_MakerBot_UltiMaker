#include <catch2/catch_all.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <sstream>
#include <string>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "libslic3r/Config.hpp"
#include "libslic3r/Flow.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/calib.hpp"
#include "libslic3r/libslic3r.h"
#include "test_helpers.hpp"

using namespace Slic3r;

namespace {

struct Move
{
    double feedrate; // mm/min
    double e_per_mm;
};

// Extruding moves under a ";TYPE:<type>" tag: only the first one after each tag, or all of them. The PA line test prints
// no object, so its fast segments are the first move after each ";TYPE:Outer wall" and the box under its numbers is
// all of ";TYPE:Bottom surface".
std::vector<Move> extrusions_of_type(const std::string &gcode, const std::string &type, bool first_only)
{
    const std::string  tag = ";TYPE:" + type;
    std::vector<Move>  out;
    std::istringstream lines(gcode);
    std::string        line;
    bool               relative = false;
    bool               armed    = false;
    double             x = 0., y = 0., e = 0., f = 0.;
    while (std::getline(lines, line)) {
        if (line.rfind(";TYPE:", 0) == 0) {
            armed = line == tag;
            continue;
        }
        if (line.rfind("M83", 0) == 0)
            relative = true;
        else if (line.rfind("M82", 0) == 0)
            relative = false;
        const bool is_move = line.rfind("G1 ", 0) == 0 || line.rfind("G0 ", 0) == 0;
        if (!is_move && line.rfind("G92 ", 0) != 0)
            continue;

        std::istringstream words(line.substr(0, line.find(';')));
        std::string        word;
        words >> word; // the command
        double nx = x, ny = y, ev = 0.;
        bool   has_e = false;
        while (words >> word) {
            const double v = std::stod(word.substr(1));
            switch (word[0]) {
            case 'X': nx = v; break;
            case 'Y': ny = v; break;
            case 'E': ev = v; has_e = true; break;
            case 'F': f = v; break;
            default: break;
            }
        }
        if (!is_move) { // G92
            if (has_e)
                e = ev;
            continue;
        }
        const double length = std::hypot(nx - x, ny - y);
        if (has_e && armed && length > 0.) {
            out.push_back({f, (relative ? ev : ev - e) / length});
            armed = !first_only;
        }
        if (has_e)
            e = relative ? e + ev : ev;
        x = nx;
        y = ny;
    }
    return out;
}

} // namespace

TEST_CASE("The PA line test prints with the speed and extrusion of the filament assigned to it", "[Calib]")
{
    // Filament 1: 1.75 mm, flow ratio 1, up to 21 mm3/s. Filament 2: 2.85 mm, flow ratio 0.9, up to 4 mm3/s, so its
    // volumetric limit caps the fast lines well below filament 1's.
    const int  filament      = GENERATE(1, 2);
    const bool print_numbers = GENERATE(false, true);
    CAPTURE(filament, print_numbers);
    DynamicPrintConfig config = Test::multifilament_config(2, {
        {"filament_self_index", "1,2"},
        {"filament_extruder_variant", "Direct Drive Standard;Direct Drive Standard"},
        {"filament_diameter", "1.75,2.85"},
        {"filament_flow_ratio", "1,0.9"},
        {"filament_max_volumetric_speed", "21,4"},
        {"print_flow_ratio", "1"},
        {"outer_wall_speed", "200"},
        {"initial_layer_print_height", "0.2"},
        {"enable_prime_tower", 0},
        {"skirt_loops", 0},
        {"brim_type", "no_brim"},
    });
    Print print;
    Model model;
    const std::vector<std::vector<ConfigBase::SetDeserializeItem>> overrides{{{"extruder", std::to_string(filament)}}};
    Test::init_print({Test::cube(20)}, print, model, config, &overrides);
    Calib_Params params;
    params.mode          = CalibMode::Calib_PA_Line;
    params.start         = 0.;
    params.end           = 0.02;
    params.step          = 0.002;
    params.print_numbers = print_numbers;
    print.set_calib_params(params);
    const std::string       gcode    = Test::gcode(print);
    const std::vector<Move> segments = extrusions_of_type(gcode, "Outer wall", true);
    REQUIRE_FALSE(segments.empty());
    // The box under the numbers is drawn with the same line width and height as the PA lines.
    const std::vector<Move> box = extrusions_of_type(gcode, "Bottom surface", false);
    CHECK(box.empty() != print_numbers);

    // The test prints 1.5 nozzle-wide lines on the 0.2 mm first layer (CalibPressureAdvanceLine).
    const size_t idx          = size_t(filament - 1);
    const double mm3_per_mm   = Flow(0.4 * 1.5, 0.2, 0.4).mm3_per_mm();
    const double max_vol      = config.option<ConfigOptionFloats>("filament_max_volumetric_speed")->get_at(idx);
    const double diameter     = config.option<ConfigOptionFloats>("filament_diameter")->get_at(idx);
    const double flow_ratio   = config.option<ConfigOptionFloatsNullable>("filament_flow_ratio")->get_at(idx);
    // Fast lines run at the outer wall speed (at least 100 mm/s), capped by the filament's volumetric speed.
    const double fast_speed   = std::floor(std::min(std::max(100., 200.), max_vol / mm3_per_mm));
    const double e_per_mm     = mm3_per_mm * flow_ratio / (PI * diameter * diameter / 4.);
    for (const Move &move : segments) {
        CHECK_THAT(move.feedrate, Catch::Matchers::WithinAbs(fast_speed * 60., 1.));
        CHECK_THAT(move.e_per_mm, Catch::Matchers::WithinRel(e_per_mm, 0.005));
    }
    for (const Move &move : box)
        CHECK_THAT(move.e_per_mm, Catch::Matchers::WithinRel(e_per_mm, 0.005));
}

namespace {

// The filament each layer extrudes, in mm3, in the order of the layers.
std::vector<double> extruded_volume_per_layer(const std::string &gcode, double filament_diameter)
{
    const double        area = PI * filament_diameter * filament_diameter / 4.;
    std::vector<double> layers;
    std::istringstream  lines(gcode);
    std::string         line;
    bool                relative = false;
    double              e        = 0.;
    while (std::getline(lines, line)) {
        if (line.rfind(";LAYER_CHANGE", 0) == 0) {
            layers.push_back(0.);
            continue;
        }
        if (line.rfind("M83", 0) == 0)
            relative = true;
        else if (line.rfind("M82", 0) == 0)
            relative = false;
        const bool g92 = line.rfind("G92 ", 0) == 0;
        if (line.rfind("G1 ", 0) != 0 && !g92)
            continue;
        std::istringstream words(line.substr(0, line.find(';')));
        std::string        word;
        words >> word; // the command
        bool   has_xy = false, has_e = false;
        double ev     = 0.;
        while (words >> word) {
            if (word.size() < 2)
                continue;
            if (word[0] == 'X' || word[0] == 'Y')
                has_xy = true;
            else if (word[0] == 'E') {
                ev    = std::stod(word.substr(1));
                has_e = true;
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
        if (has_xy && de > 0. && !layers.empty())
            layers.back() += de * area;
    }
    return layers;
}

} // namespace

// A tile of the Z offset test is 0.6 mm high: three layers at 0.2 mm, five at
// 0.12 mm. A layer is solid where the top or bottom shell thickness reaches
// it; where the two together stay thinner than the tile, the layers between
// the shells are sparse infill. Every layer of a patch has to be full
// whatever the shells of the profile, so the test turns them off. A full
// layer extrudes about the volume of the tile at its height, a layer with its
// wall alone a tenth of it.
TEST_CASE("Every layer of a Z offset patch is solid", "[Calib]")
{
    const double layer_height = GENERATE(0.2, 0.12);
    const bool   patch        = GENERATE(true, false);
    CAPTURE(layer_height, patch);
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        {"layer_height", layer_height},
        {"initial_layer_print_height", layer_height},
        {"top_shell_thickness", 0},
        {"bottom_shell_thickness", 0},
        {"skirt_loops", 0},
        {"brim_type", "no_brim"},
        {"enable_prime_tower", 0},
    });
    if (patch)
        config.apply(z_offset_patch_config());
    else
        // The settings of the patches before: one wall, one bottom and one top
        // layer, no sparse infill.
        config.set_deserialize_strict({
            {"wall_loops", 1},
            {"bottom_shell_layers", 1},
            {"top_shell_layers", 1},
            {"sparse_infill_density", "0%"},
        });
    Print print;
    Model model;
    Test::init_print({make_cube(20., 20., z_offset_tile_height)}, print, model, config);
    const double              diameter = config.option<ConfigOptionFloats>("filament_diameter")->get_at(0);
    const std::vector<double> layers   = extruded_volume_per_layer(Test::gcode(print), diameter);
    REQUIRE(layers.size() == size_t(std::lround(z_offset_tile_height / layer_height)));
    const double full = 20. * 20. * layer_height;
    if (patch) {
        for (size_t i = 0; i < layers.size(); ++i) {
            CAPTURE(i, layers[i]);
            CHECK(layers[i] >= 0.8 * full);
        }
    } else {
        // Without the settings of the patch a layer between the shells stays
        // hollow: this check fails if the test no longer sees the difference.
        CAPTURE(layers);
        CHECK(*std::min_element(layers.begin(), layers.end()) < 0.8 * full);
    }
}
