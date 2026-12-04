#pragma once
#include "Point.hpp"
#include <math.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <vector>
#include <utility>
#include <memory>
#define calib_pressure_advance_dd

#include "GCodeWriter.hpp"
#include "PrintConfig.hpp"
#include "BoundingBox.hpp"
#include "CustomGCode.hpp"
#include "TriangleMesh.hpp"

namespace Slic3r {

class GCode;
class Model;
class ModelObject;

enum class CalibMode : int {
    Calib_None = 0,
    Calib_PA_Line,
    Calib_PA_Pattern,
    Calib_PA_Tower,
    Calib_Auto_PA_Line,
    Calib_Flow_Rate,
    Calib_Temp_Tower,
    Calib_Vol_speed_Tower,
    Calib_VFA_Tower,
    Calib_Retraction_tower,
    Calib_Input_shaping_freq,
    Calib_Input_shaping_damp,
    Calib_Cornering,
    Calib_Z_offset
};

enum class CalibState { Start = 0, Preset, Calibration, CoarseSave, FineCalibration, Save, Finish };

struct Calib_Params
{
    Calib_Params() : mode(CalibMode::Calib_None){};
    int extruder_id = 0;
    double    start = 0.0, end = 1.0, step = 0.1;
    bool      print_numbers = false;
    double freqStartX = 0.0, freqEndX = 1.0, freqStartY = 0.0, freqEndY = 1.0;
    int test_model = 0;
    std::string shaper_type;
    std::vector<double> accelerations;
    std::vector<double> speeds;
    // Resolved layer height for the VFA tower (0 = auto: nozzle_diameter / 2). Each speed block is a
    // fixed number of layers tall, so this also determines the physical block height / tower height.
    double vfa_layer_height = 0.0;
    // Scale the calibration model to the nozzle diameter and set the layer height accordingly (temp tower / VFA).
    // When false the 0.4 mm / 0.2 mm reference model is printed as-is.
    bool nozzle_based_resize = true;
    // Z offset test: also print three patches in each corner of the bed to check the leveling.
    bool z_offset_corners = false;

