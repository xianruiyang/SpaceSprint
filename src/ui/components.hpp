#pragma once

#include "canvas.hpp"
#include "view_model.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace spacesprint::ui {
enum class Part {
    empty, choose, sources, scan, minimize, maximize, close, up, back, next, crumb,
    ancestors, details, allocated, logical, ranking, current, search, clear_search,
    tile, list_item, mark, scroll, local, copy, clear_selection, locate, open_root,
    choose_drive, help, watch, recycle, permanent, stop_cleanup, confirm_cleanup, dismiss,
    previous_page, next_page, copy_manifest, receipt, retry, previous_members, next_members,
    address, submit_address, cancel_address, divider, manifest_row, next_problem, page_track,
    group_entry, tile_mark, map_multi, map_invert, map_subtract, map_area,
    zoom_out, zoom_in, zoom_fit, pan_map, undo_map, map_groups, member_track,
    first_members, last_members, map_horizontal, map_vertical
};

struct Hit {
    Box bounds;
    Part part = Part::empty;
    Row row;
    std::size_t index = 0;
    std::wstring hint;
    bool expanded = false; // Only subtract may clear an explicitly checked directory header.
    Box check_box{}; // Where the marquee preview replaces this tile's check.

    bool same(const Hit& other) const {
        return part == other.part && row.path == other.row.path && index == other.index;
    }
};

enum class MapMode { replace, append, invert, subtract };

// Pan is expressed in viewport widths/heights. A resize keeps the same
// normalized center, and a pan can reuse the layout at its current scale.
struct MapViewport {
    static constexpr int levels[]{100,125,150,175,200,250,300,400};
    static constexpr int max_level=static_cast<int>(sizeof(levels)/sizeof(levels[0]))-1;
    int level=0;
    float x=0, y=0;
    float factor() const { return levels[level]/100.f; }
    Box layout(Box viewport) const;
    Box screen(Box cell,Box viewport) const;
    void place(float left,float top);
};

struct MapDrag {
    float start_x, start_y;
    MapMode mode;
    bool active = false;
    Box area{};

    enum class Effect { none, mark, unmark };
    bool touches(Box bounds) const;
    Effect effect(const Hit& hit, const Selection& marks) const;
};

void draw_map_effect(Canvas& canvas, const Hit& hit, MapDrag::Effect effect, bool show_sign);

std::wstring size_text(std::uint64_t value);
std::wstring size_change(std::uint64_t before, std::uint64_t after);
std::wstring count_text(std::uint64_t value);
std::wstring time_text(double ms);
std::wstring relative_parent(const Row& row, std::wstring_view scope);
std::wstring parent_of(std::wstring_view path);
std::wstring compact_path(std::wstring_view path, std::size_t limit);
std::uint64_t quantity(Bytes value, SortBy sort);
Color group_color(std::size_t n);
bool within(std::wstring_view child, std::wstring_view directory);

// Only visible cells own geometry. The immutable scan candidates are shared
// between window sizes, filters and the two display modes.
struct MapCell {
    Row item;
    std::vector<MapCell> children;
    Box bounds{};
    bool compact = false;
    Box label_box(Box screen, bool nested) const;
    Box hit_box(Box label, Box clip) const;
};

Color path_color(const std::vector<MapCell>& tiles, const Row& entry);

struct MemberSlice {
    std::size_t first = 0;
    std::vector<MapCell> tiles;
    bool bars = false;
    std::size_t page_size = 0;
};

struct MapLayout {
    MemberSlice visible;
    std::vector<Row> groups;
    void fit(const View& view, Box bounds);
    const MapCell* find(const Row& row) const;
    static std::size_t page_capacity(Box viewport, std::size_t list_rows);
    void show_members(const std::shared_ptr<const View>& view, Box bounds,
                      std::size_t member, std::size_t capacity);
private:
    std::weak_ptr<const std::vector<Tile>> source_;
    std::weak_ptr<const View> members_;
    Box bounds_{};
};

void draw_treemap(Canvas& canvas, const View& view, const MemberSlice& members, Box box,
                  std::vector<Hit>& hits, const Hit& hover, const std::wstring& focus,
                  const Selection& marks, MapMode mode, const MapViewport& viewport, const MapDrag* drag);

} // namespace spacesprint::ui
