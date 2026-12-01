#include "ForeignPresets.hpp"

#include "../Config.hpp"
#include "../Preset.hpp"
#include "../PrintConfig.hpp"
#include "../miniz_extension.hpp"

#include <boost/algorithm/string.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/xml_parser.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <locale>
#include <memory>
#include <set>
#include <sstream>

namespace Slic3r {

namespace {

using json    = nlohmann::json;
using LeftOut = ForeignPreset::LeftOut;

// A preset is a few kilobytes. Nothing larger is read into memory.
constexpr size_t MAX_TEXT = size_t(8) << 20;

bool read_text(const std::string &path, std::string &out)
{
    boost::nowide::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    std::string text;
    char        buffer[65536];
    while (in.read(buffer, sizeof(buffer)) || in.gcount() > 0) {
        text.append(buffer, size_t(in.gcount()));
        if (text.size() > MAX_TEXT)
            return false;
    }
    out = std::move(text);
    return true;
}

// The files write numbers with a decimal point, whatever the locale.
std::optional<double> number_of(const std::string &text)
{
    const std::string trimmed = boost::algorithm::trim_copy(text);
    if (trimmed.empty())
        return std::nullopt;
    std::istringstream in(trimmed);
    in.imbue(std::locale::classic());
    double value = 0.;
    in >> value;
    if (in.fail() || !std::isfinite(value))
        return std::nullopt;
    in >> std::ws;
    if (!in.eof())
        return std::nullopt;
    return value;
}

std::string text_of(double value)
{
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::setprecision(10) << value;
    return out.str();
}

std::string int_text(double value) { return std::to_string(std::lround(value)); }

std::optional<bool> bool_of(const std::string &text)
{
    const std::string t = boost::algorithm::to_lower_copy(boost::algorithm::trim_copy(text));
    if (t == "true" || t == "1")
        return true;
    if (t == "false" || t == "0")
        return false;
    return std::nullopt;
}

// --- Cura quality profiles -------------------------------------------------

// One serialized Uranium container: [general] version, name, definition;
// [metadata] type, quality_type, position (an extruder's only); [values] the
// settings (InstanceContainer.serialize()). Python's configparser writes
// "key = value" and indents the further lines of a value.
using CuraSections = std::map<std::string, std::map<std::string, std::string>>;

bool parse_cura_container(const std::string &text, CuraSections &out)
{
    std::istringstream in(text);
    std::string        line, section, last_key;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
            const std::string more = boost::algorithm::trim_copy(line);
            if (!last_key.empty() && !more.empty())
                out[section][last_key] += "\n" + more;
            continue;
        }
        const std::string trimmed = boost::algorithm::trim_copy(line);
        if (trimmed.empty())
            continue;
        if (trimmed.front() == '[' && trimmed.back() == ']') {
            section = trimmed.substr(1, trimmed.size() - 2);
            last_key.clear();
            continue;
        }
        size_t delimiter = trimmed.find('=');
        if (delimiter == std::string::npos)
            delimiter = trimmed.find(':');
        if (delimiter == std::string::npos || delimiter == 0)
            continue;
        last_key                  = boost::algorithm::trim_copy(trimmed.substr(0, delimiter));
        out[section][last_key]    = boost::algorithm::trim_copy(trimmed.substr(delimiter + 1));
    }
    return out.count("general") > 0 || out.count("values") > 0;
}

const std::string *section_value(const CuraSections &c, const char *section, const char *key)
{
    const auto s = c.find(section);
    if (s == c.end())
        return nullptr;
    const auto v = s->second.find(key);
    return v == s->second.end() ? nullptr : &v->second;
}

// Settings Orca keeps in filament or printer presets, not in a process.
bool cura_material_setting(const std::string &key)
{
    for (const char *prefix : {"material_", "default_material_", "cool_", "retraction_", "retract_", "switch_extruder_"})
        if (boost::algorithm::starts_with(key, prefix))
            return true;
    return false;
}

