#include "scan_session.hpp"
#include "../listing.hpp"
#include "../worker_priority.hpp"

#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

namespace spacesprint::ui {
namespace {
std::wstring system_message(const std::system_error& e) {
    wchar_t text[768]{};
    const auto code = static_cast<DWORD>(e.code().value());
    FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code,
                   MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), text, 768, nullptr);
    std::wstring message(text);
    while (!message.empty() && (message.back() == L'\n' || message.back() == L'\r')) message.pop_back();
    if (message.empty()) message = L"无法读取此目录";
    return message + L"  (Win32 " + std::to_wstring(code) + L")";
}
}

ScanSession::ScanSession(HWND window) : window_(window), worker_(&ScanSession::run, this) {}

ScanSession::~ScanSession() {
    {
        std::lock_guard guard(mutex_);
        closing_ = true;
    }
    changed_.notify_one();
    worker_.join();
}

void ScanSession::start(std::wstring root, Query query, Index subtree,
                        bool automatic, std::vector<std::wstring> changes,
                        Selection marked) {
    {
        std::lock_guard guard(mutex_);
        requested_ = {++generation_, requested_.revision + 1, std::move(root), subtree,
                      std::move(query), automatic, std::move(changes), std::move(marked)};
        checking_selection_ = true;
        latest_ = requested_.revision;
        pending_.reset();
    }
    changed_.notify_one();
}

void ScanSession::change(const Query& query) {
    {
        std::lock_guard guard(mutex_);
        if (requested_.query == query) return;
        requested_.query = query;
        ++requested_.revision;
        latest_ = requested_.revision;
        pending_.reset();
    }
    changed_.notify_one();
}

void ScanSession::change_selection(const Selection& marked) {
    // If Ctrl+A or a toggle races an in-flight refresh, supersede just the
    // projection / reconciliation. The directory enumeration keeps running.
    {
        std::lock_guard guard(mutex_);
        if (!checking_selection_) return;
        requested_.marked = marked;
        latest_ = ++requested_.revision;
        pending_.reset();
    }
    changed_.notify_one();
}

void ScanSession::cancel() { cancelled_ = generation_.load(); }

std::optional<Frame> ScanSession::take() {
    std::lock_guard guard(mutex_);
    if (pending_ && !pending_->scanning) {
        requested_.marked.clear();
        checking_selection_ = false;
    }
    return std::exchange(pending_, std::nullopt);
}

ScanSession::Request ScanSession::current() {
    std::lock_guard guard(mutex_);
    return requested_;
}

void ScanSession::post(const Request& request, Frame frame) {
    std::lock_guard guard(mutex_);
    if (closing_ || requested_.generation != request.generation || requested_.revision != request.revision) return;
    const bool notify = !pending_;
    pending_ = std::move(frame);
    if (notify) PostMessageW(window_, view_ready, 0, 0);
}

