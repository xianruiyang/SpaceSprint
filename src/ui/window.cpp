#include "window.hpp"
#include "../internal.hpp"

#include <Windows.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#if defined(_MSC_VER)
#pragma comment(linker, "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")
#endif

namespace spacesprint::ui {
namespace {
constexpr wchar_t class_name[] = L"SpaceSprint.Desktop";
constexpr UINT_PTR filter_timer = 3;
constexpr UINT_PTR refresh_timer = 1;
constexpr UINT_PTR notice_timer = 2;

int px(float dip, float scale) { return static_cast<int>(std::lround(dip * scale)); }

const Row* find_tile(const std::vector<Tile>& tiles, const std::wstring& path) {
    for (const auto& tile : tiles) {
        if ((tile.item.kind == Kind::file || tile.item.kind == Kind::folder) &&
            tile.item.path == path) return &tile.item;
        if (tile.item.kind == Kind::folder) {
            if (auto* child = find_tile(tile.children, path)) return child;
        }
    }
    return nullptr;
}
}

int Window::run(HINSTANCE instance, int show, std::wstring root) {
    instance_ = instance;
    WNDCLASSEXW cls{};
    cls.cbSize = sizeof(cls);
    cls.hInstance = instance;
    cls.lpfnWndProc = dispatch;
    cls.lpszClassName = class_name;
    cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    cls.style = CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW;
    cls.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(101));
    cls.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(101),
        IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR | LR_SHARED));
    if (!RegisterClassExW(&cls)) throw std::runtime_error("Cannot register window");
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const auto available_w = static_cast<int>(work.right - work.left);
    const auto available_h = static_cast<int>(work.bottom - work.top);
    scale_ = static_cast<float>(GetDpiForSystem()) / 96.f;
    const auto w = (std::min)(px(1440.f, scale_), available_w - 48);
    const auto h = (std::min)(px(875.f, scale_), available_h - 52);
    hwnd_ = CreateWindowExW(WS_EX_ACCEPTFILES, class_name, L"SpaceSprint",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        work.left + (available_w - w)/2, work.top + (available_h - h)/2,
        w, h, nullptr, nullptr, instance_, this);
    if (!hwnd_) throw std::runtime_error("Cannot create window");
    if (!root.empty()) open(std::move(root));
    ShowWindow(hwnd_, show);
    UpdateWindow(hwnd_);
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

void Window::init() {
    scale_ = static_cast<float>(GetDpiForWindow(hwnd_)) / 96.f;
    // Windows adds WS_CAPTION when creating an overlapped window, even if
    // omitted from CreateWindowEx. Clear it on the actual HWND before the
    // first frame change. Preserve sizing, snapping and the system menu.
    const auto style = GetWindowLongPtrW(hwnd_, GWL_STYLE);
    SetWindowLongPtrW(hwnd_, GWL_STYLE, style & ~static_cast<LONG_PTR>(WS_CAPTION));
    MARGINS margins{1,1,1,1};
    DwmExtendFrameIntoClientArea(hwnd_, &margins);
    SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
        SWP_FRAMECHANGED | SWP_NOSIZE | SWP_NOMOVE | SWP_NOACTIVATE | SWP_NOZORDER);
    edit_ = CreateWindowExW(0, L"EDIT", nullptr, WS_CHILD | ES_AUTOHSCROLL | WS_TABSTOP,
                            0,0,1,1, hwnd_, nullptr, instance_, nullptr);
    if (!edit_) throw std::runtime_error("Cannot create filter");
    SetWindowSubclass(edit_, edit_proc, 1, reinterpret_cast<DWORD_PTR>(this));
    address_ = CreateWindowExW(0,L"EDIT",nullptr,WS_CHILD|ES_AUTOHSCROLL|WS_TABSTOP,
                              0,0,1,1,hwnd_,nullptr,instance_,nullptr);
    if (!address_) throw std::runtime_error("Cannot create address input");
    SetWindowSubclass(address_,edit_proc,2,reinterpret_cast<DWORD_PTR>(this));
    SendMessageW(address_,EM_SETLIMITTEXT,32767,0);
    SendMessageW(address_,EM_SETCUEBANNER,TRUE,reinterpret_cast<LPARAM>(L"输入或粘贴目录路径，按 Enter 扫描"));
    SendMessageW(edit_, EM_SETLIMITTEXT, 512, 0);
    SendMessageW(edit_, EM_SETCUEBANNER, TRUE,
                 reinterpret_cast<LPARAM>(L"筛选名称、*.zip 或 >100 MiB"));
    tooltip_=CreateWindowExW(WS_EX_TOPMOST|WS_EX_NOACTIVATE|WS_EX_TRANSPARENT,
        TOOLTIPS_CLASSW,nullptr,WS_POPUP|TTS_ALWAYSTIP|TTS_NOPREFIX,
        CW_USEDEFAULT,CW_USEDEFAULT,CW_USEDEFAULT,CW_USEDEFAULT,hwnd_,nullptr,instance_,nullptr);
    if (tooltip_) {
        TOOLINFOW tool{sizeof(tool)};
        tool.hwnd=hwnd_;
        tool.uId=1;
        tool.uFlags=TTF_TRACK|TTF_ABSOLUTE|TTF_TRANSPARENT;
        tool.lpszText=const_cast<LPWSTR>(L" ");
        SendMessageW(tooltip_,TTM_ADDTOOLW,0,reinterpret_cast<LPARAM>(&tool));
    }
    set_font();
    session_ = std::make_unique<ScanSession>(hwnd_);
    watcher_ = std::make_unique<FolderWatch>(hwnd_);
    picker_ = std::make_unique<FolderPicker>(hwnd_);
}

