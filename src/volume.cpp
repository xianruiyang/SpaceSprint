#include "internal.hpp"
#include "volume_layout.hpp"
#include "win_handle.hpp"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace spacesprint::detail {
namespace {
using Frn = std::uint64_t;
constexpr Frn record_number(Frn ref) { return ref & 0x0000ffffffffffffULL; }
constexpr bool metadata(Frn ref) { return record_number(ref) < 16; }

struct Folder {
    Frn parent;
    std::wstring name;
    bool reparse;
    Index index = none;
    bool resolved = false;
    bool visiting = false;
};

struct Pending {
    Frn parent, id;
    std::uint64_t logical, allocated;
    Index name_end;
    bool recheck, reparse;
};

// In particular, MSVC's deque would allocate a block per large Pending.
// Pack the paths together, keeping only offsets into a block-local UTF-16
// buffer. Release the whole block as soon as it has been imported.
struct PendingBlock {
    static constexpr std::size_t limit = 2048;
    std::vector<Pending> paths;
    std::vector<wchar_t> names;

    PendingBlock() {
        paths.reserve(limit);
        names.reserve(limit * 24);
    }
};

bool valid_leaf(std::wstring_view name) {
    return !name.empty() && name != L"." && name != L".." &&
        name.find_first_of(L"\\/:") == std::wstring_view::npos &&
        name.find(L'\0') == std::wstring_view::npos;
}

// A record can precede its parent in the volume stream. Fold complete paths
// only after enumeration, and distinguish missing parents from excluded trees.
class LayoutTree {
public:
    LayoutTree(Builder& builder, Frn root_id) : builder_(builder), root_(root_id) {
        dirs_.emplace(root_, Folder{0, {}, false, 0, true, false});
    }

