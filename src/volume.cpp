#include "internal.hpp"
#include "volume_layout.hpp"
#include "win_handle.hpp"

#include <cstdint>
#include <deque>
#include <string>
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
    Frn parent;
    std::wstring name;
    Meta meta;
    bool recheck;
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
        for (auto& name : r.names) {
            if (!valid_leaf(name.text)) { invalid_ = true; return false; }
            if (directory) {
                if (!dirs_.try_emplace(r.id, Folder{name.parent, std::move(name.text), reparse}).second) {
                    invalid_ = true;
                    return false;
                }
            } else {
                Meta meta;
                meta.id = {r.id, 0};
                meta.reparse = reparse;
                if (r.size_known) {
                    meta.logical = r.logical;
                    meta.allocated = r.allocated;
                }
                // A resident stream needs no extra clusters, but its standard
                // allocation may be nonzero. Keep both backends on the same basis.
                const bool check_resident = r.size_known && r.logical && !r.allocated;
                files_.push_back({name.parent, std::move(name.text), meta,
                                  !r.size_known || special || check_resident});
            }
        }
        return true;
    }

    bool invalid() const { return invalid_; }

    void reduce() {
        for (auto& [id, dir] : dirs_) {
            if (builder_.stopped()) { builder_.result.cancelled = true; return; }
            if (!dir.resolved) resolve(id);
        }
        while (!files_.empty()) {
            if (builder_.stopped()) { builder_.result.cancelled = true; return; }
            auto& file = files_.front();
            const auto parent = resolve(file.parent);
            if (parent != none) {
                if (file.recheck && !file.meta.reparse) {
                    ++builder_.result.metadata_queries;
                    auto current = inspect(extended_path(join(builder_.result.directory_path(parent), file.name)));
                    if (!current.error && current.id == file.meta.id) file.meta = current;
                    else {
                        file.meta.error = current.error ? current.error : ERROR_FILE_INVALID;
                        file.meta.allocated = unknown;
                    }
                }
                builder_.file(parent, file.name, file.meta);
            }
            files_.pop_front();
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
            path_.push_back(&dir);
            id = dir.parent;
        }
        for (auto it = path_.rbegin(); it != path_.rend(); ++it) {
            auto& dir = **it;
            if (parent != none) {
                if (dir.reparse) { builder_.skip(parent); parent = none; }
                else parent = builder_.directory(parent, dir.name);
            }
            dir.resolved = true;
            dir.visiting = false;
            dir.index = parent;
        }
        return parent;
    }

    Builder& builder_;
    const Frn root_;
    bool invalid_ = false;
    std::unordered_map<Frn, Folder> dirs_;
    std::deque<Pending> files_;
    std::vector<Folder*> path_;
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
    if (!status.error) tree.reduce();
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
