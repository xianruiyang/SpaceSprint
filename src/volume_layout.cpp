#include "volume_layout.hpp"

#include <Windows.h>
#include <winioctl.h>

#include <cstddef>
#include <cstring>
#include <span>
#include <utility>

namespace spacesprint::layout {
namespace {

using Bytes = std::span<const std::byte>;

constexpr std::size_t name_header = offsetof(FILE_LAYOUT_NAME_ENTRY, FileName);
constexpr std::size_t stream_header = offsetof(STREAM_LAYOUT_ENTRY, StreamIdentifier);
constexpr DWORD data_attribute = 0x80;  // NTFS $DATA attribute type.
constexpr wchar_t default_stream[] = L"::$DATA";
constexpr std::size_t initial_buffer_size = 1u << 20;
constexpr std::size_t maximum_buffer_size = 64u << 20;

struct VolumeHandle {
    VolumeHandle() = default;
    VolumeHandle(const VolumeHandle&) = delete;
    VolumeHandle& operator=(const VolumeHandle&) = delete;

    ~VolumeHandle() {
        if (value != INVALID_HANDLE_VALUE) {
            CloseHandle(value);
        }
    }

    HANDLE value = INVALID_HANDLE_VALUE;
};

DWORD open_volume(wchar_t letter, VolumeHandle& volume) {
    if ((letter < L'A' || letter > L'Z') && (letter < L'a' || letter > L'z')) {
        return ERROR_INVALID_DRIVE;
    }
    const wchar_t path[] = {L'\\', L'\\', L'.', L'\\', letter, L':', L'\0'};
    volume.value = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
    return volume.value == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
}

// Relative next-entry offsets also bound the payload of the current entry.
std::size_t entry_size(Bytes bytes, DWORD next, std::size_t header) {
    if (next == 0) {
        return bytes.size();
    }
    return next >= header && next <= bytes.size() ? next : 0;
}

bool read_names(Bytes bytes, Record& record) {
    std::size_t used = 0;
    while (!bytes.empty()) {
        if (bytes.size() < name_header) {
            return false;
        }

        FILE_LAYOUT_NAME_ENTRY name;
        std::memcpy(&name, bytes.data(), name_header);
        const auto length = entry_size(bytes, name.NextNameOffset, name_header);
        if (length < name_header || name.FileNameLength % sizeof(wchar_t) != 0 ||
            name.FileNameLength > length - name_header || name.FileNameLength == 0) {
            return false;
        }

        // A DOS-only entry is an alias. PRIMARY | DOS is a real name.
        constexpr DWORD name_flags = FILE_LAYOUT_NAME_ENTRY_PRIMARY | FILE_LAYOUT_NAME_ENTRY_DOS;
        if ((name.Flags & name_flags) != FILE_LAYOUT_NAME_ENTRY_DOS) {
            if (used == record.names.size()) record.names.emplace_back();
            auto& link = record.names[used++];
            link.parent = name.ParentFileReferenceNumber;
            link.text.resize(name.FileNameLength / sizeof(wchar_t));
            std::memcpy(link.text.data(), bytes.data() + name_header, name.FileNameLength);
        }

        if (name.NextNameOffset == 0) {
            record.names.resize(used);
            return true;
        }
        bytes = bytes.subspan(length);
    }
    return false;
}

bool read_streams(Bytes bytes, Record& record) {
    const bool is_directory = (record.attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    while (!bytes.empty()) {
        if (bytes.size() < stream_header) {
            return false;
        }

        STREAM_LAYOUT_ENTRY stream;
        std::memcpy(&stream, bytes.data(), stream_header);
        const auto length = entry_size(bytes, stream.NextStreamOffset, stream_header);
        if ((stream.Version != 1 && stream.Version != 2) || length < stream_header ||
            stream.StreamIdentifierLength % sizeof(wchar_t) != 0 ||
            stream.StreamIdentifierLength > length - stream_header) {
            return false;
        }

        const auto identifier_length = stream.StreamIdentifierLength;
        constexpr auto default_length = sizeof(default_stream) - sizeof(wchar_t);
        if (!is_directory && stream.AttributeTypeCode == data_attribute &&
            (identifier_length == 0 ||
             (identifier_length == default_length &&
              std::memcmp(bytes.data() + stream_header, default_stream, default_length) == 0))) {
            if (record.size_known || stream.EndOfFile.QuadPart < 0 ||
                stream.AllocationSize.QuadPart < 0) {
                return false;
            }
            constexpr DWORD unallocated = STREAM_LAYOUT_ENTRY_RESIDENT |
                                          STREAM_LAYOUT_ENTRY_NO_CLUSTERS_ALLOCATED;
            record.logical = static_cast<std::uint64_t>(stream.EndOfFile.QuadPart);
            record.allocated = (stream.Flags & unallocated) != 0
                ? 0
                : static_cast<std::uint64_t>(stream.AllocationSize.QuadPart);
            record.size_known = true;
        }

        if (stream.NextStreamOffset == 0) {
            return true;
        }
        bytes = bytes.subspan(length);
    }
    return false;
}

bool read_file(Bytes bytes, const FILE_LAYOUT_ENTRY& file, Record& record) {
    if (file.Version != 1) {
        return false;
    }
    const std::size_t names = file.FirstNameOffset;
    const std::size_t streams = file.FirstStreamOffset;
    if ((names != 0 && (names < sizeof(file) || names >= bytes.size())) ||
        (streams != 0 && (streams < sizeof(file) || streams >= bytes.size())) ||
        (names != 0 && names == streams)) {
        return false;
    }

    record.id = file.FileReferenceNumber;
    record.attributes = file.FileAttributes;
    record.logical = record.allocated = 0;
    record.size_known = (file.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;

    if (!names) record.names.clear();
    if (names != 0) {
        const auto end = streams > names ? streams : bytes.size();
        if (!read_names(bytes.subspan(names, end - names), record)) {
            return false;
        }
    }
    if (streams != 0) {
        const auto end = names > streams ? names : bytes.size();
        if (!read_streams(bytes.subspan(streams, end - streams), record)) {
            return false;
        }
    }
    return true;
}

DWORD read_page(Bytes bytes, const std::function<bool(Record&&)>& consume,
                std::uint64_t& accepted) {
    QUERY_FILE_LAYOUT_OUTPUT page;
    if (bytes.size() < sizeof(page)) {
        return ERROR_INVALID_DATA;
    }
    std::memcpy(&page, bytes.data(), sizeof(page));
    if (page.FileEntryCount == 0) {
        return ERROR_NO_MORE_ITEMS;
    }
    if (page.FirstFileOffset < sizeof(page) || page.FirstFileOffset >= bytes.size()) {
        return ERROR_INVALID_DATA;
    }

    bytes = bytes.subspan(page.FirstFileOffset);
    // The consumer may move the record. When it only copies data into
    // its compact pending blocks, reuse the name buffers on the next row.
    Record record{};
    for (DWORD index = 0; index < page.FileEntryCount; ++index) {
        FILE_LAYOUT_ENTRY file;
        if (bytes.size() < sizeof(file)) {
            return ERROR_INVALID_DATA;
        }
        std::memcpy(&file, bytes.data(), sizeof(file));
        const auto length = entry_size(bytes, file.NextFileOffset, sizeof(file));
        const bool last = index == page.FileEntryCount - 1;
        if (length < sizeof(file) || last != (file.NextFileOffset == 0)) {
            return ERROR_INVALID_DATA;
        }

        if (!read_file(bytes.first(length), file, record)) {
            return ERROR_INVALID_DATA;
        }
        if (!consume(std::move(record))) {
            return ERROR_CANCELLED;
        }
        ++accepted;
        bytes = bytes.subspan(length);
    }
    return ERROR_SUCCESS;
}

}  // namespace

Status probe(wchar_t drive_letter) {
    VolumeHandle volume;
    const DWORD error = open_volume(drive_letter, volume);
    return {error, 0, L"open-volume"};
}

Status enumerate(wchar_t drive_letter, const std::function<bool(Record&&)>& consume) {
    VolumeHandle volume;
    if (const DWORD error = open_volume(drive_letter, volume); error != ERROR_SUCCESS) {
        return {error, 0, L"open-volume"};
    }

    alignas(std::uint64_t) QUERY_FILE_LAYOUT_INPUT input{};
    input.Flags = QUERY_FILE_LAYOUT_RESTART | QUERY_FILE_LAYOUT_INCLUDE_NAMES |
                  QUERY_FILE_LAYOUT_INCLUDE_STREAMS |
                  QUERY_FILE_LAYOUT_INCLUDE_STREAMS_WITH_NO_CLUSTERS_ALLOCATED;
    input.FilterType = QUERY_FILE_LAYOUT_FILTER_TYPE_NONE;

    // METHOD_NEITHER requires aligned buffers. Keep just one page in memory.
    std::vector<std::uint64_t> buffer(initial_buffer_size / sizeof(std::uint64_t));
    std::uint64_t accepted = 0;
    for (;;) {
        DWORD transferred = 0;
        const auto capacity = buffer.size() * sizeof(buffer.front());
        const BOOL ok = DeviceIoControl(volume.value, FSCTL_QUERY_FILE_LAYOUT, &input,
                                        static_cast<DWORD>(sizeof(input)), buffer.data(),
                                        static_cast<DWORD>(capacity), &transferred, nullptr);
        const DWORD error = ok ? ERROR_SUCCESS : GetLastError();
        if (error == ERROR_HANDLE_EOF) {
            return {ERROR_SUCCESS, accepted, L"complete"};
        }
        if (error != ERROR_SUCCESS && error != ERROR_MORE_DATA &&
            error != ERROR_INSUFFICIENT_BUFFER) {
            return {error, accepted, L"query-file-layout"};
        }
        if (transferred > capacity) {
            return {ERROR_INVALID_DATA, accepted, L"parse-file-layout"};
        }

        if (error != ERROR_INSUFFICIENT_BUFFER && transferred != 0) {
            const auto page = std::as_bytes(std::span{buffer}).first(transferred);
            const DWORD parsed = read_page(page, consume, accepted);
            if (parsed == ERROR_SUCCESS) {
                input.Flags &= ~QUERY_FILE_LAYOUT_RESTART;
                continue;
            }
            if (parsed != ERROR_NO_MORE_ITEMS) {
                return {parsed, accepted,
                        parsed == ERROR_CANCELLED ? L"cancelled" : L"parse-file-layout"};
            }
        }

        if (error == ERROR_SUCCESS) {
            return {ERROR_INVALID_DATA, accepted, L"parse-file-layout"};
        }
        if (capacity >= maximum_buffer_size) {
            return {error, accepted, L"query-file-layout"};
        }
        // No complete entry fit. Reissue at the same position with room for more names/streams.
        buffer.resize(buffer.size() * 2);
    }
}

}  // namespace spacesprint::layout
