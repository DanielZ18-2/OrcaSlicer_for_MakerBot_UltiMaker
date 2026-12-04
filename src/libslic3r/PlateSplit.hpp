#ifndef slic3r_PlateSplit_hpp_
#define slic3r_PlateSplit_hpp_

#include "Point.hpp"

#include <optional>
#include <utility>
#include <vector>

namespace Slic3r {

// MakerBot / UltiMaker Fork: a model with more colours than the printer has
// filament slots can be printed without merging any colour when its objects
// go on plates of their own, each plate printed with the filaments it needs.
struct PlateSplit
{
    std::vector<int>              plate_of_object; // per object, 0 based
    std::vector<std::vector<int>> plate_colours;   // per plate, the model's filaments, 1 based, ascending
};

// object_colours[i] are the model's filaments (1 based) object i is printed
// with; an object without any counts as filament 1. The objects with the
// most filaments are placed first, each on the plate it adds the fewest
// filaments to -- the first such plate on a tie -- or on a new plate.
// Nothing comes back when slots < 1, when one object alone needs more than
// slots filaments, or when all objects fit on one plate.
std::optional<PlateSplit> split_onto_plates(const std::vector<std::vector<int>> &object_colours, int slots);

// The renumbering for ModelObject::remap_extruders() on one plate: index 0
// stays 0, the plate's k-th filament becomes filament k + 1, any other
// filament -- none is on the plate -- filament 1. highest is the highest
// filament number the model uses.
std::vector<int> plate_mapping(const std::vector<int> &plate_colours, int highest);

// Where the objects of one plate go. boxes are their footprints as they
// stand, min and max corner; moves[i] puts box i on a plate of plate_size
// around centre, the group in the middle. Objects that fit on the plate
// together as they stand keep their places to each other; otherwise they are
// set out in rows, gap apart, in the order given, as deep as the plate.
// Those that find no room are in left_over, with no move; the first box is
// always placed, so that every call places at least one.
struct PlateMoves
{
    std::vector<Vec2d>  moves;
    std::vector<size_t> left_over;
};
PlateMoves plate_moves(const std::vector<std::pair<Vec2d, Vec2d>> &boxes, const Vec2d &plate_size, const Vec2d &centre, double gap);

// The plates a split comes out on, with the objects that do not fit on the
// plate of their colours: plate_moves() for the objects of each plate of
// split, again for what it leaves over on a further plate with the same
// filaments, and so on until every object has a place. The plates of split
// keep their order -- one without objects is left out -- and each further
// plate comes right after the plate it continues, so that plates with the
// same filaments are printed one after the other and the filaments are
// changed as seldom as the split allows. boxes[i] is the footprint of object
// i as it stands, as for plate_moves().
//
// Worked out once, before the split is offered, so that the offer names the
// number of plates the objects will need, and applied as it is when the
// objects are placed. Nothing in it depends on where the objects stand: an
// object's place is the position of its min corner relative to the middle of
// its plate.
struct PlateLayout
{
    std::vector<std::vector<int>> plate_colours;    // per plate, the model's filaments, 1 based, ascending
    std::vector<int>              plate_of_object;  // per object, 0 based; -1 where split gives it no plate
    std::vector<Vec2d>            corner_of_object; // per object, its min corner relative to the middle of its plate
};
PlateLayout lay_out_plates(const PlateSplit &split, const std::vector<std::pair<Vec2d, Vec2d>> &boxes, const Vec2d &plate_size, double gap);

} // namespace Slic3r

#endif // slic3r_PlateSplit_hpp_