// Cura's settings by what becomes of them here. Checked against Cura's
// definitions of the UltiMaker and MakerBot printers (Cura 1a221ec,
// 2026-11-09: ultimaker*, makerbotreplicator, their extruders); a value the
// profile sets itself wins over a definition's formula for the same setting.
//  - Taken: Orca has a setting that means the same, the value goes in
//    unchanged. speed_support also sets the support body: speed_support_infill
//    copies it in fdmprinter and in every one of these definitions.
//  - Converted: only the reference or the kind of value changes, by the rule
//    given where it happens.
//  - Left out as Derived: settings Cura works others out from, which these
//    printer definitions change: speed_print, speed_wall, speed_layer_0,
//    wall_thickness; top_bottom_thickness (ultimaker_method_base:
//    top_thickness = top_bottom_thickness * 1.5, ultimaker_s8:
//    bottom_thickness = 3 * layer_height); wall_line_width and line_width
//    (ultimaker_sketch_sprint: wall_line_width_x = 0.58); speed_topbottom
//    (ultimaker.def.json prints a roofing layer, whose speed_roofing the
//    Method, S8, Sketch, Factor 4 and Replicator+ definitions set apart).
void map_cura_process(const std::map<std::string, std::string> &merged, ForeignPreset &out)
{
    // A value that starts with "=" is a formula: Cura works it out from other
    // settings, Orca has no way to.
    std::map<std::string, std::string> text;
    std::map<std::string, double>      num;
    for (const auto &[key, value] : merged) {
        if (!value.empty() && value.front() == '=') {
            out.leave(key, LeftOut::Formula);
            continue;
        }
        text[key] = value;
        if (const auto n = number_of(value))
            num[key] = *n;
    }
    std::set<std::string> used;
    auto has  = [&num](const char *key) { return num.count(key) > 0; };
    auto take = [&out, &used](const char *orca, const std::string &value, const char *from, bool converted = false) {
        out.take(orca, value, from, converted);
        used.insert(from);
    };

    static const std::vector<std::pair<const char *, std::vector<const char *>>> same = {
        {"layer_height", {"layer_height"}},
        {"layer_height_0", {"initial_layer_print_height"}},
        {"wall_line_width_0", {"outer_wall_line_width"}},
        {"wall_line_width_x", {"inner_wall_line_width"}},
        {"infill_line_width", {"sparse_infill_line_width"}},
        {"wall_line_count", {"wall_loops"}},
        {"top_layers", {"top_shell_layers"}},
        {"bottom_layers", {"bottom_shell_layers"}},
        {"top_thickness", {"top_shell_thickness"}},
        {"bottom_thickness", {"bottom_shell_thickness"}},
        {"speed_infill", {"sparse_infill_speed"}},
        {"speed_wall_0", {"outer_wall_speed"}},
        {"speed_wall_x", {"inner_wall_speed"}},
        {"speed_print_layer_0", {"initial_layer_speed", "initial_layer_infill_speed"}},
        {"speed_travel", {"travel_speed"}},
        {"speed_support", {"support_speed"}},
        {"brim_width", {"brim_width"}},
        {"skirt_line_count", {"skirt_loops"}},
    };
    for (const auto &[from, orca_keys] : same)
        if (has(from))
            for (const char *orca : orca_keys)
                take(orca, text_of(num.at(from)), from);
    // The top surface takes speed_roofing where the printer prints roofing
    // layers and speed_topbottom where it does not: no unambiguous
    // counterpart for either.
    if (has("speed_roofing")) {
        out.leave("speed_roofing", LeftOut::Ambiguous);
        used.insert("speed_roofing");
    }
    if (has("infill_sparse_density"))
        take("sparse_infill_density", text_of(num.at("infill_sparse_density")) + "%", "infill_sparse_density");

    // The same pattern under the same name in both programs (fdmprinter's
    // infill_pattern options, Orca's s_keys_map_InfillPattern). "lines" may be
    // Orca's "line" or "rectilinear", "cubicsubdiv" is not Orca's adaptive
    // cubic: no unambiguous counterpart.
    if (const auto pattern = text.find("infill_pattern"); pattern != text.end()) {
        static const std::map<std::string, std::string> patterns = {
            {"grid", "grid"},       {"triangles", "triangles"},     {"trihexagon", "tri-hexagon"},
            {"cubic", "cubic"},     {"quarter_cubic", "quartercubic"}, {"concentric", "concentric"},
            {"zigzag", "zigzag"},   {"gyroid", "gyroid"},           {"lightning", "lightning"}};
        if (const auto p = patterns.find(pattern->second); p != patterns.end())
            take("sparse_infill_pattern", p->second, "infill_pattern");
        else if (pattern->second == "lines" || pattern->second == "cubicsubdiv") {
            out.leave("infill_pattern", LeftOut::Ambiguous);
            used.insert("infill_pattern");
        }
    }

    if (const auto it = text.find("support_enable"); it != text.end())
        if (const auto on = bool_of(it->second))
            take("enable_support", *on ? "1" : "0", "support_enable");
    if (const auto it = text.find("magic_spiralize"); it != text.end())
        if (const auto on = bool_of(it->second))
            take("spiral_mode", *on ? "1" : "0", "magic_spiralize");
    // Cura measures support_angle from the vertical ("0 deg all overhangs
    // supported, 90 none", fdmprinter), Orca its threshold from the
    // horizontal ("slope angle below the threshold"); 0 is a special value
    // there.
    if (has("support_angle"))
        take("support_threshold_angle", std::to_string(std::clamp(std::lround(90. - num.at("support_angle")), 1L, 90L)),
             "support_angle", true);
    if (const auto it = text.find("support_type"); it != text.end()) {
        if (it->second == "buildplate" || it->second == "everywhere")
            take("support_on_build_plate_only", it->second == "buildplate" ? "1" : "0", "support_type", true);
    }
    if (const auto it = text.find("support_structure"); it != text.end()) {
        if (it->second == "normal" || it->second == "tree")
            take("support_type", it->second == "tree" ? "tree(auto)" : "normal(auto)", "support_structure", true);
    }
    // Cura prints a skirt, a brim, a raft or none of them (adhesion_type);
    // its brim lies outside only by default (brim_outside_only).
    if (const auto it = text.find("adhesion_type"); it != text.end()) {
        const std::string &adhesion = it->second;
        if (adhesion == "brim") {
            take("brim_type", "outer_only", "adhesion_type", true);
            take("skirt_loops", "0", "adhesion_type", true);
        } else if (adhesion == "skirt") {
            take("brim_type", "no_brim", "adhesion_type", true);
        } else if (adhesion == "none") {
            take("brim_type", "no_brim", "adhesion_type", true);
            take("skirt_loops", "0", "adhesion_type", true);
        }
    }
    if (const auto it = text.find("ironing_enabled"); it != text.end())
        if (const auto on = bool_of(it->second)) {
            bool topmost = false;
            if (const auto only = text.find("ironing_only_highest_layer"); only != text.end()) {
                topmost = bool_of(only->second).value_or(false);
                used.insert("ironing_only_highest_layer");
            }
            take("ironing_type", !*on ? "no ironing" : (topmost ? "topmost" : "top"), "ironing_enabled", true);
        }

    static const std::set<std::string> derived = {"speed_print",          "speed_wall",      "speed_layer_0",
                                                  "wall_thickness",       "top_bottom_thickness", "wall_line_width",
                                                  "line_width",           "speed_topbottom"};
    for (const auto &[key, value] : text) {
        if (used.count(key) > 0)
            continue;
        if (derived.count(key) > 0)
            out.leave(key, LeftOut::Derived);
        else
            out.leave(key, cura_material_setting(key) ? LeftOut::Material : LeftOut::NoCounterpart);
    }
}

