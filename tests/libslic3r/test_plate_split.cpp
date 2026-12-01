#include <catch2/catch_test_macros.hpp>

#include "libslic3r/PlateSplit.hpp"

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
