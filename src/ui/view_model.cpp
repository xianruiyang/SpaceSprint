#include "view_model.hpp"
#include "direct_rows.hpp"
#include "../internal.hpp"
#include "../listing.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <array>
#include <bit>
#include <iterator>
#include <optional>
#include <string_view>
#include <utility>

namespace spacesprint::ui {
namespace {

constexpr std::size_t ranking_limit = 100;
// Bound the worker's snapshot, not the number of rectangles on screen.
// At each depth sibling folders share this budget in proportion to their bytes.
constexpr std::size_t map_candidate_budget = 2048;
constexpr std::size_t inline_row_limit = 512;

struct Obsolescence {
    const std::function<bool()>& check;
    mutable bool canceled = false;

    bool now() const {
        if (!canceled && check) canceled = check();
        return canceled;
    }
    bool periodically(std::size_t offset) const {
        return (offset & 1023) == 0 && now();
    }
};

bool equal_ordinal(std::wstring_view left, std::wstring_view right) {
    return left.size() == right.size() &&
        CompareStringOrdinal(left.data(), static_cast<int>(left.size()),
            right.data(), static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
}

bool contains_name(std::wstring_view name, std::wstring_view term, bool suffix) {
    return FindNLSStringEx(LOCALE_NAME_INVARIANT,
        (suffix ? FIND_ENDSWITH : FIND_FROMSTART) | NORM_IGNORECASE,
        name.data(), static_cast<int>(name.size()), term.data(), static_cast<int>(term.size()),
        nullptr, nullptr, nullptr, 0) >= 0;
}

wchar_t ascii_lower(wchar_t c) {
    return c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c + (L'a' - L'A')) : c;
}

bool basic_name_character(wchar_t c) {
    const auto lower = ascii_lower(c);
    return (lower >= L'a' && lower <= L'z') || (c >= L'0' && c <= L'9') ||
        c == L'.' || c == L'_';
}

bool basic_contains(std::wstring_view name, std::wstring_view lower, bool suffix) {
    const auto equal = [](wchar_t character, wchar_t expected) {
        return ascii_lower(character) == expected;
    };
    if (suffix) {
        if (name.size() < lower.size()) return false;
        const auto tail = name.substr(name.size() - lower.size());
        return std::equal(tail.begin(), tail.end(), lower.begin(), equal);
    }
    return std::search(name.begin(), name.end(), lower.begin(), lower.end(), equal) !=
        name.end();
}

std::uint64_t selected(Bytes size, SortBy sort) {
    return sort == SortBy::logical ? size.logical : size.allocated;
}

std::uint64_t known(std::uint64_t value) {
    return value == unknown ? 0 : value;
}

Bytes file_bytes(const File& file) {
    return {known(file.logical), known(file.allocated)};
}

bool space(wchar_t c) {
    return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n';
}

struct SizeTerm {
    long double bytes;
    bool inclusive;
};

struct NameTerm {
    std::wstring text;
    bool suffix;
    std::wstring basic_lower;
};

struct Filter {
    std::vector<NameTerm> names;
    std::vector<SizeTerm> sizes;

    bool name_matches(std::wstring_view name) const {
        const bool basic_name = !names.empty() && !names.front().basic_lower.empty() &&
            std::all_of(name.begin(), name.end(), basic_name_character);
        return std::all_of(names.begin(), names.end(), [&](const NameTerm& term) {
            if (basic_name && !term.basic_lower.empty()) {
                return basic_contains(name, term.basic_lower, term.suffix);
            }
            return contains_name(name, term.text, term.suffix);
        });
    }

