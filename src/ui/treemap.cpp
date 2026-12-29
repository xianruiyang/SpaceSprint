#include "components.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <numeric>
#include <string>
#include <string_view>
#include <vector>

namespace spacesprint::ui {

std::wstring size_text(std::uint64_t value) {
    if (value == unknown) return L"未知";
    constexpr const wchar_t* units[] = {L"B", L"KiB", L"MiB", L"GiB", L"TiB", L"PiB", L"EiB"};
    double v = static_cast<double>(value);
    int unit = 0;
    while (v >= 1024 && unit < 6) { v /= 1024; ++unit; }
    wchar_t text[64]{};
    swprintf_s(text, L"%.*f %s", !unit ? 0 : v < 10 ? 2 : 1, v, units[unit]);
    return text;
}

std::wstring size_change(std::uint64_t before, std::uint64_t after) {
    if (before == unknown || after == unknown) return L"未知";
    if (before == after) return L"0 B";
    return after > before ? L"+" + size_text(after-before) : L"−" + size_text(before-after);
}

std::wstring count_text(std::uint64_t value) {
    auto text = std::to_wstring(value);
    for (auto i = static_cast<int>(text.size()) - 3; i > 0; i -= 3) text.insert(i, 1, L',');
    return text;
}

std::wstring time_text(double ms) {
    wchar_t text[64]{};
    if (ms < .01) return L"<0.01 毫秒";
    if (ms < 1000) swprintf_s(text, L"%.*f 毫秒", ms<10?2:ms<100?1:0, ms);
    else if (ms < 60000) swprintf_s(text, L"%.2f 秒", ms / 1000);
    else swprintf_s(text, L"%d 分 %d 秒", static_cast<int>(ms / 60000), static_cast<int>(ms / 1000) % 60);
    return text;
}

std::wstring parent_of(std::wstring_view path) {
    const auto end = path.find_last_of(L'\\');
    if (end == path.npos) return {};
    return std::wstring(path.substr(0, end == 2 && path[1] == L':' ? 3 : end));
}

bool within(std::wstring_view child, std::wstring_view directory) {
    return !directory.empty() && child.starts_with(directory) &&
        (child.size() == directory.size() || directory.back() == L'\\' || child[directory.size()] == L'\\');
}

std::wstring relative_parent(const Row& row, std::wstring_view scope) {
    auto parent = parent_of(row.path);
    if (parent == scope) return L"当前目录";
    if (within(parent, scope)) parent.erase(0, scope.size() + (scope.back() != L'\\'));
    return parent;
}

std::wstring compact_path(std::wstring_view path, std::size_t limit) {
    if (path.size() <= limit || limit < 12) return std::wstring(path);
    const auto head = (std::min)(path.find_first_of(L'\\') + 1, limit / 3);
    auto start = path.size() - (limit - head - 2);
    if (path[start] >= 0xdc00 && path[start] <= 0xdfff) ++start;
    return std::wstring(path.substr(0, head)) + L"…" + std::wstring(path.substr(start));
}

std::uint64_t quantity(Bytes value, SortBy sort) {
    return sort == SortBy::allocated ? value.allocated : value.logical;
}

Color group_color(std::size_t n) {
    constexpr std::array<Color, 10> palette = {0x127c72, 0x376eb1, 0x7663ad, 0xb77536,
        0x387f9a, 0xb35876, 0x588056, 0x697eb5, 0x9a634c, 0x457886};
    return palette[n % palette.size()];
}

Color path_color(const View& view, const Row& entry) {
    for (std::size_t i = 0; i < view.tiles.size(); ++i)
        if (within(entry.path, view.tiles[i].item.path)) return group_color(i);
    return 0x63808d;
}

namespace {
// Partition by weight on the longer axis. Adjacent items share the same cut,
// so small rounding errors cannot create overlap or gaps between branches.
template<class T, class Size, class Draw>
void partition(const std::vector<T>& items, Box bounds, Size weight, Draw draw) {
    if (items.empty()) return;
    std::vector<double> totals(items.size() + 1);
    for (std::size_t i = 0; i < items.size(); ++i) totals[i + 1] = totals[i] + static_cast<double>(weight(items[i]));
    const auto place = [&](auto&& self, std::size_t begin, std::size_t end, Box area) -> void {
        const double total = totals[end] - totals[begin];
        if (total <= 0 || area.w < .5f || area.h < .5f) return;
        if (end - begin == 1) { draw(items[begin], area, begin); return; }
        std::size_t split = begin + 1;
        const auto distance = [&](std::size_t pos) {
            return std::abs(totals[pos] - totals[begin] - total * .5);
        };
        while (split + 1 < end && distance(split + 1) < distance(split)) ++split;
        const float proportion = static_cast<float>((totals[split] - totals[begin]) / total);
        Box first = area, second = area;
        if (area.w >= area.h) {
            first.w = area.w * proportion;
            second.x += first.w;
            second.w -= first.w;
        } else {
            first.h = area.h * proportion;
            second.y += first.h;
            second.h -= first.h;
        }
        self(self, begin, split, first);
        self(self, split, end, second);
    };
    place(place, 0, items.size(), bounds);
}

bool aggregate(const Row& r) {
    return r.kind == Kind::others || r.kind == Kind::shared;
}

void marker(Canvas& c, Box box, bool active) {
    if (box.w < 52 || box.h < 40) return;
    const auto x = box.right() - 15, y = box.y + 15;
    c.circle(x, y, 9.5f, paper);
    c.icon(active ? Icon::check : Icon::chevron, x, y, 15, teal, 1.8f);
}

void draw_title(Canvas& c, const Row& r, Box bounds, Color fg, Color secondary,
                std::uint64_t bytes, float title_size, bool nested, bool checked) {
    if (bounds.w < 31 || bounds.h < 20) return;
    const auto name = r.kind == Kind::others && bounds.w < 83 ?
        std::wstring_view(L"其他") : std::wstring_view(r.name);
    if (bounds.w < 57) {
        if (c.width(name, 12, 600) <= bounds.w-6)
            c.text(name, {bounds.x+3,bounds.y+1,bounds.w-6,19},12,fg,600,Align::center);
        return;
    }
    const float padding = bounds.w < 94 ? 6.f : nested ? 9.f : 13.f;
    const bool large = bounds.w > 180 && bounds.h > 87;
    const bool symbol = bounds.w >= 123 && r.kind == Kind::folder;
    const float left = bounds.x + padding;
    const float text_x = left + (symbol ? title_size + 6 : 0);
    const float cap = checked && bounds.w > 52 && bounds.h >= 40 ? 26.f : 0.f;
    const float title_y = bounds.y + (bounds.h > 54 ? padding - 3 : 1.f);
    const auto height = (std::min)(title_size + 7, bounds.h - 2);
    if (symbol) c.icon(Icon::folder, left + title_size*.5f, title_y + height*.5f - 1, title_size + 1, fg, 1.45f);
    c.text(name, {text_x, title_y, bounds.right() - text_x - padding - cap, height}, title_size, fg, 600);
    if (bounds.h > (nested ? 48 : 54) && bounds.w > 62) {
        const float size = nested ? (title_size >= 15 ? 13.f : 12.f) : (large ? 17.f : 13.f);
        const auto label = size_text(bytes);
        const int weight = nested ? 400 : 600;
        if (bounds.w > 108 || c.width(label, size, weight) <= bounds.w - padding*2)
            c.text(label, {left, title_y + height, bounds.w - padding*2, size + 6}, size, secondary, weight);
    }
    if (r.kind == Kind::others && bounds.w >= 142 && bounds.h >= 113) {
        const auto label = (bounds.w >= 250 ? L"查看全部 " : L"查看 ") + count_text(r.members) + L" 项";
        const auto w = (std::min)(bounds.w - 2*padding, c.width(label,14,600)+42);
        const Box button{left,bounds.bottom()-padding-32,w,32};
        c.fill(button, paper, 6);
        c.text(label,{left+11,button.y,w-33,32},14,teal,600);
        c.icon(Icon::chevron,button.right()-14,button.cy(),15,teal,1.8f);
    } else if (r.kind == Kind::others && bounds.w >= 108) marker(c,bounds,false);
    if (checked) marker(c, bounds, true);
}

void draw_group_preview(Canvas& c, const Tile& group, Box b, SortBy sort, std::uint64_t total,
                        std::vector<Hit>& hits, const Hit& hover) {
    if (b.w < 274 || b.h < 195 || group.children.empty()) return;
    constexpr float pad = 14;
    const auto space = b.h - 151;
    const auto count = (std::min)(group.children.size(), static_cast<std::size_t>(space / 36));
    const auto step = (std::min)(46.f, space / static_cast<float>(count));
    const Box label{b.x+pad,b.y+68,b.w-2*pad,25};
    c.text(L"组内较大项目",label,13,0xe6f1f4,600);
    if (total && total != unknown) {
        wchar_t share[40]{};
        swprintf_s(share,L"占本层 %.1f%%",100.0 * quantity(group.item.size,sort) / total);
        c.text(share,label,13,0xe6f1f4,500,Align::right);
    }
    for (std::size_t i=0; i<count; ++i) {
        const auto& row=group.children[i].item;
        const Box line{label.x,label.bottom()+4+step*static_cast<float>(i),label.w,step-4};
        const bool hot=hover.part==Part::group_entry && hover.row.path==row.path;
        c.fill(line,hot?0x345766:0x526978,5);
        c.icon(row.kind==Kind::folder ? Icon::folder : Icon::file,line.x+19,line.cy(),16,0xbcece6);
        c.text(row.name,{line.x+36,line.y,line.w-154,line.h},14,paper,500);
        c.text(size_text(quantity(row.size,sort)),{line.right()-115,line.y,88,line.h},
               13,0xe6f1f4,500,Align::right);
        c.icon(Icon::chevron,line.right()-14,line.cy(),14,hot?mint:0xbcd3db);
        hits.push_back({line,Part::group_entry,row,group.item.others_limit,L"在「其他项目」完整列表中定位这一项"});
    }
}
} // namespace

void draw_treemap(Canvas& c, const View& view, const MemberSlice& members, Box box,
                  std::vector<Hit>& hits, const Hit& hover, const std::wstring& focus,
                  const Selection& marks) {
    const auto& tiles = view.query.others_limit ? members.tiles : view.tiles;
    const auto value = [&](const Row& r) { return quantity(r.size, view.query.sort); };
    const auto weight = [&](const Tile& tile) { return value(tile.item); };
    // A tiny member next to a very large file can round to zero pixels.
    // In this detail view each row needs a usable hit target. Switch the
    // whole slice to labelled bars if any area would be unreadable.
    bool bars = false;
    if (view.query.others_limit) {
        std::size_t readable = 0;
        partition(tiles, box, weight, [&](const Tile&, Box area, std::size_t) {
            if (area.w >= 112 && area.h >= 70) ++readable;
        });
        bars = readable != tiles.size();
    }
    c.clip(box);
    partition(tiles, box, [&](const Tile& t) { return bars ? 1 : weight(t); },
        [&](const Tile& tile, Box space, std::size_t i) {
            const auto& r = tile.item;
            const Box b = space.inset(2.f);
            if (b.w <= 1 || b.h <= 1) return;
            const bool marked = marks.contains(r);
            const bool selected = !r.path.empty() && focus == r.path;
            const bool related = (!focus.empty() && within(focus, r.path)) ||
                (hover.part == Part::list_item && within(hover.row.path, r.path));
            const bool hot = hover.part == Part::tile && hover.index == i;
            const Color base = aggregate(r) ? 0x647989 : group_color(members.first+i);
            const bool inset = r.kind == Kind::folder && !tile.children.empty() && b.w >= 112 && b.h >= 117 &&
                b.w*b.h >= 25600;
            const auto strength = hot || selected ? .1f : 0.f;
            const Color title = mix(base, navy, .09f);
            const float radius = (std::min)({7.f, b.w*.15f, b.h*.15f});
            c.fill(b, bars ? mix(base, paper, hot || selected ? .79f : .91f) :
                mix(title, paper, strength), radius);
            hits.push_back({b, Part::tile, r, i, {}});
            if (bars) {
                draw_title(c,r,b,ink,muted,value(r),b.w > 185 ? 16.f : 13.f,false,marked);
                const auto ratio = static_cast<double>(value(r))/static_cast<double>(weight(tiles.front()));
                const auto width = b.w-24;
                c.fill({b.x+12,b.bottom()-16,width,5},paper,2);
                c.fill({b.x+12,b.bottom()-16,(std::max)(2.f,width*static_cast<float>(ratio)),5},base,2);
            } else if (inset) {
                const bool wide = b.w > 258;
                const float header = wide ? 39.f : 56.f;
                const float offset = marked ? 22.f : 0.f;
                if (wide) {
                    c.icon(Icon::folder, b.x + 21, b.y + 19, 18, paper, 1.5f);
                    const auto label = size_text(value(r));
                    const auto label_width = c.width(label, 14, 600) + 3;
                    c.text(r.name, {b.x + 36, b.y, b.w - 60 - label_width - offset, header}, 16, paper, 600);
                    c.text(label, {b.right() - label_width - 13 - offset, b.y, label_width, header},
                           14, 0xf1f9fb, 600, Align::right);
                    if (marked) marker(c, b, true);
                } else draw_title(c, r, {b.x,b.y,b.w,57}, paper, 0xeef6fa, value(r), 15, false, marked);
                const Box content{b.x + 4, b.y + header, b.w - 8, b.h - header - 4};
                const auto draw_branch = [&](auto&& self, const Tile& branch, Box rect, std::size_t j,
                                             bool detail) -> void {
                    const auto& child = branch.item;
                    const Box inner = rect.inset(1.3f);
                    if (inner.w < 1 || inner.h < 1) return;
                    const auto id = tiles.size() + hits.size();
                    const bool child_hot = hover.part == Part::tile && hover.index == id;
                    const bool child_selected = !child.path.empty() && focus == child.path;
                    const bool child_checked = marks.contains(child);
                    const bool expand = !branch.children.empty() && inner.w >= 107 && inner.h >= 136 &&
                                        inner.w*inner.h >= 22000;
                    const auto shade = static_cast<float>((j*7+2)%5);
                    const float tone = aggregate(child) ? .88f : expand ? .45f + shade*.033f :
                                       detail ? .67f + shade*.055f : .55f + shade*.070f;
                    const auto child_bg = mix(base, paper, tone + (child_hot ? .09f : 0));
                    const auto child_fg = mix(base, navy, .68f);
                    c.fill(inner, child_bg, (std::min)({4.f,inner.w*.18f,inner.h*.18f}));
                    if ((inner.w > 25 && inner.h > 15) || child.kind == Kind::others) {
                        hits.push_back({inner, Part::tile, child, id, {}});
                        const bool roomy = inner.w > 160 && inner.h > 75;
                        draw_title(c, child, inner, child_fg, mix(base, navy, .48f), value(child),
                                   roomy ? (expand ? 16.f : 15.f) : 13.f, true, child_checked);
                    }
                    if (expand) {
                        const Box inside{inner.x+2, inner.y+49, inner.w-4, inner.h-51};
                        partition(branch.children, inside, weight, [&](const Tile& leaf, Box cell, std::size_t k) {
                            self(self, leaf, cell, k, true);
                        });
                    }
                    if (child_selected || child_hot)
                        c.border(inner.inset(1), child_selected ? navy : paper, 3, 2);
                };
                partition(tile.children, content, weight, [&](const Tile& child, Box rect, std::size_t j) {
                    draw_branch(draw_branch, child, rect, j, false);
                });
            } else {
                const float fs = b.w > 235 && b.h > 120 ? 21.f : b.w > 115 && b.h > 62 ? 16.f : 13.f;
                draw_title(c, r, b, paper, 0xecf5f7, value(r), fs, false, marked);
                if (r.kind == Kind::others)
                    draw_group_preview(c,tile,b,view.query.sort,quantity(view.scope.unique,view.query.sort),hits,hover);
            }
            if ((selected || related || hot) && b.w > 11 && b.h > 11) {
                c.border(b.inset(1), (selected || related) ? 0x0d3443 : 0xcafcf1, radius, 2);
                if (selected || related) c.border(b.inset(3), paper, radius-1, 1.5f);
            }
        });
    c.unclip();
}

} // namespace spacesprint::ui