// --- Cura materials --------------------------------------------------------

namespace pt = boost::property_tree;

// The <setting> and <cura:setting> children of node, in file order; later
// ones of the same key win.
void collect_settings(const pt::ptree &node, std::vector<std::pair<std::string, std::string>> &out)
{
    for (const auto &child : node) {
        if (child.first != "setting" && child.first != "cura:setting")
            continue;
        const std::string key = child.second.get<std::string>("<xmlattr>.key", "");
        if (!key.empty())
            out.emplace_back(key, boost::algorithm::trim_copy(child.second.data()));
    }
}

std::string setting_in(const pt::ptree &node, const char *key)
{
    std::vector<std::pair<std::string, std::string>> settings;
    collect_settings(node, settings);
    std::string value;
    for (const auto &[k, v] : settings)
        if (k == key)
            value = v;
    return value;
}

// "0.4 mm", "AA 0.4", "BB 0.8": a hotend is named by its nozzle size.
bool hotend_for_nozzle(const std::string &id, double nozzle)
{
    std::vector<std::string> words;
    boost::algorithm::split(words, id, boost::algorithm::is_space(), boost::algorithm::token_compress_on);
    for (const std::string &word : words)
        if (const auto size = number_of(word); size && std::abs(*size - nozzle) < 1e-6)
            return true;
    return false;
}