    bool size_matches(std::uint64_t value) const {
        return std::all_of(sizes.begin(), sizes.end(), [&](const SizeTerm& term) {
            if (value == unknown) return false;
            const auto bytes = static_cast<long double>(value);
            return term.inclusive ? bytes >= term.bytes : bytes > term.bytes;
        });
    }
};

std::optional<std::uint64_t> unit_scale(std::wstring_view unit) {
    if (unit.empty() || equal_ordinal(unit, L"B")) return 1;
    constexpr std::wstring_view decimal[] = {L"KB", L"MB", L"GB", L"TB", L"PB"};
    constexpr std::wstring_view binary[] = {L"KiB", L"MiB", L"GiB", L"TiB", L"PiB"};
    std::uint64_t scale_decimal = 1, scale_binary = 1;
    for (std::size_t i = 0; i < std::size(decimal); ++i) {
        scale_decimal *= 1000;
        scale_binary *= 1024;
        if (equal_ordinal(unit, decimal[i])) return scale_decimal;
        if (equal_ordinal(unit, binary[i])) return scale_binary;
    }
    return std::nullopt;
}

bool read_size(std::wstring_view input, std::size_t& position, Filter& filter) {
    std::size_t cursor = position + 1;
    const bool inclusive = cursor < input.size() && input[cursor] == L'=';
    if (inclusive) ++cursor;
    while (cursor < input.size() && space(input[cursor])) ++cursor;
    bool digit = false;
    bool fraction = false;
    long double value = 0;
    long double divisor = 1;
    while (cursor < input.size()) {
        const wchar_t c = input[cursor];
        if (c == L'.' && !fraction) {
            fraction = true;
        } else if (c >= L'0' && c <= L'9') {
            digit = true;
            if (fraction) {
                divisor *= 10;
                value += (c - L'0') / divisor;
            } else {
                value = value * 10 + (c - L'0');
            }
        } else {
            break;
        }
        ++cursor;
    }
    if (!digit) return false;

    const auto number_end = cursor;
    while (cursor < input.size() && space(input[cursor])) ++cursor;
    const auto unit_start = cursor;
    while (cursor < input.size() && !space(input[cursor])) ++cursor;
    const auto scale = unit_scale(input.substr(unit_start, cursor - unit_start));
    if (!scale && unit_start == number_end) return false;
    filter.sizes.push_back({value * scale.value_or(1), inclusive});
    position = scale ? cursor : number_end;
    return true;
}

Filter parse_filter(std::wstring_view input) {
    Filter result;
    for (std::size_t i = 0; i < input.size();) {
        if (space(input[i])) {
            ++i;
            continue;
        }
        if (input[i] == L'>' && read_size(input, i, result)) continue;
        const bool quoted = input[i] == L'"';
        if (quoted) ++i;
        const auto start = i;
        while (i < input.size() && (quoted ? input[i] != L'"' : !space(input[i]))) ++i;
        auto name = input.substr(start, i - start);
        if (quoted && i < input.size()) ++i;
        const bool suffix = name.starts_with(L"*.");
        if (suffix) name.remove_prefix(1);
        if (!name.empty()) {
            NameTerm term{std::wstring(name), suffix, {}};
            // Keep Windows linguistic matching for names outside this simple ASCII set.
            if (std::all_of(name.begin(), name.end(), basic_name_character)) {
                term.basic_lower = term.text;
                std::transform(term.basic_lower.begin(), term.basic_lower.end(),
                    term.basic_lower.begin(), ascii_lower);
            }
            result.names.push_back(std::move(term));
        }
    }
    return result;
}

struct Candidate {
    Kind kind;
    Index index;
    std::uint64_t score;
};

struct Listing {
    std::vector<Candidate> order;
    std::size_t units = 0, folders = 0;
    std::uint64_t bytes = 0;

    void add(Candidate item, std::size_t length) {
        order.push_back(item);
        units += length;
        folders += item.kind == Kind::folder;
        bytes += item.score;
    }
};

bool higher(const Candidate& left, const Candidate& right) {
    if (left.score != right.score) return left.score > right.score;
    if (left.kind != right.kind) return left.kind < right.kind;
    return left.index < right.index;
}

// Incremental merges can renumber entries. Compare sibling names in-place so
// equal-sized objects keep their map membership without allocating paths.
struct MapOrder {
    const Snapshot& data;

    std::wstring_view name(const Candidate& candidate) const {
        if (candidate.kind == Kind::folder) return data.directories[candidate.index].name;
        return data.entry_name(candidate.index);
    }

