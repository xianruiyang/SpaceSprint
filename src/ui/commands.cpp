#include "window.hpp"

#include <Windows.h>
#include <shlobj.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace spacesprint::ui {
namespace {
std::vector<std::wstring> drives() {
    wchar_t names[512]{};
    const auto length = GetLogicalDriveStringsW(512,names);
    std::vector<std::wstring> paths;
    if (length && length < 512) {
        for (auto* p=names; *p; p+=wcslen(p)+1) {
            const auto type=GetDriveTypeW(p);
            if (type==DRIVE_FIXED || type==DRIVE_REMOVABLE) paths.emplace_back(p);
        }
    }
    return paths;
}

void menu_item(HMENU menu, UINT command, const std::wstring& text, bool enabled=true) {
    AppendMenuW(menu,MF_STRING | (enabled ? MF_ENABLED : MF_GRAYED),command,text.c_str());
}

POINT below(HWND w, const Box& box, float scale) {
    POINT pt{static_cast<LONG>(box.x*scale),static_cast<LONG>((box.bottom()+4)*scale)};
    ClientToScreen(w,&pt);
    return pt;
}
}

void Window::choose() {
    if (choosing_ || closing_ || modal()) return;
    choosing_ = true;
    picker_->show();
    redraw();
}

void Window::picker_done() {
    auto result = picker_->take();
    choosing_ = false;
    if (closing_) { PostMessageW(hwnd_, WM_CLOSE, 0, 0); return; }
    if (SUCCEEDED(result.status) && !result.path.empty()) open(std::move(result.path));
    else if (result.status != HRESULT_FROM_WIN32(ERROR_CANCELLED))
        toast(L"无法打开文件夹选择器，可将目录拖入窗口。");
    redraw();
}

UINT Window::popup(HMENU m, POINT p) {
    menu_=true;
    const auto pick=TrackPopupMenu(m,TPM_RETURNCMD|TPM_NONOTIFY|TPM_RIGHTBUTTON,p.x,p.y,0,hwnd_,nullptr);
    DestroyMenu(m);
    menu_=false;
    hover_={};
    redraw();
    return static_cast<UINT>(pick);
}

void Window::sources(const Box& box) {
    auto m=CreatePopupMenu();
    auto paths=drives();
    for (std::size_t i=0;i<paths.size();++i) {
        auto label=L"扫描磁盘   "+paths[i];
        menu_item(m,static_cast<UINT>(100+i),label);
    }
    if (!paths.empty()) AppendMenuW(m,MF_SEPARATOR,0,nullptr);
    menu_item(m,1,L"选择文件夹…\tCtrl+O");
    const auto id=popup(m,below(hwnd_,box,scale_));
    if (id==1) choose();
    if (id>=100 && id<paths.size()+100) open(paths[id-100]);
}

void Window::crumbs(const Box& box) {
    if (!view()) return;
    auto m=CreatePopupMenu();
    const auto snapshot=frame_.view;
    for (std::size_t i=0;i<snapshot->trail.size();++i)
        menu_item(m,static_cast<UINT>(100+i),compact_path(snapshot->trail[i].path,95));
    const auto id=popup(m,below(hwnd_,box,scale_));
    if (id>=100 && id<snapshot->trail.size()+100) navigate(snapshot->trail[id-100].path);
}

void Window::selection_changed() {
    // Only a pending scan can publish a reconciled selection. The common
    // idle key path does not have to lock the worker's request queue.
    if (updating_ || frame_.scanning) session_->change_selection(marks_);
}

void Window::toggle(const Row& row) {
    if (row.path.empty() || (row.kind!=Kind::file && row.kind!=Kind::folder)) return;
    marks_.toggle(row);
    selection_changed();
    select(row);
}

void Window::select(const Row& row) {
    focus_=row;
    receipt_bar_=false;
    notice_.clear();
    redraw();
}

void Window::activate(const Row& row) {
    if (row.kind==Kind::folder) navigate(row.path);
    else if (row.kind==Kind::file) {
        if (view() && view()->query.others_limit) show_item(row);
        else navigate(parent_of(row.path),row.path);
    }
    else {
        navigate(row.aggregate_parent,{},row.others_limit,row.kind==Kind::shared);
        if (row.kind==Kind::shared) toast(L"同一文件有多条路径，容量仅在共同目录计入一次。");
    }
}

