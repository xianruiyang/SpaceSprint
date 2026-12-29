#include "cleanup.hpp"

#include "internal.hpp"
#include "listing.hpp"
#include "recycle_shell.hpp"
#include "win_handle.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace spacesprint::cleanup {
namespace {
using detail::Clock;
using detail::Handle;
using detail::extended_path;

constexpr DWORD pinned_share = FILE_SHARE_READ | FILE_SHARE_WRITE;
constexpr DWORD open_flags = FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT;
constexpr auto stopped = HRESULT_FROM_WIN32(ERROR_CANCELLED);

struct Leaf {
    Index entry, owner;
};

struct Branch {
    Index directory, owner;
    std::vector<Leaf> files;
};

std::wstring_view parent_path(std::wstring_view path) {
    const auto at = path.find_last_of(L'\\');
    if (at == path.npos) return {};
    return path.substr(0, at == 2 && path[1] == L':' ? 3 : at);
}

bool below(std::wstring_view root, std::wstring_view path) {
    return path.size() > root.size() && path.starts_with(root) &&
        (root.back() == L'\\' || path[root.size()] == L'\\');
}

std::uint64_t available(const std::wstring& root) {
    ULARGE_INTEGER bytes{};
    auto path = extended_path(root);
    if (!path.ends_with(L'\\')) path += L'\\';
    return GetDiskFreeSpaceExW(path.c_str(), &bytes, nullptr, nullptr) ? bytes.QuadPart : unknown;
}

// Every ancestor is opened without FILE_SHARE_DELETE and retained until its
// child operation completes. A manifest never authorizes following a junction.
DWORD identify(HANDLE handle, FileId expected, std::uint64_t volume, bool directory,
               std::uint64_t length = unknown, DWORD* links = nullptr) {
    if (handle == INVALID_HANDLE_VALUE) return GetLastError();
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle, &info)) return GetLastError();
    if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return ERROR_CANT_ACCESS_FILE;
    if (bool(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory) return ERROR_FILE_INVALID;
    const auto current = detail::handle_identity(handle, info);
    if (!detail::valid(expected) || current.id != expected || current.volume_serial != volume)
        return ERROR_FILE_INVALID;
    if (length != unknown && ((std::uint64_t{info.nFileSizeHigh} << 32) | info.nFileSizeLow) != length)
        return ERROR_FILE_INVALID;
    if (links) *links = info.nNumberOfLinks;
    return ERROR_SUCCESS;
}

class PinnedPath {
    std::vector<std::unique_ptr<Handle>> chain_;
public:
    std::wstring path;
    DWORD open(const Snapshot& data, Index folder) {
        std::vector<Index> ancestors;
        for (auto i = folder; i != none; i = data.directories[i].parent) ancestors.push_back(i);
        path = extended_path(data.root);
        chain_.reserve(ancestors.size());
        for (auto it = ancestors.rbegin(); it != ancestors.rend(); ++it) {
            const auto& dir = data.directories[*it];
            if (*it) path = detail::join(path, dir.name);
            auto held = std::make_unique<Handle>(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                pinned_share, nullptr, OPEN_EXISTING, open_flags, nullptr));
            if (!*held) return GetLastError();
            if (const auto error = identify(held->value, dir.id, data.volume_serial, true)) return error;
            chain_.push_back(std::move(held));
        }
        return ERROR_SUCCESS;
    }
};

