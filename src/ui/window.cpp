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
        if (auto* child = find_tile(tile.children, path)) return child;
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
    SendMessageW(edit_, EM_SETLIMITTEXT, 512, 0);
    SendMessageW(edit_, EM_SETCUEBANNER, TRUE,
                 reinterpret_cast<LPARAM>(L"筛选名称、*.zip 或 >100 MiB"));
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
    if (old) DeleteObject(old);
}

void Window::layout_edit() {
    if (!edit_) return;
    if (!view() || modal() || search_box_.w < 50) {
        if (IsWindowVisible(edit_)) ShowWindow(edit_, SW_HIDE);
        return;
    }
    const Box b{search_box_.x + 34, search_box_.cy() - 10, search_box_.w - 67, 22};
    const int x=px(b.x,scale_), y=px(b.y,scale_), w=px(b.w,scale_), h=px(b.h,scale_);
    RECT rect{};
    GetWindowRect(edit_, &rect);
    MapWindowPoints(nullptr, hwnd_, reinterpret_cast<POINT*>(&rect), 2);
    if (rect.left != x || rect.top != y || rect.right != x+w || rect.bottom != y+h ||
        !(GetWindowLongPtrW(edit_, GWL_STYLE) & WS_VISIBLE)) {
        SetWindowPos(edit_, nullptr, x,y,w,h, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
}

void Window::redraw() { InvalidateRect(hwnd_, nullptr, FALSE); }

void Window::redraw_body() {
    RECT rect{};
    GetClientRect(hwnd_, &rect);
    rect.top = px(frame_.scanning ? 60.f : 64.f, scale_);
    InvalidateRect(hwnd_, &rect, FALSE);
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
    SetTimer(hwnd_, filter_timer, 120, nullptr);
    redraw_body();
}

void Window::toast(std::wstring text, bool status_only) {
    notice_ = std::move(text);
    notice_until_ = GetTickCount64() + 2600;
    SetTimer(hwnd_, notice_timer, 2600, nullptr);
    if (status_only) redraw_status();
    else redraw();
}

void Window::open(std::wstring path, bool reload) {
    if (modal()) return;
    try { path = detail::absolute_path(path); }
    catch (...) { toast(L"无法识别目录路径"); return; }
    session_->cancel();
    if (!reload) {
        position_ = 0;
        history_.clear();
        query_.location.clear();
        query_.others_limit = query_.others_page = 0;
        marks_.clear();
        set_search({});
        query_.ranking = true;
        receipt_bar_ = false;
        syncing_receipt_ = false;
    }
    root_ = std::move(path);
    restore_scroll_.reset();
    focus_.reset();
    hover_ = {};
    hits_.clear();
    reveal_.clear();
    scroll_ = 0;
    stable_until_ = 0;
    started_ = GetTickCount64();
    frame_ = {};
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
    if (!frame_.scanning) KillTimer(hwnd_, refresh_timer);
    if (const auto* v = view()) {
        root_ = v->root;
        if (history_.empty()) history_.push_back({v->query});
        if (!frame_.scanning || query_.location.empty()) {
            if (query_.others_limit && !v->query.others_limit && query_.location != v->location) {
                query_.others_limit = query_.others_page = 0;
                query_.ranking = v->query.ranking;
                toast(L"原目录已不存在，已返回上级目录");
            }
            query_.location = v->location;
            if (position_ < history_.size()) history_[position_].query.location = v->location;
        }
        if (old && old->location != v->location) {
            scroll_ = 0;
            focus_.reset();
            last_sync_.clear();
        } else if (sync_finished && old && frame_.error.empty()) {
            describe_change(old->scope,v->scope);
        }
        if (v->query == query_) {
            if (restore_scroll_) {
                scroll_ = *restore_scroll_;
                restore_scroll_.reset();
            }
            if (!frame_.scanning && query_.others_limit) query_.others_page = v->others_page;
        }
        if (!reveal_.empty() && !v->query.ranking && !v->query.others_limit) {
            const auto i = v->find_row(reveal_);
            if (i != v->row_count()) {
                focus_ = v->row_at(i);
                scroll_ = (std::max)(0.f, static_cast<float>(i) * item_height_ - 2*item_height_);
            }
            reveal_.clear();
        }
        if (focus_) {
            const auto match = v->find_row(focus_->path);
            std::optional<Row> row;
            if (match != v->row_count()) row = v->row_at(match);
            const Row* current = row ? &*row : find_tile(v->tiles,focus_->path);
            if (current && current->id == focus_->id && current->volume_serial == focus_->volume_serial)
                focus_ = *current;
            else if (current || replaced) focus_.reset();
        }
        if (frame_.reconciled) {
            marks_ = std::move(*frame_.reconciled);
            frame_.reconciled.reset();
        }
        if (!frame_.error.empty()) toast(frame_.error);
    }
    if (sync_finished) sync_complete();
    else if (!frame_.scanning && !frame_.automatic && !frame_.local && syncing_receipt_ && !dirty_since_) {
        updating_receipt_ = true;
        sync_complete();
    }
    update_caption();
    hover_ = {};
    hits_.clear();
    if (body_only) redraw_body(); else redraw();
}

void Window::request(bool keep_page) {
    if (!keep_page) query_.others_page = 0;
    restore_scroll_.reset();
    scroll_ = 0;
    hover_ = {};
    stable_until_ = 0;
    session_->change(query_);
    redraw_body();
}

void Window::navigate(std::wstring path, std::wstring reveal, std::size_t others_limit, bool shared) {
    if (!view() || path.empty()) return;
    if (path != query_.location || query_.others_limit != others_limit) {
        history_[position_] = {query_, scroll_};
        if (position_+1 < history_.size()) history_.resize(position_+1);
        history_.emplace_back();
        position_ = history_.size()-1;
    }
    query_.location = std::move(path);
    query_.others_limit = others_limit;
    query_.others_page = 0;
    if (others_limit || shared) query_.ranking = shared;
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
    history_[position_] = {query_, scroll_};
    if (delta < 0) --position_; else ++position_;
    query_ = history_[position_].query;
    set_search(query_.filter);
    reveal_.clear();
    focus_.reset();
    request(true);
    restore_scroll_ = history_[position_].scroll;
}

void Window::up() {
    if (view() && query_.others_limit) { move_history(-1); return; }
    if (view() && position_ && history_[position_-1].query.others_limit &&
        history_[position_-1].query.location == parent_of(view()->location)) {
        move_history(-1);
        return;
    }
    if (view() && view()->trail.size() > 1) navigate(view()->trail[view()->trail.size()-2].path);
}

LRESULT CALLBACK Window::edit_proc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) {
    auto* self = reinterpret_cast<Window*>(data);
    if (message == WM_KEYDOWN && wp == VK_ESCAPE) {
        self->set_search({});
        self->request();
        SetFocus(self->hwnd_);
        return 0;
    }
    if (message == WM_KEYDOWN && (wp == VK_RETURN || wp == VK_TAB)) {
        SendMessageW(self->hwnd_, WM_TIMER, filter_timer, 0);
        SetFocus(self->hwnd_);
        return 0;
    }
    if (message == WM_CHAR && (wp == L'\r' || wp == L'\t' || wp == VK_ESCAPE)) return 0;
    if (message == WM_KEYDOWN && wp == 'A' && GetKeyState(VK_CONTROL)<0) {
        SendMessageW(hwnd, EM_SETSEL, 0, -1);
        return 0;
    }
    if (message == WM_SETFOCUS || message == WM_KILLFOCUS) self->redraw_body();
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
        scale_ = static_cast<float>(HIWORD(wp))/96;
        const auto* r = reinterpret_cast<RECT*>(lp);
        SetWindowPos(hwnd_,nullptr,r->left,r->top,r->right-r->left,r->bottom-r->top,SWP_NOZORDER|SWP_NOACTIVATE);
        set_font();
        redraw();
        return 0;
    }
    case WM_SIZE:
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
        if (IsWindowVisible(edit_)) {
            RECT e{}; GetWindowRect(edit_,&e);
            MapWindowPoints(nullptr,hwnd_,reinterpret_cast<POINT*>(&e),2);
            const auto save=SaveDC(dc);
            SetViewportOrgEx(dc,e.left,e.top,nullptr);
            IntersectClipRect(dc,0,0,e.right-e.left,e.bottom-e.top);
            SendMessageW(edit_,WM_PRINTCLIENT,wp,PRF_CLIENT|PRF_ERASEBKGND);
            RestoreDC(dc,save);
        }
        return 0;
    }
    case WM_CTLCOLOREDIT: {
        auto dc=reinterpret_cast<HDC>(wp);
        SetTextColor(dc,RGB(21,47,60));
        SetBkColor(dc,RGB(255,255,255));
        return reinterpret_cast<LRESULT>(GetStockObject(WHITE_BRUSH));
    }
    case WM_COMMAND:
        if (reinterpret_cast<HWND>(lp)==edit_ && HIWORD(wp)==EN_CHANGE) search_changed();
        return 0;
    case WM_TIMER:
        if (wp == live_timer) sync_changes();
        else if (wp == sync_timer) {
            KillTimer(hwnd_,sync_timer);
            if (updating_) { show_sync_=true; redraw_body(); }
        }
        else if (wp == cleanup_timer && busy()) redraw_status();
        else if (wp == close_timer) {
            if (choosing_) picker_->dismiss();
            else if (!busy()) PostMessageW(hwnd_,WM_CLOSE,0,0);
        } else if (wp == filter_timer) {
            KillTimer(hwnd_,filter_timer);
            if (query_.filter != filter_) {
                query_.filter=filter_;
                focus_.reset();
                request();
            }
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
            if (frame_.scanning) redraw_body();
            else if (!awaiting_) KillTimer(hwnd_,refresh_timer);
        }
        return 0;
    case view_ready: accept(); return 0;
    case folders_changed: watch_event(); return 0;
    case folder_picked: picker_done(); return 0;
    case cleanup_ready: cleanup_done(); return 0;
    case clipboard_ready:
        if (auto notice = clipboard_.finish(hwnd_); !notice.empty()) toast(std::move(notice),true);
        return 0;
    case WM_MOUSEMOVE:
        if (dragging_) {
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
        tracking_=false; hover_={}; redraw(); return 0;
    case WM_SETCURSOR:
        if (LOWORD(lp)==HTCLIENT) {
            const auto hand=hover_.part!=Part::empty && hover_.part!=Part::scroll;
            SetCursor(LoadCursorW(nullptr,hand?IDC_HAND:IDC_ARROW));
            return TRUE;
        }
        break;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {
        SetFocus(hwnd_);
        // Aggregate tiles navigate on the first click. The new map may already be under the cursor.
        if (msg==WM_LBUTTONDBLCLK && press_.part==Part::tile && press_.row.path.empty()) return 0;
        press_=hit(x,y);
        if (press_.part==Part::empty) { if (!modal()) focus_.reset(); redraw_body(); return 0; }
        if (msg == WM_LBUTTONDBLCLK && (press_.part == Part::tile || press_.part == Part::list_item)) {
            click(press_,true,false);
            return 0;
        }
        down_=true;
        SetCapture(hwnd_);
        if (press_.part==Part::scroll) {
            if (thumb_.contains(x,y)) {
                dragging_=true; drag_y_=y; drag_scroll_=scroll_;
            } else scroll(scroll_+(y<thumb_.y?-1.f:1.f)*list_box_.h*.88f);
        }
        return 0;
    }
    case WM_LBUTTONUP:
        if (down_) {
            const auto clicked = press_;
            const bool invoke=!dragging_ && clicked.same(hit(x,y));
            down_=dragging_=false;
            ReleaseCapture();
            if (invoke) click(clicked,false,(wp & MK_CONTROL)!=0);
            if (awaiting_) accept();
        }
        return 0;
    case WM_CAPTURECHANGED: down_=dragging_=false; return 0;
    case WM_MOUSEWHEEL:
        if (modal()) turn_page(GET_WHEEL_DELTA_WPARAM(wp)>0?-1:1);
        else if (view()) scroll(scroll_ - GET_WHEEL_DELTA_WPARAM(wp)/120.f * item_height_ * 3);
        return 0;
    case WM_XBUTTONUP: if (!modal()) move_history(GET_XBUTTON_WPARAM(wp)==XBUTTON1 ? -1:1); return TRUE;
    case WM_CONTEXTMENU: {
        POINT screen{GET_X_LPARAM(lp),GET_Y_LPARAM(lp)};
        context(screen);
        return 0;
    }
    case WM_KEYDOWN: case WM_SYSKEYDOWN:
        if (key(wp)) return 0;
        break;
    case WM_DROPFILES: {
        const auto drop=reinterpret_cast<HDROP>(wp);
        std::wstring path(DragQueryFileW(drop,0,nullptr,0)+1,L'\0');
        path.resize(DragQueryFileW(drop,0,path.data(),static_cast<UINT>(path.size())));
        DragFinish(drop);
        const auto attr=GetFileAttributesW(path.c_str());
        if (attr!=INVALID_FILE_ATTRIBUTES && (attr&FILE_ATTRIBUTE_DIRECTORY)) open(std::move(path));
        else toast(L"请拖入文件夹或磁盘");
        return 0;
    }
    case WM_CLOSE:
        if (choosing_ || busy()) {
            closing_=true;
            if (busy()) task_->progress.cancel = true;
            if (choosing_) picker_->dismiss();
            SetTimer(hwnd_,close_timer,150,nullptr);
            return 0;
        }
        DestroyWindow(hwnd_); return 0;
    case WM_DESTROY:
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
    INITCOMMONCONTROLSEX controls{sizeof(controls),ICC_STANDARD_CLASSES};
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