    CalibMode mode;
};

// Number of printed layers per speed block in the VFA tower. The base model has 5 mm blocks designed
// for a 0.2 mm layer height (0.4 mm nozzle), i.e. 25 layers per block.
static constexpr int vfa_layers_per_block = 25;
static constexpr double vfa_base_block_height = 5.0;
static constexpr double vfa_base_nozzle_diameter = 0.4;

// Z offset test with the leveling check: three patches in each corner of the
// bed, named z_offset_corner_prefix + "<corner>_<patch>", patch 1 to 3 from
// the lowest to the highest. They sit at the middle of the row's range and
// two row steps below and above it, but never outside the range, so no
// corner patch is squeezed more than the row. Plater prints the height on
// the flag, GCode shifts the Z offset by it; both take it from here.
static constexpr const char *z_offset_corner_prefix = "z_offset_corner_";
inline double z_offset_corner_height(const Calib_Params &params, int patch)
{
    const double middle = 0.5 * (params.start + params.end);
    const double step   = std::min(2.0 * params.step, 0.5 * (params.end - params.start));
    return middle + double(patch - 2) * step;
}

// A height as the flag of its patch shows it, for a text in the user's
// number format: rounded to 0.001 mm, with two decimals, or three when it is
// not on a 0.01 mm step. The flag rounds the same way (zoff_flag_text,
// calib.cpp), so 0.1025 reads 0.103 in both, not 0.102 in the text.
inline double z_offset_flag_value(double value) { return double(std::llround(value * 1000.0)) / 1000.0; }
inline int    z_offset_flag_decimals(double value) { return std::llround(value * 1000.0) % 10 == 0 ? 2 : 3; }

// The tiles of the Z offset test are this high: three layers of 0.2 mm.
static constexpr double z_offset_tile_height = 0.6;

// The orientation mark of the Z offset test: a flat triangle next to tile 1
// of the row, left of it or in front of it, its tip toward the front of the
// bed, so that the plate can be turned the right way by touch, without
// reading a flag. An object of its own, named z_offset_mark_name, as high as
// a tile. It prints after every patch, so that it takes no patch along if it
// tears off, its first layer at the height of the lowest tile of the row, the
// one closest to the bed: it sticks best there. At the height of the highest
// tile, the one farthest from the bed, it tore off on a Replicator Z18 and
// could not be found by touch. GCode shifts the Z offset of the mark by it.
static constexpr const char *z_offset_mark_name = "z_offset_mark";
inline double z_offset_mark_height(const Calib_Params& params) { return params.start; }

// The Z offset test as it is laid out on a bed: a row of tiles, each with a
// flag that shows its height, and, when asked for and when they fit, the
// groups of the leveling check in the corners. The patches come in the order
// they are created and printed: a sequential print takes the objects in the
// order of the object list. The orientation mark comes after all of them.
struct ZOffsetPatch
{
    std::string  name;   // GCode reads the height of the patch back from it
    double       height; // first layer height of the patch
    TriangleMesh flag;   // around a tile with its front left corner at 0, 0
    Vec2d        pos;    // front left corner of the tile on the bed
};
struct ZOffsetPlan
{
    int                       n       = 0; // tiles in the row; 0: the bed is too small for the test
    double                    tile    = 0.0;
    double                    tile_h  = z_offset_tile_height;
    Calib_Params              run;         // params with the step spread over the row
    std::vector<ZOffsetPatch> patches;
    bool                      corners = false;
    TriangleMesh              mark;                     // the orientation mark; empty: no room for it
    Vec2d                     mark_pos = Vec2d::Zero(); // front left corner of the box of the mark on the bed
};
// bed_origin and bed_size: the printable area of the plate. clearance: the
// extruder clearance radius kept between the tiles of the row.
// idle_nozzle_left: how far left of the printing nozzle a second nozzle hangs
// at the same height, as on a Replicator 2X (35 mm); 0 for none. While the
// low layers of a patch print, that nozzle passes over whatever lies there.
// The row runs from right to left, away from it, and the corner groups then
// do so too. Where it would still come near a patch printed before, the
// corner groups are left out, and the orientation mark likewise.
ZOffsetPlan z_offset_plan(const Vec2d &bed_origin, const Vec2d &bed_size, double clearance, const Calib_Params &params,
                          double idle_nozzle_left = 0.);
// The settings of every patch of the Z offset test: one wall, one top layer,
// two bottom layers, no sparse infill and a bottom shell as thick as the
// tile. Every layer above the first is solid infill, the top layer a top
// surface, whatever the shells and the sparse infill pattern of the profile.
// Shells that together did not reach through the tile, as in the finest
// profiles for a 0.2 mm nozzle, left it hollow.
DynamicPrintConfig z_offset_patch_config();
// A printer profile with a negative z_offset lowers every patch of the Z
// offset test by that much, so a patch below -z_offset prints below Z 0.
// Whether a printer moves there is not known; the Z offset dialog says how to
// read such patches when its range starts below -z_offset. Orca writes Z with
// three decimals, a Z above -0.0005 as Z0: a test lifted to start at
// -z_offset, as the MakerBot scripts lift theirs, has no patch below the bed.
inline bool z_offset_patches_below_bed(double start, double z_offset) { return z_offset < 0. && start + z_offset < -0.0005; }
// Every patch of the Z offset test gets the volume of a first layer of
// height h1, so a patch at height h is squeezed h1 / h times. The default
// range spreads h1 by 0.06 mm, but never by more than 0.3 * h1 (at most 1.43
// times), in three steps to each side. A range typed in may not start below
// 0.6 * h1 (at most 1.67 times). The old fixed 0.08 mm squeezed a 0.20 mm
// first layer 2.5 times, and a Z18 with a good offset stopped at once with a
// filament jam.
struct ZOffsetRange
{
    double start, end, step;
};
ZOffsetRange z_offset_default_range(double first_layer_height);
inline double z_offset_min_start(double first_layer_height) { return 0.6 * first_layer_height; }
// The height step between neighbouring tiles of the row: the range spread
// over the n tiles z_offset_plan() lays out on the bed, 0 for fewer than two.
// The step is not chosen; the Z offset dialog only shows it.
inline double z_offset_row_step(double start, double end, int n) { return n > 1 ? (end - start) / double(n - 1) : 0.0; }

enum FlowRatioCalibrationType {
    COMPLETE_CALIBRATION = 0,
    FINE_CALIBRATION,
};

class X1CCalibInfos
{
public:
    struct X1CCalibInfo
    {
        int         extruder_id = 0;
        int         tray_id;
        int         ams_id = 0;
        int         slot_id = 0;
        int         bed_temp;
        ExtruderType        extruder_type{ExtruderType::etDirectDrive};
        NozzleVolumeType    nozzle_volume_type = NozzleVolumeType::nvtStandard;
        int         nozzle_temp;
        float       nozzle_diameter;
        std::string filament_id;
        std::string setting_id;
        float       max_volumetric_speed;
        float       flow_rate = 0.98f; // for flow ratio
    };