    bool operator()(const Candidate& left, const Candidate& right) const {
        if (left.score != right.score || left.kind != right.kind) return higher(left,right);
        return name(left) < name(right);
    }
};

bool sort_listing(const Snapshot& data, std::vector<Candidate>& rows, const Obsolescence& stop) {
    if (stop.now()) return false;
    const MapOrder order{data};
    // Large enumerations often arrive in name order (or its reverse, from
    // the index chains). Verify the exact tie order first. Stable byte passes
    // then need no further string comparisons, even for equal allocations.
    if (rows.size() >= 2048) {
        bool ordered = true;
        std::uint64_t varying = 0;
        std::vector<Candidate> scratch;
        std::size_t group = 0;
        for (std::size_t first = 0; first < rows.size() && ordered; ) {
            if (first && rows[first-1].kind > rows[first].kind) { ordered = false; break; }
            if (first && rows[first-1].kind != rows[first].kind) group = first;
            auto end = first+1;
            int direction = 0;
            varying |= rows.front().score ^ rows[first].score;
            for (; end < rows.size() && rows[end].kind == rows[first].kind; ++end) {
                if (stop.periodically(end)) return false;
                varying |= rows.front().score ^ rows[end].score;
                const auto diff = order.name(rows[end-1]).compare(order.name(rows[end]));
                if (!diff) continue;
                const int step = diff < 0 ? 1 : -1;
                if (direction && direction != step) break;
                direction = step;
            }
            if (direction < 0) std::reverse(rows.begin()+first, rows.begin()+end);
            // Fresh entries followed by survivors give two sorted runs.
            // Avoid repeated merging on fragmented or unordered input.
            if (group != first) {
                if (end < rows.size() && rows[end].kind == rows[first].kind) { ordered = false; break; }
                scratch.resize(rows.size());
                auto a = group, b = first;
                for (auto i = group; i < end; ++i) {
                    if (stop.periodically(i)) return false;
                    if (b == end || (a < first && order.name(rows[a]) <= order.name(rows[b])))
                        scratch[i] = rows[a++];
                    else scratch[i] = rows[b++];
                }
                std::copy(scratch.begin()+group,scratch.begin()+end,rows.begin()+group);
            }
            first = end;
        }
        if (ordered) {
            if (!varying) return !stop.now();
            scratch.resize(rows.size());
            for (unsigned shift = 0; varying; shift += 8, varying >>= 8) {
                if (!(varying & 255)) continue;
                std::array<std::size_t,256> offsets{};
                const auto bucket = [shift](const Candidate& c) { return (~c.score >> shift) & 255; };
                for (const auto& c : rows) ++offsets[bucket(c)];
                std::size_t pos = 0;
                for (auto& n : offsets) { const auto count = n; n = pos; pos += count; }
                for (std::size_t i = 0; i < rows.size(); ++i) {
                    if (stop.periodically(i)) return false;
                    scratch[offsets[bucket(rows[i])]++] = rows[i];
                }
                rows.swap(scratch);
            }
            return !stop.now();
        }
    }
    if (!stop.check) {
        std::sort(rows.begin(), rows.end(), order);
    } else {
        struct Superseded {};
        std::size_t comparisons = 0;
        try {
            std::sort(rows.begin(), rows.end(), [&](const Candidate& a, const Candidate& b) {
                if (stop.periodically(comparisons++)) throw Superseded{};
                return order(a,b);
            });
        } catch (const Superseded&) { return false; }
    }
    return !stop.now();
}

template<class Compare>
std::optional<Candidate> retain(std::vector<Candidate>& items, Candidate candidate,
    std::size_t limit, Compare compare) {
    if (items.size() < limit) {
        items.push_back(candidate);
        std::push_heap(items.begin(), items.end(), compare);
        return std::nullopt;
    }
    if (!compare(candidate, items.front())) return candidate;
    const auto displaced = items.front();
    std::pop_heap(items.begin(), items.end(), compare);
    items.back() = candidate;
    std::push_heap(items.begin(), items.end(), compare);
    return displaced;
}

Row folder_row(const Snapshot& data, Index index, std::wstring path) {
    const auto& dir = data.directories[index];
    const auto& usage = dir.usage;
    auto name = std::wstring_view(dir.name);
    if (index == 0) {
        name = data.root;
        while (name.ends_with(L'\\')) name.remove_suffix(1);
        const auto separator = name.find_last_of(L'\\');
        if (separator != std::wstring_view::npos) name.remove_prefix(separator + 1);
    }
    return {Kind::folder, std::wstring(name), std::move(path),
        usage.unique, usage.files, usage.folders, usage.errors, false,
        dir.id, data.volume_serial, {}, 0, 0};
}

Row file_row(const Snapshot& data, Index index, std::wstring_view parent) {
    const auto& entry = data.entries[index];
    const auto& file = data.files[entry.file];
    const auto name = data.entry_name(index);
    return {Kind::file, std::wstring(name), detail::join(parent, name), {file.logical, file.allocated},
        1, 0, 0, index != file.first_entry || entry.parent != file.charged_to,
        file.id, data.volume_serial, {}, 0, 0};
}

bool index_names(DirectRows& rows, const Obsolescence& stop) {
    if (rows.base) {
        rows.positions.assign(rows.base->items.size() + rows.items.size(), none);
        for (Index i = 0; i < rows.order.size(); ++i) {
            if (stop.periodically(i)) return false;
            rows.positions[rows.order[i]] = i;
        }
    }
    if (rows.items.empty() || rows.items.size() >= none) return true;
    rows.lookup.assign(std::bit_ceil(rows.items.size() + (rows.items.size()+1)/2), none);
    for (Index i = 0; i < rows.items.size(); ++i) {
        if (stop.periodically(i)) return false;
        rows.lookup[rows.slot_for(rows.name(i))] = i;
    }
    return true;
}

bool matches(const DirectRows& rows, const Snapshot& data, Candidate c, Index index) {
    const auto& old = rows.items[index];
    if (c.kind == Kind::folder) {
        if (old.folder == none) return false;
        const auto& dir = data.directories[c.index];
        const auto& u = dir.usage;
        const auto& counts = rows.folders[old.folder];
        return old.id == dir.id && old.size.logical == u.unique.logical &&
            old.size.allocated == u.unique.allocated && counts.files == u.files &&
            counts.folders == u.folders && counts.errors == u.errors;
    }
    const auto& e = data.entries[c.index];
    const auto& f = data.files[e.file];
    return old.folder == none && old.id == f.id && old.size.logical == f.logical &&
        old.size.allocated == f.allocated &&
        rows.aliases[index] == (c.index != f.first_entry || e.parent != f.charged_to);
}

bool before(const DirectRows& rows, std::size_t i, const Snapshot& data, Candidate other) {
    const auto& item = rows.items[i];
    const auto score = known(selected(item.size, rows.sort));
    if (score != other.score) return score > other.score;
    const auto kind = item.folder == none ? Kind::file : Kind::folder;
    if (kind != other.kind) return kind < other.kind;
    return rows.name(i) < MapOrder{data}.name(other);
}

void append(DirectRows& rows, const Snapshot& data, Candidate c, std::size_t offset) {
    if (c.kind == Kind::folder) {
        const auto& dir = data.directories[c.index];
        const auto& u = dir.usage;
        rows.items.push_back({u.unique, dir.id, offset, static_cast<Index>(dir.name.size()),
                              static_cast<Index>(rows.folders.size())});
        rows.folders.push_back({u.files, u.folders, u.errors});
        rows.aliases.push_back(false);
    } else {
        const auto& entry = data.entries[c.index];
        const auto& file = data.files[entry.file];
        rows.items.push_back({{file.logical, file.allocated}, file.id, offset, entry.length});
        rows.aliases.push_back(c.index != file.first_entry || entry.parent != file.charged_to);
    }
}
} // namespace

std::size_t View::row_count() const noexcept {
    return direct ? direct->size() : rows.size();
}

Row View::row_at(std::size_t i) const {
    if (!direct) return rows.at(i);
    const auto& pool = direct->resolve(i);
    const auto& item = pool.items.at(i);
    Row row;
    row.name = pool.name(i);
    row.path = detail::join(location, row.name);
    row.id = item.id;
    row.volume_serial = pool.volume;
    row.size = item.size;
    row.alias = pool.aliases[i];
    row.files = 1;
    if (item.folder != none) {
        const auto& counts = pool.folders[item.folder];
        row.kind = Kind::folder;
        row.files = counts.files;
        row.folders = counts.folders;
        row.errors = counts.errors;
    }
    return row;
}

std::size_t View::find_row(std::wstring_view path) const {
    if (!direct) {
        const auto it = std::find_if(rows.begin(), rows.end(), [&](const Row& row) { return row.path == path; });
        return static_cast<std::size_t>(it - rows.begin());
    }
    const auto pos = direct->find(direct->leaf(path));
    return pos == none ? row_count() : pos;
}

struct Projector::State {
    std::weak_ptr<const DirectRows> previous_rows;
    std::shared_ptr<detail::DirectoryIndex> links = std::make_shared<detail::DirectoryIndex>();
    std::vector<bool> seen, shared;
    std::vector<std::uint64_t> shared_count;
    std::vector<Index> progress_links;

