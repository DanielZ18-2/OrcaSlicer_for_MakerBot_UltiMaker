#include <catch2/catch_all.hpp>

#include <algorithm>
#include "libslic3r/CustomGCode.hpp"
#include <cstdio>
#include <sstream>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include "libslic3r/calib.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/Polygon.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/Geometry/ConvexHull.hpp"

using namespace Slic3r;

namespace {

// The width-resolution getters are protected; expose them so the resolution can be asserted directly.
struct PaPatternProbe : public CalibPressureAdvancePattern
{
    using CalibPressureAdvancePattern::CalibPressureAdvancePattern;
    using CalibPressureAdvancePattern::line_width;
    using CalibPressureAdvancePattern::line_width_first_layer;
};

} // namespace

TEST_CASE("Zero calibration line width resolves to a positive default", "[Calib][Regression]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        {"line_width", "0"},
        {"initial_layer_line_width", "0"},
    });

    Model model;
    model.add_object("cube", "", make_cube(20, 20, 20))->add_instance();

    Calib_Params params;
    params.mode = CalibMode::Calib_PA_Pattern;

    PaPatternProbe pattern(params, config, /* is_bbl_machine */ true, *model.objects.front(), Vec3d(0, 0, 0));

    REQUIRE(pattern.line_width() > 0.);
    REQUIRE(pattern.line_width_first_layer() > 0.);
}

namespace {

struct EndState { double final_e; double max_e; };

EndState simulate_absolute_e(const std::string &gcode)
{
    double final_e = 0.;
    double max_e   = 0.;

    std::istringstream lines(gcode);
    std::string        line;
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::string        op;
        if (!(words >> op))
            continue;
        if (op != "G1" && op != "G0" && op != "G92")
            continue;

        std::string word;
        while (words >> word) {
            if (word.size() >= 2 && word[0] == 'E') {
                final_e = std::stod(word.substr(1));
                max_e   = std::max(max_e, final_e);
                break;
            }
        }
    }

    return {final_e, max_e};
}

} // namespace

TEST_CASE("PA pattern resets the extruder after the final layer in absolute E mode", "[Calib][Regression]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        {"use_relative_e_distances", "0"},
        {"line_width", "0.45"},
        {"initial_layer_line_width", "0.45"},
    });

    Model model;
    model.add_object("cube", "", make_cube(20, 20, 20))->add_instance();

    Calib_Params params;
    params.mode  = CalibMode::Calib_PA_Pattern;
    params.start = 0.;
    params.end   = 0.08;
    params.step  = 0.002;

    CalibPressureAdvancePattern pattern(params, config, /* is_bbl_machine */ false, *model.objects.front(), Vec3d(0, 0, 0));
    const CustomGCode::Info     info = pattern.generate_custom_gcodes(config, /* is_bbl_machine */ false, *model.objects.front(),
                                                                      Vec3d(0, 0, 0));

    std::string gcode;
    for (const CustomGCode::Item &item : info.gcodes)
        gcode += item.extra;

    const EndState state = simulate_absolute_e(gcode);

    REQUIRE(state.max_e > 1.);
    REQUIRE_THAT(state.final_e, Catch::Matchers::WithinAbs(0., 1e-9));
}

