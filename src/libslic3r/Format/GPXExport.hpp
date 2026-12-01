#ifndef slic3r_Format_GPXExport_hpp_
#define slic3r_Format_GPXExport_hpp_

// MakerBot / UltiMaker Fork - Orca Slicer 2.4
// =============================================================================
// Post-processes a finished G-code file into the native .x3g archive required
// by the entire pre-Birdwing MakerBot/Sailfish lineage - Cupcake through
// Replicator 2X (gcfMakerBotLegacy). Called by the G-code export
// (BackgroundSlicingProcess::finalize_gcode() and export_gcode()) once the
// G-code file is at its final path.
//
// This module is independent of MakerBotExport.* (Birdwing/Lava) and
// UltimakerUFPExport.* - removing either of those from a build does not
// affect .x3g export, and vice versa. The only shared dependency across all
// three vendor/format modules is Format/GCodeArchiveUtils.hpp.
//
// The conversion itself is done by GPX (markwal/GPX 2.6.8), which is embedded
// in this tree under src/gpx and linked statically. Orca used to shell out to
// a `gpx` binary on PATH; that required a separate install, never worked in
// the Windows/macOS packages, and reported failures as a bare exit code.
// See src/gpx/README.orca.md.
//
// Output: gcfMakerBotLegacy -> .x3g
// The original .gcode file is removed after successful conversion.
// =============================================================================

#include <string>
#include "libslic3r/PrintConfig.hpp"

namespace Slic3r {

// Native Orca-controlled GPX / X3G export wrapper.
// This is intentionally not a user post-processing script: Orca owns the export
// decision, chooses a GPX machine profile from the active printer preset, and
// writes the final .x3g path directly.
class GPXExport
{
public:
    static bool export_to_x3g(
        const std::string& gcode_filepath,
        const std::string& output_filepath,
        const PrintConfig& config,
        std::string* error_message = nullptr);

    // Maps the active printer preset (model name + extruder count) to one of
    // GPX's built-in machine ids (the strings GPX itself accepts via "-m").
    // See the .cpp for the verified alias table and its source.
    static std::string gpx_machine_for_config(const PrintConfig& config);

    // A legacy MakerBot with two extruders carries both nozzles side by side
    // at the same height: the right one is the first extruder, and while it
    // prints, the left one hangs beside it by GPX's toolhead offset (33 mm on
    // a Replicator Dual and a dual Thing-O-Matic, 35 mm on a Replicator 2X).
    // That distance, or 0 for one extruder or another flavor.
    static double idle_nozzle_left(const PrintConfig& config);

    // -- Dispatch-friendly wrapper, API-compatible with MakerBotExport:: and
    // UltimakerUFPExport::'s pack_to_archive() ------------------------------
    static std::string get_archive_extension(GCodeFlavor flavor);

    // gcode_path : path of the freshly written .gcode file
    // config     : full print config
    // Returns the path of the created .x3g file on success, or an empty
    // string if conversion was not needed (flavor isn't gcfMakerBotLegacy) or
    // failed - check the log for the exact reason, GPX's own diagnostics are
    // forwarded there.
    static std::string pack_to_archive(const std::string& gcode_path,
                                        const PrintConfig& config);
};

} // namespace Slic3r

#endif // slic3r_Format_GPXExport_hpp_
