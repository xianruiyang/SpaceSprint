#include "internal.hpp"
#include "win_handle.hpp"
#include "worker_priority.hpp"

#include <winioctl.h>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace spacesprint::detail {
namespace {
FileId key(const FILE_ID_128& id) {
    FileId result{};
    static_assert(sizeof(result) == sizeof(id.Identifier));
    std::memcpy(&result, id.Identifier, sizeof(result));
    return result;
}
} // namespace

DirectoryIdentity handle_identity(HANDLE h, const BY_HANDLE_FILE_INFORMATION& basic) {
    FILE_ID_INFO info{};
    if (GetFileInformationByHandleEx(h, FileIdInfo, &info, sizeof(info)))
        return {key(info.FileId), info.VolumeSerialNumber};
    return {{(std::uint64_t{basic.nFileIndexHigh} << 32) | basic.nFileIndexLow, 0}, basic.dwVolumeSerialNumber};
}

namespace {
DWORD checked_directory_identity(HANDLE handle, DirectoryIdentity& identity) {
    if (handle == INVALID_HANDLE_VALUE) return GetLastError();
    BY_HANDLE_FILE_INFORMATION basic{};
    if (!GetFileInformationByHandle(handle, &basic)) return GetLastError();
    if (!(basic.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return ERROR_DIRECTORY;
    if (basic.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return ERROR_CANT_ACCESS_FILE;
    identity = handle_identity(handle, basic);
    return ERROR_SUCCESS;
}

struct Job {
    Index directory;
    std::wstring path;
    FileId expected;
};

// The children added by a single commit have consecutive indices. Keep
// one path prefix for the whole page and reuse each reader's path buffer.
struct DirectoryRange {
    Index next, end;
    std::wstring prefix;
};

struct Item {
    std::wstring_view name; // Points into a worker's page, valid until commit returns.
    Meta meta;
    bool is_directory = false;
};

struct FindHandle {
    HANDLE value;
    ~FindHandle() { if (value != INVALID_HANDLE_VALUE) FindClose(value); }
};

bool dots(std::wstring_view name) { return name == L"." || name == L".."; }

// This handle has no data access. Ask only for the device's seek penalty;
// it does not grant permission to enumerate NTFS volume records.
bool no_seek_penalty(wchar_t drive) {
    wchar_t device[] = L"\\\\.\\X:";
    device[4] = drive;
    Handle partition(CreateFileW(device, 0, share_all, nullptr, OPEN_EXISTING, 0, nullptr));
    if (!partition) return false;
    STORAGE_PROPERTY_QUERY query{};
    query.PropertyId = StorageDeviceSeekPenaltyProperty;
    query.QueryType = PropertyStandardQuery;
    DEVICE_SEEK_PENALTY_DESCRIPTOR descriptor{};
    DWORD returned = 0;
    return DeviceIoControl(partition.value, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query),
                           &descriptor, sizeof(descriptor), &returned, nullptr) &&
        returned >= sizeof(descriptor) && descriptor.Size >= sizeof(descriptor) &&
        !descriptor.IncursSeekPenalty;
}

// NTFS normally returns "." first for a non-root directory. Only accept
// positive corroboration of the full ID. A missing/invalid row, any doubt
// about its attributes, or a mismatch needs a regular handle check.
bool matches_self(const FILE_ID_EXTD_DIR_INFO& row, DWORD capacity, FileId expected) {
    constexpr auto required = offsetof(FILE_ID_EXTD_DIR_INFO, FileName) + sizeof(wchar_t);
    return capacity >= required && (!row.NextEntryOffset ||
        (row.NextEntryOffset >= required && row.NextEntryOffset <= capacity &&
         row.NextEntryOffset % alignof(FILE_ID_EXTD_DIR_INFO) == 0)) &&
        row.FileNameLength == sizeof(wchar_t) && row.FileName[0] == L'.' &&
        (row.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ==
            FILE_ATTRIBUTE_DIRECTORY && key(row.FileId) == expected;
}

class Scheduler {
public:
    Scheduler(Builder& builder, bool use_reference, bool shallow, FileId expected,
              std::uint64_t expected_volume, Index start)
        : builder_(builder), reference_(use_reference), shallow_(shallow),
          expected_volume_(expected_volume), start_(start), expected_(expected) {
        jobs_.push_back({start, start + 1, extended_path(builder.result.directory_path(start))});
    }

    void run(unsigned workers) {
        limit_ = workers;
        // A flat directory needs only this reader. Start helpers when the
        // enumeration actually finds independent directories to visit.
        builder_.result.workers = (std::max)(builder_.result.workers, 1u);
        worker();
        // Once stopped or drained no commit can submit more work. Cancel
        // callbacks still waiting to start and join every running reader
        // before allowing the builder or this scheduler to go out of scope.
        if (work_) {
            WaitForThreadpoolWorkCallbacks(work_, TRUE);
            CloseThreadpoolWork(work_);
        }
        if (failure_) std::rethrow_exception(failure_);
    }

private:
    Builder& builder_;
    const bool reference_;
    const bool shallow_;
    const std::uint64_t expected_volume_;
    const Index start_;
    const FileId expected_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<DirectoryRange> jobs_;
    // Only the requested readers use this work object. The calling thread
    // also drains jobs, so a delayed pool callback cannot hold up completion.
    PTP_WORK work_ = nullptr;
    std::size_t scheduled_ = 1;
    unsigned limit_ = 1;
    bool ntfs_ = false;
    std::size_t active_ = 0, queued_ = 1;
    bool stop_ = false;
    std::exception_ptr failure_;

    void take(Job& job) {
        auto& range = jobs_.front();
        job.directory = range.next++;
        if (job.directory == start_) {
            job.path = std::move(range.prefix);
            job.expected = expected_;
        } else {
            const auto& dir = builder_.result.directories[job.directory];
            job.path.reserve(range.prefix.size() + dir.name.size());
            job.path.assign(range.prefix);
            job.path += dir.name;
            job.expected = dir.id;
        }
        if (range.next == range.end) jobs_.pop_front();
        --queued_;
        ++active_;
        builder_.result.workers = (std::max)(builder_.result.workers, static_cast<unsigned>(active_));
    }

    static void CALLBACK read_jobs(PTP_CALLBACK_INSTANCE, void* context, PTP_WORK) noexcept {
        auto& scanner = *static_cast<Scheduler*>(context);
        const BackgroundRead priority(scanner.builder_.options.background);
        scanner.worker();
    }

    void enqueue(const Job& parent, Index first, Index end) {
        // While the pool is starting, expose siblings first. With readers
        // already in flight, put newly discovered branches up front.
        DirectoryRange range{first, end, join(parent.path, {})};
        if (active_ > 1) jobs_.push_front(std::move(range));
        else jobs_.push_back(std::move(range));
        queued_ += end - first;
        const auto demand = (std::min<std::size_t>)(limit_, active_ + queued_);
        if (scheduled_ < demand && !work_) {
            work_ = CreateThreadpoolWork(read_jobs, this, nullptr);
            if (!work_) win_error(GetLastError(), "Create directory reader work");
        }
        while (scheduled_ < demand) {
            ++scheduled_;
            SubmitThreadpoolWork(work_);
        }
    }

    void worker() noexcept {
        try {
            // One bounded page per worker. No per-file queue or per-file UI calls.
            std::vector<std::uint64_t> page(reference_ ? 0 : 65536 / sizeof(std::uint64_t));
            std::vector<Item> items;
            items.reserve(reference_ ? 64 : 640);
            Job job;
            std::unique_lock lock(mutex_);
            for (;;) {
                wake_.wait(lock, [&] { return stop_ || !jobs_.empty() || !active_; });
                if (stop_ || jobs_.empty()) return;
                take(job);
                lock.unlock();
                const DWORD error = read(job, page, items);
                lock.lock();
                --active_;
                if (error == ERROR_CANCELLED || builder_.stopped()) {
                    builder_.result.cancelled = true;
                    stop_ = true;
                } else if (error && !stop_) {
                    if (job.directory == start_) win_error(error, "Open or enumerate root");
                    builder_.issue(job.directory, {}, L"enumerate", error);
                    builder_.publish();
                }
                if (stop_ || (!active_ && jobs_.empty())) {
                    lock.unlock();
                    wake_.notify_all();
                    return;
                }
            }
        } catch (...) {
            {
                std::lock_guard lock(mutex_);
                if (!failure_) failure_ = std::current_exception();
                stop_ = true;
            }
            wake_.notify_all();
        }
    }

    bool commit(const Job& job, std::span<const Item> items, std::size_t queries, bool matched = false) {
        std::size_t wake = 0;
        {
            std::lock_guard lock(mutex_);
            if (stop_ || builder_.stopped()) return false;
            builder_.result.metadata_queries += queries;
            auto& out = builder_.result;
            out.directory_ids_from_page += matched;
            // For the first substantial page, we already know the exact
            // number of names and UTF-16 units. Reserve those once instead
            // of repeatedly moving three arrays while other readers wait.
            if (!shallow_ && items.size() > out.entries.size() && items.size() >= 16) {
                std::size_t paths = 0, units = 0;
                for (const auto& item : items) {
                    if (item.is_directory || item.meta.reparse) continue;
                    ++paths;
                    units += item.name.size();
                }
                out.entries.reserve(out.entries.size() + paths);
                out.names.reserve(out.names.size() + units);
                if (out.files.size() == out.entries.size())
                    out.files.reserve(out.files.size() + paths);
            }
            const auto first = static_cast<Index>(builder_.result.directories.size());
            for (const auto& item : items) {
                if (item.meta.reparse) {
                    builder_.skip(job.directory);
                } else if (item.is_directory) {
                    builder_.directory(job.directory, item.name, item.meta.id);
                } else {
                    builder_.file(job.directory, item.name, item.meta);
                }
            }
            const auto end = static_cast<Index>(builder_.result.directories.size());
            if (!shallow_ && end != first) {
                const auto idle = scheduled_ - active_;
                wake = (std::min<std::size_t>)(end - first, idle);
                enqueue(job, first, end);
            }
            builder_.publish();
        }
        for (std::size_t i = 0; i < wake; ++i) wake_.notify_one();
        return true;
    }

    // Run once, before the first child is queued. Flat directories have
    // no need to ask for volume properties. Keep explicit/background limits.
    void configure_root(HANDLE handle) {
        const auto& root = builder_.result.root;
        if (reference_ || shallow_ || start_ || expected_volume_ || root.size() < 3 ||
            root[1] != L':' || root[2] != L'\\') return;
        const wchar_t drive[] = {root[0], L':', L'\\', L'\0'};
        if (GetDriveTypeW(drive) != DRIVE_FIXED) return;
        wchar_t fs[32]{};
        ntfs_ = GetVolumeInformationByHandleW(handle, nullptr, 0, nullptr, nullptr, nullptr, fs, 32) &&
                std::wstring_view(fs) == L"NTFS";
        if (!ntfs_ || root.size() != 3) return;
        builder_.share_leaf_names();
        if (!builder_.options.workers && !builder_.options.background && no_seek_penalty(root[0])) {
            const auto budget = (std::min)(8u, std::thread::hardware_concurrency() / 2);
            limit_ = (std::max)(limit_, budget);
        }
    }

    DWORD verify(const Job& job, HANDLE handle) {
        DirectoryIdentity identity;
        const auto status = checked_directory_identity(handle, identity);
        if (status) return status;
        if (expected_volume_ && identity.volume_serial != expected_volume_) return ERROR_NOT_SAME_DEVICE;
        if (valid(job.expected) && identity.id != job.expected) return ERROR_FILE_INVALID;
        if (job.directory == start_ || !valid(job.expected)) {
            std::lock_guard lock(mutex_);
            builder_.result.directories[job.directory].id = identity.id;
            if (!job.directory || (job.directory == start_ && !builder_.result.volume_serial))
                builder_.result.volume_serial = identity.volume_serial;
        }
        return ERROR_SUCCESS;
    }

    DWORD read(const Job& job, std::vector<std::uint64_t>& page, std::vector<Item>& items) {
        if (builder_.stopped()) return ERROR_CANCELLED;
        Handle dir(CreateFileW(job.path.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
            share_all, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!dir) return GetLastError();
        // Never enumerate a replacement junction. Only the identity check
        // may be deferred to the first page; reject reparse points up front.
        bool check_page = ntfs_ && job.directory != start_ && valid(job.expected);
        if (check_page) {
            FILE_ATTRIBUTE_TAG_INFO info{};
            if (!GetFileInformationByHandleEx(dir.value, FileAttributeTagInfo, &info, sizeof(info)))
                check_page = false;
            else if (!(info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return ERROR_DIRECTORY;
            else if (info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return ERROR_CANT_ACCESS_FILE;
        }
        if (!check_page) {
            if (const auto error = verify(job, dir.value)) return error;
        }
        if (reference_) return read_by_handle(job, items);

        const auto capacity = static_cast<DWORD>(page.size() * sizeof(page.front()));
        bool configure = job.directory == start_ && !shallow_;
        bool first = true;
        for (;;) {
            const auto kind = first ? FileIdExtdDirectoryRestartInfo : FileIdExtdDirectoryInfo;
            if (!GetFileInformationByHandleEx(dir.value, kind, page.data(), capacity)) {
                const auto error = GetLastError();
                if (check_page) {
                    if (const auto status = verify(job, dir.value)) return status;
                }
                if (error == ERROR_NO_MORE_FILES || error == ERROR_FILE_NOT_FOUND) return ERROR_SUCCESS;
                if (first && (error == ERROR_INVALID_PARAMETER || error == ERROR_INVALID_FUNCTION ||
                              error == ERROR_NOT_SUPPORTED || error == ERROR_CALL_NOT_IMPLEMENTED)) {
                    {
                        std::lock_guard lock(mutex_);
                        ++builder_.result.fallback_directories;
                    }
                    return read_by_handle(job, items);
                }
                return error;
            }
            const bool matched = check_page &&
                matches_self(*reinterpret_cast<const FILE_ID_EXTD_DIR_INFO*>(page.data()), capacity, job.expected);
            if (check_page && !matched) {
                if (const auto error = verify(job, dir.value)) return error;
            }
            check_page = first = false;
            items.clear();
            std::size_t queries = 0;
            DWORD pos = 0;
            constexpr auto header = offsetof(FILE_ID_EXTD_DIR_INFO, FileName);
            for (;;) {
                const auto left = capacity - pos;
                if (left < header) return ERROR_INVALID_DATA;
                const auto* row = reinterpret_cast<const FILE_ID_EXTD_DIR_INFO*>(
                    reinterpret_cast<const std::byte*>(page.data()) + pos);
                const auto next = row->NextEntryOffset;
                const auto available = next ? next : left;
                if (available > left || available < header || next % alignof(FILE_ID_EXTD_DIR_INFO) ||
                    !row->FileNameLength || row->FileNameLength % sizeof(wchar_t) ||
                    row->FileNameLength > available - header) return ERROR_INVALID_DATA;
                const std::wstring_view name(row->FileName, row->FileNameLength / sizeof(wchar_t));
                if (!dots(name)) {
                    const auto attrs = row->FileAttributes;
                    const bool directory = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
                    Meta meta;
                    meta.id = key(row->FileId);
                    meta.reparse = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
                    if (configure && directory && !meta.reparse) {
                        configure_root(dir.value);
                        configure = false;
                    }
                    if (!directory && !meta.reparse) {
                        meta.logical = static_cast<std::uint64_t>(row->EndOfFile.QuadPart);
                        meta.allocated = static_cast<std::uint64_t>(row->AllocationSize.QuadPart);
                        if (!valid(meta.id) || row->EndOfFile.QuadPart < 0 || row->AllocationSize.QuadPart < 0 ||
                            (attrs & (FILE_ATTRIBUTE_COMPRESSED | FILE_ATTRIBUTE_SPARSE_FILE))) {
                            ++queries;
                            const auto measured = inspect(join(job.path, name));
                            if (measured.error || (valid(meta.id) && measured.id != meta.id)) {
                                meta.allocated = unknown;
                                meta.error = measured.error ? measured.error : ERROR_FILE_INVALID;
                            } else {
                                meta = measured;
                            }
                        }
                    }
                    items.push_back({name, meta, directory});
                }
                if (!next) break;
                pos += next;
            }
            if (!commit(job, items, queries, matched)) return ERROR_CANCELLED;
        }
    }

    DWORD read_by_handle(const Job& job, std::vector<Item>& items) {
        std::array<WIN32_FIND_DATAW, 64> rows;
        const auto wildcard = join(job.path, L"*");
        FindHandle find{FindFirstFileExW(wildcard.c_str(), FindExInfoBasic, &rows[0],
            FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH)};
        if (find.value == INVALID_HANDLE_VALUE) {
            const auto error = GetLastError();
            return error == ERROR_FILE_NOT_FOUND ? ERROR_SUCCESS : error;
        }
        std::size_t used = 0, queries = 0;
        items.clear();
        for (;;) {
            const auto& row = rows[used++];
            std::wstring_view name(row.cFileName);
            if (!dots(name)) {
                const auto attr = row.dwFileAttributes;
                const bool directory = (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
                Meta meta;
                meta.reparse = (attr & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
                if (directory && !meta.reparse && shallow_) {
                    DirectoryIdentity identity;
                    ++queries;
                    if (!directory_identity(join(job.path, name), identity)) meta.id = identity.id;
                } else if (!directory && !meta.reparse) {
                    ++queries;
                    meta = inspect(join(job.path, name));
                    if (meta.error && meta.logical == unknown)
                        meta.logical = (std::uint64_t{row.nFileSizeHigh} << 32) | row.nFileSizeLow;
                }
                items.push_back({name, meta, directory});
            }
            if (used == rows.size()) {
                if (!commit(job, items, queries)) return ERROR_CANCELLED;
                used = queries = 0;
                items.clear();
            }
            if (!FindNextFileW(find.value, &rows[used])) {
                const auto error = GetLastError();
                if (!commit(job, items, queries)) return ERROR_CANCELLED;
                return error == ERROR_NO_MORE_FILES ? ERROR_SUCCESS : error;
            }
        }
    }
};
} // namespace

std::uint32_t directory_identity(const std::wstring& native_path, DirectoryIdentity& identity) {
    Handle dir(CreateFileW(native_path.c_str(), FILE_READ_ATTRIBUTES, share_all, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    return checked_directory_identity(dir.value, identity);
}

Meta inspect(const std::wstring& native_path) {
    Meta result;
    Handle file(CreateFileW(native_path.c_str(), FILE_READ_ATTRIBUTES, share_all, nullptr,
        OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (!file) { result.error = GetLastError(); return result; }
    BY_HANDLE_FILE_INFORMATION basic{};
    if (!GetFileInformationByHandle(file.value, &basic)) { result.error = GetLastError(); return result; }
    if (basic.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        result.reparse = true;
        return result;
    }
    if (basic.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        result.error = ERROR_FILE_INVALID;
        return result;
    }
    result.id = handle_identity(file.value, basic).id;
    FILE_STANDARD_INFO sizes{};
    if (!GetFileInformationByHandleEx(file.value, FileStandardInfo, &sizes, sizeof(sizes))) {
        result.error = GetLastError();
        return result;
    }
    if (sizes.EndOfFile.QuadPart < 0 || sizes.AllocationSize.QuadPart < 0) {
        result.error = ERROR_INVALID_DATA;
        return result;
    }
    result.logical = static_cast<std::uint64_t>(sizes.EndOfFile.QuadPart);
    result.allocated = static_cast<std::uint64_t>(sizes.AllocationSize.QuadPart);
    return result;
}

void scan_directory(Builder& builder, bool reference, bool shallow, FileId expected,
    std::uint64_t expected_volume, Index start) {
    auto& out = builder.result;
    out.backend = reference ? Backend::reference : Backend::directory;
    const auto workers = shallow ? 1 : builder.options.workers ? builder.options.workers :
        std::clamp(std::thread::hardware_concurrency(), 1u, 4u);
    Scheduler(builder, reference, shallow, expected, expected_volume, start).run(workers);
}

} // namespace spacesprint::detail