    std::wstring filter_text;
    Filter filter;
    Index ranking_directory = none;
    SortBy ranking_sort = SortBy::allocated;
    std::vector<bool> in_scope;
    std::vector<Index> names_in_scope;
    std::vector<Candidate> ranked;
    std::size_t ranked_entries = 0;
    std::size_t ranked_matches = 0;
    bool static_ranked = false;
    Index static_scope = none;
    std::vector<bool> static_in_scope;
    std::vector<Index> scoped_entries;
    Index tile_directory = none;
    SortBy tile_sort = SortBy::allocated;
    std::shared_ptr<const std::vector<Tile>> static_tiles;

    bool linked(Index object) const {
        return !shared.empty() && shared[object];
    }

    bool ingest(const Snapshot& data, bool final, const Obsolescence& stop) {
        if (links->matches(data)) return true;
        if (final) {
            // A scope/filter change can leave empty vectors with sizeable
            // capacity. Drop all progress-only ranking storage before growing
            // the final index, including on a superseded final query.
            std::vector<Index>().swap(names_in_scope);
            std::vector<bool>().swap(in_scope);
            links->next_entry.reserve(data.entries.size());
            links->first_child.reserve(data.directories.size());
            links->next_child.reserve(data.directories.size());
            links->first_entry.reserve(data.directories.size());
        }
        for (std::size_t i = links->first_child.size(); i < data.directories.size(); ++i) {
            if (stop.periodically(i)) return false;
            links->add_directory(data.directories[i].parent);
        }

        links->first_entry.resize(data.directories.size(), none);
        const bool aliases = data.shared_files != 0;
        if (aliases) {
            // Before the first alias the append-only scan has exactly one
            // object per indexed entry. Its canonical name can change later.
            if (seen.empty()) seen.resize(links->next_entry.size(), true);
            seen.resize(data.files.size());
            shared.resize(data.files.size());
        }
        for (std::size_t i = links->next_entry.size(); i < data.entries.size(); ++i) {
            if (stop.periodically(i)) return false;
            const auto& entry = data.entries[i];
            links->add_entry(entry.parent);
            if (!aliases) continue;
            // The canonical name can change when the scanner discovers a
            // lexicographically earlier link. Count observed names instead.
            if (seen[entry.file] && !shared[entry.file]) {
                if (!final) progress_links.push_back(entry.file);
                shared[entry.file] = true;
            }
            seen[entry.file] = true;
        }
        // Charge can move to a higher ancestor as new names arrive. Keep a
        // compact list during enumeration and count each final object once.
        if (aliases) {
            shared_count.assign(data.directories.size(), 0);
            if (final) {
                for (Index i = 0; i < data.files.size(); ++i) {
                    if (stop.periodically(i)) return false;
                    if (shared[i]) ++shared_count[data.files[i].charged_to];
                }
            } else {
                for (const auto i : progress_links) ++shared_count[data.files[i].charged_to];
            }
        }
        if (final) {
            links->owner = &data;
            std::vector<bool>().swap(seen);
            std::vector<Index>().swap(progress_links);
        }
        return true;
    }