void Window::set_font() {
    const HFONT old = font_;
    font_ = CreateFontW(-px(14,scale_), 0,0,0, FW_NORMAL, 0,0,0, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, FF_DONTCARE, L"Microsoft YaHei UI");
    SendMessageW(edit_, WM_SETFONT, reinterpret_cast<WPARAM>(font_), TRUE);
    SendMessageW(address_, WM_SETFONT, reinterpret_cast<WPARAM>(font_), TRUE);
    if (tooltip_) {
        SendMessageW(tooltip_,WM_SETFONT,reinterpret_cast<WPARAM>(font_),FALSE);
        SendMessageW(tooltip_,TTM_SETMAXTIPWIDTH,0,px(610,scale_));
    }
    if (old) DeleteObject(old);
}

void Window::layout_edit() {
    if (!edit_) return;
    const auto place=[&](HWND child,const Box& b,bool show) {
        const bool visible=(GetWindowLongPtrW(child,GWL_STYLE)&WS_VISIBLE)!=0;
        if (!show || modal() || b.w<20) {
            if (visible) ShowWindow(child,SW_HIDE);
            return;
        }
        const int x=px(b.x,scale_), y=px(b.y,scale_), w=px(b.w,scale_), h=px(b.h,scale_);
        RECT rect{};
        GetWindowRect(child, &rect);
        MapWindowPoints(nullptr, hwnd_, reinterpret_cast<POINT*>(&rect), 2);
        if (!visible || rect.left!=x || rect.top!=y || rect.right!=x+w || rect.bottom!=y+h)
            SetWindowPos(child,nullptr,x,y,w,h,SWP_NOZORDER|SWP_NOACTIVATE|SWP_SHOWWINDOW);
    };
    place(address_,{address_box_.x+39,address_box_.cy()-10,address_box_.w-51,22},entering_path_);
    place(edit_,{search_box_.x+34,search_box_.cy()-10,search_box_.w-67,22},view()!=nullptr);
}

void Window::redraw() { InvalidateRect(hwnd_, nullptr, FALSE); }

void Window::redraw_body() {
    RECT rect{};
    GetClientRect(hwnd_, &rect);
    rect.top = px(frame_.scanning ? 60.f : 64.f, scale_);
    InvalidateRect(hwnd_, &rect, FALSE);
}

RECT Window::list_rect() const {
    const auto b=list_panel_box_;
    return {px(b.x,scale_)-1,px(b.y,scale_)-1,px(b.right(),scale_)+1,px(b.bottom(),scale_)+1};
}

RECT Window::map_rect() const {
    const auto b=map_box_;
    const auto pad=viewport_.level?px(11,scale_):1;
    return {px(b.x,scale_)-1,px(b.y,scale_)-1,px(b.right(),scale_)+pad,px(b.bottom(),scale_)+pad};
}

void Window::redraw_list() {
    if (!view() || modal() || view()->query.others_limit || list_panel_box_.w<=0) {
        redraw_body();
        return;
    }
    const auto rect=list_rect();
    InvalidateRect(hwnd_,&rect,FALSE);
}

RECT Window::progress_rect() const {
    RECT rect{};
    GetClientRect(hwnd_,&rect);
    rect.top=px(60,scale_);
    rect.bottom=px(118,scale_);
    return rect;
}

void Window::hide_tip() {
    KillTimer(hwnd_,tip_timer);
    if (!tooltip_ || tip_text_.empty()) return;
    TOOLINFOW tool{sizeof(tool)};
    tool.hwnd=hwnd_;
    tool.uId=1;
    SendMessageW(tooltip_,TTM_TRACKACTIVATE,FALSE,reinterpret_cast<LPARAM>(&tool));
    tip_text_.clear();
}

void Window::show_tip() {
    KillTimer(hwnd_,tip_timer);
    if (!tooltip_ || down_ || menu_ || GetForegroundWindow()!=hwnd_) return;
    POINT pt{};
    GetCursorPos(&pt);
    auto client=pt;
    ScreenToClient(hwnd_,&client);
    if (!hover_.bounds.contains(client.x/scale_,client.y/scale_)) return;
    const auto& row=hover_.row;
    if (hover_.part==Part::manifest_row) tip_text_=hover_.hint;
    else if (hover_.part==Part::address && !entering_path_) tip_text_=root_;
    else if (!row.path.empty()) {
        tip_text_=row.path+L"\n分配大小  "+size_text(row.size.allocated)+L"     逻辑大小  "+size_text(row.size.logical);
        if (row.kind==Kind::folder)
            tip_text_+=L"\n"+count_text(row.files)+L" 个文件    "+count_text(row.folders)+L" 个目录";
        if (row.alias) tip_text_+=L"\n共享硬链接，容量已在其他位置计入";
    }
    if (tip_text_.empty()) return;
    TOOLINFOW tool{sizeof(tool)};
    tool.hwnd=hwnd_;
    tool.uId=1;
    tool.lpszText=tip_text_.data();
    SendMessageW(tooltip_,TTM_UPDATETIPTEXTW,0,reinterpret_cast<LPARAM>(&tool));
    const auto size=SendMessageW(tooltip_,TTM_GETBUBBLESIZE,0,reinterpret_cast<LPARAM>(&tool));
    MONITORINFO monitor{sizeof(monitor)};
    GetMonitorInfoW(MonitorFromPoint(pt,MONITOR_DEFAULTTONEAREST),&monitor);
    const auto& area=monitor.rcWork;
    const auto x=(std::max)(area.left,(std::min)(pt.x+px(13,scale_),area.right-LOWORD(size)-6));
    auto y=pt.y+px(22,scale_);
    if (y+HIWORD(size)>area.bottom) y=(std::max)(area.top,pt.y-HIWORD(size)-px(10,scale_));
    SendMessageW(tooltip_,TTM_TRACKPOSITION,0,MAKELPARAM(x,y));
    SendMessageW(tooltip_,TTM_TRACKACTIVATE,TRUE,reinterpret_cast<LPARAM>(&tool));
}

