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

Color path_color(const std::vector<MapCell>& tiles, const Row& entry) {
    for (std::size_t i = 0; i < tiles.size(); ++i)
        if (within(entry.path, tiles[i].item.path)) return group_color(i);
    return 0x63808d;
}

MapDrag::Effect MapDrag::effect(const Hit& h, const Selection& marks) const {
    if (!active || (h.expanded && mode!=MapMode::subtract) || h.row.path.empty() ||
        (h.part!=Part::tile && h.part!=Part::group_entry)) return Effect::none;
    // Ignore a grazing edge, but keep a target even on the smallest tiles.
    const auto b=h.bounds.inset((std::min)({2.f,h.bounds.w*.2f,h.bounds.h*.2f}));
    if (area.right()<=b.x || area.x>=b.right() || area.bottom()<=b.y || area.y>=b.bottom())
        return Effect::none;
    if (mode==MapMode::replace) return Effect::mark;
    if (!marks.contains(h.row)) return mode==MapMode::subtract ? Effect::none : Effect::mark;
    return mode==MapMode::append ? Effect::none : Effect::unmark;
}

namespace {
// Favor landscape cells for names. Adjacent items share the same cut, so
// small rounding errors cannot create overlap or gaps between branches.
constexpr float min_width=48.f, min_height=24.f;

void partition(std::vector<MapCell>& cells, Box bounds, float gap, SortBy sort, bool equal=false) {
    std::vector<MapCell*> items;
    items.reserve(cells.size());
    for (auto& cell:cells) {
        cell.bounds={};
        if (!cell.compact) items.push_back(&cell);
    }
    // A separate label row is outside the area chart. The chart itself
    // continues to compare bytes, even when a file is only a few hundred bytes.
    const auto labels=cells.size()-items.size();
    if (labels) {
        const auto h=(std::min)(36.f,bounds.h-min_height-2*gap);
        const auto w=bounds.w/static_cast<float>(labels);
        bounds.h-=h;
        auto x=bounds.x;
        for (auto& cell:cells) if (cell.compact) {
            cell.bounds=Box{x,bounds.bottom(),w,h}.inset(gap);
            x+=w;
        }
    }
    if (items.empty()) return;
    const auto weight=[&](const MapCell* cell){return equal?1:quantity(cell->item.size,sort);};
    std::vector<double> totals(items.size() + 1);
    for (std::size_t i = 0; i < items.size(); ++i) totals[i + 1] = totals[i] + static_cast<double>(weight(items[i]));
    const auto place = [&](auto&& self, std::size_t begin, std::size_t end, Box area) -> void {
        const double total = totals[end] - totals[begin];
        if (total <= 0 || area.w < .5f || area.h < .5f) return;
        if (end - begin == 1) { items[begin]->bounds=area.inset(gap); return; }
        // Equal allocation units are common. Balanced rows avoid alternating
        // stacks of narrow and wide cells, keeping exactly equal areas.
        const auto n=end-begin;
        if (n>=6 && std::all_of(items.begin()+begin+1,items.begin()+end,
                [&](const MapCell* item){return weight(item)==weight(items[begin]);})) {
            const auto rows=std::clamp(static_cast<std::size_t>(std::round(
                std::sqrt(static_cast<double>(n)*area.h*2.0/area.w))),std::size_t{1},n);
            for (std::size_t line=0;line<rows;++line) {
                const auto first=line*n/rows, last=(line+1)*n/rows;
                const auto top=area.y+area.h*static_cast<float>(first)/static_cast<float>(n);
                const auto bottom=area.y+area.h*static_cast<float>(last)/static_cast<float>(n);
                const auto w=area.w/static_cast<float>(last-first);
                for (auto i=first;i<last;++i)
                    items[begin+i]->bounds=Box{area.x+w*static_cast<float>(i-first),top,w,bottom-top}.inset(gap);
            }
            return;
        }
        std::size_t split = begin + 1;
        const auto distance = [&](std::size_t pos) {
            return std::abs(totals[pos] - totals[begin] - total * .5);
        };
        while (split + 1 < end && distance(split + 1) < distance(split)) ++split;
        const float proportion = static_cast<float>((totals[split] - totals[begin]) / total);
        Box first = area, second = area;
        const auto smaller_share=(std::min)(proportion,1.f-proportion);
        const bool across=area.w*smaller_share>=min_width+2*gap;
        const bool down=area.h*smaller_share>=min_height+2*gap;
        if (across!=down ? across : area.w*min_height>=area.h*min_width) {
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
    place(place,0,items.size(),bounds);
}

bool aggregate(const Row& r) {
    return r.kind == Kind::others || r.kind == Kind::shared;
}

Box folder_interior(Box b, bool nested) {
    if (nested) {
        if (b.w<107 || b.h<136 || b.w*b.h<22000) return {};
        return {b.x+2,b.y+49,b.w-4,b.h-51};
    }
    if (b.w<112 || b.h<117 || b.w*b.h<25600) return {};
    const float header=b.w>258?39.f:56.f;
    return {b.x+4,b.y+header,b.w-8,b.h-header-4};
}

struct PreviewGrid {
    std::size_t columns=0, rows=0;
    float pad=0, start=0, bottom=0;
};

PreviewGrid preview_grid(Box b, bool nested) {
    if (b.w<142 || b.h<145) return {};
    const float pad=nested?9.f:13.f;
    const float start=nested?51.f:61.f;
    const float bottom=b.h-pad-38;
    const auto rows=static_cast<std::size_t>((bottom-start)/34);
    const auto columns=(std::max)(1u,static_cast<unsigned>((b.w-2*pad+6)/222));
    return {columns,rows,pad,start,bottom};
}

// A group is a suffix in MapOrder. Count only real items in its cutoff:
// shared hard-link bytes are a separate tile, never a member of the suffix.
void add_to_group(Row& group, const Row& r) {
    group.members+=r.kind==Kind::others?r.members:1;
    if (r.size.logical!=unknown) group.size.logical+=r.size.logical;
    if (r.size.allocated!=unknown) group.size.allocated+=r.size.allocated;
    group.files+=r.files;
    group.folders+=r.folders+(r.kind==Kind::folder);
    group.errors+=r.errors;
}

// Check the actual hit rectangles after gutters. Removing a label from the
// proportional chart changes its remaining cuts, so check that layout too.
bool arrange(std::vector<MapCell>& cells, Box bounds, SortBy sort, bool nested, std::uint64_t total) {
    const auto capacity=(std::max)(1u,static_cast<unsigned>(bounds.w/170.f));
    const auto gap=nested?1.3f:2.f;
    // Remove unavoidable labels before cutting. A few bytes at the end can
    // otherwise change the split of a whole row of equal-sized siblings.
    const auto area_per_byte=static_cast<double>(bounds.w)*bounds.h/total;
    const auto area_min=(min_width+2*gap)*(min_height+2*gap);
    std::size_t labels=0;
    for (auto& cell:cells) {
        cell.compact=area_per_byte*quantity(cell.item.size,sort)<area_min;
        if (cell.compact) ++labels;
    }
    while (labels<=capacity && labels<cells.size()) {
        partition(cells,bounds,gap,sort);
        const auto before=labels;
        for (auto& cell:cells) {
            if (cell.compact) continue;
            const auto b=cell.bounds;
            if (b.w>=min_width && b.h>=min_height &&
                (!aggregate(cell.item) || b.w*b.h>=2400.f)) continue;
            cell.compact=true;
            ++labels;
        }
        if (labels==before) return true;
    }
    return false;
}

std::vector<MapCell> fit_level(const std::vector<Tile>& source, Box bounds, const std::wstring& path,
                               std::uint64_t total, SortBy sort, bool nested) {
    if (source.empty() || bounds.w<=0 || bounds.h<=0 || !total) return {};
    // Budget in device-independent pixels. The average cell needs room for
    // two lines; a much smaller tail is more useful as named preview rows.
    const auto area=static_cast<double>(bounds.w)*bounds.h;
    const auto slots=(std::max)(std::size_t{1},static_cast<std::size_t>(area/(nested?4300.:5400.)));
    std::vector<MapCell> result;
    result.reserve((std::min)(source.size(),slots+2));
    Row group;
    group.kind=Kind::others;
    std::size_t first_hidden=source.size();
    for (std::size_t i=0;i<source.size();++i) {
        const auto& tile=source[i];
        const auto& row=tile.item;
        if (row.kind==Kind::shared) {
            result.push_back({row,{}});
            continue;
        }
        const auto pixels=area*quantity(row.size,sort)/total;
        // A single remaining file gets its own name, never a one-item group
        // just because it is too small to represent proportionally.
        const bool last=i+1==source.size() || (i+2==source.size() && source.back().item.kind==Kind::shared);
        const bool fits=(group.others_limit<slots && pixels>=1450.) || last;
        if (row.kind!=Kind::others && first_hidden==source.size() && fits) {
            ++group.others_limit;
            result.push_back({row,{}});
        } else {
            first_hidden=(std::min)(first_hidden,i);
            add_to_group(group,row);
        }
    }
    group.name=L"其他项目";
    group.aggregate_parent=path;
    for (;;) {
        if (group.members) {
            result.push_back({group,{}});
            if (!group.others_limit) result.back().item.others_limit=all_map_members;
        }
        if (arrange(result,bounds,sort,nested,total)) break;
        if (!group.others_limit) {
            // Only the two aggregate actions can remain in a narrow folder.
            for (auto& cell:result) cell.compact=false;
            partition(result,bounds,nested?1.3f:2.f,sort,true);
            break;
        }
        if (group.members) result.pop_back();
        // Keep a prefix in the exact same order as the group details. Fold
        // from the first failed cut and bound retries on very dense levels.
        std::size_t keep=0;
        for (const auto& cell:result) {
            if (cell.item.kind==Kind::shared) continue;
            if (cell.compact) break;
            ++keep;
        }
        keep=(std::min)(keep,group.others_limit-(group.others_limit+7)/8);
        std::size_t ordinal=0;
        for (std::size_t i=0;i<result.size();++i) {
            auto& cell=result[i];
            if (cell.item.kind!=Kind::shared && ordinal++>=keep) {
                first_hidden=(std::min)(first_hidden,i);
                add_to_group(group,cell.item);
            }
        }
        group.others_limit=keep;
        result.erase(std::remove_if(result.begin()+first_hidden,result.end(),
            [](const MapCell& cell){return cell.item.kind!=Kind::shared;}),result.end());
    }
    for (std::size_t i=0;i<result.size();++i) {
        auto& tile=result[i];
        const auto b=tile.bounds;
        auto& children=tile.children;
        if (tile.item.kind==Kind::others) {
            const auto grid=preview_grid(b,nested);
            const auto capacity=grid.columns*grid.rows;
            for (auto j=first_hidden;j<source.size() && children.size()<capacity;++j)
                if (!aggregate(source[j].item)) children.push_back({source[j].item,{}});
        } else if (tile.item.kind==Kind::folder && !source[i].children.empty()) {
            // Every retained folder precedes the first excluded real item,
            // so it has the same index in the sorted candidate prefix.
            const auto inside=folder_interior(b,nested);
            if (inside.w>0)
                children=fit_level(source[i].children,inside,tile.item.path,quantity(tile.item.size,sort),sort,true);
        }
    }
    return result;
}

bool compact_check(Box b) { return b.w<60 || b.h<30; }

bool show_check(const MapCell& cell, bool hot, bool checked, bool multi) {
    if (aggregate(cell.item)) return false;
    if (cell.compact || !cell.children.empty()) return true;
    const auto b=cell.bounds;
    return !compact_check(b) &&
        (hot || checked || multi || (b.w>=142 && b.h>=62));
}

void tile_check(Canvas& c, std::vector<Hit>& hits, const Hit& hover, std::size_t owner,
                float x, float y, bool checked, bool light) {
    const Box target{x-14,y-14,28,28};
    auto& tile=hits[owner];
    const bool hot=hover.part==Part::tile_mark && hover.row.path==tile.row.path;
    const auto square=target.inset(5);
    tile.check_box=square;
    if (checked) {
        c.fill(square,hot?0x075946:teal,4);
        c.border(square,paper,4,1.5f);
        c.icon(Icon::check,x,y,15,paper,2);
    } else {
        c.fill(square,paper,4,hot?1.f:light?.79f:.12f);
        c.border(square.inset(.75f),hot?teal:light?0x65848b:paper,3.5f,hot?2.2f:1.5f);
    }
    hits.push_back({target,Part::tile_mark,tile.row,tile.index,{}});
}

Box small_check_box(Box b) {
    const auto size=(std::min)({18.f,b.w-2,b.h-2});
    const float y=b.h>=55?b.bottom()-15:b.cy();
    return {b.cx()-size*.5f,y-size*.5f,size,size};
}

void small_check(Canvas& c, Box b) {
    c.fill(b,teal,2,.58f);
    if (b.w<13 || b.h<13) return;
    const auto mark=small_check_box(b);
    c.fill(mark,teal,3);
    c.icon(Icon::check,mark.cx(),mark.cy(),mark.w,paper,1.8f);
}

void draw_name(Canvas& c, const Row& row, std::wstring_view name, Box label, float size, Color fg) {
    if (label.w<=0) return;
    // Keep numbered siblings distinguishable when the common prefix alone
    // would fill the entire tile. Only the displayed caption is shortened.
    const auto stem=row.kind==Kind::file?name.substr(0,name.rfind(L'.')):name;
    auto split=stem.size();
    while (split && stem[split-1]>=L'0' && stem[split-1]<=L'9') --split;
    if (split && stem.size()-split>=2 && c.width(name,size,600)>label.w) {
        auto digits=stem.substr(split);
        const auto room=static_cast<std::size_t>(label.w/(size*.61f));
        if (room<=digits.size()+1) {
            if (room && room<digits.size()) digits.remove_prefix(digits.size()-room);
            c.text(digits,label,size,fg,600);
        } else {
            auto prefix=(std::min)(split,room-digits.size()-2);
            if (prefix && name[prefix-1]>=0xd800 && name[prefix-1]<=0xdbff) --prefix;
            auto text=std::wstring(name.substr(0,prefix))+L"…"+std::wstring(digits);
            if (c.width(text,size,600)>label.w) text=digits;
            c.text(text,label,size,fg,600);
        }
        return;
    }
    c.text(name,label,size,fg,600);
}

void draw_compact(Canvas& c, const Row& r, Box b, Color base, std::uint64_t bytes, bool active) {
    c.fill(b,mix(base,paper,active?.81f:.94f),5);
    c.border(b.inset(.5f),mix(base,paper,.70f),5,1);
    const bool others=r.kind==Kind::others;
    const bool symbol=b.w>=146;
    const float left=b.x+(symbol?34.f:8.f);
    if (symbol) {
        const auto icon=others?Icon::list:r.kind==Kind::shared?Icon::details:
                        r.kind==Kind::folder?Icon::folder:Icon::file;
        c.icon(icon,b.x+18,b.cy(),16,base,1.6f);
    }
    if (others) c.icon(Icon::chevron,b.right()-15,b.cy(),15,teal,1.8f);
    auto right=b.right()-(r.kind==Kind::shared?10.f:32.f);
    const auto caption=others?L"其他 "+count_text(r.members)+L" 项":std::wstring{};
    const std::wstring_view name=others?caption:r.name;
    const auto size=size_text(bytes);
    const auto width=c.width(size,13,600)+3;
    if (right-left>=width+62) {
        const auto start=(std::min)(right-width,left+c.width(name,13,600)+16);
        c.text(size,{start,b.y,width,b.h},13,muted,600);
        right=start-11;
    }
    draw_name(c,r,name,{left,b.y,right-left,b.h},13,ink);
}

void draw_title(Canvas& c, const Row& r, Box bounds, Color fg, Color secondary,
                std::uint64_t bytes, float title_size, bool nested, bool checkbox) {
    if (bounds.w < 31 || bounds.h < 20) return;
    if (r.kind==Kind::others && bounds.h<34 && bounds.w>=98) {
        auto caption=L"其他 "+count_text(r.members)+L" 项";
        if (bounds.w>=200) caption+=L"   ·   "+size_text(bytes);
        c.text(caption,{bounds.x+9,bounds.y,bounds.w-35,bounds.h},13,fg,600);
        c.icon(Icon::chevron,bounds.right()-14,bounds.cy(),15,fg,1.8f);
        return;
    }
    const auto name = r.kind == Kind::others && bounds.w < 83 ?
        std::wstring_view(L"其他") : std::wstring_view(r.name);
    if (bounds.w < 57) {
        draw_name(c,r,name,{bounds.x+3,bounds.y+1,bounds.w-6,19},12,fg);
        return;
    }
    const float padding = bounds.w < 94 ? 6.f : nested ? 9.f : 13.f;
    const bool large = bounds.w > 180 && bounds.h > 87;
    const bool symbol = bounds.w >= 123 && r.kind == Kind::folder;
    const float left = bounds.x + padding;
    const float text_x = left + (symbol ? title_size + 6 : 0);
    const float cap = checkbox ? 30.f-padding : 0.f;
    const float title_y = bounds.y + (bounds.h > 54 ? padding - 3 : 1.f);
    const auto height = (std::min)(title_size + 7, bounds.h - 2);
    if (symbol) c.icon(Icon::folder, left + title_size*.5f, title_y + height*.5f - 1, title_size + 1, fg, 1.45f);
    draw_name(c,r,name,{text_x,title_y,bounds.right()-text_x-padding-cap,height},title_size,fg);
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
    } else if (r.kind == Kind::others && bounds.w >= 108 && bounds.h>=40) {
        c.circle(bounds.right()-15,bounds.y+15,9.5f,paper);
        c.icon(Icon::chevron,bounds.right()-15,bounds.y+15,15,teal,1.8f);
    }
}

void draw_group_preview(Canvas& c, const MapCell& group, Box b, SortBy sort, std::uint64_t total, bool nested,
                        std::vector<Hit>& hits, const Hit& hover, const Selection& marks, MapMode mode) {
    if (group.children.empty()) return;
    const auto grid=preview_grid(b,nested);
    if (!grid.rows) return;
    const bool multi=mode!=MapMode::replace;
    const auto count=(std::min)(group.children.size(),grid.columns*grid.rows);
    const auto columns=(count+grid.rows-1)/grid.rows;
    const auto rows=(count+columns-1)/columns;
    const auto step=(std::min)(44.f,(grid.bottom-grid.start)/static_cast<float>(rows));
    const Box label{b.x+grid.pad,b.y+(nested?5.f:11.f),b.w-2*grid.pad,25};
    if (b.w>=245 && total && total!=unknown) {
        wchar_t share[40]{};
        swprintf_s(share,L"占本层 %.1f%%",100.0 * quantity(group.item.size,sort) / total);
        c.text(share,label,13,nested?muted:0xe6f1f4,500,Align::right);
    }
    const auto column_w=(label.w+6)/static_cast<float>(columns);
    for (std::size_t i=0; i<count; ++i) {
        const auto& row=group.children[i].item;
        const Box line{label.x+column_w*static_cast<float>(i/rows),b.y+grid.start+step*static_cast<float>(i%rows),
                       column_w-6,step-3};
        const bool hot=(hover.part==Part::group_entry || hover.part==Part::tile_mark) && hover.row.path==row.path;
        const bool marked=marks.contains(row);
        const auto light=nested && !marked;
        c.fill(line,marked?0x22675f:light?(hot?0xc5e2de:paper):hot?0x345766:0x526978,5);
        const bool show_icon=line.w>=254;
        const bool show_size=line.w>=184;
        const float end=show_icon?26.f:9.f;
        draw_name(c,row,row.name,{line.x+33,line.y,line.w-33-end-(show_size?79.f:0.f),line.h},
                  line.w>=260?14.f:13.f,light?ink:paper);
        if (show_size)
            c.text(size_text(quantity(row.size,sort)),{line.right()-end-76,line.y,76,line.h},
                   12,light?muted:0xe6f1f4,500,Align::right);
        if (show_icon) c.icon(multi ? (row.kind==Kind::folder ? Icon::folder:Icon::file) : Icon::chevron,
               line.right()-14,line.cy(),14,light?teal:hot?mint:0xbcd3db);
        hits.push_back({line,Part::group_entry,row,group.item.others_limit,
            mode==MapMode::subtract?(marked?L"单击取消这一项的勾选":L"此项未勾选，保持不变"):
            multi?L"点选此项，再次单击取消":L"在「其他项目」完整列表中定位这一项"});
        if (marked || mode!=MapMode::subtract)
            tile_check(c,hits,hover,hits.size()-1,line.x+17,line.cy(),marked,light);
    }
}
bool same_box(Box a,Box b) {
    return a.x==b.x && a.y==b.y && a.w==b.w && a.h==b.h;
}
} // namespace

void MapLayout::fit(const View& view, Box bounds) {
    members_.reset();
    visible.first=0;
    visible.bars=false;
    if (!view.map_candidates) {
        source_.reset();
        visible.tiles.clear();
        return;
    }
    if (same_box(bounds,bounds_) && source_.lock()==view.map_candidates) return;
    visible.tiles=fit_level(*view.map_candidates,bounds,view.location,
        quantity(view.scope.unique,view.query.sort),view.query.sort,false);
    source_=view.map_candidates;
    bounds_=bounds;
}

void MapLayout::show_members(const std::shared_ptr<const View>& view, Box bounds,
                             std::size_t first, std::size_t list_rows) {
    // The list is a viewport into the larger map page. Keep that page
    // still when a click scrolls its corresponding row into the list.
    source_.reset();
    const auto count=view->row_count();
    const auto columns=static_cast<std::size_t>((std::max)(1.f,bounds.w/155));
    const auto rows=static_cast<std::size_t>((std::max)(1.f,bounds.h/88));
    const auto page=(std::min)(count,(std::max)(columns*rows,list_rows));
    const bool same_page=members_.lock()==view && visible.tiles.size()==page && first>=visible.first &&
        (std::min)(count,first+list_rows)<=visible.first+page;
    if (same_page && same_box(bounds,bounds_)) return;
    if (!same_page) {
        visible.first=(std::min)(first,count-page);
        visible.tiles.clear();
        visible.tiles.reserve(page);
        for (std::size_t i=0;i<page;++i)
            visible.tiles.push_back({view->row_at(visible.first+i),{}});
        members_=view;
    }
    bounds_=bounds;
    // The detail page must always expose every member, including entries
    // too small for a proportional cell. Use individual bars in that case.
    partition(visible.tiles,bounds,2.f,view->query.sort);
    visible.bars=std::any_of(visible.tiles.begin(),visible.tiles.end(),[](const MapCell& cell){
        return cell.bounds.w<108 || cell.bounds.h<66;
    });
    if (visible.bars) partition(visible.tiles,bounds,2.f,view->query.sort,true);
}

void draw_map_effect(Canvas& c, const Hit& h, MapDrag::Effect effect, bool show_sign) {
    const bool remove=effect==MapDrag::Effect::unmark;
    const auto& b=h.bounds;
    c.fill(b,remove?0xffaa48:0x24c697,3,.19f);
    if (b.w<7 || b.h<7) return;
    c.border(b.inset(1),remove?0x823b08:navy,3,2);
    c.border(b.inset(2.5f),remove?0xffc173:mint,2,1.5f);
    if (!show_sign || b.w<13 || b.h<13) return;
    // Cover the old tick even when a narrow tile puts it near the bottom.
    const auto mark=h.check_box.w ? h.check_box :
        h.part==Part::group_entry ? Box{b.x+9,b.cy()-9,18,18} :
        compact_check(b) ? small_check_box(b) : Box{b.right()-25,b.y+6,18,18};
    const auto x=mark.cx(), y=mark.cy(), half=mark.w*.27f;
    c.fill(mark.inset(-1),paper,4);
    c.fill(mark.inset(.5f),remove?0xa34b09:teal,3);
    c.line(x-half,y,x+half,y,paper,2);
    if (!remove) c.line(x,y-half,x,y+half,paper,2);
}

void draw_treemap(Canvas& c, const View& view, const MemberSlice& members, Box box,
                  std::vector<Hit>& hits, const Hit& hover, const std::wstring& focus,
                  const Selection& marks, MapMode mode) {
    const bool multi=mode!=MapMode::replace;
    const auto& tiles = members.tiles;
    const auto value = [&](const Row& r) { return quantity(r.size, view.query.sort); };
    const bool bars=members.bars;
    std::size_t next_id=tiles.size();
    c.clip(box);
    for (std::size_t i=0;i<tiles.size();++i) {
        const auto& tile=tiles[i];
        const auto& r = tile.item;
        const Box b=tile.bounds;
        if (b.w <= 1 || b.h <= 1) continue;
        const bool marked = marks.contains(r);
        const bool selected = !r.path.empty() && focus == r.path;
        const bool related = (!focus.empty() && within(focus, r.path)) ||
            (hover.part == Part::list_item && within(hover.row.path, r.path));
        const bool hot = (hover.part==Part::tile && hover.index==i) ||
            (hover.part==Part::tile_mark && hover.row.path==r.path);
        const Color base = aggregate(r) ? 0x647989 : group_color(members.first+i);
        const bool inset = r.kind == Kind::folder && !tile.children.empty();
        const bool wide = b.w > 258;
        const float header = wide ? 39.f : 56.f;
        const bool checkbox=(mode!=MapMode::subtract || marked) &&
            show_check(tile,hot,marked,multi);
        const auto strength = hot || selected ? .1f : 0.f;
        const Color title = mix(base, navy, .09f);
        const float radius = (std::min)({7.f, b.w*.15f, b.h*.15f});
        if (tile.compact) draw_compact(c,r,b,base,value(r),hot || selected || marked);
        else c.fill(b, bars ? mix(base, paper, hot || selected ? .79f : .91f) :
                 mix(title, paper, strength), radius);
        const auto tile_hit=hits.size();
        hits.push_back({{b.x,b.y,b.w,inset?header:b.h},Part::tile,r,i,{},inset});
        if (bars) {
            draw_title(c,r,b,ink,muted,value(r),b.w > 185 ? 16.f : 13.f,false,checkbox);
            const auto ratio = static_cast<double>(value(r))/static_cast<double>(value(tiles.front().item));
            const auto width = b.w-24;
            c.fill({b.x+12,b.bottom()-16,width,5},paper,2);
            c.fill({b.x+12,b.bottom()-16,(std::max)(2.f,width*static_cast<float>(ratio)),5},base,2);
        } else if (inset) {
            const float offset = 24.f;
            if (wide) {
                c.icon(Icon::folder, b.x + 21, b.y + 19, 18, paper, 1.5f);
                const auto label = size_text(value(r));
                const auto label_width = c.width(label, 14, 600) + 3;
                c.text(r.name, {b.x + 36, b.y, b.w - 60 - label_width - offset, header}, 16, paper, 600);
                c.text(label, {b.right() - label_width - 13 - offset, b.y, label_width, header},
                       14, 0xf1f9fb, 600, Align::right);
            } else draw_title(c, r, {b.x,b.y,b.w,57}, paper, 0xeef6fa, value(r), 15, false, checkbox);
            const auto draw_branch = [&](auto&& self, const MapCell& branch, std::size_t j,
                                         bool detail, std::uint64_t parent_size) -> void {
                const auto& child = branch.item;
                const Box inner=branch.bounds;
                if (inner.w < 1 || inner.h < 1) return;
                const auto id = next_id++;
                const bool child_hot = (hover.part==Part::tile && hover.index==id) ||
                    (hover.part==Part::tile_mark && hover.row.path==child.path);
                const bool child_selected = !child.path.empty() && focus == child.path;
                const bool child_checked = marks.contains(child);
                const bool expand = child.kind==Kind::folder && !branch.children.empty();
                const auto shade = static_cast<float>((j*7+2)%5);
                const float tone = aggregate(child) ? .88f : expand ? .45f + shade*.033f :
                                   detail ? .67f + shade*.055f : .55f + shade*.070f;
                const auto child_bg = mix(base, paper, tone + (child_hot ? .09f : 0));
                const auto child_fg = mix(base, navy, .68f);
                if (branch.compact)
                    draw_compact(c,child,inner,base,value(child),child_hot || child_selected || child_checked);
                else c.fill(inner, child_bg, (std::min)({4.f,inner.w*.18f,inner.h*.18f}));
                const auto child_hit=hits.size();
                hits.push_back({{inner.x,inner.y,inner.w,expand?49.f:inner.h},
                                Part::tile,child,id,{},expand});
                const bool roomy = inner.w > 160 && inner.h > 75;
                const bool check=(mode!=MapMode::subtract || child_checked) &&
                    show_check(branch,child_hot,child_checked,multi);
                if (!branch.compact)
                    draw_title(c, child, inner, child_fg, mix(base, navy, .48f), value(child),
                               roomy ? (expand ? 16.f : 15.f) : 13.f, true, check);
                if (expand) {
                    for (std::size_t k=0;k<branch.children.size();++k)
                        self(self,branch.children[k],k,true,value(child));
                } else if (child.kind==Kind::others)
                    draw_group_preview(c,branch,inner,view.query.sort,parent_size,true,hits,hover,marks,mode);
                if (child_selected || child_hot || child_checked)
                    c.border(inner.inset(1),child_checked?teal:child_selected?navy:paper,3,2);
                if (check)
                    tile_check(c,hits,hover,child_hit,inner.right()-16,
                               branch.compact?inner.cy():inner.y+15,child_checked,true);
                else if (child_checked) small_check(c,inner);
            };
            for (std::size_t j=0;j<tile.children.size();++j)
                draw_branch(draw_branch,tile.children[j],j,false,value(r));
        } else if (!tile.compact) {
            const float fs = b.w > 235 && b.h > 120 ? 21.f : b.w > 115 && b.h > 62 ? 16.f : 13.f;
            draw_title(c, r, b, paper, 0xecf5f7, value(r), fs, false, checkbox);
            if (r.kind == Kind::others)
                draw_group_preview(c,tile,b,view.query.sort,quantity(view.scope.unique,view.query.sort),false,hits,hover,marks,mode);
        }
        if ((marked || selected || related || hot) && b.w > 11 && b.h > 11) {
            c.border(b.inset(1),marked ? 0x06483f : (selected || related) ? 0x0d3443 : 0xcafcf1,radius,2);
            if (marked || selected || related) c.border(b.inset(3),marked?mint:paper,radius-1,1.5f);
        }
        if (checkbox)
            tile_check(c,hits,hover,tile_hit,b.right()-17,tile.compact?b.cy():b.y+(inset && wide?19.f:15.f),
                       marked,bars || tile.compact);
        else if (marked) small_check(c,b);
    }
    c.unclip();
}

} // namespace spacesprint::ui