    Index resolve(const Snapshot& data, std::wstring_view request) const {
        if (request.empty()) return 0;
        auto path = std::wstring(request);
        std::replace(path.begin(), path.end(), L'/', L'\\');
        auto root = std::wstring_view(data.root);
        while (root.ends_with(L'\\')) root.remove_suffix(1);
        if (path.size() < root.size() ||
            (!equal_ordinal(std::wstring_view(path).substr(0, root.size()), root)) ||
            (path.size() > root.size() && path[root.size()] != L'\\')) return 0;

        Index directory = 0;
        auto rest = std::wstring_view(path).substr(root.size());
        while (!rest.empty()) {
            if (rest.front() == L'\\') {
                rest.remove_prefix(1);
                continue;
            }
            const auto end = rest.find(L'\\');
            const auto part = rest.substr(0, end);
            Index match = none;
            bool ambiguous = false;
            for (auto child = links->first_child[directory]; child != none; child = links->next_child[child]) {
                const auto& name = data.directories[child].name;
                if (part == name) {
                    match = child;
                    ambiguous = false;
                    break;
                }
                if (equal_ordinal(part, name)) {
                    ambiguous = match != none;
                    match = child;
                }
            }
            if (match == none || ambiguous) break;
            directory = match;
            if (end == std::wstring_view::npos) break;
            rest.remove_prefix(end);
        }
        return directory;
    }

    void consider(const Snapshot& data, Index entry) {
        const auto& file = data.files[data.entries[entry].file];
        const auto value = ranking_sort == SortBy::logical ? file.logical : file.allocated;
        if (value == unknown || !filter.size_matches(value)) return;
        ++ranked_matches;
        retain(ranked, {Kind::file, entry, known(value)}, ranking_limit, higher);
    }

    void rank_progress(const Snapshot& data, Index directory, SortBy sort) {
        bool rebuild = ranking_directory != directory || ranking_sort != sort;
        const bool aliases = data.shared_files != 0;
        // Only names that compete with another link need a per-file choice.
        // If the first link arrives later, rebuild that choice from the start.
        if (aliases && names_in_scope.empty() && ranked_entries) rebuild = true;
        if (rebuild) {
            ranking_directory = directory;
            ranking_sort = sort;
            in_scope.clear();
            names_in_scope.clear();
            ranked_entries = 0;
        }
        if (directory != 0) {
            for (std::size_t i = in_scope.size(); i < data.directories.size(); ++i) {
                in_scope.push_back(i == directory ||
                    (i != 0 && in_scope[data.directories[i].parent]));
            }
        }
        if (!aliases) {
            if (rebuild) {
                ranked.clear();
                ranked_matches = 0;
            }
            for (auto i = ranked_entries; i < data.entries.size(); ++i) {
                const auto index = static_cast<Index>(i);
                if (directory && !in_scope[data.entries[i].parent]) continue;
                if (filter.names.empty() || filter.name_matches(data.entry_name(index))) consider(data, index);
            }
            ranked_entries = data.entries.size();
            return;
        }
        names_in_scope.resize(data.files.size(), none);
        for (std::size_t i = ranked_entries; i < data.entries.size(); ++i) {
            const auto& entry = data.entries[i];
            auto& chosen = names_in_scope[entry.file];
            if (chosen != none) {
                // A later link can revise the engine's sizes even when outside this subtree.
                if (chosen < ranked_entries) rebuild = true;
            } else if ((directory == 0 || in_scope[entry.parent]) &&
                filter.name_matches(data.entry_name(static_cast<Index>(i)))) {
                chosen = static_cast<Index>(i);
                if (!rebuild) consider(data, chosen);
            }
        }
        ranked_entries = data.entries.size();
        if (rebuild) {
            ranked.clear();
            ranked_matches = 0;
            for (const auto entry : names_in_scope) {
                if (entry != none) consider(data, entry);
            }
        }
    }

    bool rank_static(const Snapshot& data, Index directory, SortBy sort,
        const Obsolescence& stop) {
        if (static_ranked && ranking_directory == directory && ranking_sort == sort) return true;
        // For a small subtree, walk its links once and keep only its entry
        // numbers for subsequent filters. For a broad scope a sequential scan
        // is cheaper and avoids a second, nearly full array of indices.
        const auto& usage = data.directories[directory].usage;
        const bool narrow = directory && (usage.paths + usage.folders) * 8 <
            data.entries.size() + data.directories.size();
        if (static_scope != directory) {
            static_scope = none;
            static_in_scope.clear();
            scoped_entries.clear();
            if (narrow) {
                scoped_entries.reserve(static_cast<std::size_t>(usage.paths));
                bool aliases = false;
                std::size_t visited = 0;
                auto dir = directory;
                for (;;) {
                    if (stop.periodically(visited++)) return false;
                    for (auto e = links->first_entry[dir]; e != none; e = links->next_entry[e]) {
                        if (stop.periodically(visited++)) return false;
                        scoped_entries.push_back(e);
                        aliases |= linked(data.entries[e].file);
                    }
                    if (links->first_child[dir] != none) {
                        dir = links->first_child[dir];
                        continue;
                    }
                    while (dir != directory && links->next_child[dir] == none)
                        dir = data.directories[dir].parent;
                    if (dir == directory) break;
                    dir = links->next_child[dir];
                }
                // Keep the first matching hard-link name in scan order.
                if (aliases) std::sort(scoped_entries.begin(), scoped_entries.end());
            } else if (directory != 0) {
                for (std::size_t i = 0; i < data.directories.size(); ++i) {
                    if (stop.periodically(i)) return false;
                    static_in_scope.push_back(i == directory ||
                        (i != 0 && static_in_scope[data.directories[i].parent]));
                }
            }
            static_scope = directory;
        }

        // A completed, alias-free scan cannot revise the sizes of the
        // previously ranked prefix. Keep a private heap until cancellation
        // checks pass, so switching the query never publishes a partial top.
        const bool resume = !static_ranked && ranked_entries && !narrow && !data.shared_files &&
            ranking_directory == directory && ranking_sort == sort;
        std::vector<Candidate> best;
        best.reserve(ranking_limit);
        if (resume) best.assign(ranked.begin(), ranked.end());
        std::vector<bool> matched_links;
        std::size_t matches = resume ? ranked_matches : 0;
        const auto length = narrow ? scoped_entries.size() : data.entries.size();
        for (std::size_t i = resume ? ranked_entries : 0; i < length; ++i) {
            if (stop.periodically(i)) return false;
            const auto index = narrow ? scoped_entries[i] : static_cast<Index>(i);
            const auto& entry = data.entries[index];
            if (!narrow && directory != 0 && !static_in_scope[entry.parent]) continue;
            const auto& file = data.files[entry.file];
            const auto value = sort == SortBy::logical ? file.logical : file.allocated;
            if (value == unknown || !filter.size_matches(value)) continue;
            const bool alias = linked(entry.file);
            if (alias && !matched_links.empty() && matched_links[entry.file]) continue;
            if (!filter.names.empty() && !filter.name_matches(data.entry_name(index))) continue;
            if (alias) {
                if (matched_links.empty()) matched_links.resize(data.files.size());
                matched_links[entry.file] = true;
            }
            ++matches;
            retain(best, {Kind::file, index, value}, ranking_limit, higher);
        }
        if (stop.now()) return false;
        ranked = std::move(best);
        ranked_matches = matches;
        ranking_directory = directory;
        ranking_sort = sort;
        static_ranked = true;
        return true;
    }