void Window::show_item(const Row& row) {
    if (row.path.empty()) return;
    PIDLIST_ABSOLUTE item{};
    HRESULT hr=SHParseDisplayName(row.path.c_str(),nullptr,&item,0,nullptr);
    if (SUCCEEDED(hr)) {
        hr=SHOpenFolderAndSelectItems(item,0,nullptr,0);
        CoTaskMemFree(item);
    }
    if (FAILED(hr)) toast(L"无法定位此项目，路径可能已变化。");
}

void Window::copy(bool selection) {
    if (selection && !marks_.empty()) {
        start_copy(marks_,L"已复制 "+count_text(marks_.size())+L" 条路径");
        return;
    }
    if (!focus_ && !view()) return;
    const auto& path = focus_ ? focus_->path : view()->location;
    if (path.empty()) return;
    try { toast(clipboard_.single(hwnd_,path),true); }
    catch (...) { toast(L"无法分配剪贴板空间"); }
}

void Window::start_copy(Clipboard::Source source, std::wstring notice) {
    try {
        clipboard_.request(hwnd_,std::move(source),std::move(notice));
        notice_.clear();
        redraw_status();
    } catch (...) { toast(L"无法启动复制任务"); }
}

void Window::details() {
    const auto current=frame_.view;
    if (!current) return;
    const auto& u=current->total;
    std::wstring text=current->root+L"\n\n";
    text+=L"文件路径    "+count_text(u.paths)+L"    去重文件    "+count_text(u.files);
    text+=L"\n子目录        "+count_text(u.folders)+L"    耗时            "+time_text(current->elapsed_ms);
    text+=L"\n分配大小    "+size_text(u.unique.allocated)+L"    逻辑大小    "+size_text(u.unique.logical);
    text+=L"\n跳过重解析点    "+count_text(u.reparse)+L"    读取错误    "+count_text(u.errors);
    text+=L"\n未知大小    "+count_text(u.unknown_sizes)+L"    身份未知    "+count_text(u.unknown_ids);
    text+=L"\n\n只统计文件主数据流。硬链接在共同目录计一次，目录联接和符号链接不跟随。";
    if(!frame_.error.empty()) text+=L"\n\n"+frame_.error;
    if(!current->issues.empty()) {
        text+=L"\n\n未完整读取的项目";
        for (std::size_t i=0;i<(std::min)(current->issues.size(),std::size_t{7});++i) {
            const auto& entry=current->issues[i];
            text+=L"\n["+std::to_wstring(entry.error)+L"]  "+compact_path(entry.path,90);
        }
        if (u.errors>7) text+=L"\n仅显示前 7 项。";
    }
    MessageBoxW(hwnd_,text.c_str(),L"扫描详情 · SpaceSprint",MB_OK|MB_ICONINFORMATION);
}

void Window::help() {
    MessageBoxW(hwnd_,
        L"双击目录进入，双击文件定位到所在目录。右键可打开位置或复制路径。\n"
        L"单击「其他项目」展开明细。滚轮连续浏览，Home / End 跳到首尾。\n"
        L"左侧跟随右侧列表，双击其中的文件可在资源管理器中定位。\n"
        L"Ctrl + 单击或空格键可跨目录多选，Ctrl + C 复制路径。\n\n"
        L"Ctrl + O    选择目录\nCtrl + F    筛选右侧列表\n"
        L"Alt + ← / →    回退或前进\nBackspace    回到上层\n"
        L"F5    重新扫描根目录\nShift + F5    只刷新当前子树\nEsc    清除筛选或选择\n\n"
        L"筛选示例   *.zip >100 MiB    或    \"project files\" >=10MB\n"
        L"多个条件须同时命中。「其他项目」中两侧同步筛选。\n\n"
        L"Ctrl + A  选择右侧全部匹配项（含屏幕外的项目，排行最多 100 项）\n"
        L"Delete  预览移入回收站    Shift + Delete  预览永久删除\n"
        L"两种操作均需点击确认。永久删除无法撤销。\n"
        L"默认监听当前扫描范围的外部变更，可点「实时更新」暂停。",
        L"使用帮助 · SpaceSprint",MB_OK|MB_ICONINFORMATION);
}

Hit Window::hit(float x, float y) const {
    for(auto it=hits_.rbegin();it!=hits_.rend();++it)
        if(it->bounds.contains(x,y)) return *it;
    return {};
}

void Window::hover(float x, float y) {
    auto h=hit(x,y);
    if (hover_.same(h)) return;
    const auto caption = [](Part p) {
        return p==Part::close || p==Part::minimize || p==Part::maximize;
    };
    const bool panel = modal() && !caption(hover_.part) && !caption(h.part);
    hover_=std::move(h);
    SetCursor(LoadCursorW(nullptr,hover_.part!=Part::empty && hover_.part!=Part::scroll ? IDC_HAND:IDC_ARROW));
    if (panel) redraw_status();
    else redraw();
}

