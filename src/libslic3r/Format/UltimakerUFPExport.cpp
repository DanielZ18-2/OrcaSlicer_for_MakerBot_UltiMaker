#include "UltimakerUFPExport.hpp"
#include "GCodeArchiveUtils.hpp"

#include <miniz.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <locale>
#include <sstream>
#include <fstream>
#include <string>
#include <vector>

#include <boost/algorithm/string.hpp>
#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>

namespace Slic3r {
namespace UltimakerUFPExport {

// Generic, vendor-neutral helper functions (see GCodeArchiveUtils.hpp) -
// visible only in this translation unit, no dependency on
// Format/MakerBotExport.* irgendeiner Art.
using namespace GCodeArchiveUtils;

// -- Public: archive extension helper ----------------------------------------

std::string get_archive_extension(GCodeFlavor flavor)
{
    return (flavor == gcfGriffin || flavor == gcfCheetah) ? ".ufp" : ".gcode";
}

// -- Internal: minimal, UltiMaker-eigener G-code-Header-Parser --------------
//
// Deliberately NOT identical to MakerBotExport.cpp's parse_header() - this
// module needs only a small subset of the fields (no tool_type, no
// Birdwing retraction/speed profiles etc.) and should stay completely independent of the
// MakerBot module, even though both read the same Orca comment style.

struct GriffinSourceData
{
    double first_layer_temp   = 215.0;
    double layer_height       = 0.20;
    // The first value of "; filament_diameter = ..." in the config block;
    // 0 without the block (see sliced_filament_diameter()).
    double filament_diameter  = 0.0;
    double filament_density   = 1.24;
    int    duration_s         = 0;
    int    num_layers         = 0;
    double total_filament_mm  = 0.0;
    // Per extruder instead of one scalar for every train. Measured on a
    // Method X dual export: nozzle_temperature_initial_layer = 245,240 yet
    // train 1 received 245; filament used [cm3] = 9.36, 9.10 yet train 1
    // received 0.0.
    std::vector<double> first_layer_temps;   // fallback, see build_griffin_header
    std::vector<double> volume_used_mm3;     // from "filament used [cm3]", x1000
    // "; first_layer_bed_temperature = N" from the config block: the first
    // layer bed temperature GCode::_do_export() chose for the plate: the
    // highest or that of the first extruder to print, as
    // bed_temperature_formula says. -1: not in the file.
    int first_layer_bed_temp = -1;
    // The box of the extruding moves, in the coordinates of the file: what
    // CuraEngine writes as PRINT.SIZE (gcodeExport.cpp, total_bounding_box_).
    bool   has_extrusion_box = false;
    double box_min[3] = {0., 0., 0.};
    double box_max[3] = {0., 0., 0.};
    // Per extruder from the footer: "filament used [mm]", "filament used [g]"
    // and "filament cost", for the slice metadata.
    std::vector<double> length_mm, weight_g, cost;
    // The objects of the print, once per instance, from the label lines
    // "; printing object <name> id:<id> copy <n>" (gcode_label_objects).
    std::vector<std::string> objects;
};

// Splits "245,240" or "9.36, 9.10" into a list. Orca writes multi-value
// settings comma- or semicolon-separated into the G-code footer.
static std::vector<double> parse_double_list(const std::string& s)
{
    std::vector<double> out;
    std::string cur;
    for (char c : s) {
        if (c == ',' || c == ';') {
            boost::algorithm::trim(cur);
            if (!cur.empty()) out.push_back(parse_double_safe(cur, 0.0));
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    boost::algorithm::trim(cur);
    if (!cur.empty()) out.push_back(parse_double_safe(cur, 0.0));
    return out;
}


static GriffinSourceData parse_griffin_source_data(const std::string& gcode_path)
{
    const ScopedCNumericLocale locale_guard; // see GCodeArchiveUtils.hpp
    GriffinSourceData d;

    // boost::nowide: the path is UTF-8, also on Windows (umlauts in a user name).
    boost::nowide::ifstream gf(gcode_path);
    if (!gf.is_open()) return d;

    // Position and modes while reading: absolute XYZ (G90) and absolute E
    // (M82) until the file says otherwise.
    double pos[4]  = {0., 0., 0., 0.}; // X Y Z E
    bool   rel_xyz = false;
    bool   rel_e   = false;
    static const std::string axes = "XYZE";
    // The words X, Y, Z and E of a command line, without its comment.
    auto read_words = [](const std::string& l, double (&v)[4], bool (&has)[4]) {
        std::istringstream in(l.substr(0, l.find(';')));
        std::string        w;
        in >> w; // the command itself
        while (in >> w)
            if (const size_t a = axes.find(w[0]); a != std::string::npos) {
                v[a]   = parse_double_safe(w.substr(1), 0.0);
                has[a] = true;
            }
    };
    auto include = [&d](const double (&p)[4]) {
        for (int i = 0; i < 3; ++i) {
            d.box_min[i] = d.has_extrusion_box ? std::min(d.box_min[i], p[i]) : p[i];
            d.box_max[i] = d.has_extrusion_box ? std::max(d.box_max[i], p[i]) : p[i];
        }
        d.has_extrusion_box = true;
    };

    std::vector<std::string> instances; // " id:<id> copy <n>" of the objects seen
    std::string line;
    while (std::getline(gf, line)) {
        // -- G0/G1: filament and the box of the extruding moves ----------
        // Not G10/G11 (firmware retraction) or other G1x commands.
        if (line.size() >= 2 && line[0] == 'G' && (line[1] == '0' || line[1] == '1') &&
            (line.size() == 2 || line[2] == ' ' || line[2] == '\t' || line[2] == ';')) {
            double v[4]   = {0., 0., 0., 0.};
            bool   has[4] = {false, false, false, false};
            read_words(line, v, has);
            const double e_delta = has[3] ? (rel_e ? v[3] : v[3] - pos[3]) : 0.0;
            // Relative E: retractions are negative and have to be netted out,
            // otherwise every prime move would count as extra filament.
            // Measured on spielpruefer_40mm_ABS: 3680.82 mm reported, 976.82 mm real.
            d.total_filament_mm += e_delta;
            double next[4];
            for (int i = 0; i < 4; ++i)
                next[i] = !has[i] ? pos[i] : (i == 3 ? (rel_e ? pos[i] : 0.) : (rel_xyz ? pos[i] : 0.)) + v[i];
            if (e_delta > 0.0 && (has[0] || has[1])) {
                include(pos);
                include(next);
            }
            std::copy(std::begin(next), std::end(next), std::begin(pos));
            continue;
        }
        if (line.rfind("G90", 0) == 0) { rel_xyz = false; continue; }
        if (line.rfind("G91", 0) == 0) { rel_xyz = true;  continue; }
        if (line.rfind("M82", 0) == 0) { rel_e = false;   continue; }
        if (line.rfind("M83", 0) == 0) { rel_e = true;    continue; }
        if (line.rfind("G92", 0) == 0) {
            double v[4]   = {0., 0., 0., 0.};
            bool   has[4] = {false, false, false, false};
            read_words(line, v, has);
            for (int i = 0; i < 4; ++i)
                if (has[i])
                    pos[i] = v[i];
            continue;
        }

        // -- Object labels: the names for UFP_Global.json ----------------
        if (line.rfind("; printing object ", 0) == 0) {
            const std::string rest = line.substr(18);
            const size_t      at   = rest.rfind(" id:");
            if (at != std::string::npos && std::find(instances.begin(), instances.end(), rest.substr(at)) == instances.end()) {
                instances.push_back(rest.substr(at));
                d.objects.push_back(rest.substr(0, at));
            }
            continue;
        }

        // -- Settings-Kommentare ------------------------------------------
        if (line.empty() || line[0] != ';') continue;

        if (line.find("thumbnail begin") != std::string::npos) {
            while (std::getline(gf, line) && line.find("thumbnail end") == std::string::npos) {}
            continue;
        }

        std::string comment = line.substr(1);
        boost::algorithm::trim(comment);

        size_t sep = comment.find('=');
        if (sep == std::string::npos) sep = comment.find(':');
        if (sep == std::string::npos) continue;

        std::string key = comment.substr(0, sep);
        std::string val = comment.substr(sep + 1);

        const size_t paren = key.find('(');
        if (paren != std::string::npos) key = key.substr(0, paren);

        boost::algorithm::trim(key);
        boost::algorithm::trim(val);
        boost::algorithm::to_lower(key);

        if      (key == "nozzle_temperature_initial_layer" || key == "first_layer_temperature")
                                                {
            d.first_layer_temp  = parse_double_safe(val, d.first_layer_temp);
            {
                std::vector<double> lst = parse_double_list(val);
                if (!lst.empty()) d.first_layer_temps = lst;
            }
        }
        else if (key == "layer_height")        d.layer_height       = parse_double_safe(val, d.layer_height);
        else if (key == "first_layer_bed_temperature")
                                                d.first_layer_bed_temp = parse_int_safe(val, d.first_layer_bed_temp);
        else if (key == "filament_diameter")   d.filament_diameter  = parse_double_safe(val, d.filament_diameter);
        else if (key == "filament_density")    d.filament_density   = parse_double_safe(val, d.filament_density);
        else if (key == "total layer number")  d.num_layers         = parse_int_safe(val, d.num_layers);
        else if (key.find("estimated printing time") != std::string::npos)
                                                d.duration_s         = std::max(d.duration_s, hms_to_seconds(val));
        else if (key == "nozzle_temperature") {
            // Fallback only; the authoritative source is PrintConfig.
            if (d.first_layer_temps.empty()) {
                std::vector<double> lst = parse_double_list(val);
                if (!lst.empty()) d.first_layer_temps = lst;
            }
        }
        else if (key == "filament used [cm3]") {
            // Orca already computed this per extruder - more accurate than
            // deriving it from a single filament diameter.
            std::vector<double> lst = parse_double_list(val);
            d.volume_used_mm3.clear();
            for (double v : lst) d.volume_used_mm3.push_back(v * 1000.0);
        }
        else if (key == "filament used [mm]") d.length_mm = parse_double_list(val);
        else if (key == "filament used [g]")  d.weight_g  = parse_double_list(val);
        else if (key == "filament cost")      d.cost      = parse_double_list(val);
    }
    return d;
}

// The GUID of the generic UltiMaker material that filament i is, for
// EXTRUDER_TRAIN.<n>.MATERIAL.GUID as CuraEngine writes it (gcodeExport.cpp,
// getFileHeader). From Ultimaker/fdm_materials 5.14.0 (CC0),
// generic_<material>.xml.fdm_material, all 2.85 mm. Only for the fork's
// "Generic" filaments of 2.85 mm whose type has a counterpart there; CoPE
// (CPE is not shown to be the same), other vendors and 1.75 mm get none.
static const char* generic_material_guid(const PrintConfig& config, size_t i)
{
    static const std::pair<const char*, const char*> guids[] = {
        {"PLA", "506c9f0d-e3aa-4bd4-b2d2-23e2425b1aa9"},   {"ABS", "60636bb4-518f-42e7-8237-fe77b194ebe0"},
        {"ASA", "50361850-7d30-404d-943e-a3166dc11be2"},   {"PETG", "1cbfaeb3-1906-4b26-b2e7-6f777a8c197a"},
        {"PA", "28fb4162-db74-49e1-9008-d05f1e8bef5c"},    {"PP", "aa22e9c7-421f-4745-afc2-81851694394a"},
        {"PVA", "86a89ceb-4159-47f6-ab97-e9953803d70f"},   {"TPU", "1d52b2be-a3a2-41de-a8b1-3bcdb5618695"},
        {"BVOH", "9d9527bf-7087-4f67-9fac-c79bb5816795"},  {"PA-CF", "bd66b243-9d50-4e12-bfc3-51c874fca16a"},
    };
    if (i >= config.filament_type.values.size() || i >= config.filament_vendor.values.size() ||
        i >= config.filament_diameter.values.size())
        return nullptr;
    if (!boost::algorithm::iequals(config.filament_vendor.values[i], "Generic") ||
        std::abs(config.filament_diameter.values[i] - 2.85) > 0.1)
        return nullptr;
    for (const auto& [type, guid] : guids)
        if (config.filament_type.values[i] == type)
            return guid;
    return nullptr;
}

// The diameter of the filament the E values of the G-code are lengths of:
// the one the file's config block names, without that block the first
// filament's of the print's configuration. Only a G-code without its totals
// ("filament used [cm3]" and "[g]") needs it, as after a post-processing
// script that strips the comments; a fixed 1.75 mm stood in for the missing
// block before, 38 % of the 2.85 mm filament's cross section.
static double sliced_filament_diameter(const PrintConfig& config, const GriffinSourceData& d)
{
    if (d.filament_diameter > 0.0)
        return d.filament_diameter;
    return config.filament_diameter.values.empty() ? 0.0 : config.filament_diameter.values.front();
}

// -- Griffin-Header (von libCharon zwingend verlangt) ------------------------
//
// Replaces the earlier placeholder implementation, never called here,
// of this class, AND the separate one living in the MakerBot module,
// pack_ufp() stopgap (which used a wrong OPC relationship type and
// wrote no Griffin header at all). Every field written here is 1:1
// aligned to __validateGriffinHeader() in libCharon's GCodeFile.py -
// empirically tested against a Python reimplementation of this validation
// (single- AND dual-extruder case, both pass the check).
//
// Reference: Ultimaker/libCharon (GCodeFile.py) and Ultimaker/Cura
// (plugins/UFPWriter/UFPWriter.py), as of June 2026 ("Cura 5.12").

struct GriffinBBox
{
    double min_x =  std::numeric_limits<double>::infinity();
    double max_x = -std::numeric_limits<double>::infinity();
    double min_y =  std::numeric_limits<double>::infinity();
    double max_y = -std::numeric_limits<double>::infinity();
    double min_z =  std::numeric_limits<double>::infinity();
    double max_z = -std::numeric_limits<double>::infinity();

    void update(double x, double y, double z)
    {
        min_x = std::min(min_x, x); max_x = std::max(max_x, x);
        min_y = std::min(min_y, y); max_y = std::max(max_y, y);
        min_z = std::min(min_z, z); max_z = std::max(max_z, z);
    }
};

static std::string build_griffin_header(
    const PrintConfig&       config,
    const GriffinSourceData& d,
    const GriffinBBox&       bbox)
{
    std::string machine = "ultimaker3"; // generischer, breit kompatibler Fallback
    if (const auto* opt = config.option("printer_model"))
        if (const auto* s = dynamic_cast<const ConfigOptionString*>(opt))
            if (!s->value.empty()) machine = s->value;
    // Cura writes the machine_name of its definitions, which kept the old
    // spelling: "Ultimaker S5", "Ultimaker 3 Extended", "Ultimaker Factor 4+"
    // (resources/definitions/ultimaker_*.def.json). printer_model says
    // "UltiMaker S5".
    if (boost::algorithm::starts_with(machine, "UltiMaker "))
        machine.replace(0, 9, "Ultimaker");

    // Only the extruders the print uses get a train, as in CuraEngine
    // (gcodeExport.cpp, getFileHeader: extruder_is_used). Without the amounts
    // per extruder, the first one.
    auto extruder_used = [&d](size_t i) {
        return d.volume_used_mm3.empty() ? i == 0 : i < d.volume_used_mm3.size() && d.volume_used_mm3[i] > 0.0;
    };

    // The first layer bed temperature of the current plate. PrintConfig has
    // no option "first_layer_bed_temperature" or "bed_temperature" -- both
    // exist only as G-code placeholders (TemperaturesConfigDef) -- so asking
    // for them gave 0 in every .ufp. The value in the config block is the one
    // the G-code itself heats the plate to. Without it, the plate's first
    // layer temperature from the configuration: the highest of the
    // filaments with bed_temperature_formula "highest", otherwise the first
    // filament's -- close to the G-code's choice, which looks only at the
    // filaments of the first layer.
    int bed_temp = 0; // 0 is valid per isAPositiveNumber() (>= 0)
    if (d.first_layer_bed_temp >= 0)
        bed_temp = d.first_layer_bed_temp;
    else if (const auto* opt = config.option(get_bed_temp_1st_layer_key(config.curr_bed_type.value)))
        if (const auto* v = dynamic_cast<const ConfigOptionInts*>(opt))
            if (!v->values.empty())
                bed_temp = config.bed_temperature_formula.value == BedTempFormula::btfHighestTemp ?
                               *std::max_element(v->values.begin(), v->values.end()) :
                               v->values.front();

    // Nozzle diameter per extruder for EXTRUDER_TRAIN.<n>.NOZZLE.DIAMETER.
    std::vector<double> nozzle_d = { 0.4 };
    if (const auto* opt = config.option("nozzle_diameter"))
        if (const auto* v = dynamic_cast<const ConfigOptionFloats*>(opt))
            if (!v->values.empty()) nozzle_d = v->values;

    const double volume_used_mm3 =
        3.14159265358979323846 * std::pow(sliced_filament_diameter(config, d) / 2.0, 2) * d.total_filament_mm;

    std::ostringstream hdr;
    hdr.imbue(std::locale::classic()); // numbers ALWAYS in dot format - see GCodeArchiveUtils.hpp
    hdr << ";START_OF_HEADER\n";
    hdr << ";HEADER_VERSION:0.1\n";
    // Cheetah is Griffin plus M214/M215 - Cura itself labels the enum
    // entry "Griffin+Cheetah". Same header structure, different name.
    hdr << ";FLAVOR:"
        << (config.gcode_flavor == gcfCheetah ? "Cheetah" : "Griffin")
        << "\n";
    hdr << ";GENERATOR.NAME:OrcaSlicer\n";
    hdr << ";GENERATOR.VERSION:" << SLIC3R_VERSION << "\n";
    hdr << ";GENERATOR.BUILD_DATE:" << build_iso_date_today() << "\n";
    hdr << ";TARGET_MACHINE.NAME:" << machine << "\n";
    hdr << ";PRINT.TIME:" << d.duration_s << "\n";
    hdr << ";PRINT.SIZE.MIN.X:" << bbox.min_x << "\n";
    hdr << ";PRINT.SIZE.MIN.Y:" << bbox.min_y << "\n";
    hdr << ";PRINT.SIZE.MIN.Z:" << bbox.min_z << "\n";
    hdr << ";PRINT.SIZE.MAX.X:" << bbox.max_x << "\n";
    hdr << ";PRINT.SIZE.MAX.Y:" << bbox.max_y << "\n";
    hdr << ";PRINT.SIZE.MAX.Z:" << bbox.max_z << "\n";
    hdr << ";BUILD_PLATE.INITIAL_TEMPERATURE:" << bed_temp << "\n";
    // The chamber goes in the header, as CuraEngine writes it for machines
    // with a heated build volume; UltiMaker printers get no M141/M191 from
    // Cura (gcodeExport.cpp, writeBuildVolumeTemperatureCommand) and none
    // from GCodeWriter. Written when a filament the print uses switches
    // chamber control on.
    int chamber = 0;
    for (size_t i = 0; i < config.chamber_temperature.values.size(); ++i)
        if (extruder_used(i) && i < config.activate_chamber_temp_control.values.size() &&
            config.activate_chamber_temp_control.values[i])
            chamber = std::max(chamber, config.chamber_temperature.values[i]);
    if (chamber > 0)
        hdr << ";BUILD_VOLUME.TEMPERATURE:" << chamber << "\n";
    // Initial temperature per extruder, straight from the configuration.
    // The config block is no reliable source for these: near its end it
    // has the compatibility line "; first_layer_temperature = N"
    // (GCode.cpp), one value for the first extruder to print, and
    // parse_griffin_source_data() lets it replace the list per extruder
    // read from nozzle_temperature_initial_layer before it.
    std::vector<int> cfg_first_temps;
    if (const auto* opt = config.option("nozzle_temperature_initial_layer"))
        if (const auto* v = dynamic_cast<const ConfigOptionInts*>(opt))
            cfg_first_temps = v->values;
    if (cfg_first_temps.empty())
        if (const auto* opt = config.option("nozzle_temperature"))
            if (const auto* v = dynamic_cast<const ConfigOptionInts*>(opt))
                cfg_first_temps = v->values;

    for (size_t i = 0; i < nozzle_d.size(); ++i) {
        if (!extruder_used(i))
            continue;
        double t_i = d.first_layer_temp;
        if (i < cfg_first_temps.size() && cfg_first_temps[i] > 0)
            t_i = static_cast<double>(cfg_first_temps[i]);
        else if (i < d.first_layer_temps.size() && d.first_layer_temps[i] > 0.0)
            t_i = d.first_layer_temps[i];
        double v_i = (i == 0) ? volume_used_mm3 : 0.0;
        if (i < d.volume_used_mm3.size())
            v_i = d.volume_used_mm3[i];
        hdr << ";EXTRUDER_TRAIN." << i << ".INITIAL_TEMPERATURE:" << t_i << "\n";
        hdr << ";EXTRUDER_TRAIN." << i << ".MATERIAL.VOLUME_USED:" << v_i << "\n";
        if (const char* guid = generic_material_guid(config, i))
            hdr << ";EXTRUDER_TRAIN." << i << ".MATERIAL.GUID:" << guid << "\n";
        hdr << ";EXTRUDER_TRAIN." << i << ".NOZZLE.DIAMETER:" << nozzle_d[i] << "\n";
    }
    hdr << ";END_OF_HEADER\n";
    return hdr.str();
}

// -- OPC-Containerstruktur ([Content_Types].xml + _rels) --------------------

static std::string build_ufp_content_types_xml(bool has_thumbnail)
{
    std::ostringstream xml;
    xml << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    xml << "<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\">\n";
    xml << "  <Default Extension=\"rels\" ContentType=\"application/vnd.openxmlformats-package.relationships+xml\"/>\n";
    xml << "  <Default Extension=\"gcode\" ContentType=\"text/x-gcode\"/>\n";
    if (has_thumbnail)
        xml << "  <Default Extension=\"png\" ContentType=\"image/png\"/>\n";
    xml << "  <Default Extension=\"json\" ContentType=\"application/json\"/>\n";
    xml << "</Types>\n";
    return xml.str();
}

static std::string build_ufp_root_rels_xml()
{
    // Der reale, von libCharon (OpenPackagingConvention.py) erwartete
    // Relationship type for the G-code part is ".../relationships/gcode".
    std::ostringstream xml;
    xml << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    xml << "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">\n";
    xml << "  <Relationship Id=\"rel0\" Type=\"http://schemas.ultimaker.org/package/2018/relationships/gcode\" Target=\"/3D/model.gcode\"/>\n";
    // The package's global metadata, as libCharon relates it
    // (OpenPackagingConvention.py, _writeMetadata: opc_metadata).
    xml << "  <Relationship Id=\"rel1\" Type=\"http://schemas.ultimaker.org/package/2018/relationships/opc_metadata\" Target=\"/Metadata/UFP_Global.json\"/>\n";
    xml << "</Relationships>\n";
    return xml.str();
}

// The generator line, "; generated by OrcaSlicer ... on 2026-11-09 at
// 12:34:56" (local time), carries two colons in its time of day, and more
// than one colon in a line makes UltiMaker printers crash. UltiMaker::upload()
// rewrites the line of a plain G-code for that reason
// (makeGriffinCompatible()), but sends a package unchanged, so the package
// gets the line already rewritten: colons become dashes, as there.
static void make_generator_line_griffin_safe(std::string& gcode)
{
    static const std::string prefix = "; generated by OrcaSlicer";
    size_t start = gcode.compare(0, prefix.size(), prefix) == 0 ? 0 : gcode.find("\n" + prefix);
    if (start == std::string::npos)
        return;
    if (start != 0)
        ++start; // past the newline
    const size_t end = gcode.find('\n', start);
    std::replace(gcode.begin() + start, end == std::string::npos ? gcode.end() : gcode.begin() + end, ':', '-');
}

static std::string build_ufp_model_rels_xml()
{
    std::ostringstream xml;
    xml << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    xml << "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">\n";
    xml << "  <Relationship Id=\"rel0\" Type=\"http://schemas.openxmlformats.org/package/2006/relationships/metadata/thumbnail\" Target=\"/Metadata/thumbnail.png\"/>\n";
    xml << "</Relationships>\n";
    return xml.str();
}

// The parts of a .ufp under the names Cura gives them, with a leading slash
// ("/3D/model.gcode"). Cura writes the package through libCharon
// (OpenPackagingConvention.py), whose part names keep the slash, and libCharon
// reads a package back only under such names: _readRels opens every .rels
// part as "/" + its name, UltimakerFormatPackage looks up "/3D/model.gcode".
// A package without the slash fails there at once (KeyError "There is no item
// named '/_rels/.rels'"), and libCharon is the file metadata service of the
// UltiMaker printers (service/charon.service, WantedBy=griffin.target).
// miniz refuses a leading slash (mz_zip_writer_validate_archive_name), so each
// part goes in under a '#' of the same length, which then becomes '/' in the
// local header and in the central directory; a name is not part of the CRC.
// The file is written through boost::nowide, so a path with umlauts works on
// Windows as well (miniz opens a path with fopen).
static bool write_ufp_archive(const std::string& out_path,
                              const std::vector<std::pair<std::string, std::string>>& entries)
{
    mz_zip_archive zip;
    mz_zip_zero_struct(&zip);
    if (!mz_zip_writer_init_heap(&zip, 0, 0))
        return false;
    for (const auto& e : entries)
        if (!mz_zip_writer_add_mem(&zip, ("#" + e.first).c_str(), e.second.data(), e.second.size(), MZ_DEFAULT_COMPRESSION)) {
            mz_zip_writer_end(&zip);
            return false;
        }
    void*      heap      = nullptr;
    size_t     heap_size = 0;
    const bool finalized = mz_zip_writer_finalize_heap_archive(&zip, &heap, &heap_size) != 0;
    mz_zip_writer_end(&zip);
    if (!finalized || heap == nullptr)
        return false;
    std::string bytes(static_cast<const char*>(heap), heap_size);
    mz_free(heap);

    mz_zip_archive reader;
    mz_zip_zero_struct(&reader);
    if (!mz_zip_reader_init_mem(&reader, bytes.data(), bytes.size(), 0))
        return false;
    const mz_uint count = mz_zip_reader_get_num_files(&reader);
    bool          named = count == entries.size();
    for (mz_uint i = 0; i < count && named; ++i) {
        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(&reader, i, &st)) {
            named = false;
            break;
        }
        // The name follows the 30 byte local file header and the 46 byte
        // central directory header (ZIP APPNOTE 4.3.7 and 4.3.12).
        const size_t at[2] = {size_t(st.m_local_header_ofs) + 30,
                              size_t(reader.m_central_directory_file_ofs + st.m_central_dir_ofs) + 46};
        for (const size_t o : at)
            if (o < bytes.size() && bytes[o] == '#')
                bytes[o] = '/';
            else
                named = false;
    }
    mz_zip_reader_end(&reader);
    if (!named)
        return false;
    boost::nowide::ofstream out(out_path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), std::streamsize(bytes.size()));
    out.close();
    return bool(out);
}

// -- Public entry point -------------------------------------------------------

std::string pack_to_archive(const std::string& gcode_path, const PrintConfig& config)
{
    if (config.gcode_flavor != gcfGriffin && config.gcode_flavor != gcfCheetah)
        return {}; // not our flavor - nothing to do

    namespace fs = boost::filesystem;

    const fs::path gcode_p(gcode_path);
    const std::string archive_path = (gcode_p.parent_path() / (gcode_p.stem().string() + ".ufp")).string();

    // BUG FIX (2026-06-19): identical collision bug already fixed in
    // GPXExport::pack_to_archive (x3g/Legacy) and MakerBotExport::pack_to_archive
    // (Birdwing/.makerbot, Lava). When the export dialog already names the
    // target with the final ".ufp" extension, gcode_path and archive_path
    // collapse onto the same file. The code below used to read the G-code
    // into memory, write the UFP zip OVER that same path, and then
    // unconditionally fs::remove(gcode_path) - deleting the just-written
    // archive with no trace in the log (the try/catch swallows it silently).
    //
    // Fix: stage the source G-code aside to a distinct temp path whenever
    // the paths collide, exactly mirroring the other two modules.
    std::string gcode_source = gcode_path;
    bool used_temp_source = false;
    if (archive_path == gcode_path) {
        gcode_source = gcode_path + ".tmp_gcode_for_ufp";
        try {
            fs::rename(gcode_path, gcode_source);
            used_temp_source = true;
        } catch (const std::exception& e) {
            BOOST_LOG_TRIVIAL(warning) << "UltimakerUFPExport: could not stage temp G-code for "
                << gcode_path << ": " << e.what();
            return {};
        }
    }

    std::string gcode;
    {
        boost::nowide::ifstream f(gcode_source, std::ios::binary);
        if (!f.is_open()) {
            BOOST_LOG_TRIVIAL(error) << "UltimakerUFPExport: input G-code not found: " << gcode_source;
            if (used_temp_source) {
                try { fs::rename(gcode_source, gcode_path); } catch (...) {}
            }
            return {};
        }
        gcode.assign(std::istreambuf_iterator<char>(f), {});
    }

    const GriffinSourceData data = parse_griffin_source_data(gcode_source);
    const std::vector<ExtractedThumbnail> thumbnails = extract_gcode_thumbnails(gcode_source);

    // PRINT.SIZE: the box of the extruding moves in the file's coordinates.
    // The build volume centred on 0,0 that stood here gave negative minima on
    // the UltiMaker machines, whose origin is the front left corner
    // (printable_area 0x0 ... 330x240). Without any extrusion, CuraEngine's
    // own fallback, 0,0,0 to 10,10,10 (gcodeExport.cpp, getFileHeader).
    GriffinBBox bbox;
    if (data.has_extrusion_box) {
        bbox.update(data.box_min[0], data.box_min[1], data.box_min[2]);
        bbox.update(data.box_max[0], data.box_max[1], data.box_max[2]);
    } else {
        bbox.update(0.0, 0.0, 0.0);
        bbox.update(10.0, 10.0, 10.0);
    }

    const std::string griffin_header = build_griffin_header(config, data, bbox);
    make_generator_line_griffin_safe(gcode);
    const std::string full_gcode = griffin_header + gcode;

    const ExtractedThumbnail* thumb = choose_best_thumbnail(thumbnails, 320, 320);
    if (!thumb && !thumbnails.empty()) thumb = &thumbnails.front();

    // "material" in the form of Cura's slice metadata (cura/API/Interface/
    // Settings.py, getSliceMetadata): per extruder the length in m, the
    // weight in g and the cost. Cura's "global" and "extruder_<n>" hold
    // Cura's own setting names and stay out.
    nlohmann::json lengths = nlohmann::json::array(), weights = nlohmann::json::array(), costs = nlohmann::json::array();
    for (double mm : data.length_mm) lengths.push_back(mm / 1000.0);
    for (double g : data.weight_g) weights.push_back(g);
    for (double c : data.cost) costs.push_back(c);
    if (lengths.empty()) lengths.push_back(data.total_filament_mm / 1000.0);
    if (weights.empty())
        weights.push_back(extrusion_mass_g(data.total_filament_mm, sliced_filament_diameter(config, data), data.filament_density));
    nlohmann::json slicemeta;
    slicemeta["generator"]         = "OrcaSlicer";
    slicemeta["generator_version"] = SLIC3R_VERSION;
    slicemeta["material"]          = { {"length", lengths}, {"weight", weights}, {"cost", costs} };
    slicemeta["print_time_s"]      = data.duration_s;
    slicemeta["layer_height"]      = data.layer_height;

    // /Metadata/UFP_Global.json: the global metadata libCharon writes for
    // Cura, the list of the print's objects (UFPWriter.py, _writeObjectList:
    // "metadata/objects", one {"name": ...} each).
    nlohmann::json ufp_global;
    ufp_global["metadata"]["objects"] = nlohmann::json::array();
    for (const std::string& name : data.objects)
        ufp_global["metadata"]["objects"].push_back({{"name", name}});

    std::vector<std::pair<std::string, std::string>> entries;
    entries.emplace_back("[Content_Types].xml",       build_ufp_content_types_xml(thumb != nullptr));
    entries.emplace_back("_rels/.rels",                build_ufp_root_rels_xml());
    entries.emplace_back("3D/model.gcode",             full_gcode);
    entries.emplace_back("Cura/slicemetadata.json",    slicemeta.dump(4));
    entries.emplace_back("Metadata/UFP_Global.json",   ufp_global.dump(4, ' ', false, nlohmann::json::error_handler_t::replace));
    if (thumb) {
        entries.emplace_back("3D/_rels/model.gcode.rels", build_ufp_model_rels_xml());
        entries.emplace_back("Metadata/thumbnail.png",     thumb->png_bytes);
    }

    if (!write_ufp_archive(archive_path, entries)) {
        BOOST_LOG_TRIVIAL(error) << "UltimakerUFPExport: failed to write UFP archive: " << archive_path;
        if (used_temp_source) {
            try { fs::rename(gcode_source, gcode_path); } catch (...) {}
        }
        return {};
    }

    // gcode_source is now guaranteed to differ from archive_path - either it
    // was already distinct, or it is our temp staging file - so this can
    // never remove the archive we just wrote.
    try { fs::remove(gcode_source); } catch (...) {}

    BOOST_LOG_TRIVIAL(info) << "UltimakerUFPExport: UFP archive created: " << archive_path
        << " [" << data.duration_s << "s, " << data.total_filament_mm << "mm filament, Griffin header included]";
    return archive_path;
}

// -- UltiGCode head (UltiMaker 2 family) --------------------------------------
//
// Measured on Cura 5.13.0's file for the UltiMaker 2+ (2025_20mm_Cube):
//   ;FLAVOR:UltiGCode  ;TIME:2882  ;MATERIAL:3306  ;MATERIAL2:0
//   ;NOZZLE_DIAMETER:0.4  ;MINX..;MAXZ  ;TARGET_MACHINE.NAME  ;Generated with
// TIME in seconds, MATERIAL in mm3 per extruder: the file's last E, 3306.66,
// is the same amount. Written here are the lines the firmware reads: the
// dialect from the first line, the print screen and the extruders to heat
// from the first lines. The MIN/MAX lines are the box of the extruding moves,
// as for PRINT.SIZE in the Griffin header; without any extrusion they are left
// out, a wrong box being worse than none.

bool add_ultigcode_header(const std::string& gcode_path, const PrintConfig& config)
{
    if (config.gcode_flavor != gcfUltiGCode)
        return false;

    std::string gcode;
    {
        boost::nowide::ifstream f(gcode_path, std::ios::binary);
        if (!f.is_open()) {
            BOOST_LOG_TRIVIAL(error) << "UltimakerUFPExport: G-code for the UltiGCode head not found: " << gcode_path;
            return false;
        }
        gcode.assign(std::istreambuf_iterator<char>(f), {});
    }
    static const std::string flavor_line = ";FLAVOR:UltiGCode\n";
    if (boost::algorithm::starts_with(gcode, flavor_line))
        return true; // written before -- never a second head

    const GriffinSourceData d = parse_griffin_source_data(gcode_path);

    double nozzle = 0.4;
    if (const auto* opt = config.option("nozzle_diameter"))
        if (const auto* v = dynamic_cast<const ConfigOptionFloats*>(opt))
            if (!v->values.empty()) nozzle = v->values.front();
    std::string machine;
    if (const auto* opt = config.option("printer_model"))
        if (const auto* s = dynamic_cast<const ConfigOptionString*>(opt))
            machine = s->value;
    auto material = [&d](size_t i) -> long {
        return i < d.volume_used_mm3.size() ? std::lround(d.volume_used_mm3[i]) : 0L;
    };
    // The firmware heats, primes and converts mm3 to mm only for an extruder
    // whose ;MATERIAL is at least 1. Without the amount (no "filament used
    // [cm3]", say a post-processing script removed the comments) the head
    // would start a cold print fed in mm3 as mm -- no head then, and no file.
    if (material(0) < 1) {
        BOOST_LOG_TRIVIAL(error) << "UltimakerUFPExport: no amount of material for extruder 1 in " << gcode_path
                                 << " (\"filament used [cm3]\"), no UltiGCode head";
        return false;
    }

    std::ostringstream hdr;
    hdr.imbue(std::locale::classic()); // numbers ALWAYS in dot format - see GCodeArchiveUtils.hpp
    hdr << flavor_line;
    hdr << ";TIME:" << d.duration_s << "\n";
    hdr << ";MATERIAL:" << material(0) << "\n";
    hdr << ";MATERIAL2:" << material(1) << "\n";
    hdr << ";NOZZLE_DIAMETER:" << nozzle << "\n";
    if (d.has_extrusion_box) {
        hdr << ";MINX:" << d.box_min[0] << "\n;MINY:" << d.box_min[1] << "\n;MINZ:" << d.box_min[2] << "\n";
        hdr << ";MAXX:" << d.box_max[0] << "\n;MAXY:" << d.box_max[1] << "\n;MAXZ:" << d.box_max[2] << "\n";
    }
    if (!machine.empty())
        hdr << ";TARGET_MACHINE.NAME:" << machine << "\n";

    // Next to the file first, then over it: a failed write leaves the old file.
    const std::string temp_path = gcode_path + ".ultigcode_head";
    {
        boost::nowide::ofstream out(temp_path, std::ios::binary | std::ios::trunc);
        out << hdr.str() << gcode;
        out.close();
        if (!out) {
            BOOST_LOG_TRIVIAL(error) << "UltimakerUFPExport: could not write " << temp_path;
            boost::system::error_code ec;
            boost::filesystem::remove(temp_path, ec);
            return false;
        }
    }
    boost::system::error_code ec;
    boost::filesystem::rename(temp_path, gcode_path, ec);
    if (ec) {
        BOOST_LOG_TRIVIAL(error) << "UltimakerUFPExport: could not replace " << gcode_path << ": " << ec.message();
        boost::filesystem::remove(temp_path, ec);
        return false;
    }
    BOOST_LOG_TRIVIAL(info) << "UltimakerUFPExport: UltiGCode head written to " << gcode_path << " ["
                            << d.duration_s << "s, " << material(0) << " mm3]";
    return true;
}

} // namespace UltimakerUFPExport
} // namespace Slic3r
