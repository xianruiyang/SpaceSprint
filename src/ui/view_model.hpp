#pragma once

#include <spacesprint/scan.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace spacesprint::detail { struct DirectoryIndex; struct SelectedPath; }

namespace spacesprint::ui {

enum class Kind { folder, file, others, shared };

// Zero already means the regular directory view. This cutoff opens the
// full group when even its largest member is too small for its own cell.
inline constexpr std::size_t all_map_members = none;

struct Row {
    Kind kind = Kind::file;
    std::wstring name;
    std::wstring path; // Absolute path. Empty only for an aggregate tile.
    Bytes size;
    std::uint64_t files = 0;
    std::uint64_t folders = 0;
    std::uint64_t errors = 0;
    bool alias = false; // The bytes are attributed to another path or ancestor.
    FileId id{};
    std::uint64_t volume_serial = 0;
    std::wstring aggregate_parent; // Never use an aggregate as a filesystem target.
    std::size_t others_limit = 0;
    std::size_t members = 0;
};

struct Tile {
    Row item;
    std::vector<Tile> children;
};

struct Query {
    std::wstring location; // Empty selects the scan root.
    std::wstring filter;   // The overview stays in context. Group details follow the list.
    SortBy sort = SortBy::allocated;
    bool ranking = true;
    std::size_t others_limit = 0; // Preserve the original map level's cutoff.
    bool operator==(const Query&) const = default;
};

struct DirectRows;

struct View {
    std::wstring root;
    std::wstring location;
    std::vector<Row> trail; // From the scan root through the current folder.
    Usage total;
    Usage scope;
    // Bounded, sorted candidates shared across filter changes. The actual
    // visible prefix is chosen separately for each on-screen rectangle.
    std::shared_ptr<const std::vector<Tile>> map_candidates;
    std::vector<Row> rows;
    std::shared_ptr<const DirectRows> direct;
    std::size_t row_count() const noexcept;
    Row row_at(std::size_t index) const;
    std::size_t find_row(std::wstring_view path) const; // row_count() if absent
    std::size_t matches = 0;
    std::uint64_t member_bytes = 0; // All matching members in the selected size mode.
    Index directory = 0; // Only valid for the source snapshot.
    double elapsed_ms = 0;
    std::vector<Issue> issues;
    Query query;
};

// Cheap immutable handoffs to refresh and cleanup. The UI owns the writable
// value, and only clones exceptions if a reader still holds an older value.
class Selection {
public:
    using Visitor = std::function<bool(std::wstring_view, FileId, std::uint64_t, Kind)>;
    std::size_t size() const;
    bool empty() const { return size() == 0; }
    bool contains(const Row& row) const;
    void clear() { state_.reset(); }
    void select_all(const View& view);
    void select_range(const View& view, std::size_t first, std::size_t last);
    void toggle(const Row& row);
    void erase(const std::wstring& path, bool descendants = false);
    // Only explicit copy and cleanup need full paths. Stop when visitor returns false.
    bool visit(const Visitor& visitor, bool path_order = false,
               const std::function<bool()>& obsolete = {}) const;
    bool visit_entries(const std::function<bool(const detail::SelectedPath&)>& visitor,
                       bool path_order, const std::function<bool()>& obsolete) const;
private:
    friend class Projector;
    struct State;
    std::shared_ptr<State> state_;
    State& write();
};

// One projector per scan generation. Only its caller accesses it, serially.
// A view owns its displayed strings, never references the in-flight snapshot.
class Projector {
public:
    Projector();
    explicit Projector(const View* previous);
    ~Projector();
    Projector(const Projector&) = delete;
    Projector& operator=(const Projector&) = delete;
    // Final queries may supply an obsolescence check. A canceled query returns
    // an empty view. Supply a fresh projector when replacing the snapshot.
    View project(const Snapshot& data, const Query& query, bool final,
        const std::function<bool()>& obsolete = {});
    std::shared_ptr<const detail::DirectoryIndex> index() const;
    // Called after the final projection. Check selections outside the filtered
    // list against the same index, without opening files on the window thread.
    std::optional<Selection> reconcile(const Snapshot& data, const Selection& marked,
        const View& visible, const std::function<bool()>& obsolete = {}) const;
private:
    Index resolve_directory(const Snapshot& data, std::wstring_view path) const;
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace spacesprint::ui
