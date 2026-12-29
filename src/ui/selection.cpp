#include "view_model.hpp"
#include "direct_rows.hpp"
#include "../listing.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace spacesprint::ui {
namespace {
struct Identity {
    FileId id;
    std::uint64_t volume;
    Kind kind;
    bool operator==(const Identity&) const = default;
};

Identity identity(const DirectRows& rows, std::size_t pos) {
    const auto& item = rows.visible_item(pos);
    return {item.id, rows.volume, item.folder == none ? Kind::file : Kind::folder};
}

std::wstring prefix_for(const std::wstring& location) {
    auto prefix = location;
    if (!prefix.ends_with(L'\\')) prefix += L'\\';
    return prefix;
}

// Sort only selected row positions. For large lists, compare the first four
// distinguishing UTF-16 units as a number before consulting the name pool.
// Equal keys always fall back to the original ordinal comparison.
template<class Cancel>
bool sort_paths(const DirectRows& rows, std::vector<Index>& order, Cancel cancelled) {
    if (order.size() < 2) return true;
    struct Superseded {};
    const auto less = [&](Index a, Index b) { return rows.visible_name(a) < rows.visible_name(b); };
    if (order.size() < 1024) {
        std::sort(order.begin(),order.end(),less);
        return !cancelled();
    }
    auto common = rows.visible_name(order.front());
    bool sorted = true;
    for (std::size_t i = 1; i < order.size(); ++i) {
        if (cancelled()) return false;
        const auto name = rows.visible_name(order[i]);
        if (sorted && name < rows.visible_name(order[i-1])) sorted = false;
        const auto n = (std::min)(common.size(),name.size());
        std::size_t j = 0;
        while (j < n && common[j] == name[j]) ++j;
        common = common.substr(0,j);
    }
    if (sorted) return true;
    struct Key { std::uint64_t head; Index row; };
    std::vector<Key> keys;
    keys.reserve(order.size());
    for (const auto i : order) {
        if (cancelled()) return false;
        const auto name = rows.visible_name(i).substr(common.size(),4);
        std::uint64_t head = 0;
        for (std::size_t j = 0; j < name.size(); ++j)
            head |= std::uint64_t{name[j]} << (48-16*j);
        keys.push_back({head,i});
    }
    try {
        std::sort(keys.begin(),keys.end(),[&](const Key& a, const Key& b) {
            if (cancelled()) throw Superseded{};
            return a.head == b.head ? less(a.row,b.row) : a.head < b.head;
        });
    } catch (const Superseded&) { return false; }
    for (std::size_t i = 0; i < keys.size(); ++i) order[i] = keys[i].row;
    return true;
}
} // namespace

struct Selection::State {
    // Ranges share the original list just like Ctrl+A. Avoid building a
    // table of full paths or an exclusion mask while extending a range.
    std::shared_ptr<const DirectRows> bulk;
    std::size_t begin = 0, end = none;
    std::size_t count = 0;
    std::vector<bool> excluded;
    std::map<std::wstring, Identity, std::less<>> extra;

    Index find(std::wstring_view path) const {
        return bulk ? bulk->find(bulk->leaf(path)) : none;
    }

    bool covers(Index i) const {
        return i != none && i >= begin && i < end;
    }

    bool selected(Index i) const {
        return covers(i) && (excluded.empty() || !excluded[i]);
    }

    void drop_bulk() {
        bulk.reset();
        count = 0;
        std::vector<bool>().swap(excluded);
    }

    void exclude(Index i) {
        if (!selected(i)) return;
        if (count == 1) { drop_bulk(); return; }
        if (excluded.empty()) excluded.resize(bulk->size());
        excluded[i] = true;
        --count;
    }
};

Selection::State& Selection::write() {
    if (!state_) state_ = std::make_shared<State>();
    else if (state_.use_count() != 1) state_ = std::make_shared<State>(*state_);
    return *state_;
}

std::size_t Selection::size() const {
    return state_ ? state_->count + state_->extra.size() : 0;
}

bool Selection::contains(const Row& row) const {
    if (!state_ || row.path.empty()) return false;
    const Identity id{row.id, row.volume_serial, row.kind};
    const auto pos = state_->find(row.path);
    if (state_->selected(pos) && identity(*state_->bulk, pos) == id) return true;
    const auto it = state_->extra.find(row.path);
    return it != state_->extra.end() && it->second == id;
}

void Selection::select_all(const View& view) {
    select_range(view,0,view.row_count());
}

