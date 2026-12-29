#pragma once

#include <Windows.h>

namespace spacesprint::detail {

// Only affect the current worker. Keep the UI thread and interactive queries
// at normal priority. Restore the scan thread even on cancellation or failure.
class BackgroundRead {
public:
    explicit BackgroundRead(bool requested) noexcept
        : changed_(requested && SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN)) {}
    ~BackgroundRead() {
        if (changed_) SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
    }
    BackgroundRead(const BackgroundRead&) = delete;
    BackgroundRead& operator=(const BackgroundRead&) = delete;
private:
    bool changed_;
};

} // namespace spacesprint::detail