// UltiMaker sells the former MakerBot printers under its own name: Cura's
// "UltiMaker Sketch" is "MakerBot Sketch" here. Names are compared without
// the maker and without case.
bool same_machine(const std::string &product, const std::string &model)
{
    auto bare = [](std::string name) {
        boost::algorithm::trim(name);
        for (const char *maker : {"ultimaker ", "makerbot "})
            if (boost::algorithm::istarts_with(name, maker)) {
                name = boost::algorithm::trim_copy(name.substr(std::strlen(maker)));
                break;
            }
        return name;
    };
    return !product.empty() && !model.empty() && boost::algorithm::iequals(bare(product), bare(model));
}

bool hex_colour(const std::string &text)
{
    return text.size() == 7 && text.front() == '#' &&
           std::all_of(text.begin() + 1, text.end(), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; });
}

void map_cura_material(const std::vector<std::pair<std::string, std::string>> &settings, ForeignPreset &out)
{
    std::map<std::string, std::string> merged;
    for (const auto &[key, value] : settings)
        merged[key] = value;
    // XmlMaterialProfile.__material_settings_setting_map, as far as Orca has a
    // counterpart in a filament preset. Where Cura copies a material setting
    // into one below it and a printer definition changes that copy, the copy
    // is left out, named "<file setting> -> <Orca setting>":
    // material_print_temperature_layer_0 = material_print_temperature + 5 and
    // retraction_retract_speed = 50 (ultimaker_replicator_plus),
    // cool_fan_speed_max = 100 (ultimaker.def.json).
    static const std::set<std::string> known = {"print temperature",        "heated bed temperature", "standby temperature",
                                                "print cooling",            "build volume temperature",
                                                "retraction amount",        "retraction speed"};
    for (const auto &[key, value] : merged) {
        if (key == "hardware compatible" || key == "hardware recommended")
            continue; // which machines the file is for, not a setting
        const auto n = number_of(value);
        if (known.count(key) > 0 && !n) {
            out.leave(key, LeftOut::BadValue);
            continue;
        }
        if (key == "print temperature" && n) {
            out.take("nozzle_temperature", int_text(*n), key);
            out.leave(key + " -> nozzle_temperature_initial_layer", LeftOut::Derived);
        } else if (key == "heated bed temperature" && n)
            out.bed_temperature = *n;
        else if (key == "standby temperature" && n)
            out.take("idle_temperature", int_text(*n), key);
        else if (key == "print cooling" && n) {
            out.take("fan_min_speed", int_text(*n), key);
            out.leave(key + " -> fan_max_speed", LeftOut::Derived);
        } else if (key == "build volume temperature" && n)
            out.take("chamber_temperature", int_text(*n), key);
        else if (key == "retraction amount" && n)
            out.take("filament_retraction_length", text_of(*n), key);
        else if (key == "retraction speed" && n)
            out.leave(key + " -> filament_retraction_speed", LeftOut::Derived);
        else
            out.leave(key, LeftOut::NoCounterpart);
    }
}

// --- MakerBot Print --------------------------------------------------------

