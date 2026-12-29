#include "clipboard.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace spacesprint::ui {
namespace {
// The first pass only counts UTF-16 units. The second writes into the final
// movable block, without an intermediate concatenated string.
class TextBlock {
    HGLOBAL block_{};
    wchar_t* output_{};
    std::size_t size_ = 0, limit_ = (std::numeric_limits<std::size_t>::max)()/sizeof(wchar_t)-1;
public:
    TextBlock() = default;
    TextBlock(const TextBlock&) = delete;
    TextBlock& operator=(const TextBlock&) = delete;
    ~TextBlock() {
        if (output_) GlobalUnlock(block_);
        if (block_) GlobalFree(block_);
    }

    void append(std::wstring_view part) {
        if (part.size() > limit_-size_) throw std::length_error("Clipboard text too large");
        if (output_ && !part.empty()) std::copy(part.begin(),part.end(),output_+size_);
        size_ += part.size();
    }
    void line(std::wstring_view path) {
        if (size_) append(L"\r\n");
        append(path);
    }
    void allocate() {
        limit_ = std::exchange(size_,0);
        block_ = GlobalAlloc(GMEM_MOVEABLE,(limit_+1)*sizeof(wchar_t));
        if (block_) output_ = static_cast<wchar_t*>(GlobalLock(block_));
        if (!output_) throw std::bad_alloc{};
    }
    HGLOBAL release() {
        if (size_ != limit_ || !size_) return nullptr;
        output_[size_] = L'\0';
        GlobalUnlock(block_);
        output_ = nullptr;
        return std::exchange(block_,nullptr);
    }
};

HGLOBAL build_text(const Clipboard::Source& source, const std::function<bool()>& obsolete) {
    TextBlock text;
    auto write = [&](bool ordered) {
        if (const auto* selection = std::get_if<Selection>(&source)) {
            // The temporary name keys go away before the first path arrives.
            bool allocate = ordered;
            return selection->visit([&](std::wstring_view path, FileId, std::uint64_t, Kind) {
                if (allocate) { text.allocate(); allocate = false; }
                text.line(path);
                return true;
            },ordered,obsolete);
        }
        std::size_t i = 0;
        if (const auto* preview = std::get_if<std::shared_ptr<const cleanup::Plan>>(&source)) {
            const auto& plan = **preview;
            for (const auto& item : plan.items) {
                if (!(i++ & 255) && obsolete()) return false;
                text.line(plan.prefix(item));
                text.append(item.name);
            }
        } else {
            const auto& report = *std::get<std::shared_ptr<const cleanup::Report>>(source);
            HRESULT last = S_OK;
            std::wstring status = L"成功";
            for (const auto& r : report.items) {
                if (!(i++ & 255) && obsolete()) return false;
                text.line(r.target.path);
                text.append(L"\t");
                if (r.status != S_OK && last != r.status) { last = r.status; status = cleanup::reason(last); }
                if (r.status == S_OK) text.append(L"成功");
                else text.append(status);
                if (!r.problem_path.empty()) { text.append(L"\t"); text.append(r.problem_path); }
            }
        }
        return true;
    };
    if (!write(false) || obsolete()) return nullptr;
    if (!std::holds_alternative<Selection>(source)) text.allocate();
    if (!write(true) || obsolete()) return nullptr;
    return text.release();
}
} // namespace

Clipboard::~Clipboard() { stop(); }

void Clipboard::stop() {
    if (!thread_.joinable()) return;
    {
        std::lock_guard lock(mutex_);
        closing_ = true;
        ++serial_;
        job_.reset();
        ready_.reset();
    }
    changed_.notify_one();
    thread_.join();
    pending_ = false;
}

void Clipboard::request(HWND window, Source source, std::wstring notice) {
    const auto sequence = GetClipboardSequenceNumber();
    const auto owner = GetClipboardOwner();
    if (!thread_.joinable()) thread_ = std::thread(&Clipboard::run,this);
    manifest_ = !std::holds_alternative<Selection>(source);
    {
        std::lock_guard lock(mutex_);
        ready_.reset();
        job_ = Job{window,std::move(source),{sequence,owner,std::move(notice),{},++serial_}};
    }
    pending_ = true;
    changed_.notify_one();
}

void Clipboard::run() {
    for (;;) {
        std::unique_lock lock(mutex_);
        changed_.wait(lock,[&]{ return closing_ || job_.has_value(); });
        if (closing_) return;
        auto current = std::move(*job_);
        job_.reset();
        lock.unlock();

        const auto obsolete = [&]{ return current.result.serial != serial_.load(std::memory_order_relaxed); };
        try { current.result.block.reset(build_text(current.source,obsolete)); }
        catch (...) { current.result.block.reset(); }
        if (obsolete()) continue;
        {
            std::lock_guard guard(mutex_);
            if (obsolete()) continue;
            ready_ = std::move(current.result);
        }
        PostMessageW(current.window,clipboard_ready,0,0);
    }
}

std::wstring Clipboard::publish(HWND window, Result result) {
    if (!result.block) return L"无法生成复制内容";
    if (!OpenClipboard(window)) return L"剪贴板暂时不可用";
    const bool stale = result.sequence != GetClipboardSequenceNumber() || result.owner != GetClipboardOwner();
    if (!stale && EmptyClipboard() && SetClipboardData(CF_UNICODETEXT,result.block.get()))
        result.block.release(); // Windows owns the memory from this point on.
    CloseClipboard();
    if (stale) return L"剪贴板已变化，已取消复制";
    if (result.block) return L"剪贴板暂时不可用";
    return std::move(result.notice);
}

std::wstring Clipboard::finish(HWND window) {
    std::optional<Result> result;
    {
        std::lock_guard lock(mutex_);
        result = std::exchange(ready_,std::nullopt);
    }
    if (!result || result->serial != serial_) return {};
    pending_ = false;
    return publish(window,std::move(*result));
}

std::wstring Clipboard::single(HWND window, std::wstring_view path) {
    {
        std::lock_guard lock(mutex_);
        ++serial_;
        job_.reset();
        ready_.reset();
    }
    pending_ = manifest_ = false;
    Result result{GetClipboardSequenceNumber(),GetClipboardOwner(),L"已复制完整路径",{},serial_.load()};
    TextBlock text;
    text.append(path);
    text.allocate();
    text.append(path);
    result.block.reset(text.release());
    return publish(window,std::move(result));
}

} // namespace spacesprint::ui