    std::vector<X1CCalibInfo> calib_datas;
    CalibMode                 cali_mode{ CalibMode::Calib_None };
};

class CaliPresetInfo
{
public:
    int         tray_id;
    int         extruder_id = 0;
    NozzleVolumeType nozzle_volume_type{nvtStandard};
    BedType     bed_type{btDefault};
    float       nozzle_diameter;
    int         nozzle_pos_id{-1};
    std::string nozzle_sn;
    std::string filament_id;
    std::string setting_id;
    std::string name;
};

struct PrinterCaliInfo
{
    std::string                 dev_id;
    bool                        cali_finished = true;
    float                       cache_flow_ratio;
    std::vector<CaliPresetInfo> selected_presets;
    FlowRatioCalibrationType    cache_flow_rate_calibration_type = FlowRatioCalibrationType::COMPLETE_CALIBRATION;
};

class PACalibResult
{
public:
    enum CalibResult {
        CALI_RESULT_SUCCESS = 0,
        CALI_RESULT_PROBLEM = 1,
        CALI_RESULT_FAILED  = 2,
    };
    int         extruder_id = 0;
    NozzleVolumeType nozzle_volume_type;
    int         tray_id = 0;
    int         ams_id = 0;
    int         slot_id = 0;
    int         cali_idx = -1;
    int         nozzle_pos_id = -1; //-1 means no nozzle pos
    float       nozzle_diameter;
    std::string nozzle_sn;
    std::string filament_id;
    std::string setting_id;
    std::string name;
    float       k_value    = 0.0;
    float       n_coef     = 0.0;
    int         confidence = -1; // 0: success  1: uncertain  2: failed
};

struct PACalibIndexInfo
{
    int         extruder_id = 0;
    NozzleVolumeType nozzle_volume_type;
    int         tray_id = 0;
    int         ams_id = 0;
    int         slot_id = 0;
    int         cali_idx = -1; // -1 means default
    int         nozzle_pos_id = -1; //-1 means no nozzle pos
    float       nozzle_diameter;
    std::string nozzle_sn;
    std::string filament_id;
};

struct PACalibExtruderInfo
{
    int              extruder_id = 0;
    NozzleVolumeType nozzle_volume_type;
    int              nozzle_pos_id = -1; //-1 means no nozzle pos
    float            nozzle_diameter;
    std::string      nozzle_sn;
    std::string      filament_id = "";
    bool             use_extruder_id{true};
    bool             use_nozzle_volume_type{true};
};

struct PACalibTabInfo
{
    float pa_calib_tab_nozzle_dia;
    int   extruder_id;
    NozzleVolumeType nozzle_volume_type;
};

class FlowRatioCalibResult
{
public:
    int         tray_id;
    float       nozzle_diameter;
    std::string filament_id;
    std::string setting_id;
    float       flow_ratio;
    int         confidence; // 0: success  1: uncertain  2: failed
};

struct DrawBoxOptArgs
{
    DrawBoxOptArgs(int num_perimeters, double height, double line_width, double speed)
        : num_perimeters{num_perimeters}, height{height}, line_width{line_width}, speed{speed} {};
    DrawBoxOptArgs() = default;

    bool   is_filled{false};
    int    num_perimeters;
    double height;
    double line_width;
    double speed;
    double e_per_mm{0.}; // 0: extrude with the first filament's settings
};
struct ZOffsetPatternParams {
    double start        = 0.08;   // kleinste Testhoehe (nominal)
    double end          = 0.32;   // groesste Testhoehe (nominal)
    double step         = 0.04;
    double first_layer  = 0.20;   // initial_layer_print_height (Sollhoehe)
    double z_offset     = 0.0;    // bestehender z_offset des Druckers
    double nozzle       = 0.4;
    double line_width   = 0.45;
    double filament     = 1.75;
    double flow         = 1.0;
    double patch        = 20.0;
    double gap          = 6.0;
    int    perimeters   = 1;
    double rib_len      = 4.0;
    double rib_pitch    = 2.5;
    double rib_gap      = 2.0;
    double speed_first  = 15.0;   // mm/s
    double speed_infill = 25.0;
    double speed_travel = 100.0;
    double z_hop        = 0.6;
    double retract      = 1.0;
    double bed_x        = 250.0;   // Breite
    double bed_y        = 210.0;   // Tiefe
    double bed_min_x    = 0.0;     // Ursprung des Druckbereichs
    double bed_min_y    = 0.0;
    double handle_size  = 5.0;     // Kantenlaenge des Traegerwuerfels
    double margin       = 10.0;
    double min_z        = 0.02;
    bool   relative_e   = true;
};

struct ZOffsetPatternResult {
    bool        ok = false;
    std::string error;
    std::string gcode;
    double      total_len = 0.0;
    double      total_e   = 0.0;
    int         patches   = 0;
    double      min_emit  = 0.0;
    double      handle_x  = 0.0;   // vorgeschlagene Traegerposition (Mitte)
    double      handle_y  = 0.0;
    std::vector<double> heights;   // nominal
};

ZOffsetPatternResult generate_z_offset_pattern(const ZOffsetPatternParams &p);

class CalibPressureAdvance
{
public:
    static float find_optimal_PA_speed(const DynamicPrintConfig &config, double line_width, double layer_height, int extruder_id = 0, int filament_idx = 0);

protected:
    CalibPressureAdvance()  = default;
    CalibPressureAdvance(const DynamicPrintConfig& config) : m_config(config){};
    CalibPressureAdvance(const FullPrintConfig &config) { m_config.apply(config); };
    ~CalibPressureAdvance() = default;