RECT Window::status_rect() const {
    if (modal()) {
        // Keep rounded corners and their translucent shadow outside of the
        // opaque panel repaint. Page controls all lie inside this inset.
        const auto b = panel_bounds().inset(16);
        return {px(b.x,scale_),px(b.y,scale_),px(b.right(),scale_),px(b.bottom(),scale_)};
    }
    RECT rect{};
    GetClientRect(hwnd_,&rect);
    rect.top = rect.bottom-static_cast<LONG>(53.f*scale_);
    return rect;
}

void Window::redraw_status() {
    const auto rect = status_rect();
    InvalidateRect(hwnd_,&rect,FALSE);
}

void Window::set_search(std::wstring value) {
    if (filter_ == value && query_.filter == value) return;
    KillTimer(hwnd_, filter_timer);
    filter_ = std::move(value);
    query_.filter = filter_;
    editing_ = true;
    SetWindowTextW(edit_, filter_.c_str());
    editing_ = false;
}

void Window::search_changed() {
    if (editing_) return;
    wchar_t text[513]{};
    GetWindowTextW(edit_, text, 513);
    filter_ = text;
    pending_result_=ResultAction::none;
    SetTimer(hwnd_, filter_timer, 120, nullptr);
    redraw_list();
}

void Window::apply_search(bool focus_result) {
    KillTimer(hwnd_,filter_timer);
    if (filter_.empty() && !query_.filter.empty()) {
        clear_search();
        return;
    }
    if (query_.filter!=filter_) {
        if (query_.filter.empty()) filter_origin_=scroll_/item_height_;
        query_.filter=filter_;
        focus_.reset();
        request();
    }
    if (focus_result) select_results(ResultAction::first);
}

void Window::clear_search() {
    const auto first=filter_origin_;
    filter_origin_.reset();
    const bool changed=!query_.filter.empty();
    set_search({});
    if (changed) {
        focus_.reset();
        request();
        restore_scroll_=first.value_or(0.f);
    } else redraw_list();
}

void Window::toast(std::wstring text, Icon icon, bool status_only) {
    notice_icon_=icon;
    notice_ = std::move(text);
    notice_until_ = GetTickCount64() + 2600;
    SetTimer(hwnd_, notice_timer, 2600, nullptr);
    if (status_only) redraw_status();
    else redraw();
}

void Window::open(std::wstring path, bool reload) {
    if (modal()) return;
    cancel_map_drag();
    try { path = detail::absolute_path(path); }
    catch (...) { toast(L"无法识别目录路径",Icon::warning); return; }
    end_address();
    hide_tip();
    session_->cancel();
    auto previous=reload?frame_.view:nullptr;
    range_anchor_.reset();
    undo_marks_.reset();
    restore_map_=false;
    pending_result_=ResultAction::none;
    if (!reload) {
        reset_map_view();
        map_mode_=MapMode::replace;
        position_ = 0;
        history_.clear();
        query_.location.clear();
        query_.others_limit = 0;
        marks_.clear();
        filter_origin_.reset();
        set_search({});
        query_.ranking = true;
        receipt_bar_ = false;
        syncing_receipt_ = false;
    }
    root_ = std::move(path);
    if (reload && previous) restore_scroll_=scroll_/item_height_;
    else restore_scroll_.reset();
    focus_.reset();
    hover_ = {};
    hits_.clear();
    reveal_.clear();
    if (!previous) scroll_ = 0;
    stable_until_ = 0;
    started_ = GetTickCount64();
    frame_ = {};
    frame_.view=std::move(previous);
    frame_.scanning = true;
    update_caption();
    arm_watch();
    SetTimer(hwnd_, refresh_timer, 50, nullptr);
    layout_edit();
    redraw();
}

void Window::refresh() {
    if (frame_.scanning) {
        if (starting_watch_) {
            starting_watch_ = false;
            watcher_->watch({});
            frame_ = {};
            root_.clear();
            update_caption();
            redraw();
            return;
        }
        session_->cancel();
        toast(L"正在停止扫描，已读取的结果将保留");
    } else if (!root_.empty()) {
        open(root_, true);
    } else choose();
}

