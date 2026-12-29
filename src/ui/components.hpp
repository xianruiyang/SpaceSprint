#pragma once

#include "canvas.hpp"
#include "view_model.hpp"

#include <cstddef>
#include <cstdint>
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
    group_entry
};

struct Hit {
    Box bounds;
    Part part = Part::empty;
    Row row;
    std::size_t index = 0;
    std::wstring hint;

    bool same(const Hit& other) const {
        return part == other.part && row.path == other.row.path && index == other.index;
    }
};

std::wstring size_text(std::uint64_t value);
std::wstring size_change(std::uint64_t before, std::uint64_t after);
std::wstring count_text(std::uint64_t value);
std::wstring time_text(double ms);
std::wstring relative_parent(const Row& row, std::wstring_view scope);
std::wstring parent_of(std::wstring_view path);
std::wstring compact_path(std::wstring_view path, std::size_t limit);
std::uint64_t quantity(Bytes value, SortBy sort);
Color group_color(std::size_t n);
Color path_color(const View& view, const Row& entry);
bool within(std::wstring_view child, std::wstring_view directory);

struct MemberSlice {
    std::size_t first = 0;
    std::vector<Tile> tiles;
};

void draw_treemap(Canvas& canvas, const View& view, const MemberSlice& members, Box box,
                  std::vector<Hit>& hits, const Hit& hover, const std::wstring& focus,
                  const Selection& marks);

} // namespace spacesprint::ui