void Selection::select_range(const View& view, std::size_t first, std::size_t last) {
    last = (std::min)(last,view.row_count());
    if (first >= last) { clear(); return; }
    auto next = std::make_shared<State>();
    if (view.direct) {
        next->bulk = view.direct;
        next->begin = first;
        next->end = last;
        next->count = last-first;
    } else {
        // Ranking and small lists have bounded row counts.
        for (auto i = first; i < last; ++i) {
            const auto& row = view.rows[i];
            if (row.path.empty() || (row.kind != Kind::folder && row.kind != Kind::file)) continue;
            next->extra.try_emplace(row.path, Identity{row.id, row.volume_serial, row.kind});
        }
    }
    state_ = std::move(next);
}

void Selection::toggle(const Row& row) {
    if (row.path.empty() || (row.kind != Kind::folder && row.kind != Kind::file)) return;
    auto& s = write();
    const Identity id{row.id, row.volume_serial, row.kind};
    if (const auto it = s.extra.find(row.path); it != s.extra.end()) {
        const bool same = it->second == id;
        s.extra.erase(it);
        if (same) return;
    }
    const auto pos = s.find(row.path);
    if (s.covers(pos) && identity(*s.bulk, pos) == id) {
        if (s.selected(pos)) s.exclude(pos);
        else { s.excluded[pos] = false; ++s.count; }
    } else {
        // A newly clicked replacement is a new explicit selection. Never
        // reinterpret the previously selected identity at this path.
        s.exclude(pos);
        s.extra.emplace(row.path, id);
    }
}

void Selection::erase(const std::wstring& path, bool descendants) {
    if (empty()) return;
    auto& s = write();
    s.exclude(s.find(path));
    s.extra.erase(path);
    if (!descendants) return;
    const auto prefix = prefix_for(path);
    if (s.bulk && (s.bulk->location == path || s.bulk->location.starts_with(prefix))) s.drop_bulk();
    auto it = s.extra.lower_bound(prefix);
    while (it != s.extra.end() && it->first.starts_with(prefix)) it = s.extra.erase(it);
}

bool Selection::visit(const Visitor& visitor, bool path_order, const std::function<bool()>& obsolete) const {
    return visit_entries([&](const detail::SelectedPath& entry) {
        return visitor(entry.path,entry.id,entry.volume,entry.directory ? Kind::folder : Kind::file);
    },path_order,obsolete);
}

bool Selection::visit_entries(const std::function<bool(const detail::SelectedPath&)>& visitor,
        bool path_order, const std::function<bool()>& obsolete) const {
    if (!state_) return true;
    const auto& s = *state_;
    std::size_t steps = 0;
    const auto cancelled = [&] { return !(steps++ & 1023) && obsolete && obsolete(); };
    auto extra = s.extra.begin();
    const auto emit_extra = [&] {
        if (cancelled()) return false;
        const auto& [path,id] = *extra++;
        return visitor({path,id.id,id.volume,id.kind == Kind::folder});
    };
    if (s.bulk) {
        const auto& rows = *s.bulk;
        auto path = prefix_for(rows.location);
        const auto prefix = path.size();
        // A sparse selection should not keep a mostly unselected name pool
        // alive after the view has moved on.
        const bool share = s.count >= (rows.size()+1)/2;
        const auto emit_row = [&](std::size_t i) {
            const auto& pool = rows.resolve(i);
            const auto& item = pool.items[i];
            path.resize(prefix);
            path += pool.name(i);
            while (path_order && extra != s.extra.end() && extra->first < path)
                if (!emit_extra()) return false;
            return visitor({path,item.id,pool.volume,item.folder != none,share ? &pool.names : nullptr,item.offset});
        };
        const auto end = (std::min)(s.end,rows.size());
        if (path_order) {
            // Preserve clipboard ordering with just indices, not full paths.
            std::vector<Index> order;
            order.reserve(s.count);
            for (auto i = static_cast<Index>(s.begin); i < end; ++i) {
                if (cancelled()) return false;
                if (s.selected(i)) order.push_back(i);
            }
            if (!sort_paths(rows,order,cancelled)) return false;
            for (auto i : order) if (cancelled() || !emit_row(i)) return false;
        } else {
            for (auto i = static_cast<Index>(s.begin); i < end; ++i)
                if (cancelled() || (s.selected(i) && !emit_row(i))) return false;
        }
    }
    while (extra != s.extra.end()) if (!emit_extra()) return false;
    return true;
}

