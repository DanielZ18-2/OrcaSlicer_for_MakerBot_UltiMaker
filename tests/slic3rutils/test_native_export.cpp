// Which file an export writes for the name and the filter chosen in the
// export dialog, for the printers with a file format of their own
// (.makerbot, .ufp, .x3g).
#include <catch2/catch_test_macros.hpp>

#include <string>

#include "slic3r/GUI/BackgroundSlicingProcess.hpp"

using namespace Slic3r;

TEST_CASE("A name ending in .gcode exports the G-code itself", "[Export]")
{
    CHECK(export_keeps_gcode("/home/user/cube.gcode"));
    CHECK(export_keeps_gcode("/home/user/cube.GCode"));
    CHECK_FALSE(export_keeps_gcode("/home/user/cube.makerbot"));
    CHECK_FALSE(export_keeps_gcode("/home/user/cube"));
    CHECK_FALSE(export_keeps_gcode("/home/user/cube.gcode.makerbot"));
}

TEST_CASE("The G-code filter exports the G-code under a name ending in .gcode", "[Export]")
{
    CHECK(native_export_path("/home/user/cube.gcode", ".makerbot", true) == "/home/user/cube.gcode");
    CHECK(native_export_path("/home/user/cube.GCODE", ".ufp", true) == "/home/user/cube.GCODE");
    CHECK(native_export_path("/home/user/cube", ".makerbot", true) == "/home/user/cube.gcode");
    CHECK(native_export_path("/home/user/cube.makerbot", ".makerbot", true) == "/home/user/cube.gcode");
    CHECK(native_export_path("/home/user/v1.2/cube", ".x3g", true) == "/home/user/v1.2/cube.gcode");
    // The export then keeps the G-code: no archive takes its place.
    for (const char *chosen : {"/home/user/cube", "/home/user/cube.x3g", "/home/user/cube.gcode"}) {
        CAPTURE(chosen);
        CHECK(export_keeps_gcode(native_export_path(chosen, ".x3g", true)));
    }
}

TEST_CASE("The printer's own filter exports the archive under the name with its extension", "[Export]")
{
    CHECK(native_export_path("/home/user/cube.makerbot", ".makerbot", false) == "/home/user/cube.makerbot");
    CHECK(native_export_path("/home/user/cube", ".makerbot", false) == "/home/user/cube.makerbot");
    CHECK(native_export_path("/home/user/cube.gcode", ".makerbot", false) == "/home/user/cube.makerbot");
    CHECK(native_export_path("/home/user/cube.txt", ".ufp", false) == "/home/user/cube.ufp");
    CHECK(native_export_path("/home/user/cube.X3G", ".x3g", false) == "/home/user/cube.x3g");
    CHECK(native_export_path("/home/user/v1.2/cube", ".x3g", false) == "/home/user/v1.2/cube.x3g");
    // The export then packs the archive: it never keeps a G-code of that name.
    for (const char *chosen : {"/home/user/cube", "/home/user/cube.gcode", "/home/user/cube.ufp"}) {
        CAPTURE(chosen);
        CHECK_FALSE(export_keeps_gcode(native_export_path(chosen, ".ufp", false)));
    }
}