namespace {

// The Z offset test with its default range for a 0.20 mm first layer and the
// leveling check, on the printable area of a Replicator Z18 (300 x 305 mm).
// Plater reads the clearance from the process profile; the MakerBot profiles
// leave it at 0.
ZOffsetPlan z18_z_offset_plan()
{
    Calib_Params params;
    params.mode             = CalibMode::Calib_Z_offset;
    params.start            = 0.14;
    params.end              = 0.26;
    params.step             = 0.02;
    params.z_offset_corners = true;
    return z_offset_plan(Vec2d(0., 0.), Vec2d(300., 305.), 0., params);
}

// The box of a patch on the bed: its tile and its flag.
BoundingBoxf z_offset_footprint(const ZOffsetPlan &plan, const ZOffsetPatch &patch)
{
    const BoundingBoxf3 flag = patch.flag.bounding_box();
    BoundingBoxf        box;
    box.merge(Vec2d(patch.pos + Vec2d(std::min(0., flag.min.x()), std::min(0., flag.min.y()))));
    box.merge(Vec2d(patch.pos + Vec2d(std::max(plan.tile, flag.max.x()), std::max(plan.tile, flag.max.y()))));
    return box;
}

// The box of the orientation mark on the bed.
BoundingBoxf z_offset_mark_box(const ZOffsetPlan &plan)
{
    const BoundingBoxf3 mark = plan.mark.bounding_box();
    return BoundingBoxf(plan.mark_pos + Vec2d(mark.min.x(), mark.min.y()), plan.mark_pos + Vec2d(mark.max.x(), mark.max.y()));
}

// The patch of the plan with this name.
const ZOffsetPatch &z_offset_patch(const ZOffsetPlan &plan, const std::string &name)
{
    const auto it = std::find_if(plan.patches.begin(), plan.patches.end(), [&name](const ZOffsetPatch &p) { return p.name == name; });
    REQUIRE(it != plan.patches.end());
    return *it;
}

Polygon scaled_rectangle(const Vec2d &min, const Vec2d &max)
{
    return Polygon({Point::new_scale(min.x(), min.y()), Point::new_scale(max.x(), min.y()),
                    Point::new_scale(max.x(), max.y()), Point::new_scale(min.x(), max.y())});
}

// Every straight travel from a flag, its box from min to max, to the target
// lies in this hull.
Polygon travel_hull(const Vec2d &flag_min, const Vec2d &flag_max, const Vec2d &target)
{
    return Geometry::convex_hull(Points{Point::new_scale(flag_min.x(), flag_min.y()), Point::new_scale(flag_max.x(), flag_min.y()),
                                        Point::new_scale(flag_max.x(), flag_max.y()), Point::new_scale(flag_min.x(), flag_max.y()),
                                        Point::new_scale(target.x(), target.y())});
}

} // namespace

TEST_CASE("The Z offset test prints the row first and then the front and back corners each from its lowest patch", "[Calib]")
{
    const ZOffsetPlan plan = z18_z_offset_plan();
    REQUIRE(plan.n == 7);
    REQUIRE(plan.corners);

    std::vector<std::string> order;
    for (int k = 7; k >= 1; --k)
        order.push_back("z_offset_tile_" + std::to_string(k));
    for (const char *corner : {"front_left", "front_right", "back_right", "back_left"})
        for (int i = 1; i <= 3; ++i)
            order.push_back(std::string(z_offset_corner_prefix) + corner + "_" + std::to_string(i));
    REQUIRE(plan.patches.size() == order.size());
    for (size_t i = 0; i < order.size(); ++i) {
        CAPTURE(i);
        CHECK(plan.patches[i].name == order[i]);
    }

    // The row runs from its highest patch to its lowest, each corner from its
    // lowest patch to its highest.
    for (size_t i = 1; i < plan.patches.size(); ++i) {
        const bool starts_corner = i >= 7 && (i - 7) % 3 == 0;
        if (starts_corner)
            continue;
        CAPTURE(plan.patches[i].name);
        if (i < 7)
            CHECK(plan.patches[i].height < plan.patches[i - 1].height);
        else
            CHECK(plan.patches[i].height > plan.patches[i - 1].height);
    }
    // Along the front the groups run from left to right, along the back from right to left.
    for (size_t g = 0; g < 4; ++g) {
        const ZOffsetPatch &first = plan.patches[7 + 3 * g];
        const ZOffsetPatch &last  = plan.patches[9 + 3 * g];
        CAPTURE(first.name);
        if (g < 2)
            CHECK(last.pos.x() > first.pos.x());
        else
            CHECK(last.pos.x() < first.pos.x());
    }
}