    enum class DrawDigitMode { Left_To_Right, Bottom_To_Top };

    void delta_scale_bed_ext(BoundingBoxf &bed_ext) const { bed_ext.scale(1.0f / 1.41421f); }

    std::string move_to(Vec2d pt, GCodeWriter &writer, std::string comment = std::string(), double z = 0, double layer_height = -1);
    double e_per_mm(double line_width, double layer_height, float nozzle_diameter, float filament_diameter, float print_flow_ratio) const;
    double speed_adjust(int speed) const { return speed * 60; };

    std::string convert_number_to_string(double num, unsigned precision = 0) const;
    double      number_spacing() const { return m_digit_segment_len + m_digit_gap_len; };
    std::string draw_digit(double                              startx,
                           double                              starty,
                           char                                c,
                           CalibPressureAdvance::DrawDigitMode mode,
                           double                              line_width,
                           double                              e_per_mm,
                           GCodeWriter                        &writer);
    std::string draw_number(double                              startx,
                            double                              starty,
                            double                              value,
                            CalibPressureAdvance::DrawDigitMode mode,
                            double                              line_width,
                            double                              e_per_mm,
                            double                              speed,
                            GCodeWriter                        &writer);

    std::string draw_line(GCodeWriter       &writer,
                          Vec2d              to_pt,
                          double             line_width,
                          double             layer_height,
                          double             speed,
                          const std::string &comment  = std::string(),
                          double             e_per_mm = 0.);
    std::string draw_box(GCodeWriter &writer, double min_x, double min_y, double size_x, double size_y, DrawBoxOptArgs opt_args);

    double to_radians(double degrees) const { return degrees * M_PI / 180; };
    double get_distance(Vec2d from, Vec2d to) const;

    Vec3d m_last_pos;
    DynamicPrintConfig m_config;

    const double m_encroachment{1. / 3.};
    DrawDigitMode                m_draw_digit_mode{DrawDigitMode::Left_To_Right};
    const double                 m_digit_segment_len{2};
    const double                 m_digit_gap_len{1};
    const std::string::size_type m_max_number_len{5};
    std::string::size_type       m_number_len{m_max_number_len}; /* Current length of number labels */
};

class CalibPressureAdvanceLine : public CalibPressureAdvance
{
public:
    CalibPressureAdvanceLine(GCode* gcodegen);
    ~CalibPressureAdvanceLine(){};
    // Return the X‑bounds of the pattern on the given bed.
    BoundingBoxf print_extents(const BoundingBoxf &bed_ext) const;

    std::string generate_test(double start_pa = 0, double step_pa = 0.002, int count = 50);

    void set_speed(double fast = 100.0, double slow = 20.0)
    {
        m_slow_speed = slow;
        m_fast_speed = fast;
    }

    const double &line_width() { return m_line_width; };
    const double &height_layer() { return m_height_layer; };
    bool          is_delta() const;
    bool         &draw_numbers() { return m_draw_numbers; }

private:
    std::string print_pa_lines(double start_x, double start_y, double start_pa, double step_pa, int num);

    void delta_modify_start(double &startx, double &starty, int count);

    GCode *mp_gcodegen;

    double m_nozzle_diameter;
    double m_slow_speed, m_fast_speed;

    double m_height_layer{0.2};
    double m_line_width{0.6};
    double m_thin_line_width{0.44};
    double m_number_line_width{0.48};
    const double m_space_y{3.5};

    double m_length_short{20.0}, m_length_long{40.0};
    bool   m_draw_numbers{true};
};

struct SuggestedConfigCalibPAPattern
{
    const std::vector<std::pair<std::string, std::vector<double>>> floats_pairs{{"initial_layer_speed", {30}}};

