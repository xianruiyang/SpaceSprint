#include "internal.hpp"
#include "listing.hpp"
#include "win_handle.hpp"
#include "worker_priority.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace spacesprint {
namespace {
using detail::RefreshStatus;

bool equal_path_component(std::wstring_view a, std::wstring_view b) {
    return a.size() == b.size() && CompareStringOrdinal(a.data(), static_cast<int>(a.size()),
        b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

bool missing_directory(std::uint32_t error) {
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND || error == ERROR_DIRECTORY ||
        error == ERROR_CANT_ACCESS_FILE || error == ERROR_FILE_INVALID;
}

bool absolute_parent(std::wstring_view path) {
    const auto slash = [](wchar_t c) { return c == L'\\' || c == L'/'; };
    return (path.size() >= 2 && slash(path[0]) && slash(path[1])) ||
        (path.size() >= 3 && path[1] == L':' && slash(path[2]));
}

class Refresh {
public:
    Refresh(const Snapshot& base, const Options& options, const detail::DirectoryIndex* index = nullptr)
        : base_(base), merged_(base.root, options), scan_options_(options),
        links_(index && index->matches(base) ? *index : local_),
        verified_(base.directories.size()), replaced_(base.directories.size()) {
        scan_options_.top = 0; // The merged snapshot owns the ranking.
        if (&links_ == &local_) {
            local_.first_child.reserve(base_.directories.size());
            local_.next_child.reserve(base_.directories.size());
            for (const auto& dir : base_.directories) local_.add_directory(dir.parent);
        }
    }

    RefreshStatus prepare(const std::vector<std::wstring>& paths) {
        if (merged_.stopped()) return cancelled();
        load_changes(paths);
        if (merged_.result.cancelled || merged_.stopped()) return cancelled();
        // A single save can produce notifications in several batches. Keep
        // the immutable snapshot and its projection when all metadata matches.
        if (links_.matches(base_) && std::all_of(changes_.begin(), changes_.end(),
                [&](const auto& item) { return unchanged(item.first, item.second); })) {
            if (merged_.stopped()) return cancelled();
            return RefreshStatus::unchanged;
        }

        auto& out = merged_.result;
        out.backend = Backend::directory;
        out.directories.reserve(base_.directories.size());
        out.volume_serial = base_.volume_serial;
        out.directories[0].id = base_.directories[0].id;
        dest_.assign(base_.directories.size(), none);
        dest_[0] = 0;
        for (Index i = 0; i < base_.directories.size(); ++i) {
            if (merged_.stopped()) return cancelled();
            if (dest_[i] == none) continue;
            const auto changed = changes_.find(i);
            if (changed == changes_.end()) reuse_directory(i);
            else {
                replace_children(i, changed->second);
                changes_.erase(changed);
            }
            if (out.cancelled) return cancelled();
        }

        changes_.clear();
        for (const auto& issue : base_.issues) {
            if (out.issues.size() >= 32) break;
            std::wstring_view owner = issue.path;
            if (issue.operation != L"enumerate") {
                const auto separator = owner.find_last_of(L'\\');
                if (separator != std::wstring_view::npos)
                    owner = owner.substr(0, (std::max)(separator, base_.root.size()));
            }
            const auto i = locate(owner);
            if (dest_[i] != none && replaced_[i] == DirectRead::untouched) out.issues.push_back(issue);
        }
        // Partially matched directories retain only verified direct entries.
        for (Index i = 0; i < dest_.size(); ++i)
            if (replaced_[i] == DirectRead::replaced) dest_[i] = none;
        return merged_.stopped() ? cancelled() : RefreshStatus::changed;
    }

    bool reuse(Snapshot& storage) {
        return &base_ == &storage && merged_.finish_reusing(storage, dest_, cached_);
    }

    Snapshot finish() {
        if (merged_.stopped()) cancelled();
        if (!merged_.result.cancelled) {
            merged_.finish_cached(base_, dest_, cached_);
            if (merged_.stopped()) cancelled();
        }
        return take();
    }

    Snapshot take() noexcept { return std::move(merged_.result); }

private:
    const Snapshot& base_;
    detail::Builder merged_;
    Options scan_options_;
    detail::DirectoryIndex local_;
    const detail::DirectoryIndex& links_;
    std::vector<Index> dest_;
    std::vector<bool> verified_;
    enum class DirectRead : unsigned char { untouched, replaced, matched };
    std::vector<DirectRead> replaced_;
    struct DirectRun {
        Index begin = 0, next = 0;
        std::vector<bool> rewritten;
        bool unmatched(Index i) const {
            return i < begin || i >= next || (!rewritten.empty() && rewritten[i-begin]);
        }
    };
    struct Change {
        detail::Builder::DirectBatch fresh; // Unmatched files and every direct subdirectory.
        std::optional<DirectRun> run;
        std::vector<Index> missing;
        bool retained = false;
        bool same_files = false;
    };
    std::map<Index, Change> changes_;
    std::vector<detail::CachedEntry> cached_;

    // One scratch list per worker. Match the enumeration in scan order first.
    // Only build a hash table when the order diverges. Keys include the name:
    // several directory entries can legitimately point to the same file ID.
    struct DirectFiles {
        const Snapshot& base;
        const detail::DirectoryIndex& links;
        std::vector<Index> pending, slots;
        DirectRun run;
        std::size_t total = 0, remaining = 0, cursor = 0;
        Index parent = none;
        bool linear = false, ordered = false;

        DirectFiles(const Snapshot& data, const detail::DirectoryIndex& index) : base(data), links(index) {}

        void skip_old() {
            if (run.rewritten.empty()) run.rewritten.resize(total);
            run.rewritten[run.next-run.begin] = true;
            ++run.next;
        }

        // A consecutive leaf may also be name-sorted. Verify the entire
        // old run before skipping old names. If a later input goes back to
        // a skipped name, collect_remaining restores it to the lookup.
        bool align(std::wstring_view name, Index last) {
            if (!ordered) {
                if (total < 512) return false;
                for (auto i = run.begin; i <= last; ++i) {
                    if (base.entries[i].parent != parent ||
                        (i != run.begin && base.entry_name(i-1) >= base.entry_name(i))) return false;
                }
                ordered = true;
            }
            if (run.next > run.begin && name <= base.entry_name(run.next-1)) return false;
            while (run.next <= last && base.entry_name(run.next) < name) skip_old();
            return true;
        }

        void collect_remaining() {
            linear = false;
            pending.reserve(remaining);
            for (auto i = links.first_entry[parent]; i != none; i = links.next_entry[i])
                if (run.unmatched(i)) pending.push_back(i);
            cursor = remaining = pending.size();
        }

        void reset(Index dir) {
            pending.clear();
            slots.clear();
            run.rewritten.clear();
            ordered = false;
            parent = dir;
            run.begin = run.next = 0;
            remaining = 0;
            // A single large leaf usually occupies one consecutive run.
            // Always check the parent too: parallel scans can interleave rows.
            const auto last = links.first_entry[dir];
            const auto paths = base.directories[dir].usage.paths;
            linear = links.first_child[dir] == none && last != none && paths && paths <= last + 1ull;
            if (linear) {
                remaining = static_cast<std::size_t>(paths);
                run.begin = run.next = static_cast<Index>(last + 1ull - paths);
            } else collect_remaining();
            total = remaining;
        }

        std::size_t hash(FileId id, std::wstring_view name) const {
            return detail::file_hash(id) ^ (base.shared_files ? std::hash<std::wstring_view>{}(name) : 0);
        }

        bool consume(std::wstring_view name, const detail::Meta& meta) {
            if (!remaining || !detail::valid(meta.id) ||
                meta.logical == unknown || meta.allocated == unknown) return false;
            const auto exact = [&](Index i) {
                const auto& file = base.files[base.entries[i].file];
                return file.id == meta.id && file.logical == meta.logical &&
                    file.allocated == meta.allocated && base.entry_name(i) == name;
            };
            if (linear) {
                // Replacing a directory often leaves its names in exactly
                // the same order, with different identities or sizes. Record
                // these misses in one bit per row without building a hash.
                const auto last = links.first_entry[parent];
                if (run.next > last && !ordered) return false;
                const bool same = run.next <= last && base.entries[run.next].parent == parent &&
                                  base.entry_name(run.next) == name;
                if (same || align(name, last)) {
                    if (!same && (run.next > last || base.entry_name(run.next) != name)) return false;
                    const auto& file = base.files[base.entries[run.next].file];
                    const bool match = file.id == meta.id && file.logical == meta.logical &&
                                       file.allocated == meta.allocated;
                    if (match) { --remaining; ++run.next; }
                    else skip_old();
                    return match;
                }
                collect_remaining();
            }
            const auto matches = [&](std::size_t pos) {
                if (pending[pos] == none || !exact(pending[pos])) return false;
                pending[pos] = none;
                --remaining;
                cursor = pos;
                return true;
            };
            if (cursor && matches(cursor - 1)) return true;
            if (slots.empty()) {
                // Before the first miss, consumed names are a suffix of pending.
                const auto capacity = std::bit_ceil(remaining + (remaining+1)/2);
                slots.assign(capacity, none);
                for (Index pos = 0; pos < remaining; ++pos) {
                    const auto i = pending[pos];
                    auto slot = hash(base.files[base.entries[i].file].id, base.entry_name(i)) & (capacity-1);
                    while (slots[slot] != none) slot = (slot + 1) & (capacity-1);
                    slots[slot] = pos;
                }
            }
            const auto mask = slots.size()-1;
            auto slot = hash(meta.id, name) & mask;
            while (slots[slot] != none) {
                // Consumed positions stay in the probe chain as tombstones.
                if (matches(slots[slot])) return true;
                slot = (slot+1) & mask;
            }
            return false;
        }
    };

    Change read_change(Index parent, DirectFiles& files, bool only_parent) {
        detail::Builder fresh(base_.directory_path(parent), scan_options_);
        const auto expected = base_.directories[parent].id;
        const bool indexed = links_.matches(base_) && base_.volume_serial && detail::valid(expected);
        if (indexed) {
            files.reset(parent);
            fresh.expect_replacement(files.total);
            fresh.reuse_file = [&](std::wstring_view name, const detail::Meta& meta) {
                return files.consume(name, meta);
            };
        }
        detail::scan_directory(fresh, false, true, expected, base_.volume_serial);
        Change change;
        if (indexed && !fresh.result.cancelled) {
            if (fresh.result.volume_serial != base_.volume_serial || fresh.result.directories[0].id != expected)
                detail::win_error(ERROR_FILE_INVALID, "Refresh directory identity");
            change.same_files = !files.remaining && fresh.result.entries.empty();
            change.retained = files.remaining < files.total;
            if (change.retained && files.remaining) {
                if (files.linear) {
                    change.run = std::move(files.run);
                } else {
                    change.missing.reserve(files.remaining);
                    for (const auto e : files.pending) if (e != none) change.missing.push_back(e);
                }
            }
        }
        // Keep one large identity table for adoption. Do not retain a
        // separate hash table per directory in a multi-parent refresh.
        change.fresh = fresh.release_direct(only_parent && fresh.result.files.size() >= 1024);
        return change;
    }

    bool unchanged(Index parent, const Change& change) const {
        const auto& fresh = change.fresh.data;
        const auto& previous = base_.directories[parent];
        if (!change.same_files || !fresh.complete() || previous.usage.errors ||
            previous.usage.unknown_ids || previous.usage.unknown_sizes ||
            fresh.usage().reparse || previous.usage.reparse) return false;
        auto child = links_.first_child[parent];
        for (auto j = fresh.directories.size(); j-- > 1;) {
            if (child == none) return false;
            const auto& a = base_.directories[child];
            const auto& b = fresh.directories[j];
            if (a.name != b.name || !detail::valid(a.id) || a.id != b.id) return false;
            child = links_.next_child[child];
        }
        return child == none;
    }

    Index child(Index parent, std::wstring_view name) const {
        Index fallback = none;
        bool ambiguous = false;
        for (auto i = links_.first_child[parent]; i != none; i = links_.next_child[i]) {
            const auto& leaf = base_.directories[i].name;
            if (leaf == name) return i;
            if (equal_path_component(leaf, name)) {
                ambiguous |= fallback != none;
                fallback = i;
            }
        }
        return ambiguous ? none : fallback;
    }

    Index locate(std::wstring_view path) const {
        const auto& root = base_.root;
        if (path.size() < root.size() || !equal_path_component(path.substr(0, root.size()), root) ||
            (path.size() > root.size() && root.back() != L'\\' && path[root.size()] != L'\\'))
            throw std::invalid_argument("Refresh parent is outside the scan root");

        path.remove_prefix(root.size());
        if (path.starts_with(L"\\")) path.remove_prefix(1);
        Index parent = 0;
        while (!path.empty()) {
            const auto separator = path.find(L'\\');
            const auto next = child(parent, path.substr(0, separator));
            if (next == none) break; // Refresh the closest recorded parent.
            parent = next;
            if (separator == std::wstring_view::npos) break;
            path.remove_prefix(separator + 1);
        }
        return parent;
    }

    Index check_path(Index target) {
        std::vector<Index> pending;
        for (auto i = target; i != none && !verified_[i]; i = base_.directories[i].parent)
            pending.push_back(i);
        for (auto it = pending.rbegin(); it != pending.rend(); ++it) {
            if (merged_.stopped()) return target;
            const auto i = *it;
            const auto& dir = base_.directories[i];
            detail::DirectoryIdentity identity;
            const auto error = detail::directory_identity(detail::extended_path(base_.directory_path(i)), identity);
            if (error) {
                if (i && missing_directory(error)) return dir.parent;
                detail::win_error(error, "Check refresh directory");
            }
            if (base_.volume_serial && base_.volume_serial != identity.volume_serial)
                detail::win_error(ERROR_FILE_INVALID, "Check refresh volume");
            if (detail::valid(dir.id) && dir.id != identity.id) {
                if (i) return dir.parent;
                detail::win_error(ERROR_FILE_INVALID, "Check refresh root identity");
            }
            verified_[i] = true;
        }
        return target;
    }

    void load_changes(const std::vector<std::wstring>& paths) {
        std::vector<decltype(changes_)::iterator> jobs;
        const auto queue = [&](Index target) {
            if (target) {
                // The enumeration handle validates the target's ID and volume.
                // Check each intermediate component once before dispatch.
                const auto parent = base_.directories[target].parent;
                const auto verified = check_path(parent);
                if (verified != parent) target = verified;
            }
            const auto [it, inserted] = changes_.try_emplace(target);
            if (inserted) jobs.push_back(it);
        };
        for (const auto& path : paths) {
            if (merged_.stopped()) return;
            if (!absolute_parent(path)) throw std::invalid_argument("Expected an absolute refresh parent");
            queue(locate(detail::absolute_path(path)));
        }

        // Workers write independent change sets. The parent map and
        // hierarchy stay on this thread, including retries for moved directories.
        const auto limit = scan_options_.workers ? scan_options_.workers :
            std::clamp(std::thread::hardware_concurrency(), 1u, 4u);
        while (!jobs.empty() && !merged_.stopped()) {
            std::vector<std::exception_ptr> failures(jobs.size());
            std::atomic_size_t next{0};
            const auto worker = [&] {
                DirectFiles files(base_, links_);
                for (;;) {
                    const auto slot = next.fetch_add(1, std::memory_order_relaxed);
                    if (slot >= jobs.size()) return;
                    auto& [i, fresh] = *jobs[slot];
                    try {
                        if (merged_.stopped()) return;
                        fresh = read_change(i, files, jobs.size() == 1 && changes_.size() == 1);
                    } catch (...) {
                        failures[slot] = std::current_exception();
                    }
                }
            };
            const auto workers = (std::min)(limit, static_cast<unsigned>(jobs.size()));
            merged_.result.workers = (std::max)(merged_.result.workers, workers);
            {
                std::vector<std::jthread> pool;
                for (unsigned i = 1; i < workers; ++i) pool.emplace_back([&] {
                    const detail::BackgroundRead priority(scan_options_.background);
                    worker();
                });
                worker();
            }
            if (merged_.stopped()) return;
            std::vector<Index> retry;
            for (std::size_t slot = 0; slot < jobs.size(); ++slot) {
                const auto it = jobs[slot];
                const auto target = it->first;
                if (failures[slot]) {
                    try { std::rethrow_exception(failures[slot]); }
                    catch (const std::system_error& error) {
                        if (!target || &error.code().category() != &std::system_category() ||
                            !missing_directory(static_cast<std::uint32_t>(error.code().value()))) throw;
                        changes_.erase(it);
                        retry.push_back(base_.directories[target].parent);
                    }
                } else if (it->second.fresh.data.cancelled) {
                    merged_.result.cancelled = true;
                    return;
                } else replaced_[target] = it->second.retained ? DirectRead::matched : DirectRead::replaced;
            }
            jobs.clear();
            for (const auto parent : retry) queue(parent);
        }
    }

    void reuse_directory(Index i) {
        const auto& source = base_.directories[i];
        auto& usage = merged_.result.directories[dest_[i]].usage;
        usage.errors = source.usage.errors;
        usage.reparse = source.usage.reparse;
        for (auto j = links_.first_child[i]; j != none; j = links_.next_child[j]) {
            const auto& branch = base_.directories[j];
            // Read the count by index: directory() can reallocate the output.
            merged_.result.directories[dest_[i]].usage.errors -= branch.usage.errors;
            merged_.result.directories[dest_[i]].usage.reparse -= branch.usage.reparse;
            dest_[j] = merged_.directory(dest_[i], branch.name, branch.id);
        }
    }

    void record_read(const Snapshot& fresh) {
        auto& out = merged_.result;
        out.fallback_directories += fresh.fallback_directories;
        out.metadata_queries += fresh.metadata_queries;
        out.workers = (std::max)(out.workers, fresh.workers);
        if (!out.volume_serial) out.volume_serial = fresh.volume_serial;
        for (const auto& issue : fresh.issues) {
            if (out.issues.size() >= 32) break;
            out.issues.push_back(issue);
        }
    }

    void replace_children(Index previous, Change& change) {
        const auto parent = dest_[previous];
        auto& out = merged_.result;
        if (change.retained) {
            if (cached_.empty()) cached_.resize(base_.entries.size());
            for (auto e = links_.first_entry[previous]; e != none; e = links_.next_entry[e])
                cached_[e] = change.run && change.run->unmatched(e) ?
                    detail::CachedEntry::removed : detail::CachedEntry::verified;
            for (const auto e : change.missing) cached_[e] = detail::CachedEntry::removed;
        }
        auto& fresh = change.fresh.data;
        out.directories[parent].id = fresh.directories[0].id;
        out.directories[parent].usage.errors = fresh.usage().errors;
        out.directories[parent].usage.reparse = fresh.usage().reparse;
        record_read(fresh);
        if (out.entries.empty() && !fresh.entries.empty()) merged_.take_direct(parent, change.fresh);
        else if (!fresh.entries.empty()) {
            for (const auto& entry : fresh.entries) {
                if (merged_.stopped()) return;
                const auto& file = fresh.files[entry.file];
                merged_.file(parent, {fresh.names.data() + entry.offset, entry.length},
                             {file.id, file.logical, file.allocated});
            }
            std::vector<Entry>().swap(fresh.entries);
            std::vector<File>().swap(fresh.files);
            std::vector<wchar_t>().swap(fresh.names);
        }
        std::unordered_map<std::wstring_view, Index> previous_children;
        for (auto i = links_.first_child[previous]; i != none; i = links_.next_child[i])
            previous_children.emplace(base_.directories[i].name, i);
        for (Index i = 1; i < fresh.directories.size(); ++i) {
            if (merged_.stopped()) return;
            const auto& dir = fresh.directories[i];
            const auto prior = previous_children.find(dir.name);
            const auto output = merged_.directory(parent, dir.name, dir.id);
            if (prior != previous_children.end() && detail::valid(dir.id) &&
                dir.id == base_.directories[prior->second].id) {
                dest_[prior->second] = output;
            } else {
                // The merge is private until publication. Enumerate this
                // whole new branch directly into it, including shared objects
                // in other branches. Opening its root must still succeed.
                const auto count = prior == previous_children.end() ? 0 :
                    base_.directories[prior->second].usage.paths;
                merged_.expect_replacement(count);
                detail::scan_directory(merged_, false, false, dir.id, base_.volume_serial, output);
                merged_.expect_replacement(0);
                if (out.cancelled) return;
            }
        }
    }

    RefreshStatus cancelled() {
        merged_.result.cancelled = true;
        return RefreshStatus::cancelled;
    }
};

Options refresh_options(const Snapshot& base, const Options& options) {
    if (base.directories.empty() || base.backend != Backend::directory || base.cancelled ||
        options.backend != Backend::directory)
        throw std::invalid_argument("Refresh requires a non-cancelled directory snapshot");
    auto local = options;
    local.progress = {};
    return local;
}
} // namespace

detail::LiveSnapshot::LiveSnapshot(Snapshot data)
    : data_(std::make_shared<Snapshot>(std::move(data))) {}

std::shared_ptr<const Snapshot> detail::LiveSnapshot::pin() const {
    std::lock_guard guard(mutex_);
    return data_;
}

detail::RefreshStatus detail::LiveSnapshot::refresh(const std::vector<std::wstring>& parents,
                                                    const Options& options, const DirectoryIndex* index) {
    const auto local = refresh_options(*data_, options);
    if (parents.empty()) return RefreshStatus::unchanged;
    Refresh update(*data_, local, index);
    const auto state = update.prepare(parents);
    if (state != RefreshStatus::changed) return state;

    // Allocate the next identity first. An old directory index can never
    // match the new snapshot even when all record counts stay the same.
    auto next = std::make_shared<Snapshot>();
    {
        std::lock_guard guard(mutex_);
        if (data_.use_count() == 1 && update.reuse(*data_)) {
            *next = update.take();
            data_.swap(next);
            return RefreshStatus::changed;
        }
    }
    *next = update.finish();
    if (next->cancelled) return RefreshStatus::cancelled;
    {
        std::lock_guard guard(mutex_);
        data_.swap(next);
    }
    return RefreshStatus::changed;
}

Snapshot refresh(const Snapshot& base, const std::vector<std::wstring>& parents, const Options& options) {
    const auto local = refresh_options(base, options);
    if (parents.empty()) return base;
    Refresh update(base, local);
    if (update.prepare(parents) == RefreshStatus::unchanged) return base;
    return update.finish();
}

} // namespace spacesprint
