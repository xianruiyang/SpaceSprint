#include "window.hpp"

#include <algorithm>
#include <cwchar>
#include <utility>

namespace spacesprint::ui {

void Window::start_scan(Index subtree, bool automatic, std::vector<std::wstring> changes) {
    session_->start(root_,query_,subtree,automatic,std::move(changes),marks_);
}

void Window::arm_watch() {
    last_sync_.clear();
    watch_error_ = 0;
    dirty_ = {};
    updating_rename_ = false;
    dirty_since_ = 0;
    KillTimer(hwnd_,live_timer);
    KillTimer(hwnd_,sync_timer);
    show_sync_ = false;
    updating_receipt_ = false;
    updating_ = false;
    starting_watch_ = watching_;
    watcher_->watch(watching_ ? root_ : std::wstring{});
    if (!starting_watch_) start_scan();
}

void Window::watch_event() {
    auto event = watcher_->take();
    if (!watching_ || root_.empty()) return;
    const bool first = starting_watch_;
    if (event.error) {
        watch_error_ = event.error;
        toast(L"实时更新不可用，点击右上角的「重新连接」重试。错误 " + std::to_wstring(event.error),Icon::warning);
    }
    if (first && (event.ready || event.error)) {
        // Subscribe before enumeration so a change during a long first scan
        // is queued even if its directory was already visited.
        starting_watch_ = false;
        start_scan();
    } else if (event.ready && !first) {
        // A slow provider became ready after the initial scan had to start.
        dirty_.lose_paths();
        queue_change(root_);
    }
    if (event.overflow && !(first && event.error)) {
        dirty_.lose_paths();
        queue_change(root_);
    }
    dirty_.renamed |= event.renamed;
    while (!dirty_.overflow && !event.parents.empty())
        queue_change(std::move(event.parents.extract(event.parents.begin()).value()));
    if (event.ready || event.error) redraw();
}

void Window::toggle_watch() {
    if (root_.empty()) return;
    if (watching_ && !watch_error_) {
        watching_ = false;
        watcher_->watch({});
        if (starting_watch_) {
            starting_watch_ = false;
            start_scan();
        }
        toast(L"已暂停外部变更监听，手动清理后仍会自动刷新。");
        return;
    }
    watching_ = true;
    watch_error_ = 0;
    watcher_->watch(root_);
    redraw();
}

void Window::queue_change(std::wstring path) {
    if (path.empty()) return;
    dirty_.add(std::move(path));
    dirty_last_ = GetTickCount64();
    if (!dirty_since_) {
        dirty_since_ = dirty_last_;
        SetTimer(hwnd_,live_timer,40,nullptr);
    }
}

void Window::sync_changes(bool immediate) {
    if (!dirty_since_ || updating_ || starting_watch_ || frame_.scanning || busy() || closing_) return;
    if (!frame_.snapshot) {
        KillTimer(hwnd_,live_timer);
        dirty_since_ = 0;
        dirty_ = {};
        return;
    }
    const auto now = GetTickCount64();
    if (!immediate && now-dirty_last_ < 85 && now-dirty_since_ < 800) return;
    KillTimer(hwnd_,live_timer);
    std::vector<std::wstring> changes;
    changes.reserve(dirty_.parents.size());
    while (!dirty_.parents.empty())
        changes.push_back(std::move(dirty_.parents.extract(dirty_.parents.begin()).value()));
    updating_rename_ = dirty_.renamed;
    dirty_since_ = 0;
    dirty_ = {};
    updating_ = true;
    updating_receipt_ = syncing_receipt_;
    start_scan(none,true,std::move(changes));
    // Fast reconciliations should not flash a pair of transient status labels.
    SetTimer(hwnd_,sync_timer,300,nullptr);
}

void Window::describe_change(const Usage& before, const Usage& after) {
    // One file save can produce several notifications. A subsequent read with
    // the same totals must not erase the last measured change.
    const bool unchanged = before.paths == after.paths && before.folders == after.folders &&
        before.unique.allocated == after.unique.allocated && before.unique.logical == after.unique.logical;
    if (!last_sync_.empty() && unchanged && !updating_rename_) return;
    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t stamp[16]{};
    swprintf_s(stamp,L"%02u:%02u:%02u",static_cast<unsigned>(now.wHour),
               static_cast<unsigned>(now.wMinute),static_cast<unsigned>(now.wSecond));
    last_sync_ = stamp;
    if (unchanged && updating_rename_) last_sync_ += L"  ·  已同步移动或重命名";
    const auto counts = [&](const wchar_t* name, std::uint64_t a, std::uint64_t b) {
        if (a == b) return;
        last_sync_ += L"  ·  ";
        last_sync_ += name;
        last_sync_ += b > a ? L" +" + count_text(b-a) : L" −" + count_text(a-b);
    };
    counts(L"文件",before.paths,after.paths);
    counts(L"目录",before.folders,after.folders);
    if (before.unique.allocated != after.unique.allocated)
        last_sync_ += L"  ·  分配 " + size_change(before.unique.allocated,after.unique.allocated);
    else if (before.unique.logical != after.unique.logical)
        last_sync_ += L"  ·  逻辑 " + size_change(before.unique.logical,after.unique.logical);
}

void Window::sync_complete() {
    KillTimer(hwnd_,sync_timer);
    show_sync_ = false;
    updating_ = false;
    if (updating_receipt_ && syncing_receipt_ && receipt_ && receipt_->root == root_) {
        if (frame_.error.empty() && view()) occupied_after_ = view()->total.unique.allocated;
        refreshed_ms_ = std::chrono::duration<double,std::milli>(
            std::chrono::steady_clock::now()-completed_at_).count();
        syncing_receipt_ = false;
    }
    updating_receipt_ = false;
    if (dirty_since_) sync_changes(syncing_receipt_);
}

void Window::update_caption() {
    std::wstring title = L"SpaceSprint";
    // Counts are rendered in the toolbar during enumeration. Updating the
    // native caption for every partial snapshot also repaints the window frame.
    if (frame_.scanning && action_ == Action::idle) {
        title += L"  ·  " + root_ + L"  ·  扫描中";
    } else if (view()) {
        title += L"  ·  " + view()->location + L"  ·  ";
        if (action_ == Action::preview) {
            title += task_->plan.mode == cleanup::Mode::permanent ? L"确认永久删除  " : L"确认移入回收站  ";
            title += count_text(task_->plan.eligible) + L" 项";
        } else if (action_ == Action::running) {
            title += task_->plan.mode == cleanup::Mode::permanent ? L"正在永久删除" : L"正在移入回收站";
        } else if (action_ == Action::receipt && receipt_) {
            title += L"清理结果  成功 " + count_text(receipt_->succeeded) + L" 项  失败 " + count_text(receipt_->failed) + L" 项";
        } else {
            title += frame_.scanning ? L"扫描中  " : !frame_.error.empty() ? L"刷新失败  " :
                frame_.cancelled ? L"已停止  " : frame_.incomplete ? L"部分结果  " : L"扫描完成  ";
            title += count_text(view()->scope.paths) + L" 个文件";
        }
    } else if (frame_.scanning) title += L"  ·  正在扫描  " + root_;
    else if (!frame_.error.empty()) title += L"  ·  无法扫描";
    if (caption_ == title) return;
    caption_ = std::move(title);
    SetWindowTextW(hwnd_,caption_.c_str());
}

} // namespace spacesprint::ui