    Row materialize(const Snapshot& data, Candidate candidate, std::wstring_view parent) const {
        if (candidate.kind == Kind::file) return file_row(data, candidate.index, parent);
        const auto& name = data.directories[candidate.index].name;
        return folder_row(data, candidate.index, detail::join(parent, name));
    }

    bool direct_rows(const Snapshot& data, View& view, const Obsolescence& stop) const {
        const auto directory = view.directory;
        std::size_t visited = 0;
        Listing listing;
        if (view.query.filter.empty()) {
            auto count = view.scope.paths + view.scope.folders;
            for (auto child = links->first_child[directory]; child != none; child = links->next_child[child]) {
                if (stop.periodically(visited++)) return false;
                const auto& usage = data.directories[child].usage;
                count -= usage.paths + usage.folders;
            }
            listing.order.reserve(static_cast<std::size_t>(count));
        }
        for (auto child = links->first_child[directory]; child != none; child = links->next_child[child]) {
            if (stop.periodically(visited++)) return false;
            const auto& dir = data.directories[child];
            const auto score = selected(dir.usage.unique, view.query.sort);
            if (filter.name_matches(dir.name) && filter.size_matches(score)) {
                listing.add({Kind::folder, child, known(score)}, dir.name.size());
            }
        }
        for (auto i = links->first_entry[directory]; i != none; i = links->next_entry[i]) {
            if (stop.periodically(visited++)) return false;
            const auto& entry = data.entries[i];
            const auto& file = data.files[entry.file];
            const auto score = view.query.sort == SortBy::logical ? file.logical : file.allocated;
            if (filter.size_matches(score) && filter.name_matches(data.entry_name(i))) {
                listing.add({Kind::file, i, known(score)}, entry.length);
            }
        }
        return publish_rows(data, view, listing, stop);
    }