// On a Z18 the nozzle tore printed patches off on its way to the next one.
// Between two objects of a sequential print it travels from the last layer of
// the object it leaves, the flag of a patch, to the middle of the next object,
// at last to the orientation mark. No such travel may pass a patch printed
// before it, 2 mm around the patch included. That holds on the Z18 bed. On a
// narrower one a travel crosses the end of the row;
// tests/fff_print/test_makerbot_export.cpp checks the lift there.
TEST_CASE("On a Z18 no travel of the Z offset test crosses a patch printed before it", "[Calib]")
{
    // The check itself: a travel that passes beside a patch misses it, even
    // where its hull reaches past the patch on both sides in x, and one that
    // runs through the patch hits it. Geometry::convex_polygons_intersect()
    // takes the first pair for crossing, intersection() does not.
    const Polygon patch = scaled_rectangle(Vec2d(40., 0.), Vec2d(60., 20.));
    CHECK(intersection(travel_hull(Vec2d(0., 30.), Vec2d(10., 40.), Vec2d(100., 45.)), patch).empty());
    CHECK_FALSE(intersection(travel_hull(Vec2d(0., 5.), Vec2d(10., 15.), Vec2d(100., 10.)), patch).empty());

    const ZOffsetPlan plan = z18_z_offset_plan();
    REQUIRE(plan.patches.size() == 19);
    REQUIRE_FALSE(plan.mark.empty());

    // The objects in print order: the box of the last layer a travel starts
    // from and the box the object covers.
    struct Printed
    {
        std::string  name;
        BoundingBoxf last_layer, footprint;
    };
    std::vector<Printed> objects;
    for (const ZOffsetPatch &patch : plan.patches) {
        const BoundingBoxf3 flag = patch.flag.bounding_box();
        objects.push_back({patch.name,
                           BoundingBoxf(patch.pos + Vec2d(flag.min.x(), flag.min.y()), patch.pos + Vec2d(flag.max.x(), flag.max.y())),
                           z_offset_footprint(plan, patch)});
    }
    objects.push_back({z_offset_mark_name, z_offset_mark_box(plan), z_offset_mark_box(plan)});
    for (size_t i = 0; i + 1 < objects.size(); ++i) {
        const Polygon reach = travel_hull(objects[i].last_layer.min, objects[i].last_layer.max, objects[i + 1].footprint.center());
        for (size_t j = 0; j < i; ++j) {
            const BoundingBoxf &printed = objects[j].footprint;
            CAPTURE(objects[i].name, objects[i + 1].name, objects[j].name);
            CHECK(intersection(reach, scaled_rectangle(printed.min - Vec2d(2., 2.), printed.max + Vec2d(2., 2.))).empty());
        }
    }
}

