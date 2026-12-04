#include "PlateSplit.hpp"

#include <algorithm>
#include <iterator>
#include <numeric>
#include <set>

namespace Slic3r {

std::optional<PlateSplit> split_onto_plates(const std::vector<std::vector<int>> &object_colours, int slots)
{
    if (slots < 1 || object_colours.empty())
        return std::nullopt;
    std::vector<std::vector<int>> sets(object_colours.size());
    std::set<int>                 all;
    for (size_t i = 0; i < object_colours.size(); ++i) {
        for (const int colour : object_colours[i])
            if (colour >= 1)
                sets[i].push_back(colour);
        if (sets[i].empty())
            sets[i].push_back(1);
        std::sort(sets[i].begin(), sets[i].end());
        sets[i].erase(std::unique(sets[i].begin(), sets[i].end()), sets[i].end());
        if (int(sets[i].size()) > slots)
            return std::nullopt;
        all.insert(sets[i].begin(), sets[i].end());
    }
    if (int(all.size()) <= slots)
        return std::nullopt;

    // Most filaments first; among equals the lower filaments first, then the
    // order of the file, so that a file splits the same way every time.
    std::vector<size_t> order(sets.size());
    std::iota(order.begin(), order.end(), size_t(0));
    std::stable_sort(order.begin(), order.end(), [&sets](size_t a, size_t b) {
        if (sets[a].size() != sets[b].size())
            return sets[a].size() > sets[b].size();
        return sets[a] < sets[b];
    });

    PlateSplit split;
    split.plate_of_object.assign(sets.size(), -1);
    for (const size_t i : order) {
        int    best       = -1;
        size_t best_added = 0;
        for (size_t p = 0; p < split.plate_colours.size(); ++p) {
            std::vector<int> joined;
            std::set_union(split.plate_colours[p].begin(), split.plate_colours[p].end(), sets[i].begin(), sets[i].end(),
                           std::back_inserter(joined));
            if (int(joined.size()) > slots)
                continue;
            const size_t added = joined.size() - split.plate_colours[p].size();
            if (best < 0 || added < best_added) {
                best       = int(p);
                best_added = added;
            }
        }
        if (best < 0) {
            split.plate_colours.emplace_back();
            best = int(split.plate_colours.size()) - 1;
        }
        std::vector<int> &plate = split.plate_colours[size_t(best)];
        std::vector<int>  joined;
        std::set_union(plate.begin(), plate.end(), sets[i].begin(), sets[i].end(), std::back_inserter(joined));
        plate                    = std::move(joined);
        split.plate_of_object[i] = best;
    }
    return split;
}

std::vector<int> plate_mapping(const std::vector<int> &plate_colours, int highest)
{
    int top = std::max(highest, 0);
    for (const int colour : plate_colours)
        top = std::max(top, colour);
    std::vector<int> mapping(size_t(top) + 1, 1);
    mapping[0] = 0;
    for (size_t k = 0; k < plate_colours.size(); ++k)
        if (plate_colours[k] >= 1)
            mapping[size_t(plate_colours[k])] = int(k) + 1;
    return mapping;
}

PlateMoves plate_moves(const std::vector<std::pair<Vec2d, Vec2d>> &boxes, const Vec2d &plate_size, const Vec2d &centre, double gap)
{
    PlateMoves out;
    out.moves.assign(boxes.size(), Vec2d::Zero());
    if (boxes.empty())
        return out;
    Vec2d low  = boxes.front().first;
    Vec2d high = boxes.front().second;
    for (const auto &box : boxes) {
        low  = low.cwiseMin(box.first);
        high = high.cwiseMax(box.second);
    }
    const Vec2d size = high - low;
    if (size.x() <= plate_size.x() && size.y() <= plate_size.y()) {
        std::fill(out.moves.begin(), out.moves.end(), Vec2d(centre - 0.5 * (low + high)));
        return out;
    }
    // Rows from the front left, as wide and as deep as the plate.
    std::vector<Vec2d> corner(boxes.size(), Vec2d::Zero());
    std::vector<bool>  placed(boxes.size(), false);
    double             x = 0., y = 0., row = 0., width = 0., depth = 0.;
    bool               any = false;
    for (size_t i = 0; i < boxes.size(); ++i) {
        const Vec2d extent = boxes[i].second - boxes[i].first;
        if (x > 0. && x + extent.x() > plate_size.x()) {
            y += row + gap;
            x   = 0.;
            row = 0.;
        }
        if (any && y + extent.y() > plate_size.y()) {
            out.left_over.push_back(i);
            continue;
        }
        corner[i] = Vec2d(x, y);
        placed[i] = true;
        any       = true;
        width     = std::max(width, x + extent.x());
        depth     = std::max(depth, y + extent.y());
        row       = std::max(row, extent.y());
        x += extent.x() + gap;
    }
    const Vec2d origin = centre - 0.5 * Vec2d(width, depth);
    for (size_t i = 0; i < boxes.size(); ++i)
        if (placed[i])
            out.moves[i] = origin + corner[i] - boxes[i].first;
    return out;
}

PlateLayout lay_out_plates(const PlateSplit &split, const std::vector<std::pair<Vec2d, Vec2d>> &boxes, const Vec2d &plate_size, double gap)
{
    PlateLayout layout;
    layout.plate_of_object.assign(boxes.size(), -1);
    layout.corner_of_object.assign(boxes.size(), Vec2d::Zero());

    // The objects of each plate of split, in the order of the file.
    std::vector<std::vector<size_t>> members(split.plate_colours.size());
    for (size_t i = 0; i < boxes.size() && i < split.plate_of_object.size(); ++i) {
        const int p = split.plate_of_object[i];
        if (p >= 0 && size_t(p) < members.size())
            members[size_t(p)].push_back(i);
    }

    // Plate by plate of split, in its order; what finds no room continues on a
    // further plate right after it. plate_moves() places at least one box per
    // call, so this ends.
    for (size_t p = 0; p < members.size(); ++p) {
        std::vector<size_t> rest = members[p];
        while (!rest.empty()) {
            const int plate = int(layout.plate_colours.size());
            layout.plate_colours.push_back(split.plate_colours[p]);
            std::vector<std::pair<Vec2d, Vec2d>> rest_boxes;
            for (const size_t i : rest)
                rest_boxes.push_back(boxes[i]);
            const PlateMoves    placed = plate_moves(rest_boxes, plate_size, Vec2d::Zero(), gap);
            std::vector<size_t> left;
            for (size_t m = 0; m < rest.size(); ++m) {
                if (std::find(placed.left_over.begin(), placed.left_over.end(), m) != placed.left_over.end()) {
                    left.push_back(rest[m]);
                    continue;
                }
                layout.plate_of_object[rest[m]]  = plate;
                layout.corner_of_object[rest[m]] = rest_boxes[m].first + placed.moves[m];
            }
            rest = std::move(left);
        }
    }
    return layout;
}

} // namespace Slic3r