    bool publish_rows(const Snapshot& data, View& view, Listing& listing, const Obsolescence& stop) const {
        auto& order = listing.order;
        std::size_t visited = 0;
        view.matches = order.size();
        if (order.size() <= inline_row_limit) {
            if (!sort_listing(data, order, stop)) return false;
            view.rows.reserve(order.size());
            for (const auto item : order) view.rows.push_back(materialize(data, item, view.location));
        } else {
            auto compact = std::make_shared<DirectRows>();
            compact->volume = data.volume_serial;
            compact->location = view.location;
            compact->sort = view.query.sort;
            const auto prior = previous_rows.lock();
            auto text = std::make_shared<std::wstring>();
            compact->names = text;
            const MapOrder names{data};
            const auto add = [&](Candidate c) {
                append(*compact, data, c, text->size());
                *text += names.name(c);
            };
            bool reuse_names = false;
            if (prior && prior->volume == compact->volume && prior->location == compact->location &&
                !prior->lookup.empty() && prior->items.size() + order.size() < none) {
                // Identify full name-set matches separately from metadata
                // matches. Reusing text never transfers identity or selection.
                reuse_names = prior->items.size() == order.size() && prior->names->size() == listing.units;
                const bool same_sort = prior->sort == compact->sort;
                std::vector<bool> kept(prior->items.size()), unchanged(order.size());
                std::size_t changed = 0;
                for (std::size_t i = 0; i < order.size(); ++i) {
                    if (stop.periodically(i)) return false;
                    const auto old = prior->find(names.name(order[i]));
                    if (old == none) reuse_names = false;
                    if (same_sort && old != none && !kept[old] && matches(*prior, data, order[i], old))
                        kept[old] = unchanged[i] = true;
                    else ++changed;
                    if (changed > order.size()/4) break;
                }
                const auto common = order.size()-changed;
                if (changed <= order.size()/4 && common * 4 >= prior->items.size() * 3) {
                    std::size_t write = 0;
                    for (std::size_t i = 0; i < order.size(); ++i)
                        if (!unchanged[i]) order[write++] = order[i];
                    order.resize(write);
                    if (!sort_listing(data, order, stop)) return false;
                    compact->base = prior;
                    compact->order.reserve(view.matches);
                    compact->items.reserve(changed);
                    compact->aliases.reserve(changed);
                    std::size_t j = 0;
                    const auto add_changed = [&] {
                        compact->order.push_back(static_cast<Index>(prior->items.size()+j));
                        add(order[j++]);
                    };
                    for (Index i = 0; i < kept.size(); ++i) {
                        if (stop.periodically(i)) return false;
                        if (!kept[i]) continue;
                        while (j < changed && !before(*prior, i, data, order[j])) add_changed();
                        compact->order.push_back(i);
                    }
                    while (j < changed) add_changed();
                    if (!index_names(*compact, stop)) return false;
                    view.direct = std::move(compact);
                    return !stop.now();
                }
            }
            if (!sort_listing(data, order, stop)) return false;
            compact->items.reserve(order.size());
            compact->aliases.reserve(order.size());
            compact->folders.reserve(listing.folders);
            if (reuse_names) {
                // Verify every key exactly once during the dense rebuild.
                // Equal counts plus distinct occupied slots prove that the
                // visible name sets are identical, regardless of row order.
                compact->names = prior->names;
                compact->lookup.resize(prior->lookup.size(), none);
                for (const auto item : order) {
                    if (stop.periodically(visited++)) return false;
                    const auto slot = prior->slot_for(names.name(item));
                    if (prior->lookup[slot] == none || compact->lookup[slot] != none) {
                        reuse_names = false;
                        compact->names = text;
                        compact->items.clear();
                        compact->folders.clear();
                        compact->aliases.clear();
                        break;
                    }
                    compact->lookup[slot] = static_cast<Index>(compact->items.size());
                    append(*compact, data, item, prior->items[prior->lookup[slot]].offset);
                }
            }
            if (!reuse_names) {
                text->reserve(listing.units);
                for (const auto item : order) {
                    if (stop.periodically(visited++)) return false;
                    add(item);
                }
                if (!index_names(*compact, stop)) return false;
            }
            view.direct = std::move(compact);
        }
        return !stop.now();
    }