// The orientation mark lies next to tile 1, the free gap of the row away from
// every patch: left of it in the band of the tiles or, with less room there
// than half a tile and without the corner groups, a tile wide and deep in
// front of it, behind the 25 mm kept clear of the prime line. Its tip is at
// the front in the middle. It is as high as a tile and so below every flag.
// It prints last, and the travel to it from the flag of the last patch
// passes over no patch.
TEST_CASE("The orientation mark of the Z offset test lies next to tile 1 and its travel crosses no patch", "[Calib]")
{
    const auto [printer, width, depth, clearance, place] = GENERATE(table<std::string, double, double, double, std::string>({
        {"Replicator Z18", 300., 305., 0., "left"},
        {"Method XL", 305., 305., 0., "left"},
        {"Replicator+", 300., 200., 0., "left"},
        {"Replicator 2", 285., 153., 0., "left"},
        {"Replicator 5th Gen", 252., 199., 0., "left"},
        {"Replicator 2X", 246., 152., 0., "left"},
        {"Replicator Original", 225., 145., 0., "left"},
        {"Sketch Sprint", 221.5, 221.5, 0., "left"},
        {"Sketch Large", 220., 200., 0., "left"},
        {"Method, Method X, Method X CF", 152., 190., 0., "left"},
        {"Sketch", 150., 150., 0., "left"},
        {"Thing-O-Matic", 106., 120., 0., "front"},
        {"Replicator Mini+", 101., 126., 0., "front"},
        {"Replicator Mini", 100., 100., 0., "front"},
        {"Cupcake", 100., 100., 0., "front"},
        {"WonderMaker ZR Ultra", 300., 270., 0., "left"},
        // A clearance of 40 mm between the tiles leaves five tiles, no room
        // left of tile 1 and none for the corner groups.
        {"a clearance of 40 mm", 300., 270., 40., "front"},
        {"a bed too shallow for the mark", 100., 60., 0., "none"},
    }));
    DYNAMIC_SECTION(printer) {
        Calib_Params params;
        params.mode             = CalibMode::Calib_Z_offset;
        params.start            = 0.14;
        params.end              = 0.26;
        params.step             = 0.02;
        params.z_offset_corners = true;
        const ZOffsetPlan plan = z_offset_plan(Vec2d(0., 0.), Vec2d(width, depth), clearance, params);
        REQUIRE(plan.n > 0);
        REQUIRE(plan.mark.empty() == (place == "none"));
        if (!plan.mark.empty()) {
            const ZOffsetPatch &tile_1   = z_offset_patch(plan, "z_offset_tile_1");
            const ZOffsetPatch &tile_2   = z_offset_patch(plan, "z_offset_tile_2");
            const double        free_gap = tile_2.pos.x() - tile_1.pos.x() - plan.tile;
            const BoundingBoxf  box      = z_offset_mark_box(plan);
            const BoundingBoxf3 mesh     = plan.mark.bounding_box();

            if (place == "left") {
                // In the band of the tiles, inside the margin of the row.
                CHECK_THAT(box.max.x(), Catch::Matchers::WithinAbs(tile_1.pos.x() - free_gap, 1e-4));
                CHECK(box.min.x() >= 5. - 1e-4);
                CHECK(box.size().x() >= 0.5 * plan.tile - 1e-4);
                CHECK(box.size().x() <= plan.tile + 1e-4);
                CHECK_THAT(box.min.y(), Catch::Matchers::WithinAbs(tile_1.pos.y(), 1e-4));
                CHECK_THAT(box.max.y(), Catch::Matchers::WithinAbs(tile_1.pos.y() + plan.tile, 1e-4));
            } else {
                // A tile wide and deep, in front of the flags of the row.
                CHECK_FALSE(plan.corners);
                double row_front = tile_1.pos.y();
                for (const ZOffsetPatch &patch : plan.patches)
                    row_front = std::min(row_front, z_offset_footprint(plan, patch).min.y());
                CHECK_THAT(box.min.x(), Catch::Matchers::WithinAbs(tile_1.pos.x(), 1e-4));
                CHECK_THAT(box.max.x(), Catch::Matchers::WithinAbs(tile_1.pos.x() + plan.tile, 1e-4));
                CHECK_THAT(box.max.y(), Catch::Matchers::WithinAbs(row_front - free_gap, 1e-4));
                CHECK(box.min.y() >= 25. - 1e-4);
            }

            // The tip at the front in the middle, the back as wide as the box.
            int front = 0, back = 0;
            for (const Vec3f &v : plan.mark.its.vertices) {
                if (v.y() < mesh.min.y() + 1e-4) {
                    ++front;
                    CHECK_THAT(v.x(), Catch::Matchers::WithinAbs(0.5 * (mesh.min.x() + mesh.max.x()), 1e-4));
                } else if (v.y() > mesh.max.y() - 1e-4)
                    ++back;
            }
            CHECK(front == 2);
            CHECK(back == 4);

            // A closed solid as high as a tile, below every flag, with the
            // free gap of the row to every patch.
            CHECK(its_num_open_edges(plan.mark.its) == 0);
            CHECK_THAT(its_volume(plan.mark.its),
                       Catch::Matchers::WithinRel(0.5 * box.size().x() * box.size().y() * plan.tile_h, 1e-4));
            CHECK_THAT(mesh.max.z() - mesh.min.z(), Catch::Matchers::WithinAbs(plan.tile_h, 1e-4));
            for (const ZOffsetPatch &patch : plan.patches) {
                CAPTURE(patch.name);
                CHECK(mesh.max.z() < patch.flag.bounding_box().max.z());
                const BoundingBoxf other = z_offset_footprint(plan, patch);
                CHECK(std::max({other.min.x() - box.max.x(), box.min.x() - other.max.x(), other.min.y() - box.max.y(),
                                box.min.y() - other.max.y()}) >= free_gap - 1e-4);
            }

            // The travel to the mark passes over no patch printed before the last one.
            const ZOffsetPatch &last  = plan.patches.back();
            const BoundingBoxf3 flag  = last.flag.bounding_box();
            const Polygon       reach = travel_hull(last.pos + Vec2d(flag.min.x(), flag.min.y()),
                                                    last.pos + Vec2d(flag.max.x(), flag.max.y()), box.center());
            for (size_t j = 0; j + 1 < plan.patches.size(); ++j) {
                const BoundingBoxf printed = z_offset_footprint(plan, plan.patches[j]);
                CAPTURE(plan.patches[j].name);
                CHECK(intersection(reach, scaled_rectangle(printed.min, printed.max)).empty());
            }
        }
    }
}

