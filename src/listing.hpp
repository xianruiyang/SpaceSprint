#pragma once

#include <spacesprint/scan.hpp>

#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace spacesprint::detail {

// A single selection callback borrows path and the optional pool handle.
// A reader retaining a leaf must acquire its own reference to that pool.
struct SelectedPath {
    std::wstring_view path;
    FileId id;
    std::uint64_t volume;
    bool directory;
    const std::shared_ptr<const std::wstring>* names = nullptr;
    std::size_t offset = 0;
};

// The desktop already needs these links to draw the map. Publish the same
// links for background readers only after a complete, immutable projection.
struct DirectoryIndex {
    const Snapshot* owner = nullptr;
    std::vector<Index> first_child, next_child;
    std::vector<Index> first_entry, next_entry;

    bool matches(const Snapshot& data) const noexcept {
        return owner == &data && first_child.size() == data.directories.size() &&
            next_child.size() == data.directories.size() &&
            first_entry.size() == data.directories.size() && next_entry.size() == data.entries.size();
    }

    void add_directory(Index parent) {
        const auto dir = static_cast<Index>(first_child.size());
        first_child.push_back(none);
        next_child.push_back(parent == none ? none : first_child[parent]);
        if (parent != none) first_child[parent] = dir;
    }

    void add_entry(Index parent) {
        next_entry.push_back(first_entry[parent]);
        first_entry[parent] = static_cast<Index>(next_entry.size()-1);
    }
};

enum class RefreshStatus { unchanged, changed, cancelled };

// One scan thread owns the live data. Frames keep their independent View
// and a way to pin the data for a cleanup job, without keeping a second copy
// of every file alive through the next refresh.
class LiveSnapshot {
public:
    explicit LiveSnapshot(Snapshot data);

    // Only the writer can borrow the current generation across a projection.
    const Snapshot& current() noexcept { return *data_; }
    RefreshStatus refresh(const std::vector<std::wstring>& parents, const Options& options,
                          const DirectoryIndex* index);

    // A preview pins an immutable generation through execution. If a reader
    // has pinned the old data the writer builds a separate result instead.
    std::shared_ptr<const Snapshot> pin() const;
private:
    mutable std::mutex mutex_;
    std::shared_ptr<Snapshot> data_;
};

} // namespace spacesprint::detail
