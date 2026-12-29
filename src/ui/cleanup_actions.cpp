#include "window.hpp"
#include "../listing.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace spacesprint::ui {
namespace {
cleanup::Target target_of(const Row& row) {
    return {row.path, row.id, row.volume_serial, row.kind == Kind::folder};
}
}

void Window::prepare_cleanup(cleanup::Mode mode, bool retry, const Row* only) {
    if (busy() || !view()) return;
    if (!frame_.snapshot) {
        toast(L"完整扫描尚未结束。扫描完成后可以预览清理范围。");
        return;
    }
    Selection selected;
    std::optional<cleanup::Target> single;
    std::shared_ptr<const cleanup::Report> failed;
    if (retry && receipt_) failed = receipt_;
    else if (only) single = target_of(*only);
    else if (!marks_.empty()) selected = marks_;
    else if (focus_ && (focus_->kind == Kind::file || focus_->kind == Kind::folder)) single = target_of(*focus_);
    const auto count = failed ? failed->failed + failed->cancelled : single ? 1 : selected.size();
    if (!count) { toast(L"请勾选色块或列表中的项目，也可以在图上拖动框选。"); return; }
    if (GetFocus() != hwnd_) SetFocus(hwnd_);
    stable_until_ = 0;
    task_ = std::make_shared<CleanupTask>();
    auto* job = task_.get();
    job->root = root_;
    job->selection_count = count;
    job->worker = std::jthread([window=hwnd_,job,mode,base=frame_.snapshot,index=frame_.index,
                                single=std::move(single),selected=std::move(selected),failed=std::move(failed)] {
        try {
            const auto stream = [&](const cleanup::EmitTarget& emit) {
                const auto send = [&](const cleanup::Target& t) {
                    return emit({t.path,t.id,t.volume,t.directory});
                };
                if (single) return send(*single);
                if (failed) {
                    // Receipts keep the sorted order of the original preview.
                    for (const auto& r : failed->items) {
                        if (job->progress.cancel || (r.status != S_OK && !send(r.target))) return false;
                    }
                    return true;
                }
                return selected.visit_entries(emit,true,[&]{
                    return job->progress.cancel.load(std::memory_order_relaxed);
                });
            };
            job->plan = cleanup::prepare_ordered(base->pin(),job->selection_count,stream,mode,
                job->progress.cancel,index.get(),&job->progress.processed);
        } catch (...) { job->failure = L"无法生成清理预览。请刷新后重新选择。"; }
        PostMessageW(window,cleanup_ready,0,0);
    });
    const bool was_modal = modal();
    action_ = Action::preparing;
    notice_.clear();
    if (was_modal) { hits_.clear(); hover_ = {}; }
    else {
        std::erase_if(hits_,[&](const Hit& hit){ return hit.bounds.y >= height_-53; });
        if (hover_.bounds.y >= height_-53) hover_ = {};
    }
    SetTimer(hwnd_,cleanup_timer,100,nullptr);
    layout_edit();
    update_caption();
    if (was_modal) redraw();
    else redraw_status();
}

void Window::confirm_cleanup() {
    if (action_ != Action::preview || !task_ || !task_->plan.eligible) return;
    auto* job = task_.get();
    occupied_before_ = frame_.snapshot && view() ? view()->total.unique.allocated :
                                                  job->plan.snapshot->usage().unique.allocated;
    occupied_after_ = unknown;
    refreshed_ms_ = 0;
    job->progress.processed = 0;
    job->worker = std::jthread([window=hwnd_,job] {
        try { job->result = cleanup::execute(window,job->plan,job->progress); }
        catch (...) { job->failure = L"未能取得完整结果，正在重新核对目录内容。"; }
        PostMessageW(window,cleanup_ready,0,0);
    });
    action_ = Action::running;
    receipt_bar_ = false;
    hover_ = {};
    hits_.clear();
    SetTimer(hwnd_,cleanup_timer,100,nullptr);
    update_caption();
    redraw();
}