// Reuse a verified, rename-protected chain only for a bounded batch in one
// parent. Release it between batches so a long preview doesn't pin a folder
// for the whole scan. Execution constructs a fresh checker for each target.
class ItemCheck {
    PinnedPath ancestors_;
    Index parent_ = none;
    unsigned remaining_ = 0;
    std::size_t prefix_ = 0;
public:
    DWORD check(const Snapshot& data, const Item& item, DWORD* links = nullptr) {
        auto& path = ancestors_.path;
        if (parent_ != item.parent || !remaining_) {
            reset();
            if (const auto error = ancestors_.open(data, item.parent)) {
                reset();
                return error;
            }
            parent_ = item.parent;
            remaining_ = 256;
            if (!path.ends_with(L'\\')) path += L'\\';
            prefix_ = path.size();
        }
        --remaining_;
        path.resize(prefix_);
        path += item.name;
        Handle held(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, detail::share_all, nullptr,
                                OPEN_EXISTING, open_flags, nullptr));
        const auto length = item.directory ? unknown : data.files[data.entries[item.index].file].logical;
        return identify(held.value, item.id, data.volume_serial, item.directory, length, links);
    }

    void reset() {
        ancestors_ = {};
        parent_ = none;
    }
};

DWORD absent(const std::wstring& path) {
    if (GetFileAttributesW(extended_path(path).c_str()) != INVALID_FILE_ATTRIBUTES)
        return ERROR_ALREADY_EXISTS;
    const auto error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? ERROR_SUCCESS : error;
}

DWORD dispose(const std::wstring& path, FileId id, std::uint64_t volume, bool directory,
              std::uint64_t length, const std::atomic_bool& cancel) {
    Handle file(CreateFileW(path.c_str(), DELETE | FILE_READ_ATTRIBUTES, pinned_share, nullptr,
                            OPEN_EXISTING, open_flags, nullptr));
    if (!file) return GetLastError();
    if (const auto error = identify(file.value, id, volume, directory, length)) return error;
    if (cancel.load(std::memory_order_relaxed)) return ERROR_CANCELLED;
    // Do not clear READONLY, acquire privileges, or fall back to path deletion.
    FILE_DISPOSITION_INFO disposition{TRUE};
    return SetFileInformationByHandle(file.value, FileDispositionInfo, &disposition, sizeof(disposition))
        ? ERROR_SUCCESS : GetLastError();
}
} // namespace

struct Manifest {
    std::vector<Branch> branches;
    std::vector<std::wstring_view> prefixes;
    std::vector<std::shared_ptr<const std::wstring>> pools;
    std::pmr::monotonic_buffer_resource text;

    std::wstring_view store(std::wstring_view value) {
        if (value.empty()) return {};
        auto* p = static_cast<wchar_t*>(text.allocate(value.size()*sizeof(wchar_t),alignof(wchar_t)));
        std::copy(value.begin(),value.end(),p);
        return {p,value.size()};
    }

    std::wstring_view leaf(const detail::SelectedPath& source, std::wstring_view name) {
        if (source.names && *source.names) {
            const auto& pool = *source.names;
            // Never substitute a name based on an unchecked offset. Retain
            // the exact characters even if this selection becomes stale.
            if (source.offset <= pool->size()) {
                const auto part = std::wstring_view(*pool).substr(source.offset,name.size());
                if (part == name) {
                    if (std::find(pools.begin(),pools.end(),pool) == pools.end()) pools.push_back(pool);
                    return part;
                }
            }
        }
        return store(name);
    }
};

std::wstring_view Plan::prefix(const Item& item) const { return manifest->prefixes[item.prefix]; }

std::wstring Plan::path(const Item& item) const {
    const auto base = prefix(item);
    std::wstring full;
    full.reserve(base.size()+item.name.size());
    full.append(base).append(item.name);
    return full;
}

Target Plan::target(const Item& item) const {
    return {path(item),item.id,item.volume,item.directory};
}

Plan prepare(std::shared_ptr<const Snapshot> snapshot, std::vector<Target> selected,
             Mode mode, const std::atomic_bool& cancel) {
    return prepare(std::move(snapshot), std::move(selected), mode, cancel, nullptr);
}

Plan prepare(std::shared_ptr<const Snapshot> snapshot, std::vector<Target> selected,
             Mode mode, const std::atomic_bool& cancel, const detail::DirectoryIndex* index) {
    std::sort(selected.begin(), selected.end(), [](const Target& a, const Target& b) {
        return a.path < b.path;
    });
    return prepare_ordered(std::move(snapshot), selected.size(), [&](const EmitTarget& emit) {
        for (const auto& t : selected)
            if (!emit({t.path,t.id,t.volume,t.directory})) return false;
        std::vector<Target>().swap(selected);
        return true;
    },mode,cancel,index);
}