void map_makerbot(const std::string &key, const json &value, ForeignPreset &out)
{
    std::optional<double> n;
    if (value.is_number())
        n = value.get<double>();
    else if (value.is_string())
        n = number_of(value.get<std::string>());
    // MakerBot Print 4.x, constants/print_settings.js (SettingsKeys) and
    // utils/printSettings/format.js: millimetres, mm/s, density as a fraction.
    // outlines is the outer wall and insets the inner ones, as the fork's
    // .makerbot export writes them (MakerBotExport.cpp, miracle_config).
    static const std::map<std::string, std::string> direct = {
        {"layerHeight", "layer_height"},
        {"roofSolidThickness", "top_shell_thickness"},
        {"floorSolidThickness", "bottom_shell_thickness"},
        {"travelSpeedXY", "travel_speed"},
        {"modelShellProfiles>extent>numberOfShells", "wall_loops"},
        {"extruderProfiles>0>extrusionProfiles>outlines>feedrate", "outer_wall_speed"},
        {"extruderProfiles>0>extrusionProfiles>insets>feedrate", "inner_wall_speed"},
        {"extruderProfiles>0>extrusionProfiles>sparse>feedrate", "sparse_infill_speed"},
        {"extruderProfiles>0>extrusionProfiles>solid>feedrate", "internal_solid_infill_speed"},
        {"extruderProfiles>0>extrusionProfiles>roof_surface>feedrate", "top_surface_speed"},
        {"extruderProfiles>0>extrusionProfiles>bridges>feedrate", "bridge_speed"},
    };
    if (const auto it = direct.find(key); it != direct.end()) {
        if (n)
            out.take(it->second, text_of(*n), key);
        else
            out.leave(key, LeftOut::BadValue);
        return;
    }
    // A fraction (format.js shows it times 100); more than 1 is no fraction.
    if (key == "modelFillProfiles>sparse>density") {
        if (n && *n >= 0. && *n <= 1.)
            out.take("sparse_infill_density", text_of(*n * 100.) + "%", key, true);
        else
            out.leave(key, LeftOut::BadValue);
        return;
    }
    // MiracleGrue, miracle.config: "minimum angle from horizontal to
    // support, degrees" -- measured as Orca's threshold. 0 is a special
    // value in Orca.
    if (key == "supportAngle") {
        if (n) {
            const long angle = std::clamp(std::lround(*n), 1L, 90L);
            out.take("support_threshold_angle", std::to_string(angle), key, double(angle) != *n);
        } else
            out.leave(key, LeftOut::BadValue);
        return;
    }
    // MakerBot Print's only support switch, a string whose values the
    // extract does not list. A truth value and "none" say on or off; any
    // other value is left out.
    if (key == "supportType") {
        if (value.is_boolean())
            out.take("enable_support", value.get<bool>() ? "1" : "0", key, true);
        else if (value.is_string() && boost::algorithm::iequals(value.get<std::string>(), "none"))
            out.take("enable_support", "0", key, true);
        else
            out.leave(key, LeftOut::Ambiguous);
        return;
    }
    if (boost::algorithm::starts_with(key, "extruderProfiles>") && !boost::algorithm::starts_with(key, "extruderProfiles>0>")) {
        out.leave(key, LeftOut::OtherExtruder);
        return;
    }
    const std::string lower = boost::algorithm::to_lower_copy(key);
    for (const char *material : {"temp", "retract", "fanspeed", "fanlayer", "restart", "toolchange", "extrusionvolumemultiplier"})
        if (lower.find(material) != std::string::npos) {
            out.leave(key, LeftOut::Material);
            return;
        }
    out.leave(key, LeftOut::NoCounterpart);
}

// A preset is saved under its name. The characters Orca's own save dialog
// refuses in a name (SavePresetDialog: <>[]:/\|?*" and control characters)
// become "_"; spaces at either end go.
std::string clean_name(const std::string &name)
{
    std::string out;
    for (const char c : name)
        out += (static_cast<unsigned char>(c) < 0x20 || std::strchr("<>[]:/\\|?*\"", c) != nullptr) ? '_' : c;
    boost::algorithm::trim(out);
    return out;
}

std::string stem_of(const std::string &path, const char *extension)
{
    std::string name = path.substr(path.find_last_of("/\\") == std::string::npos ? 0 : path.find_last_of("/\\") + 1);
    if (boost::algorithm::iends_with(name, extension))
        name.resize(name.size() - std::strlen(extension));
    return name;
}

} // namespace

void ForeignPreset::leave(const std::string &from, LeftOut why)
{
    for (const auto &entry : left_out)
        if (entry.first == from)
            return;
    left_out.emplace_back(from, why);
}

ForeignFormat foreign_format_of(const std::string &path)
{
    if (boost::algorithm::iends_with(path, ".curaprofile"))
        return ForeignFormat::CuraProfile;
    if (boost::algorithm::iends_with(path, ".fdm_material"))
        return ForeignFormat::CuraMaterial;
    if (boost::algorithm::iends_with(path, ".printmode"))
        return ForeignFormat::MakerBotPrint;
    return ForeignFormat::None;
}