void Window::cleanup_done() {
    if (!busy() || !task_) return;
    KillTimer(hwnd_,cleanup_timer);
    task_->worker.join();
    const auto previous = std::exchange(action_, Action::idle);
    page_ = 0;
    page_wheel_ = 0;
    problem_.reset();
    hide_tip();
    stable_until_ = 0;
    if (closing_) { task_.reset(); PostMessageW(hwnd_,WM_CLOSE,0,0); return; }

    if (!task_->failure.empty()) {
        toast(task_->failure,Icon::warning);
        if (previous == Action::running && task_->plan.snapshot->root == root_) {
            for (const auto& item : task_->plan.items) queue_change(parent_of(task_->plan.path(item)));
        }
        task_.reset();
        sync_changes(true);
    } else if (previous == Action::preparing) {
        if (task_->progress.cancel || !task_->plan.snapshot || task_->plan.snapshot->root != root_) {
            task_.reset();
            toast(L"已取消预览，未改动文件。");
        } else {
            end_address();
            action_ = Action::preview;
            SetFocus(hwnd_);
        }
    } else {
        receipt_ = std::make_shared<const cleanup::Report>(std::move(task_->result));
        task_.reset();
        const auto& result = *receipt_;
        if (result.root == root_) {
            completed_at_ = std::chrono::steady_clock::now();
            receipt_bar_ = true;
            syncing_receipt_ = true;
            updating_receipt_ = false;
            for (const auto& path : result.affected) queue_change(path);
            for (const auto& item : result.items) {
                queue_change(parent_of(item.target.path));
                if (item.status != S_OK) continue;
                const auto& path = item.target.path;
                if (focus_ && within(focus_->path,path)) focus_.reset();
                marks_.erase(path,item.target.directory);
            }
            selection_changed();
            if (result.failed || result.cancelled) {
                end_address();
                action_ = Action::receipt;
                SetFocus(hwnd_);
            }
            sync_changes(true);
        } else toast(L"先前目录的清理已结束，结果可在清理记录中查看。");
    }
    hits_.clear();
    hover_ = {};
    update_caption();
    layout_edit();
    redraw();
}

void Window::close_panel() {
    hide_tip();
    if (action_ == Action::preview) task_.reset();
    if (action_ == Action::receipt) receipt_bar_ = false;
    action_ = Action::idle;
    page_ = 0;
    page_wheel_ = 0;
    problem_.reset();
    hits_.clear();
    hover_ = {};
    update_caption();
    redraw();
}

void Window::show_receipt() {
    if (!receipt_ || busy()) return;
    hide_tip();
    end_address();
    action_ = Action::receipt;
    page_ = 0;
    page_wheel_ = 0;
    problem_.reset();
    hits_.clear();
    hover_ = {};
    SetFocus(hwnd_);
    update_caption();
    layout_edit();
    redraw();
}

void Window::go_to_page(std::size_t requested) {
    if (!modal()) return;
    const auto count = action_ == Action::preview ? task_->plan.items.size() : receipt_->items.size();
    const auto next=(std::min)(requested,count?(count-1)/per_page_:0);
    if (next==page_ && !problem_) return;
    hide_tip();
    page_=next;
    problem_.reset();
    redraw_status();
}

void Window::seek_page(float x) {
    if (!modal() || press_.part!=Part::page_track || press_.index<=1) return;
    const auto& b=press_.bounds;
    const auto fraction=std::clamp(static_cast<double>(x-b.x)/b.w,0.,1.);
    go_to_page(static_cast<std::size_t>(fraction*(press_.index-1)+.5));
}

void Window::turn_page(int delta) {
    if (delta<0) go_to_page(page_-(std::min)(page_,static_cast<std::size_t>(-delta)));
    else if (delta>0) go_to_page(page_+static_cast<std::size_t>(delta));
}

void Window::next_problem() {
    if (!modal()) return;
    const bool preview=action_==Action::preview;
    if (preview ? task_->plan.eligible==task_->plan.items.size() :
                  !receipt_->failed && !receipt_->cancelled) return;
    const auto count=preview?task_->plan.items.size():receipt_->items.size();
    auto i=problem_?*problem_+1:page_*per_page_;
    for (std::size_t visited=0;visited<count;++visited,++i) {
        if (i>=count) i=0;
        if (preview ? task_->plan.items[i].error!=0 : receipt_->items[i].status!=S_OK) {
            go_to_page(i/per_page_);
            problem_=i;
            redraw_status();
            return;
        }
    }
}

void Window::copy_manifest() {
    if (action_ == Action::preview) {
        start_copy(std::shared_ptr<const cleanup::Plan>(task_,&task_->plan),L"已复制完整清单");
    } else if (action_ == Action::receipt && receipt_) {
        start_copy(receipt_,L"已复制完整清单");
    }
}

bool Window::cleanup_click(Part part) {
    switch (part) {
    case Part::recycle: prepare_cleanup(cleanup::Mode::recycle); break;
    case Part::permanent: prepare_cleanup(cleanup::Mode::permanent); break;
    case Part::confirm_cleanup: confirm_cleanup(); break;
    case Part::dismiss:
        if (modal()) close_panel();
        else { receipt_bar_ = false; redraw_body(); }
        break;
    case Part::stop_cleanup:
        if (busy()) { task_->progress.cancel = true; redraw_body(); }
        break;
    case Part::receipt: show_receipt(); break;
    case Part::previous_page: turn_page(-1); break;
    case Part::next_page: turn_page(1); break;
    case Part::next_problem: next_problem(); break;
    case Part::copy_manifest: copy_manifest(); break;
    case Part::retry:
        if (receipt_ && receipt_->root == root_) prepare_cleanup(receipt_->mode,true);
        break;
    default: return false;
    }
    return true;
}

} // namespace spacesprint::ui