// The orientation mark prints its first layer at the height of tile 1, the
// lowest patch of the test: closest to the bed, it sticks best and stays to be
// found by touch. At the height of the highest tile it tore off on a
// Replicator Z18. No patch of the plan, the corner patches included, lies
// lower.
TEST_CASE("The orientation mark of the Z offset test prints at the height of the lowest patch", "[Calib]")
{
    const auto [start, end, step] = GENERATE(table<double, double, double>({
        {0.14, 0.26, 0.02}, // the default range for a 0.20 mm first layer
        {0.12, 0.24, 0.04}, // a range typed in
        {0.07, 0.13, 0.01}, // the default range for a 0.10 mm first layer
    }));
    CAPTURE(start, end, step);
    Calib_Params params;
    params.mode             = CalibMode::Calib_Z_offset;
    params.start            = start;
    params.end              = end;
    params.step             = step;
    params.z_offset_corners = true;
    const ZOffsetPlan plan  = z_offset_plan(Vec2d(0., 0.), Vec2d(300., 305.), 0., params);
    REQUIRE(plan.n > 0);
    REQUIRE_FALSE(plan.mark.empty());
    const double mark = z_offset_mark_height(plan.run);
    CHECK_THAT(mark, Catch::Matchers::WithinAbs(plan.run.start, 1e-9));
    CHECK_THAT(mark, Catch::Matchers::WithinAbs(z_offset_patch(plan, "z_offset_tile_1").height, 1e-9));
    for (const ZOffsetPatch& patch : plan.patches) {
        CAPTURE(patch.name);
        CHECK(mark <= patch.height + 1e-9);
    }
}

// The Z offset dialog explains the patches below the bed where a negative
// z_offset puts the start of its default range below Z 0: on a Replicator Z18
// (z_offset -0.2) for any first layer below 0.26 mm. Not for a profile
// without an offset, nor for the test the MakerBot scripts lift to Z 0.
TEST_CASE("The Z offset dialog explains patches below the bed only where the range reaches below it", "[Calib]")
{
    const auto [h1, z_offset, below] = GENERATE(table<double, double, bool>({
        {0.20, -0.2, true},         // a Replicator Z18: patches 1 to 3 at -0.06 to -0.02
        {0.24, -0.2, true},         // start 0.18: patch 1 at -0.02
        {0.28, -0.2, false},        // start 0.22: every patch above the bed
        {0.20, -0.14, false},       // the D1 run of the MakerBot scripts: lifted by 0.06, patch 1 at Z 0
        {0.21, -0.2 + 0.05, false}, // a lift added up: 2.8e-17 below 0, written as Z0
        {0.20, 0., false},          // a printer without an offset
        {0.20, 0.1, false},         // an offset that raises the print
    }));
    CAPTURE(h1, z_offset);
    const ZOffsetRange range = z_offset_default_range(h1);
    CHECK(z_offset_patches_below_bed(range.start, z_offset) == below);
}

// A Replicator 2X carries its second nozzle 35 mm left of the first, a
// Replicator Dual and a dual Thing-O-Matic 33 mm, at the same height. While a
// patch prints its low layers, that nozzle may hang over nothing printed
// before, 3 mm around it included, nor while the orientation mark prints last.
// The row and every corner group run from right to left, away from it.
TEST_CASE("The idle second nozzle of a dual MakerBot hangs over no printed patch of the Z offset test", "[Calib]")
{
    const auto [printer, width, depth, idle, corners] = GENERATE(table<std::string, double, double, double, bool>({
        {"Replicator 2X", 246., 152., 35., true},
        {"Replicator Original Dual", 225., 145., 33., true},
        {"Thing-O-Matic dual", 106., 120., 33., false},
    }));
    DYNAMIC_SECTION(printer) {
        Calib_Params params;
        params.mode             = CalibMode::Calib_Z_offset;
        params.start            = 0.14;
        params.end              = 0.26;
        params.step             = 0.02;
        params.z_offset_corners = true;
        const ZOffsetPlan plan = z_offset_plan(Vec2d(0., 0.), Vec2d(width, depth), 0., params, idle);
        REQUIRE(plan.n > 0);
        REQUIRE(plan.corners == corners);

        // Each group from right to left.
        for (size_t i = 1; i < plan.patches.size(); ++i) {
            const bool starts_group = i == size_t(plan.n) || (i > size_t(plan.n) && (i - size_t(plan.n)) % 3 == 0);
            CAPTURE(plan.patches[i].name);
            if (!starts_group)
                CHECK(plan.patches[i].pos.x() < plan.patches[i - 1].pos.x());
        }
        // The objects in print order, the orientation mark last.
        std::vector<std::pair<std::string, BoundingBoxf>> objects;
        for (const ZOffsetPatch &patch : plan.patches)
            objects.emplace_back(patch.name, z_offset_footprint(plan, patch));
        REQUIRE_FALSE(plan.mark.empty());
        objects.emplace_back(z_offset_mark_name, z_offset_mark_box(plan));
        for (size_t i = 0; i < objects.size(); ++i) {
            const BoundingBoxf &box = objects[i].second;
            const BoundingBoxf  swept(box.min - Vec2d(idle + 3., 3.), box.max + Vec2d(3. - idle, 3.));
            for (size_t j = 0; j < i; ++j) {
                CAPTURE(objects[i].first, objects[j].first);
                CHECK_FALSE(swept.overlap(objects[j].second));
            }
        }
    }
}