namespace {
// One slot per (parent, exact leaf) in a flat hash table. No path allocation
// or separate per-name hash nodes while matching against snapshot entries.
class TargetLookup {
    Plan& plan_;
    Manifest& storage_;
    std::vector<Index> slots_;
    std::unordered_map<std::wstring_view,Index> parents_;
    std::unordered_set<std::wstring_view> ancestors_;
    Index last_ = none;
    bool covered_ = false;

    Index parent_id(std::wstring_view prefix) const {
        const auto it = parents_.find(prefix);
        return it == parents_.end() ? none : it->second;
    }

    std::size_t slot_for(Index parent, std::wstring_view name) const {
        const auto mask = slots_.size()-1;
        auto slot = (std::hash<std::wstring_view>{}(name) + parent * 2654435761u) & mask;
        while (slots_[slot] != none) {
            const auto& item = plan_.items[slots_[slot]];
            if (item.prefix == parent && item.name == name) break;
            slot = (slot+1)&mask;
        }
        return slot;
    }

    bool covered(std::wstring_view prefix) const {
        const auto& root = plan_.snapshot->root;
        if (prefix.empty()) return false;
        for (auto dir = prefix.substr(0,prefix.size()-1); below(root,dir); dir = parent_path(dir)) {
            const auto split = dir.rfind(L'\\')+1;
            const auto owner = find(parent_id(dir.substr(0,split)),dir.substr(split));
            if (owner != none && plan_.items[owner].directory) return true;
        }
        return false;
    }
public:
    TargetLookup(Plan& plan, Manifest& storage, std::size_t count)
        : plan_(plan), storage_(storage), slots_(std::bit_ceil(count+(count+1)/2),none) {}

    Index find(Index parent, std::wstring_view name) const {
        return parent == none ? none : slots_[slot_for(parent,name)];
    }

    // Only resolve intermediate paths on the way to a selected parent.
    bool ancestor(std::wstring_view path) const { return ancestors_.contains(path); }
    bool has_ancestors() const { return !ancestors_.empty(); }
    Index folder(std::wstring path) const {
        if (!path.ends_with(L'\\')) path += L'\\';
        return parent_id(path);
    }

    void add(const detail::SelectedPath& source) {
        const auto path = source.path;
        const auto split = path.rfind(L'\\')+1;
        const auto prefix = path.substr(0,split), name = path.substr(split);
        const auto& data = *plan_.snapshot;
        if (last_ == none || storage_.prefixes[last_] != prefix) {
            last_ = parent_id(prefix);
            if (last_ == none) {
                last_ = static_cast<Index>(storage_.prefixes.size());
                const auto saved = storage_.store(prefix);
                storage_.prefixes.push_back(saved);
                parents_.emplace(saved,last_);
                if (!saved.empty()) {
                    for (auto dir = saved.substr(0,saved.size()-1); below(data.root,dir); dir = parent_path(dir))
                        if (!ancestors_.insert(dir).second) break;
                }
            }
            // The stream is ordered, so an ancestor can never appear later.
            covered_ = covered(prefix);
        }
        if (covered_) { ++plan_.collapsed; return; }
        auto& owner = slots_[slot_for(last_,name)];
        if (owner != none) { ++plan_.collapsed; return; }
        const auto pos = static_cast<Index>(plan_.items.size());
        auto& item = plan_.items.emplace_back();
        item.prefix = last_;
        item.name = storage_.leaf(source,name);
        item.id = source.id;
        item.volume = source.volume;
        item.directory = source.directory;
        if (!below(data.root,path) || !detail::valid(item.id) || item.volume != data.volume_serial)
            item.error = ERROR_FILE_INVALID;
        else owner = pos;
    }
};
} // namespace

