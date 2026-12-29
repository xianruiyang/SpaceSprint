#pragma once

#include <spacesprint/scan.hpp>
#include <Windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace spacesprint::detail { struct DirectoryIndex; struct SelectedPath; }

namespace spacesprint::cleanup {

enum class Mode { recycle, permanent };

// A path alone must not transfer a user's selection to a replacement file.
struct Target {
    std::wstring path;
    FileId id{};
    std::uint64_t volume = 0;
    bool directory = false;
};

struct Item {
    // Prefix and leaf storage belong to the plan. Identity is always the
    // original selection, including when a same-name object has replaced it.
    std::wstring_view name;
    FileId id{};
    std::uint64_t volume = 0;
    std::uint64_t paths = 0, folders = 0;
    Index prefix = none;
    Index parent = none;
    Index index = none; // Directory or entry index in the pinned snapshot.
    DWORD error = ERROR_NOT_FOUND;
    bool directory = false;
};

struct Manifest;
struct Plan {
    Mode mode = Mode::recycle;
    std::shared_ptr<const Snapshot> snapshot;
    std::shared_ptr<const Manifest> manifest;
    std::vector<Item> items;
    std::size_t collapsed = 0, eligible = 0;
    std::uint64_t paths = 0, folders = 0, allocated = 0, shared = 0, unknown_sizes = 0;
    std::wstring_view prefix(const Item& item) const;
    std::wstring path(const Item& item) const;
    Target target(const Item& item) const;
};

struct Receipt {
    Target target;
    HRESULT status = E_PENDING;
    std::wstring problem_path;
    std::wstring recycled_to;
    std::uint64_t applied = 0; // Individual handle dispositions accepted.
};

struct Report {
    Mode mode = Mode::recycle;
    std::wstring root;
    std::vector<Receipt> items;
    std::vector<std::wstring> affected;
    std::size_t succeeded = 0, failed = 0, cancelled = 0;
    std::uint64_t free_before = unknown, free_after = unknown;
    double elapsed_ms = 0;
};

struct Progress {
    std::atomic_bool cancel = false;
    std::atomic<std::uint64_t> processed = 0;
};

// Feed absolute paths in lexical order, parents before descendants.
// Views need only survive the call to emit. Returning false cancels the plan.
using EmitTarget = std::function<bool(const detail::SelectedPath&)>;
using OrderedTargets = std::function<bool(const EmitTarget&)>;
Plan prepare_ordered(std::shared_ptr<const Snapshot> snapshot, std::size_t count,
                     const OrderedTargets& selected, Mode mode, const std::atomic_bool& cancel,
                     const detail::DirectoryIndex* index, std::atomic_uint64_t* checked = nullptr);

// Preview only reads metadata. execute() consumes that exact manifest after
// the caller obtains confirmation for its mode and complete list of roots.
Plan prepare(std::shared_ptr<const Snapshot> snapshot, std::vector<Target> selected,
             Mode mode, const std::atomic_bool& cancel);
Plan prepare(std::shared_ptr<const Snapshot> snapshot, std::vector<Target> selected,
             Mode mode, const std::atomic_bool& cancel, const detail::DirectoryIndex* index);
Report execute(HWND owner, const Plan& plan, Progress& progress);
std::wstring reason(HRESULT status);

} // namespace spacesprint::cleanup