void Window::scroll(float offset) {
    const auto next=std::clamp(offset,0.f,max_scroll_);
    if (next==scroll_) return;
    scroll_=next;
    hover_={};
    redraw();
}

void Window::context(POINT screen) {
    if (!view() || modal()) return;
    if (screen.x==-1 && screen.y==-1) screen=below(hwnd_,{list_box_.x,list_box_.y,0,16},scale_);
    auto pt=screen;
    ScreenToClient(hwnd_, &pt);
    const auto h=hit(pt.x/scale_,pt.y/scale_);
    if (h.part==Part::tile && h.row.kind==Kind::others) {
        auto menu=CreatePopupMenu();
        menu_item(menu,1,L"查看其他项目明细");
        if (popup(menu,screen)==1) activate(h.row);
        return;
    }
    const bool item=(h.part==Part::tile||h.part==Part::list_item||h.part==Part::mark) &&
        (h.row.kind==Kind::file||h.row.kind==Kind::folder);
    const auto target=item?h.row:view()->trail.back();
    if (item) select(target);
    auto m=CreatePopupMenu();
    if (item) {
        if (target.kind==Kind::folder || !view()->query.others_limit)
            menu_item(m,1,target.kind==Kind::folder ? L"进入目录\tEnter":L"在图中定位\tEnter");
        menu_item(m,2,marks_.contains(target)?L"取消勾选\tSpace":L"加入选择\tSpace");
        AppendMenuW(m,MF_SEPARATOR,0,nullptr);
    }
    menu_item(m,3,L"在资源管理器中显示");
    menu_item(m,4,L"复制完整路径");
    AppendMenuW(m,MF_SEPARATOR,0,nullptr);
    menu_item(m,5,L"重新扫描当前目录\tShift+F5",!frame_.scanning&&!frame_.cancelled);
    const bool batch = marks_.contains(target);
    if (item) {
        AppendMenuW(m,MF_SEPARATOR,0,nullptr);
        const bool enabled = !busy() && frame_.snapshot;
        menu_item(m,6,batch ? L"所选项目移入回收站…\tDel" : L"移入回收站…\tDel",enabled);
        menu_item(m,7,batch ? L"永久删除所选项目…\tShift+Del" : L"永久删除…\tShift+Del",enabled);
    }
    const auto action=popup(m,screen);
    if (action==1) activate(target);
    else if (action==2) toggle(target);
    else if (action==3) show_item(target);
    else if (action==4) { select(target); copy(false); }
    else if (action==5) rescan_here();
    else if (action==6 || action==7)
        prepare_cleanup(action==6?cleanup::Mode::recycle:cleanup::Mode::permanent, false, batch?nullptr:&target);
}

void Window::click(const Hit& h, bool twice, bool ctrl) {
    if (cleanup_click(h.part)) return;
    switch(h.part) {
    case Part::watch: toggle_watch(); break;
    case Part::minimize: ShowWindow(hwnd_,SW_MINIMIZE); break;
    case Part::maximize: ShowWindow(hwnd_,IsZoomed(hwnd_)?SW_RESTORE:SW_MAXIMIZE); break;
    case Part::close: PostMessageW(hwnd_,WM_CLOSE,0,0); break;
    case Part::sources: sources(h.bounds); break;
    case Part::choose: choose(); break;
    case Part::choose_drive: open(h.row.path); break;
    case Part::scan: refresh(); break;
    case Part::back: move_history(-1); break;
    case Part::next: move_history(1); break;
    case Part::up: up(); break;
    case Part::crumb: navigate(h.row.path); break;
    case Part::ancestors: crumbs(h.bounds); break;
    case Part::local: rescan_here(); break;
    case Part::details: details(); break;
    case Part::help: help(); break;
    case Part::allocated: case Part::logical:
        query_.sort=h.part==Part::allocated ? SortBy::allocated:SortBy::logical;
        request(); break;
    case Part::current: case Part::ranking:
        query_.others_limit=0;
        query_.ranking=h.part==Part::ranking;
        focus_.reset();
        request(); break;
    case Part::previous_members: case Part::next_members:
        if (view() && view()->query.others_limit) {
            focus_.reset();
            scroll(scroll_+(h.part==Part::next_members ? list_box_.h : -list_box_.h));
        }
        break;
    case Part::search:
        SetFocus(edit_);
        break;
    case Part::clear_search:
        set_search({}); request(); SetFocus(edit_); break;
    case Part::clear_selection:
        marks_.clear(); selection_changed(); focus_.reset(); redraw_body(); break;
    case Part::copy: copy(!marks_.empty()); break;
    case Part::locate: if (focus_) show_item(*focus_); break;
    case Part::mark: toggle(h.row); break;
    case Part::list_item: case Part::tile:
        if (twice) { stable_until_=0; activate(h.row); }
        else if (ctrl) toggle(h.row);
        else if (h.row.kind==Kind::others||h.row.kind==Kind::shared) activate(h.row);
        else {
            stable_until_=GetTickCount64()+GetDoubleClickTime();
            select(h.row);
        }
        break;
    default: break;
    }
}

