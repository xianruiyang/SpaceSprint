#include "folder_watch.hpp"

#include "../internal.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>

namespace spacesprint::ui {
namespace {

constexpr DWORD interests = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
    FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE;
// Bound both queues by distinct folders and UTF-16 storage. A move can
// invalidate two parents for every file in a batch.
constexpr std::size_t max_parents = 16 * 1024;
constexpr std::size_t max_path_units = 4 * 1024 * 1024;

struct Handle {
    explicit Handle(HANDLE handle) : value(handle) {}
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    HANDLE value;
};

HANDLE make_event() {
    const auto event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!event) detail::win_error(GetLastError(), "Create folder watch event");
    return event;
}

FolderChanges parse(const std::wstring& root, const std::byte* buffer, DWORD bytes) {
    constexpr std::size_t header_size = offsetof(FILE_NOTIFY_INFORMATION, FileName);
    static_assert(header_size == 3 * sizeof(DWORD));
    FolderChanges batch;
    std::size_t remaining = bytes;
    while (remaining >= header_size) {
        DWORD header[3];
        std::memcpy(header, buffer, header_size);
        const auto [next, action, name_bytes] = header;
        if (name_bytes == 0 || name_bytes % sizeof(wchar_t) || name_bytes > remaining - header_size ||
            action < FILE_ACTION_ADDED || action > FILE_ACTION_RENAMED_NEW_NAME)
            break;

        std::wstring name(name_bytes / sizeof(wchar_t), L'\0');
        std::memcpy(name.data(), buffer + header_size, name_bytes);
        if (name.front() == L'\\' || name.find(L'\0') != std::wstring::npos) break;
        batch.renamed |= action == FILE_ACTION_RENAMED_OLD_NAME || action == FILE_ACTION_RENAMED_NEW_NAME;
        const auto separator = name.find_last_of(L'\\');
        if (separator == std::wstring::npos) {
            batch.add(root);
        } else {
            name.resize(separator);
            batch.add(detail::join(root, name));
        }
        if (!next || batch.overflow) return batch;
        if (next < header_size + name_bytes || next > remaining || next % alignof(DWORD)) break;
        buffer += next;
        remaining -= next;
    }
    batch.lose_paths();
    return batch;
}

} // namespace

void FolderChanges::lose_paths() {
    parents.clear();
    path_units = 0;
    overflow = true;
}

void FolderChanges::add(std::wstring parent) {
    if (overflow) return;
    const auto [it, inserted] = parents.insert(std::move(parent));
    if (!inserted) return;
    path_units += it->size();
    if (parents.size() > max_parents || path_units > max_path_units) lose_paths();
}

struct FolderWatch::State {
    explicit State(HWND target) : window(target), worker([this] { run(); }) {}

    ~State() {
        {
            const std::lock_guard lock(mutex);
            stopping = true;
            SetEvent(control.value);
        }
        worker.join();
    }

    void watch(std::wstring root) {
        const std::lock_guard lock(mutex);
        requested = std::move(root);
        ++generation;
        pending = {};
        SetEvent(control.value);
    }

    FolderChanges take() {
        const std::lock_guard lock(mutex);
        posted = false;
        return std::exchange(pending, {});
    }

private:
    HWND window;
    Handle control{make_event()};
    Handle completed{make_event()};
    std::mutex mutex;
    std::wstring requested;
    std::uint64_t generation = 0;
    FolderChanges pending;
    bool posted = false;
    bool stopping = false;
    std::thread worker;

    void publish(std::uint64_t current, FolderChanges batch) {
        const std::lock_guard lock(mutex);
        if (stopping || current != generation) return;
        pending.ready |= batch.ready;
        pending.renamed |= batch.renamed;
        if (batch.error) pending.error = batch.error;
        if (batch.overflow || batch.error) pending.lose_paths();
        while (!pending.overflow && !batch.parents.empty())
            pending.add(std::move(batch.parents.extract(batch.parents.begin()).value()));
        post();
    }

    // Also retry an undelivered wakeup when the window's message queue fills.
    void post() {
        if (!posted && (pending.ready || pending.overflow || !pending.parents.empty()))
            posted = PostMessageW(window, folders_changed, 0, 0) != FALSE;
    }

