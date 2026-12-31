#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace spacesprint {

using Index = std::uint32_t;
inline constexpr Index none = std::numeric_limits<Index>::max();
inline constexpr std::uint64_t unknown = std::numeric_limits<std::uint64_t>::max();

enum class Backend { directory, reference, volume };
enum class SortBy { allocated, logical };

struct Snapshot;

struct Options {
    Backend backend = Backend::directory;
    SortBy sort = SortBy::allocated;
    unsigned workers = 0; // Directory reader limit. Automatic when zero.
    std::size_t top = 15;
    std::function<bool()> cancelled; // Optional, must be safe to call from workers.
    // Directory scans publish serially on scanner threads. The snapshot and all
    // its views are borrowed for the duration of each callback. Indices stay
    // stable during the scan. Use the return value for final status and ranking.
    std::function<void(const Snapshot&)> progress;
    bool background = false; // Prefer foreground apps when scheduling worker I/O.
};

struct FileId {
    std::uint64_t low = 0, high = 0;
    bool operator==(const FileId&) const = default;
};

struct Bytes {
    std::uint64_t logical = 0, allocated = 0;
};

// All counts exclude the directory itself. A shared object is charged exactly
// once at the lowest common ancestor of the observed names.
struct Usage {
    std::uint64_t paths = 0, files = 0, folders = 0;
    std::uint64_t reparse = 0, errors = 0, unknown_ids = 0, unknown_sizes = 0;
    Bytes by_path, unique, shared_here;
};

struct Directory {
    std::wstring name;
    Index parent = none;
    Index depth = 0;
    Usage usage;
    FileId id;
};

struct File {
    FileId id;
    std::uint64_t logical = unknown;
    std::uint64_t allocated = unknown;
    Index first_entry = none;
    Index charged_to = none;
};

struct Entry {
    // Unrelated entries can refer to the same immutable UTF-16 text.
    // Only the file index identifies a shared file object.
    Index file, parent, offset;
    std::uint32_t length;
};

struct Issue {
    std::wstring path;
    std::wstring operation;
    std::uint32_t error;
};

struct Snapshot {
    std::wstring root;
    Backend backend = Backend::directory;
    unsigned workers = 0; // Peak number of directory readers started.
    bool cancelled = false;
    std::uint64_t fallback_directories = 0;
    std::uint64_t metadata_queries = 0;
    std::uint64_t shared_files = 0;
    std::uint32_t volume_error = 0;
    std::wstring volume_stage;
    // Times include index construction and ranking, excluding CLI formatting.
    double first_file_ms = -1;
    double enumerate_ms = 0;
    double elapsed_ms = 0;
    std::vector<Directory> directories; // Root is always index 0.
    std::vector<File> files;
    std::vector<Entry> entries;
    std::vector<wchar_t> names;
    std::vector<Index> largest; // Indices into files.
    std::vector<Issue> issues; // Bounded detail. Root usage holds the full count.
    std::uint64_t volume_serial = 0;
    std::uint64_t directory_ids_from_page = 0; // Matched against a parent's 128-bit ID.
    std::uint64_t reused_name_bytes = 0; // UTF-16 bytes not appended during enumeration.

    const Usage& usage() const { return directories.front().usage; }
    bool complete() const;
    std::wstring directory_path(Index directory) const;
    std::wstring entry_path(Index entry) const;
    std::wstring_view entry_name(Index entry) const;
};

// Scans a single tree. An unreadable root throws std::system_error.
// Results with unreadable descendants remain available, with complete() == false.
Snapshot scan(std::wstring_view root, const Options& options = {});

// Re-enumerates this tree and replaces its part of a directory or reference
// snapshot. The caller supplies a non-cancelled base for a subtree refresh.
// Returned indices may change. Progress covers the selected tree.
// An unreadable selected directory throws std::system_error. On cancellation,
// the returned snapshot is marked cancelled and the caller can keep using base.
Snapshot rescan(const Snapshot& base, Index directory, const Options& options = {});

// Refreshes the listed absolute parent directories of a non-cancelled directory
// snapshot. Unchanged branches are reused; new branches are scanned. Indices may
// change. Only the final result is returned. A failed refresh throws, and a
// cancelled result can be discarded.
Snapshot refresh(const Snapshot& base, const std::vector<std::wstring>& parents,
    const Options& options = {});

} // namespace spacesprint