bool Window::key(WPARAM code) {
    const bool ctrl=GetKeyState(VK_CONTROL)<0;
    const bool alt=GetKeyState(VK_MENU)<0;
    if (modal()) {
        if (code==VK_ESCAPE) close_panel();
        else if (code==VK_NEXT || code==VK_RIGHT) turn_page(1);
        else if (code==VK_PRIOR || code==VK_LEFT) turn_page(-1);
        else if (code=='C' && ctrl) copy_manifest();
        else if (code==VK_F4 && alt) return false;
        return true;
    }
    if (code==VK_ESCAPE && busy()) { task_->progress.cancel=true; redraw_body(); return true; }
    if (code==VK_F1) { help(); return true; }
    if (code=='O' && ctrl) { choose(); return true; }
    if (code==VK_F5) {
        if (!frame_.scanning) {
            if(GetKeyState(VK_SHIFT)<0) rescan_here(); else refresh();
        }
        return true;
    }
    if (code==VK_ESCAPE) {
        if (!filter_.empty()) { set_search({}); request(); }
        else if (focus_||!marks_.empty()) {
            focus_.reset(); marks_.clear(); selection_changed(); redraw_body();
        }
        else if (frame_.scanning) refresh();
        return true;
    }
    if(!view()) return false;
    if (code==VK_DELETE) {
        prepare_cleanup(GetKeyState(VK_SHIFT)<0 ? cleanup::Mode::permanent : cleanup::Mode::recycle);
        return true;
    }
    if (code=='A' && ctrl) {
        marks_.select_all(*view());
        selection_changed();
        focus_.reset();
        receipt_bar_ = false;
        notice_.clear();
        // The footer always shows the current count, including changes
        // during the next refresh. A timed duplicate can show a stale total.
        if (marks_.empty()) toast(L"当前列表没有可选项目");
        else redraw_body();
        return true;
    }
    if ((code=='F' && ctrl) || (code==VK_OEM_2 && !ctrl && !alt && GetKeyState(VK_SHIFT)>=0)) {
        SetFocus(edit_);
        SendMessageW(edit_, EM_SETSEL,0,-1);
        return true;
    }
    if (code=='C' && ctrl) { copy(!marks_.empty()); return true; }
    if (code==VK_BACK || (code==VK_UP && alt)) { up(); return true; }
    if ((code==VK_LEFT||code==VK_RIGHT) && alt) { move_history(code==VK_LEFT?-1:1); return true; }
    if (code==VK_RETURN && focus_) { const auto item=*focus_; activate(item); return true; }
    if (code==VK_SPACE && focus_) { const auto item=*focus_; toggle(item); return true; }
    if (code==VK_TAB) { SetFocus(edit_); return true; }
    if (code==VK_PRIOR || code==VK_NEXT) {
        scroll(scroll_+(code==VK_PRIOR?-1:1)*list_box_.h*(view()->query.others_limit?1.f:.9f));
        return true;
    }
    const auto count=view()->row_count();
    if (count && (code==VK_DOWN||code==VK_UP||code==VK_HOME||code==VK_END)) {
        auto i=view()->query.others_limit && code!=VK_HOME ?
            (std::min)(count-1,static_cast<std::size_t>(std::round(scroll_/item_height_))) : std::size_t{0};
        if (code==VK_END) i=count-1;
        else if (code!=VK_HOME && focus_) {
            const auto match=view()->find_row(focus_->path);
            if (match!=count) {
                i=match;
                if(code==VK_UP && i) --i;
                if(code==VK_DOWN && i+1<count) ++i;
            }
        }
        select(view()->row_at(i));
        const float top=static_cast<float>(i)*item_height_;
        if(top<scroll_) scroll(top);
        else if(top+item_height_>scroll_+list_box_.h) scroll(top+item_height_-list_box_.h);
        return true;
    }
    return false;
}

} // namespace spacesprint::ui
