#ifndef slic3r_Format_ForeignPresets_hpp_
#define slic3r_Format_ForeignPresets_hpp_

#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r {

class DynamicPrintConfig;

// MakerBot / UltiMaker Fork: presets of other programs that "Import Configs"
// takes -- Cura quality profiles (.curaprofile), Cura materials
// (.xml.fdm_material) and MakerBot Print presets (.printmode). A file is read
// into a ForeignPreset: the values that have a counterpart in Orca, under
// Orca's keys, each with the setting it comes from, and the settings that
// were left out, each with the reason. Nothing is guessed: a setting goes in
// where Orca has a setting that means the same, unchanged ("taken"), or
// where only the unit or the reference changes by a stated rule
// ("converted", to be checked); anything else is left out.
enum class ForeignFormat { None, CuraProfile, CuraMaterial, MakerBotPrint };

// The format a file name stands for, by its extension.
ForeignFormat foreign_format_of(const std::string &path);

struct ForeignPreset
{
    enum class Kind { Process, Filament };
    enum class LeftOut {
        Material,      // a material setting in a process preset
        Formula,       // a Cura formula, which Cura works out from other settings
        Derived,       // Cura works other settings out from it, differently by printer
        OtherExtruder, // a setting of the second or a further extruder
        Ambiguous,     // Orca has no unambiguous counterpart for the value
        NoCounterpart, // Orca has no setting that means the same
        BadValue,      // the value is not one the setting takes
    };
    struct Value
    {
        std::string value;            // as Orca writes it: "15%" for a percentage, "1" for true
        std::string from;             // the file's setting it comes from
        bool        converted{false}; // the unit, the reference or the kind changed: to be checked
    };

    ForeignFormat format{ForeignFormat::None};
    Kind          kind{Kind::Process};
    std::string   name;    // as the file names it
    std::string   machine; // Cura: the machine definition, or the material's machine block
    // Cura material only
    std::string           material; // <material>, e.g. "PLA"
    double                diameter{0.};
    bool                  for_printer{false}; // a block for the given printer model was applied
    std::optional<double> bed_temperature;

    std::map<std::string, Value>                 values; // Orca key -> value
    std::vector<std::pair<std::string, LeftOut>> left_out; // the file's setting, why

    void take(const std::string &key, const std::string &value, const std::string &from, bool converted = false)
    {
        values[key] = {value, from, converted};
    }
    void leave(const std::string &from, LeftOut why);
};

// Read a file. false, with the reason in error, where it is not a file of the
// kind or cannot be read. printer_model picks the <machine> block of a Cura
// material, nozzle_diameter its hotend. A name from a file loses the
// characters Orca does not take in a preset name.
bool read_cura_profile(const std::string &path, ForeignPreset &out, std::string &error);
bool read_cura_material(const std::string &path, const std::string &printer_model, double nozzle_diameter,
                        ForeignPreset &out, std::string &error);
bool read_makerbot_print_preset(const std::string &path, ForeignPreset &out, std::string &error);

// The same from text. A .curaprofile is a zip archive with one serialized
// container per entry (CuraProfileWriter); containers holds their texts.
bool cura_profile_from_containers(const std::vector<std::string> &containers, ForeignPreset &out, std::string &error);
bool cura_material_from_xml(const std::string &xml, const std::string &printer_model, double nozzle_diameter,
                            ForeignPreset &out, std::string &error);
bool makerbot_print_preset_from_json(const std::string &text, ForeignPreset &out, std::string &error);

// The preset document for PresetBundle::import_json_presets(). It inherits
// base_name, whose values are base_config, and carries each value
// base_config takes, sized like the base's option; a value it does not take
// moves to preset.left_out. compatible_printers lists printer where printer
// is not empty, otherwise compatible_printers_condition is condition.
std::string foreign_preset_json(ForeignPreset &preset, const DynamicPrintConfig &base_config, const std::string &name,
                                const std::string &base_name, const std::string &printer, const std::string &condition);

} // namespace Slic3r

#endif // slic3r_Format_ForeignPresets_hpp_
