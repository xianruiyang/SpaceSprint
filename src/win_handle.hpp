#pragma once

#include <Windows.h>

#include <spacesprint/scan.hpp>

#include <cstdint>

namespace spacesprint::detail {

class Handle {
public:
    explicit Handle(HANDLE handle) noexcept : value(handle) {}
    ~Handle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    explicit operator bool() const noexcept { return value != INVALID_HANDLE_VALUE; }
    const HANDLE value;
};

inline constexpr DWORD share_all = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

struct DirectoryIdentity {
    FileId id;
    std::uint64_t volume_serial = 0;
};

DirectoryIdentity handle_identity(HANDLE handle, const BY_HANDLE_FILE_INFORMATION& basic);

} // namespace spacesprint::detail