std::optional<Selection> Projector::reconcile(const Snapshot& data, const Selection& marked,
        const View& visible, const std::function<bool()>& obsolete) const {
    if (marked.empty()) return std::nullopt;
    const auto& old = *marked.state_;
    if (old.bulk && old.bulk == visible.direct && old.extra.empty()) return std::nullopt;
    const auto links = index();
    const auto stop = [&](std::size_t n) { return !(n % 1024) && obsolete && obsolete(); };
    Selection result;
    auto& next = result.write();
    if (old.bulk && old.bulk->volume == data.volume_serial) {
        const auto& rows = *old.bulk;
        if (visible.direct && !visible.query.others_limit && visible.location == rows.location &&
            visible.query.filter.empty()) {
            // An unfiltered list covers every direct child. Rebind survivors
            // to it, so that an old set of names cannot hold a stale view alive.
            const auto& current = *visible.direct;
            next.bulk = visible.direct;
            const auto keep = [&](std::size_t i, Index pos) {
                if (old.selected(pos) && identity(rows,pos) == identity(current,i)) ++next.count;
                else {
                    if (next.excluded.empty()) next.excluded.resize(current.size());
                    next.excluded[i] = true;
                }
            };
            if (!rows.base && !current.base && rows.names == current.names &&
                !rows.lookup.empty() && rows.lookup.size() == current.lookup.size()) {
                // Sharing the name pool also preserves the slot of every
                // distinct name, independently of the visible sort order.
                for (std::size_t slot = 0; slot < current.lookup.size(); ++slot) {
                    if (stop(slot)) return std::nullopt;
                    const auto i = current.lookup[slot];
                    if (i != none) keep(i,rows.lookup[slot]);
                }
            } else {
                for (std::size_t i = 0; i < current.size(); ++i) {
                    if (stop(i)) return std::nullopt;
                    keep(i,rows.find(current.visible_name(i)));
                }
            }
        } else {
            // The user may have navigated or filtered the list. Verify the
            // entire original directory rather than dropping hidden choices.
            const auto dir = resolve_directory(data,rows.location);
            if (data.directory_path(dir) == rows.location) {
                next.bulk = old.bulk;
                next.excluded.assign(rows.size(),true);
                const auto see = [&](std::wstring_view name, Kind kind, FileId id) {
                    const auto pos = rows.find(name);
                    if (old.selected(pos) && next.excluded[pos] &&
                        identity(rows,pos) == Identity{id,data.volume_serial,kind}) {
                        next.excluded[pos] = false;
                        ++next.count;
                    }
                };
                std::size_t visited = 0;
                for (auto i = links->first_child[dir]; i != none; i = links->next_child[i]) {
                    if (stop(visited++)) return std::nullopt;
                    see(data.directories[i].name,Kind::folder,data.directories[i].id);
                }
                for (auto i = links->first_entry[dir]; i != none; i = links->next_entry[i]) {
                    if (stop(visited++)) return std::nullopt;
                    see(data.entry_name(i),Kind::file,data.files[data.entries[i].file].id);
                }
            }
        }
        if (!next.count) next.drop_bulk();
        else if (next.bulk != visible.direct && next.count <= 128 && next.count*8 < rows.size()) {
            // Keep only a handful of survivors when a hidden directory shrank.
            const auto prefix = prefix_for(rows.location);
            for (Index i = 0; i < rows.size(); ++i) {
                if (stop(i)) return std::nullopt;
                if (next.selected(i))
                    next.extra.emplace(prefix+std::wstring(rows.visible_name(i)),identity(rows,i));
            }
            next.drop_bulk();
        }
    }

    // Sparse selections span multiple directories. Resolve each parent once,
    // keeping the exact path, type, volume and object ID contract.
    using Source = decltype(old.extra)::value_type;
    using Names = std::unordered_map<std::wstring_view, const Source*>;
    std::unordered_map<std::wstring_view, Names> parents;
    for (const auto& entry : old.extra) {
        const std::wstring_view path = entry.first;
        const auto slash = path.find_last_of(L'\\');
        if (slash == path.npos) continue;
        const auto parent = path.substr(0, (std::max)(data.root.size(),slash));
        parents[parent].emplace(path.substr(slash+1), &entry);
    }
    std::size_t visited = 0;
    for (auto& [parent,names] : parents) {
        const auto directory = resolve_directory(data,parent);
        if (data.directory_path(directory) != parent) continue;
        const auto observe = [&](std::wstring_view name, Kind kind, FileId id) {
            const auto it = names.find(name);
            if (it != names.end() && it->second->second == Identity{id,data.volume_serial,kind}) {
                next.extra.insert(*it->second);
                names.erase(it);
            }
        };
        for (auto i = links->first_child[directory]; i != none && !names.empty(); i = links->next_child[i]) {
            if (stop(visited++)) return std::nullopt;
            observe(data.directories[i].name, Kind::folder, data.directories[i].id);
        }
        for (auto i = links->first_entry[directory]; i != none && !names.empty(); i = links->next_entry[i]) {
            if (stop(visited++)) return std::nullopt;
            observe(data.entry_name(i), Kind::file, data.files[data.entries[i].file].id);
        }
    }
    if (next.bulk == old.bulk && result.size() == marked.size()) return std::nullopt;
    return result;
}

} // namespace spacesprint::ui
