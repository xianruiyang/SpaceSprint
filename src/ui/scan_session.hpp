#pragma once

#include "view_model.hpp"

#include <Windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace spacesprint::detail { class LiveSnapshot; }

namespace spacesprint::ui {

inline constexpr UINT view_ready = WM_APP + 41;

struct Frame {
    std::shared_ptr<const View> view;
    // Present only for completed, non-cancelled data. Cleanup pins its own
    // immutable generation on the preview thread.
    std::shared_ptr<const detail::LiveSnapshot> snapshot;
    std::shared_ptr<const detail::DirectoryIndex> index;
    std::optional<Selection> reconciled;
    bool scanning = false;
    bool local = false;
    bool automatic = false;
    bool cancelled = false;
    bool incomplete = false;
    std::uint64_t processed = 0;
    std::wstring error;
};

// Owns the scanner and index on a background thread. The UI sees only immutable
// view projections. A single pending frame coalesces updates during navigation.
class ScanSession {
public:
    explicit ScanSession(HWND window);
    ~ScanSession();
    void start(std::wstring root, Query query, Index subtree = none,
               bool automatic = false, std::vector<std::wstring> changes = {},
               Selection marked = {});
    void change(const Query& query);
    void change_selection(const Selection& marked);
    void cancel();
    std::optional<Frame> take();

private:
    struct Request {
        std::uint64_t generation = 0, revision = 0;
        std::wstring root;
        Index subtree = none;
        Query query;
        bool automatic = false;
        std::vector<std::wstring> changes;
        Selection marked;
    };
    HWND window_;
    std::mutex mutex_;
    std::condition_variable changed_;
    Request requested_;
    std::optional<Frame> pending_;
    bool checking_selection_ = false;
    std::atomic<std::uint64_t> generation_ = 0, cancelled_ = 0;
    std::atomic<std::uint64_t> latest_ = 0;
    std::atomic<bool> closing_ = false;
    std::thread worker_;

    void run();
    void post(const Request& request, Frame frame);
    Request current();
};

} // namespace spacesprint::ui