Plan prepare_ordered(std::shared_ptr<const Snapshot> snapshot, std::size_t count,
                     const OrderedTargets& selected, Mode mode, const std::atomic_bool& cancel,
                     const detail::DirectoryIndex* index, std::atomic_uint64_t* checked) {
    if (!snapshot || snapshot->directories.empty() || snapshot->cancelled)
        throw std::invalid_argument("A completed directory snapshot is required");
    if (cancel) return {};
    if (count >= none) throw std::length_error("Too many cleanup targets");
    Plan plan;
    plan.snapshot = std::move(snapshot);
    plan.mode = mode;
    const auto& data = *plan.snapshot;
    auto manifest = std::make_shared<Manifest>();
    plan.manifest = manifest;
    plan.items.reserve(count);
    TargetLookup wanted(plan,*manifest,count);
    std::size_t seen = 0;
    if (!selected([&](const detail::SelectedPath& source) {
        if (cancel) return false;
        if (++seen > count) throw std::invalid_argument("Unexpected target count");
        wanted.add(source);
        return true;
    }) || cancel) return {};
    if (seen != count) throw std::invalid_argument("Incomplete target stream");

    ItemCheck checker;
    auto processed = plan.collapsed;
    const auto advance = [&] {
        if (checked && (++processed & 63) == 0) checked->store(processed,std::memory_order_relaxed);
    };
    std::vector<Index> branch(data.directories.size(), none);
    std::vector<bool> lookup(data.directories.size());
    lookup[0] = true;
    std::vector<Index> file_lookup(data.directories.size(),none);
    file_lookup[0] = wanted.folder(data.root);
    auto attach = [&](Index folder, Index owner) -> Branch& {
        if (branch[folder] == none) {
            branch[folder] = static_cast<Index>(manifest->branches.size());
            manifest->branches.push_back({folder, owner, {}});
        }
        return manifest->branches[branch[folder]];
    };
    for (Index i = 1; i < data.directories.size(); ++i) {
        if (cancel) return {};
        const auto& dir = data.directories[i];
        const auto parent = dir.parent;
        if (branch[parent] != none) {
            const auto owner = manifest->branches[branch[parent]].owner;
            if (owner != none) {
                attach(i, owner);
                continue;
            }
        }
        if (!lookup[parent]) continue;
        if (wanted.has_ancestors()) {
            auto path = data.directory_path(i);
            lookup[i] = wanted.ancestor(path);
            if (lookup[i]) file_lookup[i] = wanted.folder(std::move(path));
        }
        const auto owner = wanted.find(file_lookup[parent],dir.name);
        if (owner == none) continue;
        auto& item = plan.items[owner];
        item.index = i;
        item.parent = parent;
        if (!item.directory || dir.id != item.id) item.error = ERROR_FILE_INVALID;
        else if (dir.usage.reparse) item.error = ERROR_CANT_ACCESS_FILE;
        else if (dir.usage.errors || dir.usage.unknown_ids) item.error = ERROR_PARTIAL_COPY;
        else item.error = checker.check(data,item);
        advance();
        if (item.error) continue;
        item.folders = dir.usage.folders + 1;
        item.paths = dir.usage.paths;
        attach(i, owner);
    }

    checker.reset();
    // The completed map already links each parent to its direct files. With
    // multiple names per object, still inspect surviving links outside the
    // selection so shared allocation and the deletion preview remain exact.
    const bool indexed = index && index->matches(data) && data.entries.size() == data.files.size();
    const auto charge = [&](Index object, bool shared) {
        const auto size = data.files[object].allocated;
        if (size == unknown) ++plan.unknown_sizes;
        else {
            plan.allocated += size;
            if (shared) plan.shared += size;
        }
    };
    std::vector<unsigned char> names(indexed ? 0 : data.files.size());
    std::unordered_map<Index, std::pair<DWORD, DWORD>> direct_links;
    const auto consider = [&](Index i) {
        const auto& entry = data.entries[i];
        const auto& file = data.files[entry.file];
        const auto slot = branch[entry.parent];
        Index owner = slot == none ? none : manifest->branches[slot].owner;
        DWORD links = 0;
        if (owner == none && file_lookup[entry.parent] != none) {
            const auto target = wanted.find(file_lookup[entry.parent],data.entry_name(i));
            if (target != none) {
                auto& item = plan.items[target];
                item.index = i;
                item.parent = entry.parent;
                item.error = item.directory || file.id != item.id ?
                    ERROR_FILE_INVALID : checker.check(data,item,&links);
                advance();
                if (!item.error) {
                    item.paths = 1;
                    owner = target;
                    if (!indexed && links > 1) direct_links[entry.file].first = links;
                }
            }
        }
        if (owner == none) {
            if (!indexed) names[entry.file] |= 2;
            return;
        }
        if (indexed) charge(entry.file, links > 1);
        else names[entry.file] |= 1;
        attach(entry.parent, none).files.push_back({i, owner});
    };
    if (indexed) {
        for (Index dir = 0; dir < data.directories.size(); ++dir) {
            if (cancel) return {};
            if (branch[dir] == none && file_lookup[dir] == none) continue;
            for (auto i = index->first_entry[dir]; i != none; i = index->next_entry[i]) {
                if (cancel) return {};
                consider(i);
            }
            checker.reset();
            if (branch[dir] != none) {
                auto& files = manifest->branches[branch[dir]].files;
                std::reverse(files.begin(), files.end());
            }
        }
    } else {
        for (Index i = 0; i < data.entries.size(); ++i) {
            if (cancel) return {};
            consider(i);
        }
    }
    checker.reset();
    if (!direct_links.empty()) {
        for (const auto& group : manifest->branches) {
            for (const auto& leaf : group.files) {
                if (cancel) return {};
                const auto it = direct_links.find(data.entries[leaf.entry].file);
                if (it != direct_links.end()) ++it->second.second;
            }
        }
        for (const auto& [i, counts] : direct_links)
            if (counts.first > counts.second) names[i] |= 2;
    }
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (!(i & 1023) && cancel) return {};
        if (!(names[i] & 1)) continue;
        charge(static_cast<Index>(i), (names[i] & 2) != 0);
    }
    for (const auto& item : plan.items) {
        if (cancel) return {};
        if (item.error) continue;
        ++plan.eligible;
        plan.paths += item.paths;
        plan.folders += item.folders;
    }
    if (checked) checked->store(count,std::memory_order_relaxed);
    return plan;
}