void Window::rescan_here() {
    if (frame_.scanning || !view()) return;
    if (updating_) { queue_change(view()->location); return; }
    if (!view()->directory || frame_.cancelled) { open(root_, true); return; }
    query_.location = view()->location;
    frame_.scanning = true;
    frame_.local = true;
    frame_.processed = 0;
    frame_.error.clear();
    started_ = GetTickCount64();
    start_scan(view()->directory);
    SetTimer(hwnd_, refresh_timer, 50, nullptr);
    redraw();
}

void Window::accept() {
    if (starting_watch_) return;
    if (down_ || menu_ || GetTickCount64() < stable_until_) {
        awaiting_ = true;
        SetTimer(hwnd_, refresh_timer, 50, nullptr);
        return;
    }
    awaiting_ = false;
    auto next = session_->take();
    if (!next) return;
    auto old = frame_.view;
    const bool replaced = next->index && frame_.index != next->index;
    const bool sync_finished = updating_ && next->automatic && !next->scanning;
    // A duplicate filesystem notification can return the exact displayed
    // view. Finish the work without invalidating the map or moving focus.
    if (sync_finished && old && old == next->view && !replaced && !show_sync_ &&
        !updating_receipt_ && !syncing_receipt_ && !frame_.scanning && !frame_.cancelled &&
        !next->cancelled && frame_.error.empty() && next->error.empty() && !next->reconciled &&
        reveal_.empty() && !restore_scroll_) {
        sync_complete();
        return;
    }
    const bool body_only = old && next->view && old->root == next->view->root &&
                           frame_.scanning == next->scanning && frame_.cancelled == next->cancelled;
    frame_ = std::move(*next);
    if (replaced || frame_.reconciled || (old && !frame_.view)) undo_marks_.reset();
    if (!frame_.scanning) KillTimer(hwnd_, refresh_timer);
    if (const auto* v = view()) {
        root_ = v->root;
        if (!frame_.scanning && !frame_.cancelled && frame_.error.empty() &&
            (recent_.empty() || recent_.front()!=root_)) {
            std::erase(recent_,root_);
            recent_.insert(recent_.begin(),root_);
            if (recent_.size()>6) recent_.pop_back();
        }
        if (history_.empty()) history_.push_back({v->query});
        if (!frame_.scanning || query_.location.empty()) {
            if (query_.others_limit && !v->query.others_limit && query_.location != v->location) {
                query_.others_limit = 0;
                query_.ranking = v->query.ranking;
                toast(L"原目录已不存在，已返回上级目录");
            }
            query_.location = v->location;
            if (position_ < history_.size()) history_[position_].query.location = v->location;
        }
        if (old && (old->location!=v->location || old->query.others_limit!=v->query.others_limit ||
                    (v->query.others_limit && (old->query.sort!=v->query.sort || old->query.filter!=v->query.filter)))) {
            reset_map_view();
        }
        if (restore_map_ && position_<history_.size() && results_current()) {
            viewport_=history_[position_].viewport;
            member_anchor_=history_[position_].member;
            restore_map_=false;
        }
        if (old && old->location != v->location) {
            scroll_ = 0;
            focus_.reset();
            last_sync_.clear();
        } else if (sync_finished && old && frame_.error.empty()) {
            describe_change(old->scope,v->scope);
            // Keep the first visible row in place when an earlier entry
            // grows, arrives or vanishes. At the top, show new leaders.
            if (!restore_scroll_ && old->query.filter==v->query.filter &&
                old->query.sort==v->query.sort && old->query.ranking==v->query.ranking &&
                old->query.others_limit==v->query.others_limit && scroll_>=item_height_) {
                const auto pos=scroll_/item_height_;
                const auto i=static_cast<std::size_t>(v->query.others_limit?std::round(pos):pos);
                if (i<old->row_count()) {
                    const auto anchor=old->row_at(i);
                    const auto j=v->find_row(anchor.path);
                    if (j<v->row_count()) {
                        const auto updated=v->row_at(j);
                        if (updated.id==anchor.id && updated.volume_serial==anchor.volume_serial &&
                            updated.kind==anchor.kind)
                            scroll_=(static_cast<float>(j)+(pos-static_cast<float>(i)))*item_height_;
                    }
                }
            }
        }
        if (restore_scroll_ && results_current() && (!frame_.scanning || *restore_scroll_==0)) {
            scroll_ = *restore_scroll_*item_height_;
            restore_scroll_.reset();
        }
        if (!reveal_.empty() && !v->query.ranking && results_current()) {
            const auto i = v->find_row(reveal_);
            if (i != v->row_count()) {
                focus_ = v->row_at(i);
                if (v->query.others_limit) member_anchor_=i;
                scroll_ = (std::max)(0.f, static_cast<float>(i) * item_height_ - 2*item_height_);
            }
            reveal_.clear();
        }
        if (focus_) {
            const auto match = v->find_row(focus_->path);
            std::optional<Row> row;
            if (match != v->row_count()) row = v->row_at(match);
            const Row* current = row ? &*row :
                v->map_candidates ? find_tile(*v->map_candidates,focus_->path) : nullptr;
            if (current && current->id == focus_->id && current->volume_serial == focus_->volume_serial)
                focus_ = *current;
            else if (current || replaced) focus_.reset();
        }
        if (frame_.reconciled) {
            marks_ = std::move(*frame_.reconciled);
            frame_.reconciled.reset();
        }
        if (!frame_.error.empty()) {
            pending_result_=ResultAction::none;
            toast(frame_.error,Icon::warning);
        } else if (pending_result_!=ResultAction::none) select_results(pending_result_);
    }
    if (sync_finished) sync_complete();
    else if (!frame_.scanning && !frame_.automatic && !frame_.local && syncing_receipt_ && !dirty_since_) {
        updating_receipt_ = true;
        sync_complete();
    }
    update_caption();
    hide_tip();
    hover_ = {};
    hits_.clear();
    if (body_only) redraw_body(); else redraw();
}