bool cura_profile_from_containers(const std::vector<std::string> &containers, ForeignPreset &out, std::string &error)
{
    out        = ForeignPreset();
    out.format = ForeignFormat::CuraProfile;
    out.kind   = ForeignPreset::Kind::Process;
    std::map<std::string, std::string>             global;
    std::map<int, std::map<std::string, std::string>> extruders;
    bool                                           any = false;
    for (const std::string &text : containers) {
        CuraSections c;
        if (!parse_cura_container(text, c))
            continue;
        if (const std::string *type = section_value(c, "metadata", "type"); type != nullptr && *type != "quality_changes")
            continue;
        any = true;
        const auto values = c.find("values");
        if (const std::string *position = section_value(c, "metadata", "position"); position != nullptr) {
            const auto index = number_of(*position);
            auto      &into  = extruders[index ? int(*index) : 0];
            if (values != c.end())
                into.insert(values->second.begin(), values->second.end());
            if (out.name.empty())
                if (const std::string *name = section_value(c, "general", "name"))
                    out.name = *name;
        } else {
            if (const std::string *name = section_value(c, "general", "name"))
                out.name = *name;
            if (const std::string *definition = section_value(c, "general", "definition"))
                out.machine = *definition;
            if (values != c.end())
                global.insert(values->second.begin(), values->second.end());
        }
    }
    if (!any) {
        error = "no Cura profile in the file";
        return false;
    }
    // Extruder 0 holds what the first extruder prints with; it wins over the
    // global stack, as in Cura.
    std::map<std::string, std::string> merged = global;
    if (const auto first = extruders.find(0); first != extruders.end())
        for (const auto &[key, value] : first->second)
            merged[key] = value;
    for (const auto &[position, values] : extruders)
        if (position != 0)
            for (const auto &[key, value] : values)
                if (const auto same = merged.find(key); same == merged.end() || same->second != value)
                    out.leave(key, LeftOut::OtherExtruder);
    out.name = clean_name(out.name);
    map_cura_process(merged, out);
    return true;
}

bool read_cura_profile(const std::string &path, ForeignPreset &out, std::string &error)
{
    std::vector<std::string> containers;
    mz_zip_archive           zip;
    mz_zip_zero_struct(&zip);
    if (open_zip_reader(&zip, path)) {
        // CuraProfileWriter: one entry per container, named by its id. All
        // entries together stay within MAX_TEXT, as a single file does.
        const mz_uint count = mz_zip_reader_get_num_files(&zip);
        size_t        total = 0;
        for (mz_uint i = 0; i < count && i < 64; ++i) {
            mz_zip_archive_file_stat stat;
            if (!mz_zip_reader_file_stat(&zip, i, &stat) || stat.m_is_directory)
                continue;
            if (stat.m_uncomp_size > MAX_TEXT - total) {
                close_zip_reader(&zip);
                error = "the archive holds more than a profile";
                return false;
            }
            size_t size = 0;
            void  *data = mz_zip_reader_extract_to_heap(&zip, i, &size, 0);
            if (data == nullptr)
                continue;
            total += size;
            if (total <= MAX_TEXT)
                containers.emplace_back(static_cast<const char *>(data), size);
            mz_free(data);
            if (total > MAX_TEXT) {
                close_zip_reader(&zip);
                error = "the archive holds more than a profile";
                return false;
            }
        }
        close_zip_reader(&zip);
    } else {
        // Cura 2.1 and earlier wrote one container as plain text.
        std::string text;
        if (!read_text(path, text)) {
            error = "the file could not be read";
            return false;
        }
        containers.push_back(std::move(text));
    }
    if (!cura_profile_from_containers(containers, out, error))
        return false;
    if (out.name.empty())
        out.name = clean_name(stem_of(path, ".curaprofile"));
    return true;
}