namespace {
bool local_ntfs(const Snapshot& data) {
    if (data.root.starts_with(L"\\\\")) return false;
    wchar_t volume[MAX_PATH]{};
    return GetVolumePathNameW(data.root.c_str(), volume, MAX_PATH) &&
           GetDriveTypeW(volume) == DRIVE_FIXED && detail::is_ntfs(volume);
}

void permanently(const Plan& plan, Progress& progress, Report& report) {
    const auto& data = *plan.snapshot;
    const auto& branches = plan.manifest->branches;
    struct Chunk { const Branch* group; std::size_t begin, end; };
    std::vector<Chunk> chunks;
    // Opening and closing file handles dominate on local NTFS. Give workers
    // different parents where possible, retaining parallelism for a flat list.
    std::size_t limit = 4;
    std::size_t chunk_size = 96;
    if (plan.paths >= 4096 && local_ntfs(data)) {
        limit = std::clamp(std::thread::hardware_concurrency(), 4u, 16u);
        const auto per_worker = static_cast<std::size_t>(plan.paths / limit);
        chunk_size = std::clamp<std::size_t>(per_worker / 4, 96, 1024);
    }
    for (const auto& group : branches) {
        for (std::size_t i = 0; i < group.files.size(); i += chunk_size)
            chunks.push_back({&group, i, (std::min)(i + chunk_size, group.files.size())});
    }
    std::atomic_size_t cursor{0};
    std::vector<std::atomic_uint64_t> applied(plan.items.size());
    std::mutex errors;
    auto failed = [&](Index owner, DWORD error, std::wstring path) {
        std::lock_guard guard(errors);
        auto& item = report.items[owner];
        if (item.status == E_PENDING) {
            item.status = HRESULT_FROM_WIN32(error);
            item.problem_path = std::move(path);
        }
    };
    auto worker = [&] {
        try {
            while (!progress.cancel) {
                const auto index = cursor.fetch_add(1, std::memory_order_relaxed);
                if (index >= chunks.size()) break;
                const auto& job = chunks[index];
                PinnedPath parent;
                const auto opening = parent.open(data, job.group->directory);
                for (auto i = job.begin; i < job.end && !progress.cancel; ++i) {
                    const auto& leaf = job.group->files[i];
                    const auto& file = data.files[data.entries[leaf.entry].file];
                    const auto error = opening ? opening : dispose(
                        detail::join(parent.path, data.entry_name(leaf.entry)), file.id,
                        data.volume_serial, false, file.logical, progress.cancel);
                    if (error) failed(leaf.owner, error, data.entry_path(leaf.entry));
                    else {
                        applied[leaf.owner].fetch_add(1,std::memory_order_relaxed);
                        if (!plan.items[leaf.owner].directory) report.items[leaf.owner].status = S_OK;
                    }
                    ++progress.processed;
                }
            }
        } catch (...) { progress.cancel = true; }
    };
    {
        std::vector<std::jthread> workers;
        const auto count = (std::min)(limit, chunks.size());
        for (std::size_t i = 1; i < count; ++i) workers.emplace_back(worker);
        worker();
    }

    // Directory indices are parent-first. An unlisted child prevents disposal
    // of its parent; never enumerate and delete a late addition.
    for (auto it = branches.rbegin(); it != branches.rend() && !progress.cancel; ++it) {
        if (it->owner == none) continue;
        const auto& dir = data.directories[it->directory];
        PinnedPath parent;
        auto error = parent.open(data, dir.parent);
        if (!error) error = dispose(detail::join(parent.path, dir.name), dir.id,
            data.volume_serial, true, unknown, progress.cancel);
        auto& item = report.items[it->owner];
        if (error) failed(it->owner, error, data.directory_path(it->directory));
        else {
            ++applied[it->owner];
            if (it->directory == plan.items[it->owner].index && item.status == E_PENDING) item.status = S_OK;
        }
        ++progress.processed;
    }
    for (std::size_t i = 0; i < report.items.size(); ++i) report.items[i].applied = applied[i].load();
    // Even with Explorer monitoring paused, a partly cleaned folder needs
    // its interior refreshed. Its unchanged top-level ID cannot tell us that.
    for (const auto& branch : branches) {
        if (branch.owner == none) continue;
        const auto& item = report.items[branch.owner];
        if (item.status != S_OK && item.applied) report.affected.push_back(data.directory_path(branch.directory));
    }
}

void recycle(HWND owner, const Plan& plan, Progress& progress, Report& report) {
    // Each lane owns a separate STA and only writes its own receipt slots.
    // Keep ordinary selections together in one Shell operation. Large disjoint
    // directory trees can be processed concurrently after parent deduplication.
    struct Lane {
        std::vector<detail::RecycleTarget> targets;
        std::vector<std::size_t> indices;
        std::uint64_t weight = 0;
    };
    const auto large_tree = [](const Item& item) {
        return !item.error && item.directory && item.paths + item.folders >= 1024;
    };
    const auto trees = std::count_if(plan.items.begin(), plan.items.end(), large_tree);
    const bool direct = trees && local_ntfs(*plan.snapshot);
    const auto limit = direct ? std::clamp(std::thread::hardware_concurrency() / 2, 4u, 8u) : 4u;
    std::vector<Lane> lanes(std::clamp<std::size_t>(static_cast<std::size_t>(trees), 1, limit));
    for (std::size_t i = 0; i < plan.items.size(); ++i) {
        const auto& item = plan.items[i];
        if (item.error) continue;
        auto& lane = *std::min_element(lanes.begin(), lanes.end(),
            [](const Lane& a, const Lane& b) { return a.weight < b.weight; });
        lane.targets.push_back({report.items[i].target.path, direct && large_tree(item)});
        lane.indices.push_back(i);
        lane.weight += item.paths + item.folders;
    }
    auto run = [&](const Lane& lane) {
        try {
            detail::recycle_shell(owner, lane.targets, progress, [&](std::size_t i) {
                return ItemCheck{}.check(*plan.snapshot, plan.items[lane.indices[i]]);
            }, [&](std::size_t i, HRESULT status, const std::wstring& path) {
                auto& receipt = report.items[lane.indices[i]];
                receipt.status = status;
                receipt.recycled_to = path;
            });
        } catch (...) {
            for (auto i : lane.indices)
                if (report.items[i].status == E_PENDING) report.items[i].status = E_UNEXPECTED;
        }
    };
    std::vector<std::jthread> workers;
    for (std::size_t i = 1; i < lanes.size(); ++i) workers.emplace_back(run, std::cref(lanes[i]));
    run(lanes.front());
}
} // namespace

