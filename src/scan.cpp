#include "internal.hpp"
#include "win_handle.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace spacesprint {

bool Snapshot::complete() const {
    return !cancelled && !usage().errors && !usage().unknown_ids && !usage().unknown_sizes;
}

std::wstring Snapshot::directory_path(Index directory) const {
    std::vector<Index> stack;
    for (Index i = directory; i; i = directories.at(i).parent) stack.push_back(i);
    std::wstring path = root;
    for (auto it = stack.rbegin(); it != stack.rend(); ++it) {
        if (path.back() != L'\\') path += L'\\';
        path += directories[*it].name;
    }
    return path;
}

std::wstring_view Snapshot::entry_name(Index entry) const {
    const auto& e = entries.at(entry);
    return {names.data() + e.offset, e.length};
}

std::wstring Snapshot::entry_path(Index entry) const {
    return detail::join(directory_path(entries.at(entry).parent), entry_name(entry));
}

namespace detail {
namespace {
Index checked_index(std::size_t n) {
    if (n >= none) throw std::length_error("Index capacity exceeded");
    return static_cast<Index>(n);
}
} // namespace

std::wstring absolute_path(std::wstring_view input) {
    if (input.empty() || input.find(L'\0') != std::wstring_view::npos)
        throw std::invalid_argument("Expected a directory path");
    std::wstring path(input);
    std::replace(path.begin(), path.end(), L'/', L'\\');
    if (path.starts_with(L"\\\\.\\")) throw std::invalid_argument("Device paths are not directories");
    if (path.starts_with(L"\\\\?\\UNC\\")) path.replace(0, 8, L"\\\\");
    else if (path.starts_with(L"\\\\?\\")) {
        if (path.size() < 7 || path[5] != L':' || path[6] != L'\\')
            throw std::invalid_argument("Use a drive or UNC directory path");
        path.erase(0, 4);
    }
    if (path.size() == 2 && path[1] == L':') path += L'\\';
    const DWORD needed = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (!needed) win_error(GetLastError(), "GetFullPathNameW");
    std::wstring full(needed, L'\0');
    const auto size = GetFullPathNameW(path.c_str(), needed, full.data(), nullptr);
    if (!size || size >= needed) win_error(size ? ERROR_INSUFFICIENT_BUFFER : GetLastError(), "GetFullPathNameW");
    full.resize(size);
    while (full.size() > 3 && full.back() == L'\\') full.pop_back();
    return full;
}

namespace {
void add(std::uint64_t& total, std::uint64_t value) {
    if (value == unknown) return;
    if (value > std::numeric_limits<std::uint64_t>::max() - total)
        throw std::overflow_error("Byte total exceeds 64 bits");
    total += value;
}

void add(Bytes& value, std::uint64_t logical, std::uint64_t allocated) {
    add(value.logical, logical);
    add(value.allocated, allocated);
}

void roll_up(Usage& dst, const Usage& child) {
    dst.paths += child.paths;
    dst.files += child.files;
    dst.folders += 1 + child.folders;
    dst.reparse += child.reparse;
    dst.errors += child.errors;
    dst.unknown_ids += child.unknown_ids;
    dst.unknown_sizes += child.unknown_sizes;
    add(dst.by_path, child.by_path.logical, child.by_path.allocated);
    add(dst.unique, child.unique.logical, child.unique.allocated);
}

// Compare the two paths at the first component below their common ancestor.
// A directory component has a trailing backslash in the full path, which
// matters when one sibling name is a prefix of another (e.g. a.b and a\x).
bool earlier_path(const Snapshot& data, Index left, Index right) noexcept {
    const auto& dirs = data.directories;
    auto a = data.entries[left].parent, b = data.entries[right].parent;
    if (a == b) return data.entry_name(left) < data.entry_name(right);
    Index branch_a = none, branch_b = none;
    while (dirs[a].depth > dirs[b].depth) { branch_a = a; a = dirs[a].parent; }
    while (dirs[b].depth > dirs[a].depth) { branch_b = b; b = dirs[b].parent; }
    while (a != b) {
        branch_a = a; a = dirs[a].parent;
        branch_b = b; b = dirs[b].parent;
    }
    const auto x = branch_a == none ? data.entry_name(left) : std::wstring_view(dirs[branch_a].name);
    const auto y = branch_b == none ? data.entry_name(right) : std::wstring_view(dirs[branch_b].name);
    const auto n = (std::min)(x.size(), y.size());
    const auto order = x.substr(0, n).compare(y.substr(0, n));
    if (order) return order < 0;
    const auto next_a = n < x.size() ? x[n] : branch_a == none ? L'\0' : L'\\';
    const auto next_b = n < y.size() ? y[n] : branch_b == none ? L'\0' : L'\\';
    return next_a < next_b;
}
} // namespace

[[noreturn]] void win_error(std::uint32_t code, const char* where) {
    throw std::system_error(static_cast<int>(code), std::system_category(), where);
}

std::wstring extended_path(std::wstring_view absolute) {
    if (absolute.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + std::wstring(absolute.substr(2));
    return L"\\\\?\\" + std::wstring(absolute);
}

std::wstring join(std::wstring_view parent, std::wstring_view name) {
    std::wstring path;
    path.reserve(parent.size() + 1 + name.size());
    path += parent;
    if (!parent.empty() && parent.back() != L'\\') path += L'\\';
    path += name;
    return path;
}

bool is_ntfs(const std::wstring& path) {
    wchar_t fs[32]{};
    return GetVolumeInformationW(path.c_str(), nullptr, 0, nullptr, nullptr, nullptr, fs, 32)
        && std::wstring_view(fs) == L"NTFS";
}

bool valid(FileId id) {
    return (id.low || id.high) && !(id.low == unknown && (!id.high || id.high == unknown));
}

Builder::Builder(std::wstring root, const Options& opts) : options(opts),
    streaming_(opts.backend == Backend::directory && bool(opts.progress)) {
    result.root = std::move(root);
    result.directories.emplace_back();
}

double Builder::elapsed() const {
    return std::chrono::duration<double, std::milli>(Clock::now() - started_).count();
}

bool Builder::stopped() const {
    return options.cancelled && options.cancelled();
}

Index Builder::directory(Index parent, std::wstring_view name, FileId id) {
    const auto i = checked_index(result.directories.size());
    result.directories.push_back({std::wstring(name), parent, result.directories[parent].depth + 1, {}, id});
    if (streaming_) {
        for (auto dir = parent; dir != none; dir = result.directories[dir].parent)
            ++result.directories[dir].usage.folders;
    }
    return i;
}

void Builder::issue(Index parent, std::wstring_view name, std::wstring_view operation, std::uint32_t error) {
    result.directories[parent].usage.errors++;
    if (streaming_) {
        for (auto dir = result.directories[parent].parent; dir != none; dir = result.directories[dir].parent)
            ++result.directories[dir].usage.errors;
    }
    if (result.issues.size() >= 32) return;
    auto path = result.directory_path(parent);
    if (!name.empty()) path = join(path, name);
    result.issues.push_back({std::move(path), std::wstring(operation), error});
}

void Builder::skip(Index parent) {
    ++result.directories[parent].usage.reparse;
    if (streaming_) {
        for (auto dir = result.directories[parent].parent; dir != none; dir = result.directories[dir].parent)
            ++result.directories[dir].usage.reparse;
    }
}

std::size_t Builder::find_slot(FileId id) const {
    auto slot = file_hash(id) & (slots_.size() - 1);
    while (slots_[slot] != none && result.files[slots_[slot]].id != id)
        slot = (slot + 1) & (slots_.size() - 1);
    return slot;
}

void Builder::grow() {
    const auto required = std::bit_ceil(((result.files.size() + 1) * 10 + 6) / 7);
    slots_.assign(slots_.empty() ? (std::max)(std::size_t{1024}, required) : slots_.size() * 2, none);
    for (Index i = 0; i < result.files.size(); ++i) {
        const auto id = result.files[i].id;
        if (valid(id)) slots_[find_slot(id)] = i;
    }
}

Builder::DirectBatch Builder::release_direct(bool keep_index) {
    // Direct reads have no populated children. Errors, skips and missing
    // identities are already recorded at the root; the merged builder will
    // choose canonical names, count links and roll up totals exactly once.
    DirectBatch batch;
    batch.data = std::move(result);
    if (keep_index) batch.slots = std::move(slots_);
    return batch;
}

void Builder::take_direct(Index parent, DirectBatch& batch) {
    auto& shallow = batch.data;
    slots_ = std::move(batch.slots);
    result.entries = std::move(shallow.entries);
    result.files = std::move(shallow.files);
    result.names = std::move(shallow.names);
    for (auto& entry : result.entries) entry.parent = parent;
    for (auto& file : result.files) file.charged_to = parent;
    result.directories[parent].usage.unknown_ids += shallow.usage().unknown_ids;
    if (shallow.first_file_ms >= 0) result.first_file_ms = elapsed();
}

void Builder::take_subtree(Builder& branch, const std::vector<Index>& destinations) {
    auto& tree = branch.result;
    slots_ = std::move(branch.slots_);
    result.entries = std::move(tree.entries);
    result.files = std::move(tree.files);
    result.names = std::move(tree.names);
    for (auto& entry : result.entries) entry.parent = destinations[entry.parent];
    for (auto& file : result.files) {
        file.charged_to = destinations[file.charged_to];
        if (!valid(file.id)) ++result.directories[file.charged_to].usage.unknown_ids;
    }
}

void Builder::expect_replacement(std::uint64_t paths) {
    grow_at_ = none;
    if (paths < 1024 || paths >= none - result.entries.size()) return;
    expected_end_ = result.entries.size() + static_cast<std::size_t>(paths);
    grow_at_ = result.entries.size() + static_cast<std::size_t>(paths / 4);
}

void Builder::reserve_replacement() {
    // Directory sizes can collapse. Don't allocate for yesterday's contents
    // on the first miss. Cap speculative space and sample actual link density
    // and name lengths instead of assuming one file per path.
    grow_at_ = none;
    const auto count = result.entries.size();
    const auto extra = (std::min)({expected_end_ - count + 64, std::size_t{65536}, none - 1 - count});
    const auto estimate = [&](std::size_t used) {
        const auto increase = (std::min)(used * extra / count, none - 1 - used);
        return used + increase;
    };
    result.entries.reserve(count + extra);
    result.files.reserve(estimate(result.files.size()));
    result.names.reserve(estimate(result.names.size()));
}

Index Builder::ancestor(Index a, Index b) const {
    const auto& dirs = result.directories;
    while (dirs[a].depth > dirs[b].depth) a = dirs[a].parent;
    while (dirs[b].depth > dirs[a].depth) b = dirs[b].parent;
    while (a != b) {
        a = dirs[a].parent;
        b = dirs[b].parent;
    }
    return a;
}

void Builder::file(Index parent, std::wstring_view name, Meta meta, bool recheck) {
    if (meta.reparse) { skip(parent); return; }
    if (reuse_file && !parent && !meta.error && reuse_file(name, meta)) return;
    if (meta.error) issue(parent, name, L"metadata", meta.error);
    if (result.first_file_ms < 0 && meta.logical != unknown) result.first_file_ms = elapsed();
    const auto path_index = checked_index(result.entries.size());
    if (path_index == grow_at_) reserve_replacement();
    if (result.names.size() + name.size() >= none)
        throw std::length_error("Name pool exceeds 32-bit offsets");
    const auto offset = checked_index(result.names.size());
    result.names.insert(result.names.end(), name.begin(), name.end());
    if ((result.files.size() + 1) * 10 > slots_.size() * 7) grow();
    const bool has_id = valid(meta.id);
    const auto slot = has_id ? find_slot(meta.id) : 0;
    Index object = has_id ? slots_[slot] : none;
    File previous;
    if (object == none) {
        object = checked_index(result.files.size());
        result.files.push_back({meta.id, meta.logical, meta.allocated, path_index, parent});
        if (has_id) slots_[slot] = object;
        else if (!streaming_) ++result.directories[parent].usage.unknown_ids;
    } else {
        auto& existing = result.files[object];
        if (streaming_) previous = existing;
        existing.charged_to = ancestor(existing.charged_to, parent);
        if (recheck) recheck_link(existing, parent, name, meta);
    }
    result.entries.push_back({object, parent, offset, checked_index(name.size())});
    if (streaming_) stream_file(object, parent, previous);
}

void Builder::recheck_link(File& existing, Index parent, std::wstring_view name, const Meta& observed) {
    // NTFS directory metadata for another hard link can lag behind a write.
    if (existing.logical == observed.logical && existing.allocated == observed.allocated) return;
    ++result.metadata_queries;
    const auto current = inspect(extended_path(join(result.directory_path(parent), name)));
    if (current.error || current.id != observed.id || current.reparse) {
        issue(parent, name, L"hardlink-recheck", current.error ? current.error : ERROR_FILE_INVALID);
    } else {
        existing.logical = current.logical;
        existing.allocated = current.allocated;
    }
}

Index& Builder::next_link(Index entry) {
    const auto page = entry / link_page_size;
    if (page >= link_pages_.size()) link_pages_.resize(page + 1);
    auto& storage = link_pages_[page];
    if (!storage) {
        storage = std::make_unique<LinkPage>();
        storage->fill(none);
    }
    return (*storage)[entry % link_page_size];
}

void Builder::stream_file(Index object, Index parent, const File& previous) {
    auto& file = result.files[object];
    auto& dirs = result.directories;
    const auto each_ancestor = [&](Index dir, auto update) {
        for (; dir != none; dir = dirs[dir].parent) update(dirs[dir].usage);
    };
    const auto remove_bytes = [](Bytes& total, const File& old) {
        if (old.logical != unknown) total.logical -= old.logical;
        if (old.allocated != unknown) total.allocated -= old.allocated;
    };
    const bool unknown_size = file.logical == unknown || file.allocated == unknown;
    const bool shared = previous.first_entry != none;
    const bool resized = previous.logical != file.logical || previous.allocated != file.allocated;
    const bool recharged = resized || previous.charged_to != file.charged_to;
    if (shared) {
        auto& next = next_link(previous.first_entry);
        const bool first_alias = next == none;
        if (first_alias) ++result.shared_files;
        else if (recharged)
            remove_bytes(dirs[previous.charged_to].usage.shared_here, previous);
        if (recharged) each_ancestor(previous.charged_to, [&](Usage& u) {
            --u.files;
            u.unknown_sizes -= previous.logical == unknown || previous.allocated == unknown;
            remove_bytes(u.unique, previous);
        });
        if (resized) {
            for (auto i = previous.first_entry; i != none; i = next_link(i))
                each_ancestor(result.entries[i].parent, [&](Usage& u) { remove_bytes(u.by_path, previous); });
            for (auto i = previous.first_entry; i != none; i = next_link(i))
                each_ancestor(result.entries[i].parent, [&](Usage& u) { add(u.by_path, file.logical, file.allocated); });
        }
        if (first_alias || recharged)
            add(dirs[file.charged_to].usage.shared_here, file.logical, file.allocated);
        const auto entry = checked_index(result.entries.size() - 1);
        if (earlier_path(result, entry, file.first_entry)) {
            next_link(entry) = file.first_entry;
            file.first_entry = entry;
        } else {
            next_link(entry) = next;
            next = entry;
        }
    }
    each_ancestor(parent, [&](Usage& u) {
        ++u.paths;
        u.unknown_ids += !valid(file.id);
        add(u.by_path, file.logical, file.allocated);
    });
    if (!shared || recharged) each_ancestor(file.charged_to, [&](Usage& u) {
        ++u.files;
        u.unknown_sizes += unknown_size;
        add(u.unique, file.logical, file.allocated);
    });
}

void Builder::publish() {
    if (!streaming_ || result.first_file_ms < 0) return;
    const auto now = Clock::now();
    if (last_progress_ != Clock::time_point{} && now - last_progress_ < std::chrono::milliseconds(100))
        return;
    result.elapsed_ms = elapsed();
    result.enumerate_ms = result.elapsed_ms;
    options.progress(result);
    last_progress_ = Clock::now();
}

template<bool summarize>
void Builder::rank(const std::vector<bool>* shared) {
    const auto score = [&](Index i) {
        const auto& f = result.files[i];
        return options.sort == SortBy::logical ? f.logical : f.allocated;
    };
    // With "better" as heap comparator, the root is the least desirable retained item.
    const auto better = [&](Index a, Index b) {
        if (score(a) != score(b)) return score(a) > score(b);
        const auto& x = result.files[a];
        const auto& y = result.files[b];
        if (x.logical != y.logical) return x.logical > y.logical;
        if (x.id.low != y.id.low) return x.id.low < y.id.low;
        return x.id.high < y.id.high;
    };
    auto& top = result.largest;
    top.reserve((std::min)(options.top, result.files.size()));
    for (Index i = 0; i < result.files.size(); ++i) {
        if constexpr (summarize) {
            const auto& f = result.files[i];
            auto& u = result.directories[f.charged_to].usage;
            ++u.files;
            if (f.logical == unknown || f.allocated == unknown) ++u.unknown_sizes;
            add(u.unique, f.logical, f.allocated);
            if ((*shared)[i]) {
                ++result.shared_files;
                add(u.shared_here, f.logical, f.allocated);
            }
        }
        if (!options.top || score(i) == unknown) continue;
        if (top.size() == options.top) {
            if (!better(i, top.front())) continue;
            std::pop_heap(top.begin(), top.end(), better);
            top.pop_back();
        }
        top.push_back(i);
        std::push_heap(top.begin(), top.end(), better);
    }
    std::sort_heap(top.begin(), top.end(), better);
}

bool Builder::finish_reusing(Snapshot& base, const std::vector<Index>& destinations,
                             const std::vector<CachedEntry>& status) {
    if (streaming_ || options.top) return false;
    const auto keep = [&](Index i) {
        return destinations[base.entries[i].parent] != none &&
            (status.empty() || status[i] != CachedEntry::removed);
    };
    const auto incoming = result.entries.size(), incoming_files = result.files.size();
    const auto prefix = result.names.size();
    // A dense replacement is already stored in new arrays. Append the small
    // retained tail to those arrays rather than shifting it and copying every
    // incoming record back over the old generation under the publication lock.
    if (incoming && incoming >= (base.entries.size() + 1) / 2) return false;
    if (incoming_files && slots_.empty()) grow();
    bool linked = base.entries.size() != base.files.size() || incoming != incoming_files;
    std::vector<Usage> totals;
    totals.reserve(result.directories.size());
    const auto reset_totals = [&] {
        totals.clear();
        for (const auto& dir : result.directories) totals.push_back(dir.usage);
    };
    const auto account_path = [&](Index parent, const File& file) {
        auto& u = totals[parent];
        ++u.paths;
        add(u.by_path, file.logical, file.allocated);
    };
    const auto account_file = [&](Index parent, const File& file, bool shared) {
        auto& u = totals[parent];
        ++u.files;
        add(u.unique, file.logical, file.allocated);
        if (file.logical == unknown || file.allocated == unknown) ++u.unknown_sizes;
        if (shared) {
            ++result.shared_files;
            add(u.shared_here, file.logical, file.allocated);
        }
    };

    // In the common one-name case no object remapping table is necessary.
    // A new name can still point to a surviving object in an unrelated folder.
    reset_totals();
    std::size_t retained = 0, units = 0, cursor = 0;
    for (Index i = 0; i < base.entries.size(); ++i) {
        if (!(i % 4096) && stopped()) return false;
        const auto& e = base.entries[i];
        if (e.offset != cursor) return false;
        cursor += e.length;
        if (!keep(i)) continue;
        const auto& file = base.files[e.file];
        if (!linked && (e.file != i || (!slots_.empty() && valid(file.id) &&
            slots_[find_slot(file.id)] != none))) linked = true;
        if (!linked) {
            const auto parent = destinations[e.parent];
            account_path(parent, file);
            account_file(parent, file, false);
            if (!valid(file.id)) ++totals[parent].unknown_ids;
        }
        ++retained;
        units += e.length;
    }
    const auto count = checked_index(incoming + retained);
    const auto chars = checked_index(prefix + units);
    // A major purge should release capacity rather than hold empty arrays.
    if (!retained || count < base.entries.size() / 2 || chars < base.names.size() / 2) return false;

    struct ObjectRef { Index target = none, charge = none; };
    std::vector<ObjectRef> objects;
    std::size_t retained_files = retained;
    if (!linked) {
        for (const auto& file : result.files) {
            account_path(file.charged_to, file);
            account_file(file.charged_to, file, false);
        }
    } else {
        // First resolve every retained object and its surviving parents. Its
        // former canonical name or its former common ancestor may be gone.
        objects.resize(base.files.size());
        std::vector<bool> old_shared(base.files.size()), new_shared(incoming_files);
        for (Index i = 0; i < incoming; ++i) {
            const auto obj = result.entries[i].file;
            if (result.files[obj].first_entry != i) new_shared[obj] = true;
        }
        for (Index i = 0; i < base.entries.size(); ++i) {
            if (!(i % 4096) && stopped()) return false;
            if (!keep(i)) continue;
            const auto& e = base.entries[i];
            const auto parent = destinations[e.parent];
            const auto& file = base.files[e.file];
            auto& ref = objects[e.file];
            if (ref.charge == none) {
                ref.charge = parent;
                if (!slots_.empty() && valid(file.id)) ref.target = slots_[find_slot(file.id)];
            } else {
                ref.charge = ancestor(ref.charge, parent);
                old_shared[e.file] = true;
            }
            if (ref.target != none) {
                auto& fresh = result.files[ref.target];
                new_shared[ref.target] = true;
                fresh.charged_to = ancestor(fresh.charged_to, parent);
                if (!status.empty() && status[i] == CachedEntry::verified)
                    recheck_link(fresh, parent, base.entry_name(i), {file.id, file.logical, file.allocated});
            }
        }

        // Count object bytes only once, after any metadata reconciliation.
        // Assign retained object slots in old file order for safe compaction.
        reset_totals();
        retained_files = 0;
        for (Index i = 0; i < incoming_files; ++i)
            account_file(result.files[i].charged_to, result.files[i], new_shared[i]);
        for (Index i = 0; i < objects.size(); ++i) {
            auto& ref = objects[i];
            if (ref.charge == none || ref.target != none) continue;
            ref.target = checked_index(incoming_files + retained_files++);
            account_file(ref.charge, base.files[i], old_shared[i]);
        }
        for (const auto& e : result.entries) account_path(e.parent, result.files[e.file]);
        for (Index i = 0; i < base.entries.size(); ++i) {
            if (!(i % 4096) && stopped()) return false;
            if (!keep(i)) continue;
            const auto& e = base.entries[i];
            const auto parent = destinations[e.parent];
            const auto target = objects[e.file].target;
            const auto& file = target < incoming_files ? result.files[target] : base.files[e.file];
            account_path(parent, file);
            if (!valid(file.id)) ++totals[parent].unknown_ids;
        }
    }
    for (auto i = totals.size(); i-- > 1;)
        roll_up(totals[result.directories[i].parent], totals[i]);

    // Reserve each buffer separately. A failed allocation leaves every old
    // record valid; no allocation or cancellation point follows the commit.
    const auto reserve = [](auto& buffer, std::size_t needed) {
        if (needed > buffer.capacity())
            buffer.reserve(needed + (std::min)(needed / 16, none - 1 - needed));
    };
    reserve(base.files, incoming_files + retained_files);
    reserve(base.entries, count);
    reserve(base.names, chars);
    if (stopped()) return false;
    result.enumerate_ms = elapsed();

    if (linked) {
        for (Index i = 0; i < objects.size(); ++i) {
            const auto& ref = objects[i];
            if (ref.target == none || ref.target < incoming_files) continue;
            auto& file = base.files[ref.target - incoming_files];
            file = base.files[i];
            file.charged_to = ref.charge;
            file.first_entry = none;
        }
    }
    const auto old_count = base.entries.size();
    std::size_t written = 0, offset = 0;
    for (Index i = 0; i < old_count; ++i) {
        if (!keep(i)) continue;
        const auto e = base.entries[i];
        const auto parent = destinations[e.parent];
        const auto index = static_cast<Index>(incoming + written);
        if (offset != e.offset && e.length)
            std::memmove(base.names.data() + offset, base.names.data() + e.offset, e.length * sizeof(wchar_t));
        if (!linked) {
            auto& file = base.files[written];
            if (written != i) file = base.files[i];
            file.first_entry = index;
            file.charged_to = parent;
        }
        const auto object = linked ? objects[e.file].target : index;
        base.entries[written] = {object, parent, static_cast<Index>(prefix + offset), e.length};
        ++written;
        offset += e.length;
    }
    // Keep the same order as finish_cached: fresh records followed by retained
    // records in scan order. Equal-size ranking ties therefore stay stable.
    const auto prepend = [](auto& storage, auto& fresh, std::size_t kept) noexcept {
        using T = typename std::remove_reference_t<decltype(storage)>::value_type;
        static_assert(std::is_trivially_copyable_v<T> && std::is_nothrow_default_constructible_v<T>);
        storage.resize(kept + fresh.size());
        if (!fresh.empty()) {
            std::move_backward(storage.begin(), storage.begin() + kept, storage.end());
            std::copy(fresh.begin(), fresh.end(), storage.begin());
        }
        storage.swap(fresh);
    };
    prepend(base.files, result.files, retained_files);
    prepend(base.entries, result.entries, retained);
    prepend(base.names, result.names, units);
    if (linked) {
        for (Index i = 0; i < result.entries.size(); ++i) {
            auto& first = result.files[result.entries[i].file].first_entry;
            if (first == none || (first != i && earlier_path(result, i, first))) first = i;
        }
    }
    for (std::size_t i = 0; i < totals.size(); ++i) result.directories[i].usage = totals[i];
    if (result.first_file_ms < 0 && count > totals[0].unknown_sizes) result.first_file_ms = result.enumerate_ms;
    result.elapsed_ms = elapsed();
    return true;
}

void Builder::finish_cached(const Snapshot& base, const std::vector<Index>& destinations,
                            const std::vector<CachedEntry>& status) {
    // Old objects have already been deduplicated. Only a link into the freshly
    // read set can alias another object. Keep the hash table sized for that set.
    std::size_t retained = 0, units = 0;
    for (Index i = 0; i < base.entries.size(); ++i) {
        const auto& entry = base.entries[i];
        if (destinations[entry.parent] == none || (!status.empty() && status[i] == CachedEntry::removed)) continue;
        ++retained;
        units += entry.length;
    }
    if (!retained) { finish(); return; }
    if (!result.files.empty() && slots_.empty()) grow();
    if (units + result.names.size() >= none)
        throw std::length_error("Name pool exceeds 32-bit offsets");
    checked_index(result.entries.size() + retained);
    result.entries.reserve(result.entries.size() + retained);
    result.files.reserve(result.files.size() + (std::min)(base.files.size(), retained));
    result.names.reserve(result.names.size() + units);
    std::vector<Index> objects;
    // When a large branch was replaced, a few survivors should not require
    // an object-index array for the entire old snapshot. Use spare slots
    // already owned by the incoming batch if they can hold every survivor.
    const bool aliases = base.entries.size() != base.files.size();
    const bool use_slots = aliases && (result.files.size()+retained)*10 <= slots_.size()*7;
    if (aliases && !use_slots) objects.assign(base.files.size(), none);
    for (Index i = 0; i < base.entries.size(); ++i) {
        if (!(i % 4096) && stopped()) { result.cancelled = true; return; }
        const auto& entry = base.entries[i];
        const auto parent = destinations[entry.parent];
        if (parent == none || (!status.empty() && status[i] == CachedEntry::removed)) continue;
        const auto& file = base.files[entry.file];
        Index object = objects.empty() ? none : objects[entry.file];
        Index* slot = nullptr;
        if (object == none && !slots_.empty() && valid(file.id)) {
            slot = &slots_[find_slot(file.id)];
            object = *slot;
        }
        if (object == none) {
            object = static_cast<Index>(result.files.size());
            result.files.push_back({file.id, file.logical, file.allocated,
                static_cast<Index>(result.entries.size()), parent});
            if (use_slots && slot) *slot = object;
            if (!valid(file.id)) ++result.directories[parent].usage.unknown_ids;
            if (result.first_file_ms < 0 && file.logical != unknown) result.first_file_ms = elapsed();
        } else {
            // Fresh sizes take precedence even when an old link is encountered first
            // in lexical order. finish() chooses the display name and sums all links.
            auto& existing = result.files[object];
            existing.charged_to = ancestor(existing.charged_to, parent);
            if (!status.empty() && status[i] == CachedEntry::verified)
                recheck_link(existing, parent, base.entry_name(i), {file.id, file.logical, file.allocated});
        }
        if (!objects.empty()) objects[entry.file] = object;
        const auto offset = static_cast<Index>(result.names.size());
        const auto name = base.entry_name(i);
        result.names.insert(result.names.end(), name.begin(), name.end());
        result.entries.push_back({object, parent, offset, entry.length});
    }
    finish();
}

void Builder::finish(bool keep_index) {
    result.enumerate_ms = elapsed();
    if (!keep_index) std::vector<Index>().swap(slots_);
    if (streaming_) {
        link_pages_.clear();
        if (!result.cancelled) rank<false>();
        result.elapsed_ms = elapsed();
        return;
    }
    auto& dirs = result.directories;
    std::vector<bool> shared(result.files.size());
    for (Index i = 0; i < result.entries.size(); ++i) {
        const auto& e = result.entries[i];
        auto& f = result.files[e.file];
        auto& u = dirs[e.parent].usage;
        ++u.paths;
        add(u.by_path, f.logical, f.allocated);
        if (i != f.first_entry) {
            shared[e.file] = true;
            if (earlier_path(result, i, f.first_entry)) f.first_entry = i;
        }
    }
    rank<true>(&shared);
    for (auto i = dirs.size(); i-- > 1;) roll_up(dirs[dirs[i].parent].usage, dirs[i].usage);
    result.elapsed_ms = elapsed();
}
} // namespace detail

Snapshot scan(std::wstring_view root, const Options& options) {
    detail::Builder builder(detail::absolute_path(root), options);
    if (options.backend == Backend::volume) {
        const auto& path = builder.result.root;
        if (path.size() != 3 || path[1] != L':' || path[2] != L'\\' || !std::iswalpha(path[0]))
            throw std::invalid_argument("Volume mode requires a drive root, e.g. D:\\");
        detail::scan_volume(builder, path[0]);
    } else {
        detail::scan_directory(builder, options.backend == Backend::reference);
    }
    builder.finish();
    return std::move(builder.result);
}

Snapshot rescan(const Snapshot& base, Index directory, const Options& options) {
    if (directory >= base.directories.size()) throw std::out_of_range("Invalid rescan directory");
    if (options.backend == Backend::volume)
        throw std::invalid_argument("A directory refresh requires a directory backend");
    if (directory && (base.backend == Backend::volume || base.cancelled))
        throw std::invalid_argument("A subtree refresh requires a non-cancelled directory snapshot");

    Options merge_options = options;
    merge_options.progress = {};
    detail::Builder merged(base.root, merge_options);
    const auto selected = base.directory_path(directory);
    detail::Builder fresh(selected, options);
    // Open the selected path without renormalizing its enumerated leaf names.
    // Check the recorded ancestors too, since OPEN_REPARSE_POINT applies to the
    // last path component only. This probes attributes without enumerating them.
    std::vector<Index> ancestors;
    for (auto dir = base.directories[directory].parent; dir != none; dir = base.directories[dir].parent)
        ancestors.push_back(dir);
    auto path = detail::extended_path(base.root);
    for (auto it = ancestors.rbegin(); it != ancestors.rend() && !fresh.stopped(); ++it) {
        if (*it) path = detail::join(path, base.directories[*it].name);
        detail::DirectoryIdentity identity;
        const auto status = detail::directory_identity(path, identity);
        if (status) detail::win_error(status, "Check rescan ancestor");
        const auto previous = base.directories[*it].id;
        if ((detail::valid(previous) && previous != identity.id) ||
            (base.volume_serial && base.volume_serial != identity.volume_serial))
            detail::win_error(ERROR_FILE_INVALID, "Check rescan ancestor");
    }
    fresh.expect_replacement(base.directories[directory].usage.paths);
    detail::scan_directory(fresh, options.backend == Backend::reference, false, {},
        directory ? base.volume_serial : 0);
    fresh.finish(directory != 0 && !fresh.result.cancelled);
    if (!directory || fresh.result.cancelled) return std::move(fresh.result);

    auto& update = fresh.result;
    auto& out = merged.result;
    out.volume_serial = base.volume_serial ? base.volume_serial : update.volume_serial;
    out.directories[0].id = base.directories[0].id;
    out.backend = update.backend;
    out.workers = update.workers;
    out.fallback_directories = update.fallback_directories;
    out.metadata_queries = update.metadata_queries;

    // The input counters are recursive. Subtract each old child's counters from
    // its retained parent, including the root of the discarded subtree.
    const auto copy_counts = [&](Index dest, const Usage& source) {
        auto& usage = out.directories[dest].usage;
        usage.errors = source.errors;
        usage.reparse = source.reparse;
    };
    const auto subtract_child_counts = [&](Index dest, const Usage& child) {
        auto& usage = out.directories[dest].usage;
        usage.errors -= child.errors;
        usage.reparse -= child.reparse;
    };
    const auto cancelled = [&]() {
        fresh.result.cancelled = true;
        return std::move(fresh.result);
    };

    std::vector<Index> old_dirs(base.directories.size(), none);
    old_dirs[0] = 0;
    copy_counts(0, base.usage());
    Index new_root = none;
    for (Index i = 1; i < base.directories.size(); ++i) {
        if (merged.stopped()) return cancelled();
        const auto& dir = base.directories[i];
        const auto parent = old_dirs[dir.parent];
        if (parent == none) continue;
        subtract_child_counts(parent, dir.usage);
        if (i == directory) {
            new_root = merged.directory(parent, dir.name, update.directories[0].id);
        } else {
            old_dirs[i] = merged.directory(parent, dir.name, dir.id);
            copy_counts(old_dirs[i], dir.usage);
        }
    }

    std::vector<Index> new_dirs(update.directories.size(), new_root);
    copy_counts(new_root, update.usage());
    for (Index i = 1; i < update.directories.size(); ++i) {
        if (merged.stopped()) return cancelled();
        const auto& dir = update.directories[i];
        const auto parent = new_dirs[dir.parent];
        subtract_child_counts(parent, dir.usage);
        new_dirs[i] = merged.directory(parent, dir.name, dir.id);
        copy_counts(new_dirs[i], dir.usage);
    }

    out.issues = std::move(update.issues);
    const auto prefix = detail::join(selected, {});
    for (const auto& issue : base.issues) {
        if (out.issues.size() >= 32) break;
        if (issue.path != selected && !issue.path.starts_with(prefix)) out.issues.push_back(issue);
    }

    // Transfer the new observations before appending survivors. Fresh sizes
    // stay authoritative even when an object also has a name outside the tree.
    if (merged.stopped()) return cancelled();
    merged.take_subtree(fresh, new_dirs);
    out.first_file_ms = update.first_file_ms;
    merged.finish_cached(base, old_dirs, {});
    if (merged.stopped()) return cancelled();
    return std::move(out);
}

} // namespace spacesprint
