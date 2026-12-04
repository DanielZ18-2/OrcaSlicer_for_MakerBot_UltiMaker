#include <catch2/catch_test_macros.hpp>

#include "libslic3r/PlateSplit.hpp"

#include <algorithm>
#include <vector>

using namespace Slic3r;

using Colours = std::vector<std::vector<int>>;

TEST_CASE("Single colour objects fill the plates in turn", "[PlateSplit]")
{
    const auto split = split_onto_plates({{1}, {2}, {3}, {4}}, 2);
    REQUIRE(split);
    CHECK(split->plate_colours == Colours{{1, 2}, {3, 4}});
    CHECK(split->plate_of_object == std::vector<int>{0, 0, 1, 1});
}

TEST_CASE("An object goes where it adds the fewest filaments", "[PlateSplit]")
{
    // Next to {3, 4}, {3} adds nothing; next to {1, 2} it would be a third.
    const auto split = split_onto_plates({{1, 2}, {3, 4}, {3}}, 2);
    REQUIRE(split);
    CHECK(split->plate_colours == Colours{{1, 2}, {3, 4}});
    CHECK(split->plate_of_object == std::vector<int>{0, 1, 1});

    // Three two colour objects that share no plate need three plates.
    const auto three = split_onto_plates({{1, 2}, {3, 4}, {1, 3}}, 2);
    REQUIRE(three);
    CHECK(three->plate_colours.size() == 3);
    CHECK(three->plate_of_object == std::vector<int>{0, 2, 1});
}

TEST_CASE("Four slots take a six colour model in two plates", "[PlateSplit]")
{
    const auto split = split_onto_plates({{1, 2, 3}, {4, 5}, {6, 1}}, 4);
    REQUIRE(split);
    CHECK(split->plate_colours == Colours{{1, 2, 3, 6}, {4, 5}});
    CHECK(split->plate_of_object == std::vector<int>{0, 1, 0});
}

TEST_CASE("No split where it cannot help or is not needed", "[PlateSplit]")
{
    // one object alone needs more than the slots
    CHECK(!split_onto_plates({{1, 2, 3}, {4}}, 2));
    // everything fits on one plate
    CHECK(!split_onto_plates({{1}, {2}}, 2));
    CHECK(!split_onto_plates({}, 2));
    CHECK(!split_onto_plates({{1}, {2}}, 0));
}

TEST_CASE("An object without filaments counts as filament 1", "[PlateSplit]")
{
    const auto split = split_onto_plates({{}, {2}, {3}}, 2);
    REQUIRE(split);
    CHECK(split->plate_colours == Colours{{1, 2}, {3}});
    CHECK(split->plate_of_object == std::vector<int>{0, 0, 1});
}

TEST_CASE("A plate renumbers its filaments from 1", "[PlateSplit]")
{
    CHECK(plate_mapping({2, 5}, 6) == std::vector<int>{0, 1, 1, 1, 1, 2, 1});
    CHECK(plate_mapping({1, 2}, 2) == std::vector<int>{0, 1, 2});
}

TEST_CASE("Objects go in the middle of their plate", "[PlateSplit]")
{
    const Vec2d plate(100., 100.);
    const Vec2d centre(50., 50.);

    // They fit as they stand: one move for all, the group centred.
    const auto kept = plate_moves({{Vec2d(0., 0.), Vec2d(10., 10.)}, {Vec2d(20., 0.), Vec2d(30., 10.)}}, plate, centre, 5.);
    REQUIRE(kept.moves.size() == 2);
    CHECK(kept.moves[0].isApprox(Vec2d(35., 45.)));
    CHECK(kept.moves[1].isApprox(Vec2d(35., 45.)));
    CHECK(kept.left_over.empty());

    // They do not: set out in rows, 5 apart, the rows centred.
    const auto rows = plate_moves({{Vec2d(0., 0.), Vec2d(60., 10.)}, {Vec2d(200., 0.), Vec2d(260., 10.)}}, plate, centre, 5.);
    REQUIRE(rows.moves.size() == 2);
    CHECK(rows.moves[0].isApprox(Vec2d(20., 37.5)));
    CHECK(rows.moves[1].isApprox(Vec2d(-180., 52.5)));
    CHECK(rows.left_over.empty());

    CHECK(plate_moves({}, plate, centre, 5.).moves.empty());
}

TEST_CASE("Rows stop at the depth of the plate", "[PlateSplit]")
{
    const Vec2d plate(100., 100.);
    const Vec2d centre(50., 50.);
    // Three 60 mm squares: one per plate, the others are left over.
    const auto first = plate_moves({{Vec2d(0., 0.), Vec2d(60., 60.)},
                                    {Vec2d(200., 0.), Vec2d(260., 60.)},
                                    {Vec2d(400., 0.), Vec2d(460., 60.)}},
                                   plate, centre, 5.);
    CHECK(first.moves[0].isApprox(Vec2d(20., 20.)));
    CHECK(first.left_over == std::vector<size_t>{1, 2});

    // An object larger than the plate still goes on it, alone.
    const auto big = plate_moves({{Vec2d(0., 0.), Vec2d(150., 150.)}, {Vec2d(300., 0.), Vec2d(310., 10.)}}, plate, centre, 5.);
    CHECK(big.moves[0].isApprox(Vec2d(-25., -25.)));
    CHECK(big.left_over == std::vector<size_t>{1});
}