Report execute(HWND owner, const Plan& plan, Progress& progress) {
    if (!plan.snapshot || !plan.manifest) throw std::invalid_argument("Missing cleanup preview");
    Report report;
    report.mode = plan.mode;
    report.root = plan.snapshot->root;
    report.items.reserve(plan.items.size());
    for (const auto& item : plan.items)
        report.items.push_back({plan.target(item), item.error ? HRESULT_FROM_WIN32(item.error) : E_PENDING, {}, {}});
    report.free_before = available(report.root);
    const auto start = Clock::now();
    try {
        if (plan.mode == Mode::recycle) recycle(owner, plan, progress, report);
        else permanently(plan, progress, report);
    } catch (...) {
        for (auto& r : report.items) if (r.status == E_PENDING) r.status = E_UNEXPECTED;
    }
    for (auto& item : report.items) {
        if (item.status == E_PENDING) item.status = progress.cancel ? stopped : E_UNEXPECTED;
        if (item.status == S_OK) item.status = HRESULT_FROM_WIN32(absent(item.target.path));
        if (item.status == S_OK) ++report.succeeded;
        else if (item.status == stopped) ++report.cancelled;
        else ++report.failed;
    }
    report.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    report.free_after = available(report.root);
    return report;
}

std::wstring reason(HRESULT status) {
    if (status == stopped) return L"已停止，未完成";
    if (status == E_UNEXPECTED) return L"未取得完整回执，请核对当前位置";
    if (status == HRESULT_FROM_WIN32(ERROR_FILE_INVALID)) return L"对象或大小已变化，请重新选择";
    if (status == HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY)) return L"目录未完整读取，已跳过";
    if (status == HRESULT_FROM_WIN32(ERROR_CANT_ACCESS_FILE)) return L"包含重解析点，已跳过";
    if (status == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS)) return L"原路径仍存在或已被替换";
    if (status == HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION)) return L"文件正被占用";
    if (status == HRESULT_FROM_WIN32(ERROR_DIR_NOT_EMPTY)) return L"目录仍有内容，未删除目录";
    if (status == E_ACCESSDENIED) return L"无权限、只读或无法安全回收";
    if (status == HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) return L"已不在当前扫描结果中";
    wchar_t text[256]{};
    const auto code = HRESULT_FACILITY(status) == FACILITY_WIN32 ? HRESULT_CODE(status) : static_cast<DWORD>(status);
    FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, code, 0, text, 256, nullptr);
    std::wstring message(text);
    while (!message.empty() && (message.back() == L'\r' || message.back() == L'\n')) message.pop_back();
    return message.empty() ? L"操作未完成，错误码 " + std::to_wstring(code) : message;
}
} // namespace spacesprint::cleanup