// A dialog or a notification shows a height as its flag does: 0.1025 has
// the binary value 0.10249999..., which "%.3f" alone prints as 0.102, while
// the flag rounds the millimetres times 1000 and shows 0.103.
TEST_CASE("A height in a Z offset text is rounded like its flag", "[Calib]")
{
    const auto text = [](double value) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.*f", z_offset_flag_decimals(value), z_offset_flag_value(value));
        return std::string(buf);
    };
    CHECK(text(0.1025) == "0.103");
    CHECK(text(0.2025) == "0.203");
    CHECK(text(0.14 + 3. * 0.02) == "0.20");
    CHECK(text(0.16000000000000003) == "0.16");
    CHECK(text(0.12) == "0.12");
    CHECK(text(0.105) == "0.105");
}

// Every patch of the Z offset test gets the volume of a first layer of
// height h1, so a patch at height h is squeezed h1 / h times. The default
// range stays at or above 0.7 * h1, a range typed in at or above 0.6 * h1.
TEST_CASE("The Z offset test squeezes no patch more than 1.67 times", "[Calib]")
{
    for (const double h1 : {0.1, 0.16, 0.2, 0.25, 0.3, 0.4}) {
        CAPTURE(h1);
        CHECK_THAT(z_offset_min_start(h1), Catch::Matchers::WithinAbs(0.6 * h1, 1e-12));
        const ZOffsetRange range = z_offset_default_range(h1);
        CHECK(range.start >= z_offset_min_start(h1));
        CHECK(h1 / range.start <= 1.43 + 1e-3);
        CHECK(range.step > 0.);
        // Three steps to each side of h1.
        CHECK_THAT(range.start + 3. * range.step, Catch::Matchers::WithinAbs(h1, 1e-3));
        CHECK_THAT(range.start + 6. * range.step, Catch::Matchers::WithinAbs(range.end, 1e-3));
    }
}

// The Z offset dialog shows the step between the tiles of the row instead of
// asking for one: the row has the tiles that fit on the bed, and the range is
// spread over them. A step typed in before was read and checked, and never
// printed.
TEST_CASE("The step of the Z offset row follows from the range and its tiles", "[Calib]")
{
    CHECK_THAT(z_offset_row_step(0.14, 0.26, 7), Catch::Matchers::WithinAbs(0.02, 1e-12));
    CHECK_THAT(z_offset_row_step(0.07, 0.13, 7), Catch::Matchers::WithinAbs(0.01, 1e-12));
    CHECK_THAT(z_offset_row_step(0.14, 0.26, 4), Catch::Matchers::WithinAbs(0.04, 1e-12));
    CHECK(z_offset_row_step(0.14, 0.26, 1) == 0.);
    CHECK(z_offset_row_step(0.14, 0.26, 0) == 0.);

    // Whatever step comes with the range, a Replicator Z18 prints its seven
    // tiles 0.02 mm apart, the step the dialog shows.
    for (const double typed : {0.01, 0.02, 0.05}) {
        CAPTURE(typed);
        Calib_Params params;
        params.mode       = CalibMode::Calib_Z_offset;
        params.start      = 0.14;
        params.end        = 0.26;
        params.step       = typed;
        const ZOffsetPlan plan = z_offset_plan(Vec2d(0., 0.), Vec2d(300., 305.), 0., params);
        REQUIRE(plan.n == 7);
        CHECK_THAT(plan.run.step, Catch::Matchers::WithinAbs(z_offset_row_step(params.start, params.end, plan.n), 1e-12));
        for (int k = 0; k < plan.n; ++k)
            CHECK_THAT(z_offset_patch(plan, "z_offset_tile_" + std::to_string(k + 1)).height,
                       Catch::Matchers::WithinAbs(0.14 + 0.02 * k, 1e-9));
    }
}