    std::vector<Tile> tile_rows(const Snapshot& data, Index directory,
        std::wstring_view path, SortBy sort, std::size_t limit,
        const Obsolescence& stop, std::uint64_t scope_size, unsigned depth, Listing* listing = nullptr) const {
        std::vector<Candidate> items;
        const auto& scope = data.directories[directory].usage;
        if (limit != all_map_members)
            items.reserve((std::min<std::size_t>)(limit,scope.paths+scope.folders));
        bool heap = false;
        Row others;
        others.kind = Kind::others;
        others.name = L"其他项目";
        const MapOrder order{data};
        const auto group = [&](const Candidate& member) {
            if (listing) {
                // Filter after displacement so a search never changes which
                // items belong to the group, including ties at the cutoff.
                if (filter.size_matches(member.score)) {
                    const auto name = order.name(member);
                    if (filter.name_matches(name)) listing->add(member, name.size());
                }
                return;
            }
            ++others.members;
            const auto* usage = member.kind == Kind::folder
                ? &data.directories[member.index].usage : nullptr;
            const auto size = usage ? usage->unique
                : file_bytes(data.files[data.entries[member.index].file]);
            others.size.logical += size.logical;
            others.size.allocated += size.allocated;
            others.files += usage ? usage->files : 1;
            others.folders += usage ? usage->folders + 1 : 0;
            others.errors += usage ? usage->errors : 0;
        };
        const auto add = [&](Candidate candidate) {
            if (!candidate.score) return;
            if (limit==all_map_members) group(candidate);
            else if (items.size() < limit) items.push_back(candidate);
            else {
                // Only a truncated layer needs a heap. Most fit completely
                // and can go straight to the final display sort.
                if (!heap) {
                    std::make_heap(items.begin(), items.end(), order);
                    heap = true;
                }
                if (const auto remainder = retain(items, candidate, limit, order)) group(*remainder);
            }
        };
        std::size_t visited = 0;
        for (auto child = links->first_child[directory]; child != none; child = links->next_child[child]) {
            if (stop.periodically(visited++)) return {};
            const auto& usage = data.directories[child].usage;
            add({Kind::folder, child, selected(usage.unique, sort)});
        }
        for (auto index = links->first_entry[directory]; index != none; index = links->next_entry[index]) {
            if (stop.periodically(visited++)) return {};
            const auto object = data.entries[index].file;
            if (linked(object)) continue;
            const auto size = file_bytes(data.files[object]);
            add({Kind::file, index, selected(size, sort)});
        }

        if (listing) return {};
        std::sort(items.begin(), items.end(), order);
        const auto shared_bytes = scope.shared_here;
        const auto shared_score = selected(shared_bytes, sort);
        const bool have_others = selected(others.size, sort) != 0;
        std::vector<Tile> rows;
        rows.reserve(items.size() + (shared_score != 0) + have_others);
        for (const auto candidate : items) {
            if (stop.canceled) return {};
            auto& tile = rows.emplace_back(Tile{materialize(data, candidate, path),{}});
            if (depth < 2 && candidate.kind == Kind::folder && scope_size) {
                const auto share = static_cast<double>(selected(tile.item.size,sort)) / scope_size;
                const auto allowance = static_cast<std::size_t>(share * map_candidate_budget);
                if (allowance >= 5)
                    tile.children = tile_rows(data,candidate.index,tile.item.path,sort,
                        allowance,stop,scope_size,depth+1);
            }
        }
        if (shared_score) {
            const auto point = std::find_if(rows.begin(), rows.end(), [&](const Tile& row) {
                return selected(row.item.size, sort) < shared_score;
            });
            Row shared_row;
            shared_row.kind = Kind::shared;
            shared_row.name = L"共享硬链接";
            shared_row.size = shared_bytes;
            shared_row.files = shared_count[directory];
            shared_row.aggregate_parent = path;
            rows.insert(point, Tile{std::move(shared_row),{}});
        }
        if (have_others) {
            others.aggregate_parent = path;
            others.others_limit = limit;
            rows.push_back({std::move(others),{}});
        }
        return rows;
    }
};

Projector::Projector() : state_(std::make_unique<State>()) {}
Projector::Projector(const View* previous) : Projector() {
    if (previous && previous->direct)
        state_->previous_rows = previous->direct->base ? previous->direct->base : previous->direct;
}
Projector::~Projector() = default;

std::shared_ptr<const detail::DirectoryIndex> Projector::index() const {
    return state_->links;
}

Index Projector::resolve_directory(const Snapshot& data, std::wstring_view path) const {
    return state_->resolve(data, path);
}

View Projector::project(const Snapshot& data, const Query& requested, bool final,
    const std::function<bool()>& obsolete) {
    const Obsolescence stop{obsolete};
    if (stop.now()) return {};
    View view;
    view.root = data.root;
    view.query = requested;
    auto& query = view.query;
    view.elapsed_ms = data.elapsed_ms;
    view.issues = data.issues;
    if (data.directories.empty()) return view;

    if (!state_->ingest(data, final, stop)) return {};
    const bool filter_changed = state_->filter_text != query.filter;
    if (filter_changed) {
        state_->filter_text = query.filter;
        state_->filter = parse_filter(query.filter);
        state_->ranking_directory = none;
        state_->static_ranked = false;
    }

    view.directory = state_->resolve(data, query.location);
    view.location = data.directory_path(view.directory);
    if (query.others_limit && !query.location.empty() && !equal_ordinal(query.location,view.location)) {
        // A missing directory resolves to its nearest ancestor, which owns a different group.
        query.others_limit = 0;
        query.ranking = true;
    }
    view.total = data.usage();
    view.scope = data.directories[view.directory].usage;
    std::vector<Index> ancestors;
    for (auto index = view.directory; index != none; index = data.directories[index].parent) {
        ancestors.push_back(index);
    }
    auto path = data.root;
    for (auto it = ancestors.rbegin(); it != ancestors.rend(); ++it) {
        if (*it != 0) path = detail::join(path, data.directories[*it].name);
        view.trail.push_back(folder_row(data, *it, path));
    }

    if (query.others_limit) {
        // Use the original layer's cutoff even for a nested tile. The window
        // draws the visible slice from this same continuous list.
        Listing listing;
        state_->tile_rows(data, view.directory, view.location, query.sort,
                          query.others_limit, stop, 0, 0, &listing);
        view.member_bytes = listing.bytes;
        if (stop.now() || !state_->publish_rows(data, view, listing, stop)) return {};
        return view;
    }
    if (query.ranking) {
        if (final) {
            if (!state_->rank_static(data, view.directory, query.sort, stop)) return {};
        } else {
            state_->rank_progress(data, view.directory, query.sort);
        }
        view.matches = state_->ranked_matches;
        auto ranking = state_->ranked;
        std::sort(ranking.begin(), ranking.end(), higher);
        view.rows.reserve(ranking.size());
        for (const auto candidate : ranking) {
            const auto parent = data.entries[candidate.index].parent;
            view.rows.push_back(file_row(data, candidate.index,
                parent == view.directory ? view.location : data.directory_path(parent)));
        }
    } else if (!state_->direct_rows(data, view, stop)) return {};

    if (stop.now()) return {};
    if (final && state_->tile_directory == view.directory && state_->tile_sort == query.sort) {
        view.map_candidates = state_->static_tiles;
        if (stop.now()) return {};
        return view;
    }
    const auto scope_size = selected(view.scope.unique, query.sort);
    view.map_candidates = std::make_shared<const std::vector<Tile>>(
        state_->tile_rows(data,view.directory,view.location,query.sort,map_candidate_budget,stop,scope_size,0));
    if (stop.now()) return {};
    if (final) {
        state_->static_tiles = view.map_candidates;
        state_->tile_directory = view.directory;
        state_->tile_sort = query.sort;
    }
    return view;
}

} // namespace spacesprint::ui