void Window::request() {
    cancel_map_drag();
    hide_tip();
    restore_map_=false;
    range_anchor_.reset();
    pending_result_=ResultAction::none;
    // Keep the old rows still while the worker is preparing their replacements.
    restore_scroll_=0.f;
    hover_ = {};
    stable_until_ = 0;
    session_->change(query_);
    redraw_body();
}

void Window::navigate(std::wstring path, std::wstring reveal, std::size_t others_limit, bool shared) {
    if (!view() || path.empty()) return;
    if (path != query_.location || query_.others_limit != others_limit ||
        (!reveal.empty() && (query_.ranking || !query_.filter.empty()))) {
        history_[position_] = {query_,scroll_/item_height_,filter_origin_,viewport_,member_anchor_};
        if (position_+1 < history_.size()) history_.resize(position_+1);
        history_.emplace_back();
        position_ = history_.size()-1;
    }
    query_.location = std::move(path);
    query_.others_limit = others_limit;
    if (others_limit || shared) query_.ranking = shared;
    filter_origin_.reset();
    set_search({});
    focus_.reset();
    reveal_ = std::move(reveal);
    if (!reveal_.empty()) query_.ranking = false;
    if (query_ == view()->query && !reveal_.empty()) {
        const auto i = view()->find_row(reveal_);
        if (i != view()->row_count()) {
            focus_ = view()->row_at(i);
            scroll_ = (std::max)(0.f, static_cast<float>(i) * item_height_ - item_height_);
        }
        reveal_.clear();
        redraw();
        return;
    }
    request();
}

void Window::move_history(int delta) {
    if (!view() || (delta < 0 && !position_) || (delta > 0 && position_+1 >= history_.size())) return;
    history_[position_] = {query_,scroll_/item_height_,filter_origin_,viewport_,member_anchor_};
    if (delta < 0) --position_; else ++position_;
    query_ = history_[position_].query;
    filter_origin_=history_[position_].unfiltered;
    set_search(query_.filter);
    reveal_.clear();
    focus_.reset();
    request();
    restore_scroll_ = history_[position_].first_row;
    restore_map_=true;
}

void Window::up() {
    if (view() && query_.others_limit) { move_history(-1); return; }
    if (view() && position_ && history_[position_-1].query.location == parent_of(view()->location)) {
        move_history(-1);
        return;
    }
    if (view() && view()->trail.size() > 1) navigate(view()->trail[view()->trail.size()-2].path);
}

LRESULT CALLBACK Window::edit_proc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) {
    auto* self = reinterpret_cast<Window*>(data);
    const bool address=hwnd==self->address_;
    if (message==WM_MOUSEWHEEL) return SendMessageW(self->hwnd_,message,wp,lp);
    if (message==WM_KEYDOWN && GetKeyState(VK_CONTROL)<0) {
        if (wp=='L') { self->begin_address(); return 0; }
        if (wp=='O') { self->choose(); return 0; }
        if (wp=='F' && self->view()) {
            self->end_address();
            SetFocus(self->edit_);
            SendMessageW(self->edit_,EM_SETSEL,0,-1);
            return 0;
        }
    }
    if (message == WM_KEYDOWN && wp == VK_ESCAPE) {
        if (address) self->end_address();
        else self->clear_search();
        SetFocus(self->hwnd_);
        return 0;
    }
    if (message == WM_KEYDOWN && (wp == VK_RETURN || wp == VK_TAB || (!address && wp==VK_DOWN))) {
        if (address && wp==VK_RETURN) { self->submit_address(); return 0; }
        if (address) self->end_address();
        else self->apply_search(wp!=VK_TAB);
        SetFocus(self->hwnd_);
        return 0;
    }
    if (message == WM_CHAR && (wp == L'\r' || wp == L'\t' || wp == VK_ESCAPE)) return 0;
    if (message == WM_KEYDOWN && wp == 'A' && GetKeyState(VK_CONTROL)<0) {
        SendMessageW(hwnd, EM_SETSEL, 0, -1);
        return 0;
    }
    if (!address && message==WM_SETFOCUS) self->end_address();
    if (!address && (message==WM_SETFOCUS || message==WM_KILLFOCUS)) self->redraw_list();
    return DefSubclassProc(hwnd, message, wp, lp);
}

LRESULT CALLBACK Window::dispatch(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* app = static_cast<Window*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        app->hwnd_ = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    }
    auto* self = reinterpret_cast<Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self) {
        try { return self->message(msg, wp, lp); }
        catch (...) {
            if (msg == WM_CREATE) return -1;
            if (msg == WM_PAINT && ++self->paint_failures_ > 1) PostMessageW(hwnd, WM_CLOSE, 0, 0);
            return 0;
        }
    }
    return DefWindowProcW(hwnd,msg,wp,lp);
}