    DWORD wait(bool listening) {
        const HANDLE signals[] = {control.value, completed.value};
        for (;;) {
            DWORD timeout = INFINITE;
            {
                const std::lock_guard lock(mutex);
                if (stopping) return WAIT_OBJECT_0;
                post();
                if (!posted && (pending.ready || pending.overflow || !pending.parents.empty()))
                    timeout = 250;
            }
            const auto result = WaitForMultipleObjects(listening ? 2 : 1, signals, FALSE, timeout);
            if (result != WAIT_TIMEOUT) return result;
        }
    }

    void run() {
        for (;;) {
            std::wstring root;
            std::uint64_t current;
            {
                const std::lock_guard lock(mutex);
                if (stopping) return;
                ResetEvent(control.value);
                root = requested;
                current = generation;
            }
            if (!root.empty()) {
                const auto error = listen(root, current);
                if (error) {
                    FolderChanges failed;
                    failed.error = error;
                    publish(current, std::move(failed));
                }
            }
            // Empty and failed subscriptions wait for an explicit replacement.
            if (wait(false) != WAIT_OBJECT_0) return;
        }
    }

    DWORD listen(std::wstring root, std::uint64_t current) {
        if (root.size() == 2 && root[1] == L':') root += L'\\';
        const bool extended = root.starts_with(L"\\\\?\\");
        if (!extended) {
            while (root.size() > 3 && root.back() == L'\\') root.pop_back();
        }
        const auto native = extended ? root : detail::extended_path(root);
        // The filesystem monitors descendants of this handle. The watcher never
        // enumerates or opens descendant paths and rejects a reparse root.
        const Handle directory{CreateFileW(native.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_OVERLAPPED, nullptr)};
        if (directory.value == INVALID_HANDLE_VALUE) return GetLastError();
        FILE_ATTRIBUTE_TAG_INFO attributes{};
        if (!GetFileInformationByHandleEx(directory.value, FileAttributeTagInfo, &attributes, sizeof(attributes)))
            return GetLastError();
        if (!(attributes.FileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return ERROR_DIRECTORY;
        if (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return ERROR_CANT_ACCESS_FILE;

        // Arm the next read before parsing the previous buffer. Both buffers
        // stay within the network redirector limit and live until I/O completes.
        alignas(DWORD) std::array<std::byte, 64 * 1024> buffers[2];
        unsigned current_buffer = 0;
        DWORD previous_bytes = 0;
        bool ready = false;
        for (;;) {
            if (WaitForSingleObject(control.value, 0) == WAIT_OBJECT_0) return ERROR_SUCCESS;
            ResetEvent(completed.value);
            OVERLAPPED operation{};
            operation.hEvent = completed.value;
            auto& buffer = buffers[current_buffer];
            if (!ReadDirectoryChangesW(directory.value, buffer.data(), static_cast<DWORD>(buffer.size()),
                    TRUE, interests, nullptr, &operation, nullptr)) {
                const auto error = GetLastError();
                if (error != ERROR_IO_PENDING) return error;
            }
            if (!ready) {
                FolderChanges started;
                started.ready = true;
                publish(current, std::move(started));
                ready = true;
            } else {
                FolderChanges batch;
                if (previous_bytes && previous_bytes <= buffer.size())
                    batch = parse(root, buffers[current_buffer ^ 1u].data(), previous_bytes);
                else batch.lose_paths();
                publish(current, std::move(batch));
            }

            const auto result = wait(true);
            DWORD bytes = 0;
            if (result != WAIT_OBJECT_0 + 1) {
                const auto error = result == WAIT_FAILED ? GetLastError() : ERROR_SUCCESS;
                CancelIoEx(directory.value, &operation);
                // Cancellation is asynchronous. Keep the operation and buffer alive
                // until the kernel has completed this request.
                GetOverlappedResult(directory.value, &operation, &bytes, TRUE);
                return error;
            }
            if (!GetOverlappedResult(directory.value, &operation, &bytes, FALSE)) {
                const auto error = GetLastError();
                if (error != ERROR_NOTIFY_ENUM_DIR) return error;
                bytes = 0;
            }
            previous_bytes = bytes;
            current_buffer ^= 1u;
        }
    }
};

FolderWatch::FolderWatch(HWND window) : state_(std::make_unique<State>(window)) {}
FolderWatch::~FolderWatch() = default;

void FolderWatch::watch(std::wstring absolute_root) { state_->watch(std::move(absolute_root)); }
FolderChanges FolderWatch::take() { return state_->take(); }

} // namespace spacesprint::ui