using Boxes = std::vector<std::pair<Vec2d, Vec2d>>;

TEST_CASE("Objects without room go on a further plate with their filaments", "[PlateSplit]")
{
    // A Replicator 2X: 246 x 152 mm, two filaments. Four 100 mm cubes on
    // filaments 1, 1, 2 and 3, standing two by two. The colours make two
    // plates, filaments 1 and 2 with three cubes and filament 3 with one;
    // two cubes fit side by side, the third needs a further plate, which
    // comes right after the plate it continues.
    const auto split = split_onto_plates({{1}, {1}, {2}, {3}}, 2);
    REQUIRE(split);
    CHECK(split->plate_colours == Colours{{1, 2}, {3}});

    const Boxes       cubes{{Vec2d(0., 0.), Vec2d(100., 100.)},
                            {Vec2d(106., 0.), Vec2d(206., 100.)},
                            {Vec2d(0., 106.), Vec2d(100., 206.)},
                            {Vec2d(106., 106.), Vec2d(206., 206.)}};
    const PlateLayout layout = lay_out_plates(*split, cubes, Vec2d(246., 152.), 5.);
    CHECK(layout.plate_colours.size() == 3);
    CHECK(layout.plate_colours == Colours{{1, 2}, {1, 2}, {3}});
    CHECK(layout.plate_of_object == std::vector<int>{0, 0, 1, 2});
    // Plate 1: two cubes in a row, 5 mm apart, the row in the middle.
    CHECK(layout.corner_of_object[0].isApprox(Vec2d(-102.5, -50.)));
    CHECK(layout.corner_of_object[1].isApprox(Vec2d(2.5, -50.)));
    // A cube alone stands in the middle of its plate.
    CHECK(layout.corner_of_object[2].isApprox(Vec2d(-50., -50.)));
    CHECK(layout.corner_of_object[3].isApprox(Vec2d(-50., -50.)));

    // Where the objects stand does not matter.
    Boxes moved = cubes;
    for (auto &box : moved) {
        box.first += Vec2d(-73.25, 418.5);
        box.second += Vec2d(-73.25, 418.5);
    }
    const PlateLayout again = lay_out_plates(*split, moved, Vec2d(246., 152.), 5.);
    CHECK(again.plate_colours == layout.plate_colours);
    CHECK(again.plate_of_object == layout.plate_of_object);
    for (size_t i = 0; i < cubes.size(); ++i)
        CHECK(again.corner_of_object[i].isApprox(layout.corner_of_object[i]));
}

TEST_CASE("A further plate comes right after the plate it continues", "[PlateSplit]")
{
    // The 2X again, six 100 mm cubes on filaments 1, 1, 2, 3, 3 and 4,
    // standing three by two: two plates by colour, three cubes each, and
    // each needs a further plate. Plates with the same filaments follow
    // each other.
    const auto split = split_onto_plates({{1}, {1}, {2}, {3}, {3}, {4}}, 2);
    REQUIRE(split);
    CHECK(split->plate_colours == Colours{{1, 2}, {3, 4}});
    Boxes cubes;
    for (int i = 0; i < 6; ++i)
        cubes.emplace_back(Vec2d(106. * (i % 3), 106. * (i / 3)), Vec2d(106. * (i % 3) + 100., 106. * (i / 3) + 100.));
    const PlateLayout layout = lay_out_plates(*split, cubes, Vec2d(246., 152.), 5.);
    CHECK(layout.plate_colours == Colours{{1, 2}, {1, 2}, {3, 4}, {3, 4}});
    CHECK(layout.plate_of_object == std::vector<int>{0, 0, 1, 2, 2, 3});

    // Three 60 mm squares per colour on a 100 mm plate, one each per plate.
    const PlateSplit one_each{{0, 1, 0, 1, 0, 1}, {{1}, {2}}};
    Boxes            squares;
    for (int i = 0; i < 6; ++i)
        squares.emplace_back(Vec2d(70. * i, 0.), Vec2d(70. * i + 60., 60.));
    const PlateLayout rows = lay_out_plates(one_each, squares, Vec2d(100., 100.), 5.);
    CHECK(rows.plate_colours == Colours{{1}, {1}, {1}, {2}, {2}, {2}});
    CHECK(rows.plate_of_object == std::vector<int>{0, 3, 1, 4, 2, 5});
}