    bool consume(layout::Record&& r) {
        if (builder_.stopped()) return false;
        if (metadata(r.id)) return true; // Includes the root, already obtained by handle.
        if (r.names.empty()) { invalid_ = true; return false; }
        const bool directory = (r.attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        const bool reparse = (r.attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
        const bool special = (r.attributes & (FILE_ATTRIBUTE_SPARSE_FILE | FILE_ATTRIBUTE_COMPRESSED)) != 0;
        if (!directory && !reparse) ++objects_;
        for (auto& name : r.names) {
            if (!valid_leaf(name.text)) { invalid_ = true; return false; }
            if (directory) {
                if (!dirs_.try_emplace(r.id, Folder{name.parent, std::move(name.text), reparse}).second) {
                    invalid_ = true;
                    return false;
                }
            } else {
                // A resident stream needs no extra clusters, but its standard
                // allocation may be nonzero. Keep both backends on the same basis.
                const bool check_resident = r.size_known && r.logical && !r.allocated;
                if (blocks_.empty() || blocks_.back().paths.size() == PendingBlock::limit ||
                    blocks_.back().names.size() >= 128 * 1024) blocks_.emplace_back();
                auto& block = blocks_.back();
                block.names.insert(block.names.end(), name.text.begin(), name.text.end());
                block.paths.push_back({name.parent, r.id, r.size_known ? r.logical : unknown,
                    r.size_known ? r.allocated : unknown, static_cast<Index>(block.names.size()),
                    !r.size_known || special || check_resident, reparse});
            }
        }
        return true;
    }

    bool invalid() const { return invalid_; }

    void reduce() {
        auto& out = builder_.result;
        out.directories.reserve(dirs_.size());
        for (auto& [id, dir] : dirs_) {
            if (builder_.stopped()) { builder_.result.cancelled = true; return; }
            if (!dir.resolved) resolve(id);
        }
        // Resolve once before sizing the final arrays. Excluded subtrees
        // must not inflate the reservation. Drop the parent map before the
        // final snapshot and its file-ID index grow.
        std::size_t paths = 0, units = 0;
        for (auto& block : blocks_) {
            if (builder_.stopped()) { out.cancelled = true; return; }
            Index start = 0;
            for (auto& file : block.paths) {
                file.parent = resolve(file.parent);
                if (file.parent != none && !file.reparse) {
                    ++paths;
                    units += file.name_end - start;
                }
                start = file.name_end;
            }
        }
        decltype(dirs_)().swap(dirs_);
        if (paths >= none || units >= none) throw std::length_error("Volume exceeds snapshot index capacity");
        out.entries.reserve(paths);
        out.files.reserve((std::min)(objects_, paths));
        out.names.reserve(units);
        while (!blocks_.empty()) {
            const auto& block = blocks_.front();
            Index start = 0;
            for (const auto& file : block.paths) {
                if (builder_.stopped()) { out.cancelled = true; return; }
                const std::wstring_view name(block.names.data() + start, file.name_end - start);
                start = file.name_end;
                const auto parent = static_cast<Index>(file.parent);
                if (parent == none) continue;
                if (file.reparse) { builder_.skip(parent); continue; }
                Meta meta{{file.id, 0}, file.logical, file.allocated};
                if (file.recheck) {
                    ++out.metadata_queries;
                    const auto current = inspect(extended_path(join(out.directory_path(parent), name)));
                    if (!current.error && current.id == meta.id) meta = current;
                    else {
                        meta.error = current.error ? current.error : ERROR_FILE_INVALID;
                        meta.allocated = unknown;
                    }
                }
                builder_.file(parent, name, meta);
            }
            blocks_.pop_front();
        }
    }

private:
    Index resolve(Frn id) {
        path_.clear();
        Index parent = none;
        for (;;) {
            auto it = dirs_.find(id);
            if (it == dirs_.end() || it->second.visiting) {
                if (!metadata(id)) builder_.issue(0, {}, L"layout-parent", ERROR_INVALID_DATA);
                break;
            }
            auto& dir = it->second;
            if (dir.resolved) { parent = dir.index; break; }
            dir.visiting = true;
            path_.emplace_back(id, &dir);
            id = dir.parent;
        }
        for (auto it = path_.rbegin(); it != path_.rend(); ++it) {
            auto& dir = *it->second;
            if (parent != none) {
                if (dir.reparse) { builder_.skip(parent); parent = none; }
                else parent = builder_.directory(parent, dir.name, {it->first, 0});
            }
            dir.resolved = true;
            dir.visiting = false;
            dir.index = parent;
            std::wstring().swap(dir.name);
        }
        return parent;
    }

    Builder& builder_;
    const Frn root_;
    bool invalid_ = false;
    std::unordered_map<Frn, Folder> dirs_;
    std::deque<PendingBlock> blocks_;
    std::size_t objects_ = 0;
    std::vector<std::pair<Frn, Folder*>> path_;
};

layout::Status try_volume(Builder& builder, wchar_t drive) {
    const auto& path = builder.result.root;
    const auto type = GetDriveTypeW(path.c_str());
    if ((type != DRIVE_FIXED && type != DRIVE_REMOVABLE) || !is_ntfs(path))
        return {ERROR_NOT_SUPPORTED, 0, L"local-ntfs"};
    Handle root(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, share_all, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!root) return {GetLastError(), 0, L"open-root"};
    BY_HANDLE_FILE_INFORMATION root_info{};
    if (!GetFileInformationByHandle(root.value, &root_info)) return {GetLastError(), 0, L"root-id"};
    const Frn id = (Frn{root_info.nFileIndexHigh} << 32) | root_info.nFileIndexLow;
    // A substituted drive pointing at a subdirectory must never expand its scope.
    if (record_number(id) != 5) return {ERROR_NOT_SUPPORTED, 0, L"not-volume-root"};
    LayoutTree tree(builder, id);
    auto status = layout::enumerate(drive, [&](layout::Record&& r) { return tree.consume(std::move(r)); });
    if (tree.invalid() || (!status.error && !status.records))
        return {ERROR_INVALID_DATA, status.records, L"layout-entries"};
    if (!status.error) {
        const auto identity = handle_identity(root.value, root_info);
        builder.result.directories.front().id = identity.id;
        builder.result.volume_serial = identity.volume_serial;
        tree.reduce();
    }
    return status;
}
} // namespace

void scan_volume(Builder& builder, wchar_t drive_letter) {
    builder.result.backend = Backend::volume;
    builder.result.workers = 1;
    const auto status = try_volume(builder, drive_letter);
    if (status.error == ERROR_CANCELLED) {
        builder.result.cancelled = true;
    } else if (status.error) {
        // No layout entry has been committed on failure. Discard the temporary
        // graph before starting the regular scan, keeping its failure observable.
        builder.result.volume_error = status.error;
        builder.result.volume_stage = status.stage;
        scan_directory(builder, false);
    }
}

} // namespace spacesprint::detail