LRESULT Window::message(UINT msg, WPARAM wp, LPARAM lp) {
    const float x = static_cast<float>(GET_X_LPARAM(lp)) / scale_;
    const float y = static_cast<float>(GET_Y_LPARAM(lp)) / scale_;
    switch (msg) {
    case WM_CREATE: init(); return 0;
    case WM_ACTIVATE:
        if (LOWORD(wp)==WA_INACTIVE) { hide_tip(); cancel_map_drag(); }
        break;
    case WM_CANCELMODE: cancel_map_drag(); break;
    // The visible frame is client-drawn. Acknowledge activation without
    // letting the theme paint over it. Windows owns the minimized icon.
    case WM_NCPAINT: return 0;
    case WM_NCACTIVATE:
        if (!IsIconic(hwnd_)) return TRUE;
        break;
    case WM_NCCALCSIZE:
        if (wp && IsZoomed(hwnd_)) {
            MONITORINFO monitor{sizeof(MONITORINFO)};
            GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST),&monitor);
            reinterpret_cast<NCCALCSIZE_PARAMS*>(lp)->rgrc[0] = monitor.rcWork;
        }
        return 0;
    case WM_NCHITTEST: {
        POINT pt{GET_X_LPARAM(lp),GET_Y_LPARAM(lp)};
        ScreenToClient(hwnd_,&pt);
        const float dx=pt.x/scale_, dy=pt.y/scale_;
        if (!IsZoomed(hwnd_)) {
            const bool l=dx<6, r=dx>=width_-6, t=dy<5, b=dy>=height_-6;
            if (t) return l ? HTTOPLEFT : r ? HTTOPRIGHT : HTTOP;
            if (b) return l ? HTBOTTOMLEFT : r ? HTBOTTOMRIGHT : HTBOTTOM;
            if (l || r) return l ? HTLEFT : HTRIGHT;
        }
        if (dy < 64 && hit(dx,dy).part == Part::empty) return HTCAPTION;
        return HTCLIENT;
    }
    case WM_GETMINMAXINFO: {
        auto* mm = reinterpret_cast<MINMAXINFO*>(lp);
        mm->ptMinTrackSize = {px(905,scale_),px(570,scale_)};
        return 0;
    }
    case WM_DPICHANGED: {
        cancel_map_drag();
        scale_ = static_cast<float>(HIWORD(wp))/96;
        const auto* r = reinterpret_cast<RECT*>(lp);
        SetWindowPos(hwnd_,nullptr,r->left,r->top,r->right-r->left,r->bottom-r->top,SWP_NOZORDER|SWP_NOACTIVATE);
        set_font();
        redraw();
        return 0;
    }
    case WM_SIZE:
        cancel_map_drag();
        hide_tip();
        hover_={};
        if (wp != SIZE_MINIMIZED) {
            width_ = static_cast<float>(LOWORD(lp))/scale_;
            height_ = static_cast<float>(HIWORD(lp))/scale_;
            redraw();
        }
        return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        auto dc=BeginPaint(hwnd_, &ps);
        try { paint(dc,&ps.rcPaint); paint_failures_ = 0; }
        catch (...) { EndPaint(hwnd_,&ps); throw; }
        EndPaint(hwnd_,&ps);
        return 0;
    }
    case WM_PRINT: case WM_PRINTCLIENT: {
        auto dc = reinterpret_cast<HDC>(wp);
        paint(dc);
        for (const auto child:{edit_,address_}) {
            if (!IsWindowVisible(child)) continue;
            RECT e{}; GetWindowRect(child,&e);
            MapWindowPoints(nullptr,hwnd_,reinterpret_cast<POINT*>(&e),2);
            const auto save=SaveDC(dc);
            SetViewportOrgEx(dc,e.left,e.top,nullptr);
            IntersectClipRect(dc,0,0,e.right-e.left,e.bottom-e.top);
            SendMessageW(child,WM_PRINTCLIENT,wp,PRF_CLIENT|PRF_ERASEBKGND);
            RestoreDC(dc,save);
        }
        return 0;
    }
    case WM_CTLCOLORSTATIC:
        if (reinterpret_cast<HWND>(lp)!=address_) break;
        [[fallthrough]];
    case WM_CTLCOLOREDIT: {
        auto dc=reinterpret_cast<HDC>(wp);
        SetTextColor(dc,RGB(21,47,60));
        SetBkColor(dc,RGB(255,255,255));
        return reinterpret_cast<LRESULT>(GetStockObject(WHITE_BRUSH));
    }
    case WM_COMMAND:
        if (reinterpret_cast<HWND>(lp)==edit_ && HIWORD(wp)==EN_CHANGE) search_changed();
        if (reinterpret_cast<HWND>(lp)==address_ && HIWORD(wp)==EN_CHANGE && !address_error_.empty()) {
            address_error_.clear();
            redraw();
        }
        return 0;
    case WM_TIMER:
        if (wp == live_timer) sync_changes();
        else if (wp == sync_timer) {
            KillTimer(hwnd_,sync_timer);
            if (updating_) { show_sync_=true; redraw_body(); }
        }
        else if (wp == cleanup_timer && busy()) redraw_status();
        else if (wp == close_timer) {
            if (shell_action_!=FolderAction::idle) picker_->dismiss();
            else if (!busy()) PostMessageW(hwnd_,WM_CLOSE,0,0);
        } else if (wp == tip_timer) show_tip();
        else if (wp == filter_timer) {
            apply_search();
        } else if (wp == notice_timer) {
            if (GetTickCount64() >= notice_until_) {
                notice_.clear();
                KillTimer(hwnd_,notice_timer);
                redraw_status();
            }
        } else if (wp == refresh_timer) {
            if (starting_watch_ && GetTickCount64() - started_ > 500) {
                starting_watch_ = false;
                start_scan();
            }
            if (awaiting_) accept();
            if (frame_.scanning) {
                const auto rect=progress_rect();
                InvalidateRect(hwnd_,&rect,FALSE);
            }
            else if (!awaiting_) KillTimer(hwnd_,refresh_timer);
        }
        return 0;
    case view_ready: accept(); return 0;
    case folders_changed: watch_event(); return 0;
    case folder_picked: picker_done(); return 0;
    case cleanup_ready: cancel_map_drag(); cleanup_done(); return 0;
    case clipboard_ready:
        if (auto notice = clipboard_.finish(hwnd_); !notice.empty()) toast(std::move(notice),Icon::copy,true);
        return 0;
    case WM_MOUSEMOVE:
        if (pan_) {
            move_pan(x,y);
        } else if (map_drag_) {
            move_map_drag(x,y,wp);
        } else if (down_ && press_.part==Part::member_track) {
            seek_members(x);
        } else if (down_ && press_.part==Part::page_track) {
            seek_page(x);
        } else if (resizing_list_) {
            const auto next=std::round(drag_scroll_+divider_grab_-x);
            preferred_list_width_=std::clamp(next,348.f,(std::max)(348.f,width_-510.f));
            redraw_body();
        } else if (dragging_) {
            const auto span = track_.h - thumb_.h;
            if (span > 0) scroll(drag_scroll_+(y-drag_y_)*max_scroll_/span);
        } else {
            if (!tracking_) {
                TRACKMOUSEEVENT track{sizeof(track),TME_LEAVE,hwnd_,0};
                tracking_=TrackMouseEvent(&track)!=0;
            }
            hover(x,y);
        }
        return 0;
    case WM_MOUSELEAVE:
        hide_tip(); tracking_=false; hover_={}; redraw(); return 0;
    case WM_SETCURSOR:
        if (LOWORD(lp)==HTCLIENT) {
            const auto hand=hover_.part!=Part::empty && hover_.part!=Part::scroll && hover_.part!=Part::manifest_row;
            const bool map=hover_.part==Part::map_area || hover_.part==Part::tile ||
                           hover_.part==Part::tile_mark || hover_.part==Part::group_entry;
            const auto grip=pan_?pan_->grip:hover_.part;
            SetCursor(LoadCursorW(nullptr,grip==Part::map_horizontal?IDC_SIZEWE:
                grip==Part::map_vertical?IDC_SIZENS:pan_ || (hand_mode_ && map)?IDC_SIZEALL:
                resizing_list_ || hover_.part==Part::divider?IDC_SIZEWE:
                (map_drag_ && map_drag_->active) || hover_.part==Part::map_area?IDC_CROSS:hand?IDC_HAND:IDC_ARROW));
            return TRUE;
        }
        break;
    case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK:
        start_pan(x,y,true);
        return 0;
    case WM_MBUTTONUP:
        if (pan_ && pan_->middle) {
            move_pan(x,y);
            end_pan(false);
            if (awaiting_) accept();
        }
        return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {
        if (pan_) return 0;
        hide_tip();
        SetFocus(hwnd_);
        if (hand_mode_ && !modal() && map_box_.contains(x,y)) {
            start_pan(x,y,false);
            return 0;
        }
        // Aggregate tiles navigate on the first click. The new map may already be under the cursor.
        const bool normal=map_mode_==MapMode::replace && !(wp&(MK_CONTROL|MK_SHIFT));
        if (msg==WM_LBUTTONDBLCLK && ((normal && press_.part==Part::group_entry) ||
            (press_.part==Part::tile && press_.row.path.empty()))) return 0;
        press_=hit(x,y);
        if (press_.part==Part::map_horizontal || press_.part==Part::map_vertical) {
            start_pan(x,y,false,press_.part);
            return 0;
        }
        if (entering_path_ && press_.part!=Part::address && press_.part!=Part::submit_address &&
            press_.part!=Part::cancel_address) end_address();
        if (press_.part==Part::empty) {
            if (!modal()) { focus_.reset(); range_anchor_.reset(); }
            redraw_body();
            return 0;
        }
        if (press_.part==Part::divider && msg==WM_LBUTTONDBLCLK) {
            preferred_list_width_=0;
            hover_={};
            redraw_body();
            return 0;
        }
        if (msg == WM_LBUTTONDBLCLK && (press_.part == Part::list_item ||
            (press_.part == Part::tile && normal))) {
            click(press_,true,false);
            return 0;
        }
        down_=true;
        SetCapture(hwnd_);
        if (press_.part==Part::tile || press_.part==Part::tile_mark ||
            press_.part==Part::group_entry || press_.part==Part::map_area) {
            map_drag_=MapDrag{x,y,drag_mode(wp)};
        } else if (press_.part==Part::member_track) {
            seek_members(x);
        } else if (press_.part==Part::page_track) {
            seek_page(x);
        } else if (press_.part==Part::divider) {
            resizing_list_=true;
            divider_grab_=x;
            drag_scroll_=list_panel_box_.w;
        } else if (press_.part==Part::scroll) {
            if (thumb_.contains(x,y)) {
                dragging_=true; drag_y_=y; drag_scroll_=scroll_;
            } else scroll(scroll_+(y<thumb_.y?-1.f:1.f)*list_box_.h*.88f);
        }
        return 0;
    }
    case WM_LBUTTONUP:
        if (pan_) {
            if (!pan_->middle) {
                move_pan(x,y);
                end_pan(false);
                if (awaiting_) accept();
            }
            return 0;
        }
        if (down_) {
            const auto clicked = press_;
            if (map_drag_) move_map_drag(x,y,wp);
            if (press_.part==Part::member_track) seek_members(x);
            const bool boxed=map_drag_ && map_drag_->active;
            const bool invoke=!boxed && !dragging_ && !resizing_list_ && clicked.same(hit(x,y));
            if (boxed) finish_map_drag();
            map_drag_.reset();
            down_=dragging_=resizing_list_=false;
            ReleaseCapture();
            if (boxed) hover(x,y);
            if (invoke) click(clicked,false,(wp & MK_CONTROL)!=0,(wp & MK_SHIFT)!=0);
            if (awaiting_) accept();
        }
        return 0;
    case WM_CAPTURECHANGED:
        cancel_map_drag();
        if (dragging_ || resizing_list_) redraw_body();
        down_=dragging_=resizing_list_=false; return 0;
    case WM_MOUSEWHEEL:
        hide_tip();
        if (map_drag_ || pan_) return 0;
        if (modal()) {
            page_wheel_+=GET_WHEEL_DELTA_WPARAM(wp);
            const auto steps=page_wheel_/WHEEL_DELTA;
            page_wheel_%=WHEEL_DELTA;
            if (steps) turn_page(-steps);
        }
        else if (view()) {
            POINT pt{GET_X_LPARAM(lp),GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd_,&pt);
            map_wheel(pt.x/scale_,pt.y/scale_,GET_WHEEL_DELTA_WPARAM(wp),GET_KEYSTATE_WPARAM(wp));
        }
        return 0;
    case WM_XBUTTONUP: if (!modal()) move_history(GET_XBUTTON_WPARAM(wp)==XBUTTON1 ? -1:1); return TRUE;
    case WM_CONTEXTMENU: {
        if (map_drag_ || pan_) { cancel_map_drag(); return 0; }
        POINT screen{GET_X_LPARAM(lp),GET_Y_LPARAM(lp)};
        context(screen);
        return 0;
    }
    case WM_KEYUP: case WM_KEYDOWN:
        if (map_drag_ && (wp==VK_CONTROL || wp==VK_SHIFT)) {
            const bool ctrl=wp==VK_CONTROL ? msg==WM_KEYDOWN : GetKeyState(VK_CONTROL)<0;
            const bool shift=wp==VK_SHIFT ? msg==WM_KEYDOWN : GetKeyState(VK_SHIFT)<0;
            const auto mode=drag_mode((ctrl?MK_CONTROL:0)|(shift?MK_SHIFT:0));
            if (map_drag_->mode!=mode) {
                map_drag_->mode=mode;
                const auto rect=map_rect();
                InvalidateRect(hwnd_,&rect,FALSE);
            }
            return 0;
        }
        if (msg==WM_KEYUP) break;
        [[fallthrough]];
    case WM_SYSKEYDOWN:
        hide_tip();
        if (key(wp)) return 0;
        break;
    case WM_DROPFILES: {
        const auto drop=reinterpret_cast<HDROP>(wp);
        std::wstring path(DragQueryFileW(drop,0,nullptr,0)+1,L'\0');
        path.resize(DragQueryFileW(drop,0,path.data(),static_cast<UINT>(path.size())));
        DragFinish(drop);
        resolve_path(std::move(path),false);
        return 0;
    }
    case WM_CLOSE:
        if (shell_action_!=FolderAction::idle || busy()) {
            closing_=true;
            if (busy()) task_->progress.cancel = true;
            if (shell_action_!=FolderAction::idle) picker_->dismiss();
            SetTimer(hwnd_,close_timer,150,nullptr);
            return 0;
        }
        DestroyWindow(hwnd_); return 0;
    case WM_DESTROY:
        hide_tip();
        clipboard_.stop();
        watcher_.reset();
        picker_.reset();
        session_.reset();
        if (font_) DeleteObject(font_);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd_,msg,wp,lp);
}
} // namespace spacesprint::ui

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const auto com = CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED|COINIT_DISABLE_OLE1DDE);
    INITCOMMONCONTROLSEX controls{sizeof(controls),ICC_STANDARD_CLASSES|ICC_BAR_CLASSES};
    InitCommonControlsEx(&controls);
    int status=1;
    try {
        int count=0;
        auto args=CommandLineToArgvW(GetCommandLineW(),&count);
        std::wstring root=count>1?args[1]:L"";
        if (args) LocalFree(args);
        spacesprint::ui::Window app;
        status=app.run(instance,show,std::move(root));
    } catch (...) {
        MessageBoxW(nullptr,L"无法启动窗口，请确认系统支持 Direct2D 和 DirectWrite。",L"SpaceSprint",MB_OK|MB_ICONERROR);
    }
    if(SUCCEEDED(com)) CoUninitialize();
    return status;
}