    const std::vector<std::pair<std::string, double>> nozzle_ratio_pairs{{"line_width", 112.5}, {"initial_layer_line_width", 140}};

    const std::vector<std::pair<std::string, int>> int_pairs{{"skirt_loops", 0}, {"wall_loops", 3}};

    const std::pair<std::string, BrimType> brim_pair{"brim_type", BrimType::btNoBrim};
};

class CalibPressureAdvancePattern : public CalibPressureAdvance
{
    friend struct DrawBoxOptArgs;

public:
    CalibPressureAdvancePattern(
        const Calib_Params &params, const DynamicPrintConfig &config, bool is_bbl_machine, const ModelObject &object, const Vec3d &origin);

    double handle_xy_size() const { return m_handle_xy_size; };
    double handle_spacing() const { return m_handle_spacing; };
    Vec3d handle_pos_offset() const;
    double print_size_x() const { return object_size_x() + pattern_shift(); };
    double print_size_y() const { return object_size_y(); };
    double max_layer_z() const { return height_first_layer() + ((m_num_layers - 1) * height_layer()); };
    double flow_val() const;

    CustomGCode::Info generate_custom_gcodes(const DynamicPrintConfig &config, bool is_bbl_machine, const ModelObject &object, const Vec3d &origin);

    void set_start_offset(const Vec3d &offset);
    Vec3d get_start_offset();

protected:
    // todo multi_extruders:
    double speed_first_layer() const { return m_config.get_abs_value_at("initial_layer_speed", m_params.extruder_id); };
    double speed_perimeter() const { return m_config.get_abs_value_at("outer_wall_speed", m_params.extruder_id); };
    double accel_perimeter() const { return m_config.get_abs_value_at("outer_wall_acceleration", m_params.extruder_id); }
    double line_width_first_layer() const;
    double line_width() const;
    int    wall_count() const { return m_config.option<ConfigOptionInt>("wall_loops")->value; };

private:
    void refresh_setup(const DynamicPrintConfig &config, bool is_bbl_machine, const ModelObject &object, const Vec3d &origin);
    void _refresh_starting_point(const ModelObject &object);
    void _refresh_writer(bool is_bbl_machine, const ModelObject &object, const Vec3d &origin);

    double    height_first_layer() const { return m_config.option<ConfigOptionFloat>("initial_layer_print_height")->value; };
    double    height_z_offset() const { return m_config.option<ConfigOptionFloat>("z_offset")->value; };
    double    height_layer() const { return m_config.option<ConfigOptionFloat>("layer_height")->value; };
    const int get_num_patterns() const { return std::ceil((m_params.end - m_params.start) / m_params.step + 1); }

    /*
    from slic3r documentation: spacing = extrusion_width - layer_height * (1 - PI/4)
    "spacing" = center-to-center distance of adjacent extrusions, which partially overlap
        https://manual.slic3r.org/advanced/flow-math
        https://ellis3dp.com/Print-Tuning-Guide/articles/misconceptions.html#two-04mm-perimeters--08mm
    */
    double line_spacing() const { return line_width() - height_layer() * (1 - M_PI / 4); };
    double line_spacing_first_layer() const { return line_width_first_layer() - height_first_layer() * (1 - M_PI / 4); };
    double line_spacing_angle() const { return line_spacing() / std::sin(to_radians(m_corner_angle) / 2); };

    double object_size_x() const;
    double object_size_y() const;
    double frame_size_y() const { return std::sin(to_radians(double(m_corner_angle) / 2)) * m_wall_side_length * 2; };

    double glyph_start_x(int pattern_i = 0) const;
    double glyph_length_x() const;
    double glyph_tab_max_x() const;
    double max_numbering_height() const;
    size_t max_numbering_length() const;

    double pattern_shift() const;

    const Calib_Params &m_params;

    // Belt printers get belt kinematics installed on it (_refresh_writer);
    // shared_ptr keeps the class copyable — the writer is rebuilt by
    // refresh_setup() before every use anyway.
    std::shared_ptr<GCodeWriter> m_writer{std::make_shared<GCodeWriter>()};
    Vec3d              m_starting_point;
    bool               m_is_start_point_fixed = false;

    const double m_handle_xy_size{5};
    const double m_handle_spacing{1.2};
    const int    m_num_layers{4};

    const double m_wall_side_length{30.0};
    const int    m_corner_angle{90};
    const int    m_pattern_spacing{2};

    const double m_glyph_padding_horizontal{1};
    const double m_glyph_padding_vertical{1};
};

} // namespace Slic3r
