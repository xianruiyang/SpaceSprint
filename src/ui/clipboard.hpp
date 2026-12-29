#pragma once

#include "view_model.hpp"
#include "../cleanup.hpp"

#include <Windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <variant>

namespace spacesprint::ui {

inline constexpr UINT clipboard_ready = WM_APP + 47;

// A request owns an immutable view of the rows at the time of the keypress.
// Only the window thread publishes data to the system clipboard.
class Clipboard {
public:
    using Source = std::variant<Selection, std::shared_ptr<const cleanup::Plan>,
                                std::shared_ptr<const cleanup::Report>>;
    ~Clipboard();
    void request(HWND window, Source source, std::wstring notice);
    std::wstring single(HWND window, std::wstring_view path);
    std::wstring finish(HWND window);
    void stop();
    bool pending() const { return pending_; }
    bool manifest() const { return manifest_; }

private:
    struct DeleteBlock { void operator()(HGLOBAL p) const { GlobalFree(p); } };
    using Block = std::unique_ptr<std::remove_pointer_t<HGLOBAL>,DeleteBlock>;
    struct Result {
        DWORD sequence;
        HWND owner;
        std::wstring notice;
        Block block;
        std::uint64_t serial;
    };
    struct Job {
        HWND window;
        Source source;
        Result result;
    };

    std::mutex mutex_;
    std::condition_variable changed_;
    std::optional<Job> job_;
    std::optional<Result> ready_;
    std::atomic_uint64_t serial_ = 0;
    bool closing_ = false;
    bool pending_ = false, manifest_ = false;
    std::thread thread_;

    void run();
    static std::wstring publish(HWND window, Result result);
};

} // namespace spacesprint::ui