void ScanSession::run() {
    std::shared_ptr<detail::LiveSnapshot> final_data;
    std::weak_ptr<const View> last_view;
    std::unique_ptr<Projector> projector;
    std::uint64_t handled = 0, revision = 0;
    bool cancelled = false;
    std::wstring failure;
    for (;;) {
        Request job;
        {
            std::unique_lock lock(mutex_);
            changed_.wait(lock, [&] { return closing_ || requested_.revision != revision; });
            if (closing_) return;
            job = requested_;
            requested_.changes.clear();
        }
        const bool opening = job.generation != handled;
        handled = job.generation;
        if (opening) {
            const bool local = job.subtree != none && job.subtree != 0 && final_data;
            const bool update = job.automatic && final_data && !final_data->current().cancelled &&
                                !job.changes.empty() && final_data->current().root == job.root;
            cancelled = false;
            failure.clear();
            if (!local && !job.automatic) {
                final_data = {};
                last_view.reset();
                projector.reset();
            }
            try {
                if (!projector) projector = std::make_unique<Projector>();
                Options options;
                // The projector ranks the displayed subtree using the current
                // filter and size metric. No UI consumer uses the CLI top list.
                options.top = 0;
                options.background = job.automatic;
                // A full reconciliation after notification loss may touch a
                // whole drive. Limit its I/O concurrency while the UI is live.
                if (job.automatic && !update) options.workers = 2;
                options.cancelled = [this, id = job.generation] {
                    return closing_ || generation_ != id || cancelled_ == id;
                };
                std::shared_ptr<const View> previous = local ? last_view.lock() : nullptr;
                if (!job.automatic) options.progress = [&](const Snapshot& partial) {
                    const auto request = current();
                    if (request.generation != job.generation || options.cancelled()) return;
                    // A subtree scan has a different index space. Keep the old complete
                    // graph navigable until the engine has reconciled both trees.
                    if (!local || !previous || previous->query != request.query) {
                        previous = std::make_shared<View>(projector->project(
                            local ? final_data->current() : partial, request.query, local));
                    }
                    Frame frame;
                    frame.view = previous;
                    frame.scanning = true;
                    frame.local = local;
                    frame.processed = partial.entries.size();
                    post(request, std::move(frame));
                };
                const detail::BackgroundRead priority(job.automatic);
                if (update) {
                    const auto previous_view = last_view.lock();
                    auto next = std::make_unique<Projector>(previous_view.get());
                    const auto state = final_data->refresh(job.changes, options, projector->index().get());
                    cancelled = state == detail::RefreshStatus::cancelled;
                    if (state == detail::RefreshStatus::changed) {
                        projector = std::move(next);
                        last_view.reset();
                    }
                } else {
                    auto data = local ? rescan(final_data->current(), job.subtree, options) : scan(job.root, options);
                    if (closing_ || generation_ != job.generation) continue;
                    cancelled = data.cancelled || cancelled_ == job.generation;
                    if ((!local && !job.automatic) || !cancelled) {
                        auto next = std::make_shared<detail::LiveSnapshot>(std::move(data));
                        if (local || job.automatic) {
                            const auto prior = previous ? previous : last_view.lock();
                            projector = std::make_unique<Projector>(prior.get());
                        }
                        last_view.reset();
                        final_data = std::move(next);
                    }
                }
            } catch (const std::system_error& e) {
                failure = system_message(e);
            } catch (const std::bad_alloc&) {
                failure = L"可用内存不足，请选择较小的目录。";
            } catch (...) {
                failure = L"读取目录时遇到错误，请检查路径和访问权限。";
            }
        }
        const auto request = current();
        if (closing_ || request.generation != job.generation) continue;
        revision = request.revision;
        Frame frame;
        frame.cancelled = cancelled;
        frame.local = job.subtree != none;
        frame.automatic = job.automatic;
        frame.error = failure;
        if (projector && final_data && !final_data->current().directories.empty()) {
            try {
                const auto& data = final_data->current();
                const auto obsolete = [this, revision] { return closing_ || latest_ != revision; };
                frame.view = last_view.lock();
                if (!frame.view || frame.view->query != request.query) {
                    auto visible = projector->project(data, request.query, true, obsolete);
                    if (obsolete()) continue;
                    frame.view = std::make_shared<View>(std::move(visible));
                    last_view = frame.view;
                }
                if (obsolete()) continue;
                if (!request.marked.empty() && !cancelled && failure.empty())
                    frame.reconciled = projector->reconcile(data,request.marked,*frame.view,obsolete);
                if (obsolete()) continue;
                if (!data.cancelled) frame.snapshot = final_data;
                frame.index = projector->index();
                frame.incomplete = !data.complete();
                frame.processed = data.entries.size();
            } catch (...) {
                frame.error = L"无法整理当前目录的结果，请缩小扫描范围。";
            }
        }
        post(request, std::move(frame));
    }
}

} // namespace spacesprint::ui