bool cura_material_from_xml(const std::string &xml, const std::string &printer_model, double nozzle_diameter,
                            ForeignPreset &out, std::string &error)
{
    out        = ForeignPreset();
    out.format = ForeignFormat::CuraMaterial;
    out.kind   = ForeignPreset::Kind::Filament;
    pt::ptree tree;
    try {
        std::istringstream in(xml);
        pt::read_xml(in, tree, pt::xml_parser::no_comments | pt::xml_parser::trim_whitespace);
    } catch (const std::exception &e) {
        error = e.what();
        return false;
    }
    const auto root = tree.get_child_optional("fdmmaterial");
    if (!root) {
        error = "no fdmmaterial element";
        return false;
    }
    const std::string brand    = boost::algorithm::trim_copy(root->get<std::string>("metadata.name.brand", ""));
    const std::string material = boost::algorithm::trim_copy(root->get<std::string>("metadata.name.material", ""));
    const std::string colour   = boost::algorithm::trim_copy(root->get<std::string>("metadata.name.color", ""));
    out.material               = material;
    // "Generic PLA", "Ultimaker PLA Black": Cura leaves the colour "Generic"
    // out of the name it shows.
    std::vector<std::string> words;
    if (!brand.empty())
        words.push_back(brand);
    if (!material.empty())
        words.push_back(material);
    if (!colour.empty() && !boost::algorithm::iequals(colour, "Generic"))
        words.push_back(colour);
    out.name = clean_name(boost::algorithm::join(words, " "));
    if (out.name.empty()) {
        error = "material without a name";
        return false;
    }
    if (!brand.empty())
        out.take("filament_vendor", brand, "brand");
    const std::string code = boost::algorithm::trim_copy(root->get<std::string>("metadata.color_code", ""));
    if (hex_colour(code))
        out.take("default_filament_colour", boost::algorithm::to_upper_copy(code), "color_code");
    if (const auto density = number_of(root->get<std::string>("properties.density", "")))
        out.take("filament_density", text_of(*density), "density");
    if (const auto diameter = number_of(root->get<std::string>("properties.diameter", ""))) {
        out.diameter = *diameter;
        out.take("filament_diameter", text_of(*diameter), "diameter");
    }

    // The settings for every machine, then those of the machine block that
    // names the printer, then those of its nozzle. Blocks for other machines
    // do not apply and are not reported.
    std::vector<std::pair<std::string, std::string>> settings;
    if (const auto all = root->get_child_optional("settings")) {
        collect_settings(*all, settings);
        for (const auto &block : *all) {
            if (block.first != "machine" || printer_model.empty())
                continue;
            bool ours = false;
            for (const auto &id : block.second)
                if (id.first == "machine_identifier" && same_machine(id.second.get<std::string>("<xmlattr>.product", ""), printer_model))
                    ours = true;
            if (!ours)
                continue;
            out.for_printer = true;
            out.machine     = printer_model;
            collect_settings(block.second, settings);
            if (nozzle_diameter > 0.)
                for (const auto &hotend : block.second) {
                    if (hotend.first != "hotend")
                        continue;
                    const std::string id = hotend.second.get<std::string>("<xmlattr>.id", "");
                    if (!hotend_for_nozzle(id, nozzle_diameter) ||
                        boost::algorithm::iequals(setting_in(hotend.second, "hardware compatible"), "no"))
                        continue;
                    collect_settings(hotend.second, settings);
                    out.machine += " / " + id;
                    break;
                }
            break;
        }
    }
    map_cura_material(settings, out);
    return true;
}

bool read_cura_material(const std::string &path, const std::string &printer_model, double nozzle_diameter,
                        ForeignPreset &out, std::string &error)
{
    std::string text;
    if (!read_text(path, text)) {
        error = "the file could not be read";
        return false;
    }
    return cura_material_from_xml(text, printer_model, nozzle_diameter, out, error);
}

bool makerbot_print_preset_from_json(const std::string &text, ForeignPreset &out, std::string &error)
{
    out        = ForeignPreset();
    out.format = ForeignFormat::MakerBotPrint;
    out.kind   = ForeignPreset::Kind::Process;
    json doc;
    try {
        doc = json::parse(text);
    } catch (const std::exception &e) {
        error = e.what();
        return false;
    }
    // printSettingsStore.onWritePreset(): { version, name, settings }.
    if (!doc.is_object() || !doc.contains("settings") || !doc["settings"].is_object()) {
        error = "no settings in the file";
        return false;
    }
    if (doc.contains("name") && doc["name"].is_string())
        out.name = boost::algorithm::trim_copy(doc["name"].get<std::string>());
    out.name = clean_name(out.name);
    for (auto it = doc["settings"].begin(); it != doc["settings"].end(); ++it)
        map_makerbot(it.key(), it.value(), out);
    return true;
}