TEST_CASE("A plate by colour keeps its objects where they fit", "[PlateSplit]")
{
    // One filament, a cube per colour: a plate each, as on a Z18.
    const auto split = split_onto_plates({{1}, {2}, {3}}, 1);
    REQUIRE(split);
    const Boxes       cubes{{Vec2d(0., 0.), Vec2d(20., 20.)}, {Vec2d(30., 0.), Vec2d(50., 20.)}, {Vec2d(60., 0.), Vec2d(80., 20.)}};
    const PlateLayout layout = lay_out_plates(*split, cubes, Vec2d(300., 305.), 5.);
    CHECK(layout.plate_colours == Colours{{1}, {2}, {3}});
    CHECK(layout.plate_of_object == std::vector<int>{0, 1, 2});

    // Two objects that fit as they stand keep their places to each other.
    const PlateSplit  both{{0, 0}, {{1}}};
    const PlateLayout kept = lay_out_plates(both, {{Vec2d(0., 0.), Vec2d(10., 10.)}, {Vec2d(20., 0.), Vec2d(30., 10.)}}, Vec2d(100., 100.),
                                            5.);
    CHECK(kept.plate_colours == Colours{{1}});
    CHECK(kept.corner_of_object[0].isApprox(Vec2d(-15., -5.)));
    CHECK(kept.corner_of_object[1].isApprox(Vec2d(5., -5.)));
}

TEST_CASE("A plate without objects is left out", "[PlateSplit]")
{
    const PlateSplit  split{{0, 2, 5}, {{1}, {2}, {3}}};
    const PlateLayout layout = lay_out_plates(split,
                                              {{Vec2d(0., 0.), Vec2d(10., 10.)},
                                               {Vec2d(0., 0.), Vec2d(10., 10.)},
                                               {Vec2d(0., 0.), Vec2d(10., 10.)}},
                                              Vec2d(100., 100.), 5.);
    CHECK(layout.plate_colours == Colours{{1}, {3}});
    // The third object names a plate split does not have.
    CHECK(layout.plate_of_object == std::vector<int>{0, 1, -1});
}

TEST_CASE("Every plate of a layout holds its objects", "[PlateSplit]")
{
    // Boxes of many sizes on two colours; whatever the count, each plate has
    // an object, the objects of a plate lie on it, none on another, and the
    // plates of a colour follow each other.
    const Vec2d plate(246., 152.);
    for (int sizes = 1; sizes <= 7; ++sizes) {
        PlateSplit split;
        split.plate_colours = {{1, 2}, {3}};
        Boxes boxes;
        for (int i = 0; i < 12; ++i) {
            const double w = 15. + double((i * 37 + sizes * 11) % 120);
            const double d = 10. + double((i * 53 + sizes * 7) % 140);
            boxes.emplace_back(Vec2d(300. * i, 0.), Vec2d(300. * i + w, d));
            split.plate_of_object.push_back(i % 3 == 2 ? 1 : 0);
        }
        const PlateLayout layout = lay_out_plates(split, boxes, plate, 5.);
        std::vector<int>  on_plate(layout.plate_colours.size(), 0);
        std::vector<int>  group_of_plate(layout.plate_colours.size(), -1);
        for (size_t i = 0; i < boxes.size(); ++i) {
            const int p = layout.plate_of_object[i];
            REQUIRE(p >= 0);
            REQUIRE(size_t(p) < on_plate.size());
            ++on_plate[size_t(p)];
            if (group_of_plate[size_t(p)] < 0)
                group_of_plate[size_t(p)] = split.plate_of_object[i];
            CHECK(group_of_plate[size_t(p)] == split.plate_of_object[i]);
            CHECK(layout.plate_colours[size_t(p)] == split.plate_colours[size_t(split.plate_of_object[i])]);
            const Vec2d low  = layout.corner_of_object[i];
            const Vec2d high = low + boxes[i].second - boxes[i].first;
            CHECK(low.x() >= -0.5 * plate.x() - 1e-9);
            CHECK(low.y() >= -0.5 * plate.y() - 1e-9);
            CHECK(high.x() <= 0.5 * plate.x() + 1e-9);
            CHECK(high.y() <= 0.5 * plate.y() + 1e-9);
            for (size_t j = 0; j < i; ++j) {
                if (layout.plate_of_object[j] != p)
                    continue;
                const Vec2d other_low  = layout.corner_of_object[j];
                const Vec2d other_high = other_low + boxes[j].second - boxes[j].first;
                const bool  apart      = high.x() <= other_low.x() + 1e-9 || other_high.x() <= low.x() + 1e-9 ||
                                   high.y() <= other_low.y() + 1e-9 || other_high.y() <= low.y() + 1e-9;
                CHECK(apart);
            }
        }
        for (const int n : on_plate)
            CHECK(n >= 1);
        CHECK(std::is_sorted(group_of_plate.begin(), group_of_plate.end()));
    }
}
