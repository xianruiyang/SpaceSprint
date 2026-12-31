#pragma once

#include <spacesprint/scan.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace spacesprint::detail {
using Clock = std::chrono::steady_clock;

struct Meta {
    FileId id;
    std::uint64_t logical = unknown, allocated = unknown;
    std::uint32_t error = 0;
    bool reparse = false;
};

bool valid(FileId id);
inline std::size_t file_hash(FileId id) noexcept {
    // NTFS file numbers carry entropy in both record and sequence fields.
    auto h = id.low ^ (id.high * 0x9e3779b97f4a7c15ull);
    h ^= h >> 32;
    h *= 0x9e3779b97f4a7c15ull;
    return static_cast<std::size_t>(h ^ (h >> 32));
}

enum class CachedEntry : unsigned char { retained, removed, verified };
std::wstring absolute_path(std::wstring_view input);
std::wstring extended_path(std::wstring_view absolute);
std::wstring join(std::wstring_view parent, std::wstring_view name);
[[noreturn]] void win_error(std::uint32_t code, const char* where);
Meta inspect(const std::wstring& native_path);
bool is_ntfs(const std::wstring& path);

struct DirectoryIdentity;
std::uint32_t directory_identity(const std::wstring& native_path, DirectoryIdentity& identity);

// Mutations are serialized by the directory scheduler. The volume backend
// feeds this same reducer after resolving parents and excluding reparse trees.
class Builder {
public:
    Builder(std::wstring root, const Options& options);
    Snapshot result;
    const Options& options;
    // A shallow refresh may consume an exact match before copying its name
    // or inserting its identity into the per-directory builder.
    std::function<bool(std::wstring_view, const Meta&)> reuse_file;
    void share_leaf_names() { share_names_ = true; }
    Index directory(Index parent, std::wstring_view name, FileId id = {});
    void file(Index parent, std::wstring_view name, Meta meta, bool recheck = true);
    struct DirectBatch {
        Snapshot data;
    private:
        friend class Builder;
        std::vector<Index> slots;
    };
    DirectBatch release_direct(bool keep_index);
    void take_direct(Index parent, DirectBatch& shallow);
    void take_subtree(Builder& tree, const std::vector<Index>& destinations);
    // Reserve from observed growth only after a replacement has materialized.
    void expect_replacement(std::uint64_t paths);
    void issue(Index parent, std::wstring_view name, std::wstring_view operation, std::uint32_t error);
    void skip(Index parent);
    double elapsed() const;
    bool stopped() const;
    void publish();
    void finish(bool keep_index = false);
    // Append retained entries last, after all newly enumerated files are known.
    void finish_cached(const Snapshot& base, const std::vector<Index>& destinations,
                       const std::vector<CachedEntry>& status);
    // The caller has exclusive access to the previous generation. A false
    // result leaves both snapshots intact for the general merge.
    bool finish_reusing(Snapshot& base, const std::vector<Index>& destinations,
                        const std::vector<CachedEntry>& status);
private:
    Clock::time_point started_ = Clock::now();
    const bool streaming_;
    Clock::time_point last_progress_;
    // The canonical entry heads a chain of its other names. Allocate links
    // only in pages containing aliases, only during a progressive scan.
    static constexpr std::size_t link_page_size = 1024;
    using LinkPage = std::array<Index, link_page_size>;
    std::vector<std::unique_ptr<LinkPage>> link_pages_;
    Index& next_link(Index entry);
    // New, unaliased entries in one directory contribute the same totals
    // to every ancestor. Flush before an alias can change their ownership.
    struct FileBatch {
        Index parent = none;
        std::uint32_t count = 0, unknown_ids = 0, unknown_sizes = 0;
        Bytes bytes;
    } pending_;
    void flush_files();
    // Direct-mapped cache of entry indices, never pointers into growing arrays.
    bool share_names_ = false;
    std::vector<Index> recent_names_;
    Index store_name(std::wstring_view name, Index entry);
    // Open addressing: slots contain object indices only. Keys live in files.
    std::vector<Index> slots_;
    std::size_t grow_at_ = none, expected_end_ = 0;
    void reserve_replacement();
    void grow();
    std::size_t find_slot(FileId id) const;
    Index ancestor(Index left, Index right) const;
    void recheck_link(File& existing, Index parent, std::wstring_view name, const Meta& observed);
    void stream_alias(Index object, Index parent, const File& previous);
    template<bool summarize>
    void rank(const std::vector<bool>* shared = nullptr);
};

void scan_directory(Builder& builder, bool reference, bool shallow = false, FileId expected = {},
    std::uint64_t expected_volume = 0, Index start = 0);
void scan_volume(Builder& builder, wchar_t drive_letter);

} // namespace spacesprint::detail
