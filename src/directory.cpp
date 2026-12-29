#include "internal.hpp"
#include "win_handle.hpp"
#include "worker_priority.hpp"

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
    std::wstring path; // Extended native path, only kept for outstanding jobs.
    FileId expected;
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

class Scheduler {
public:
    Scheduler(Builder& builder, bool use_reference, bool shallow, FileId expected,
              std::uint64_t expected_volume, Index start)
        : builder_(builder), reference_(use_reference), shallow_(shallow),
          expected_volume_(expected_volume), start_(start) {
        jobs_.push_back({start, extended_path(builder.result.directory_path(start)), expected});
    }

    void run(unsigned workers) {
        {
            std::vector<std::jthread> group;
            group.reserve(workers - 1);
            for (unsigned i = 1; i < workers; ++i) group.emplace_back([this] {
                const BackgroundRead priority(builder_.options.background);
                worker();
            });
            worker();
        }
        if (failure_) std::rethrow_exception(failure_);
    }

private:
    Builder& builder_;
    const bool reference_;
    const bool shallow_;
    const std::uint64_t expected_volume_;
    const Index start_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Job> jobs_;
    std::size_t active_ = 0;
    bool stop_ = false;
    std::exception_ptr failure_;

    void worker() noexcept {
        try {
            // One bounded page per worker. No per-file queue or per-file UI calls.
            std::vector<std::uint64_t> page(65536 / sizeof(std::uint64_t));
            std::vector<Item> items;
            items.reserve(640);
            for (;;) {
                Job job;
                {
                    std::unique_lock lock(mutex_);
                    wake_.wait(lock, [&] { return stop_ || !jobs_.empty() || !active_; });
                    if (stop_ || jobs_.empty()) return;
                    job = std::move(jobs_.front());
                    jobs_.pop_front();
                    ++active_;
                }
                const DWORD error = read(job, page, items);
                {
                    std::lock_guard lock(mutex_);
                    --active_;
                    if (error == ERROR_CANCELLED || builder_.stopped()) {
                        builder_.result.cancelled = true;
                        stop_ = true;
                    } else if (error && !stop_) {
                        if (job.directory == start_) win_error(error, "Open or enumerate root");
                        builder_.issue(job.directory, {}, L"enumerate", error);
                        builder_.publish();
                    }
                }
                wake_.notify_all();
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

    bool commit(const Job& job, std::span<const Item> items, std::size_t queries) {
        bool queued = false;
        {
            std::lock_guard lock(mutex_);
            if (stop_ || builder_.stopped()) return false;
            builder_.result.metadata_queries += queries;
            for (const auto& item : items) {
                if (item.meta.reparse) {
                    builder_.skip(job.directory);
                } else if (item.is_directory) {
                    const auto dir = builder_.directory(job.directory, item.name, item.meta.id);
                    if (!shallow_) {
                        jobs_.push_back({dir, join(job.path, item.name), item.meta.id});
                        queued = true;
                    }
                } else {
                    builder_.file(job.directory, item.name, item.meta);
                }
            }
            builder_.publish();
        }
        if (queued) wake_.notify_all();
        return true;
    }

    DWORD read(const Job& job, std::vector<std::uint64_t>& page, std::vector<Item>& items) {
        if (builder_.stopped()) return ERROR_CANCELLED;
        Handle dir(CreateFileW(job.path.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
            share_all, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        DirectoryIdentity identity;
        const auto status = checked_directory_identity(dir.value, identity);
        if (status) return status;
        if (expected_volume_ && identity.volume_serial != expected_volume_) return ERROR_NOT_SAME_DEVICE;
        if (valid(job.expected) && identity.id != job.expected) return ERROR_FILE_INVALID;
        if (job.directory == start_ || !valid(job.expected)) {
            std::lock_guard lock(mutex_);
            builder_.result.directories[job.directory].id = identity.id;
            if (!job.directory || (job.directory == start_ && !builder_.result.volume_serial))
                builder_.result.volume_serial = identity.volume_serial;
        }
        if (reference_) return read_by_handle(job, items);

        const auto capacity = static_cast<DWORD>(page.size() * sizeof(page.front()));
        bool first = true;
        for (;;) {
            const auto kind = first ? FileIdExtdDirectoryRestartInfo : FileIdExtdDirectoryInfo;
            if (!GetFileInformationByHandleEx(dir.value, kind, page.data(), capacity)) {
                const auto error = GetLastError();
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
            first = false;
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
            if (!commit(job, items, queries)) return ERROR_CANCELLED;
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
    out.workers = (std::max)(out.workers, workers);
    Scheduler(builder, reference, shallow, expected, expected_volume, start).run(workers);
}

} // namespace spacesprint::detail