bool read_makerbot_print_preset(const std::string &path, ForeignPreset &out, std::string &error)
{
    std::string text;
    if (!read_text(path, text)) {
        error = "the file could not be read";
        return false;
    }
    if (!makerbot_print_preset_from_json(text, out, error))
        return false;
    if (out.name.empty())
        out.name = clean_name(stem_of(path, ".printmode"));
    return true;
}

std::string foreign_preset_json(ForeignPreset &preset, const DynamicPrintConfig &base_config, const std::string &name,
                                const std::string &base_name, const std::string &printer, const std::string &condition)
{
    // A bed temperature goes into the plate temperatures the base heats --
    // into all of them where it heats none.
    if (preset.bed_temperature) {
        std::vector<std::string> plates;
        bool                     heated = false;
        for (const std::string &key : base_config.keys()) {
            if (!boost::algorithm::ends_with(key, "_plate_temp") && !boost::algorithm::ends_with(key, "_plate_temp_initial_layer"))
                continue;
            const auto *temperature = base_config.option<ConfigOptionInts>(key);
            if (temperature == nullptr)
                continue;
            plates.push_back(key);
            heated |= !temperature->values.empty() && temperature->values.front() > 0;
        }
        for (const std::string &key : plates) {
            const auto *temperature = base_config.option<ConfigOptionInts>(key);
            if (heated && (temperature->values.empty() || temperature->values.front() <= 0))
                continue;
            preset.take(key, int_text(*preset.bed_temperature), "heated bed temperature", true);
        }
    }
    json doc                     = json::object();
    doc[BBL_JSON_KEY_NAME]       = name;
    doc[BBL_JSON_KEY_INHERITS]   = base_name;
    doc[BBL_JSON_KEY_FROM]       = "User";
    doc[BBL_JSON_KEY_VERSION]    = "1.0.0.0";
    if (preset.kind == ForeignPreset::Kind::Process)
        doc["print_settings_id"] = name;
    else
        doc["filament_settings_id"] = json::array({name});
    doc["compatible_printers"]           = printer.empty() ? json::array() : json::array({printer});
    doc["compatible_printers_condition"] = printer.empty() ? condition : std::string();

    for (auto it = preset.values.begin(); it != preset.values.end();) {
        const std::string     &key    = it->first;
        const ConfigOptionDef *def    = print_config_def.get(key);
        const ConfigOption    *option = base_config.option(key);
        if (def == nullptr || option == nullptr) {
            preset.leave(it->second.from, LeftOut::NoCounterpart);
            it = preset.values.erase(it);
            continue;
        }
        bool fits = true;
        if (def->type != coString && def->type != coStrings) {
            std::unique_ptr<ConfigOption> probe(option->clone());
            fits = probe->deserialize(it->second.value);
        }
        if (fits && (def->type == coEnum || def->type == coEnums) && !def->enum_values.empty())
            fits = std::find(def->enum_values.begin(), def->enum_values.end(), it->second.value) != def->enum_values.end();
        if (!fits) {
            BOOST_LOG_TRIVIAL(info) << "foreign preset " << preset.name << ": " << key << " does not take \"" << it->second.value
                                    << "\" (from " << it->second.from << ")";
            preset.leave(it->second.from, LeftOut::BadValue);
            it = preset.values.erase(it);
            continue;
        }
        if (option->is_vector()) {
            // As many values as the base has: one per extruder variant or
            // filament, which the inheriting preset must not change.
            const size_t count = std::max<size_t>(1, static_cast<const ConfigOptionVectorBase *>(option)->size());
            doc[key]           = json::array();
            for (size_t i = 0; i < count; ++i)
                doc[key].push_back(it->second.value);
        } else
            doc[key] = it->second.value;
        ++it;
    }
    return doc.dump(4);
}

} // namespace Slic3r
