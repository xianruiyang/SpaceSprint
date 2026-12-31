#include "window.hpp"

#include <Windows.h>
#include <commctrl.h>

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
    if (shell_action_!=FolderAction::idle || closing_ || modal()) return;
    end_address();
    shell_action_=FolderAction::choose;
    picker_->submit(shell_action_);
    redraw();
}

void Window::begin_address(std::wstring path) {
    if (modal() || closing_) return;
    hide_tip();
    if (!entering_path_) {
        entering_path_=true;
        if (path.empty()) path=view()?view()->location:root_;
        SetWindowTextW(address_,path.c_str());
        layout_edit();
        redraw();
    }
    SetFocus(address_);
    SendMessageW(address_,EM_SETSEL,0,-1);
}

void Window::end_address() {
    if (!entering_path_) return;
    entering_path_=false;
    address_error_.clear();
    if (shell_action_==FolderAction::resolve) {
        discard_resolution_=true;
        picker_->dismiss();
    }
    if (GetFocus()==address_) SetFocus(hwnd_);
    ShowWindow(address_,SW_HIDE);
    SendMessageW(address_,EM_SETREADONLY,FALSE,0);
    redraw();
}

void Window::submit_address() {
    std::wstring path(GetWindowTextLengthW(address_)+1,L'\0');
    path.resize(GetWindowTextW(address_,path.data(),static_cast<int>(path.size())));
    const auto first=path.find_first_not_of(L" \t\r\n\"");
    if (first==path.npos) {
        address_error_=L"请输入要扫描的文件夹路径或盘符";
        redraw();
        SetFocus(address_);
        return;
    }
    path=path.substr(first,path.find_last_not_of(L" \t\r\n\"")-first+1);
    if (path.find(L'%')!=path.npos) {
        const auto n=ExpandEnvironmentStringsW(path.c_str(),nullptr,0);
        if (n) {
            std::wstring expanded(n,L'\0');
            const auto size=ExpandEnvironmentStringsW(path.c_str(),expanded.data(),n);
            if (size && size<=n) { expanded.resize(size-1); path=std::move(expanded); }
        }
    }
    resolve_path(std::move(path),true);
}

void Window::resolve_path(std::wstring path,bool from_edit) {
    if (modal() || closing_ || shell_action_!=FolderAction::idle) return;
    if (from_edit) SendMessageW(address_,EM_SETREADONLY,TRUE,0);
    else end_address();
    address_error_.clear();
    discard_resolution_=false;
    shell_action_=FolderAction::resolve;
    picker_->submit(shell_action_,std::move(path));
    redraw();
}

void Window::picker_done() {
    auto result = picker_->take();
    const auto action=std::exchange(shell_action_,FolderAction::idle);
    if (closing_) { PostMessageW(hwnd_, WM_CLOSE, 0, 0); return; }
    if (action==FolderAction::locate) {
        if (FAILED(result.status)) toast(L"无法定位此项目，路径可能已变化。",Icon::warning);
        return;
    }
    if (action==FolderAction::resolve && discard_resolution_) { redraw(); return; }
    if (SUCCEEDED(result.status) && !result.path.empty()) {
        end_address();
        open(std::move(result.path));
    } else if (action==FolderAction::resolve) {
        const auto message=result.status==HRESULT_FROM_WIN32(ERROR_DIRECTORY)?L"这是文件，请指定它所在的文件夹。":
            result.status==HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED)?L"没有权限访问此目录。":
            L"找不到或无法访问该目录，请检查路径。";
        if (entering_path_) {
            address_error_=message;
            SendMessageW(address_,EM_SETREADONLY,FALSE,0);
            SetFocus(address_);
        } else toast(message,Icon::warning);
    }
    else if (result.status != HRESULT_FROM_WIN32(ERROR_CANCELLED))
        toast(L"无法打开文件夹选择器，可将目录拖入窗口。",Icon::warning);
    redraw();
}

UINT Window::popup(HMENU m, POINT p) {
    hide_tip();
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
    const auto recent=recent_;
    if (!recent.empty()) {
        menu_item(m,0,L"本次打开的目录",false);
        for (std::size_t i=0;i<recent.size();++i) {
            auto name=compact_path(recent[i],80);
            for (auto pos=name.find(L'&');pos!=name.npos;pos=name.find(L'&',pos+2)) name.insert(pos,1,L'&');
            menu_item(m,static_cast<UINT>(200+i),name);
        }
        AppendMenuW(m,MF_SEPARATOR,0,nullptr);
    }
    menu_item(m,1,L"选择文件夹…\tCtrl+O");
    menu_item(m,2,L"输入路径…\tCtrl+L");
    const auto id=popup(m,below(hwnd_,box,scale_));
    if (id==1) choose();
    else if (id==2) begin_address();
    else if (id>=100 && id<paths.size()+100) resolve_path(paths[id-100],false);
    else if (id>=200 && id<recent.size()+200) resolve_path(recent[id-200],false);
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
    undo_marks_.reset();
    pending_result_=ResultAction::none;
    // Only a pending scan can publish a reconciled selection. The common
    // idle key path does not have to lock the worker's request queue.
    if (updating_ || frame_.scanning) session_->change_selection(marks_);
}

void Window::toggle(const Row& row,bool keep_cursor) {
    if (row.path.empty() || (row.kind!=Kind::file && row.kind!=Kind::folder)) return;
    marks_.toggle(row);
    selection_changed();
    select(row);
    // Mouse users expect an unchecked item to lose its selection outline
    // and not become the implicit cleanup target when the last check goes.
    if (!keep_cursor && !marks_.contains(row)) focus_.reset();
}

void Window::toggle_map_item(const Row& row) {
    if (!view() || row.path.empty()) return;
    toggle(row);
    if (focus_) {
        const auto pos=view()->find_row(row.path);
        if (pos<view()->row_count()) reveal_row(pos);
    }
}

MapMode Window::drag_mode(WPARAM keys) const {
    if ((keys&MK_CONTROL) && (keys&MK_SHIFT)) return MapMode::subtract;
    if (keys&MK_CONTROL) return MapMode::invert;
    if (keys&MK_SHIFT) return MapMode::append;
    return map_mode_;
}

void Window::move_map_drag(float x,float y,WPARAM keys) {
    auto& drag=*map_drag_;
    const bool start=!drag.active;
    if (start) {
        if (std::abs(x-drag.start_x)*scale_<GetSystemMetrics(SM_CXDRAG) &&
            std::abs(y-drag.start_y)*scale_<GetSystemMetrics(SM_CYDRAG)) return;
        drag.active=true;
        hover_={};
        SetCursor(LoadCursorW(nullptr,IDC_CROSS));
    }
    x=std::clamp(x,map_box_.x,map_box_.right());
    y=std::clamp(y,map_box_.y,map_box_.bottom());
    const Box area{(std::min)(x,drag.start_x),(std::min)(y,drag.start_y),
                   std::abs(x-drag.start_x),std::abs(y-drag.start_y)};
    const auto mode=drag_mode(keys);
    if (!start && mode==drag.mode && drag.area.x==area.x && drag.area.y==area.y &&
        drag.area.w==area.w && drag.area.h==area.h)
        return;
    drag.mode=mode;
    drag.area=area;
    if (start) redraw_body(); // Clear the list hover and footer once.
    else {
        const auto rect=map_rect();
        InvalidateRect(hwnd_,&rect,FALSE);
    }
}

void Window::finish_map_drag() {
    // Reuse the actual hit regions from the displayed map. No walking the
    // directory tree, expanding aggregates, or editing marks on mouse move.
    Selection next=map_drag_->mode==MapMode::replace ? Selection{} : marks_;
    bool found=false;
    for (const auto& h:hits_) {
        const auto effect=map_drag_->effect(h,marks_);
        if (effect==MapDrag::Effect::none) continue;
        found=true;
        if (effect==MapDrag::Effect::unmark) next.erase(h.row.path);
        else next.toggle(h.row);
    }
    if (found) {
        auto previous=std::move(marks_);
        marks_=std::move(next);
        selection_changed();
        undo_marks_=std::move(previous);
        range_anchor_.reset();
        focus_.reset();
        receipt_bar_=false;
        notice_.clear();
    }
    redraw_body();
}

void Window::cancel_map_drag() {
    if (pan_) end_pan(true);
    if (!map_drag_) return;
    map_drag_.reset();
    down_=false;
    if (GetCapture()==hwnd_) ReleaseCapture();
    hover_={};
    SetCursor(LoadCursorW(nullptr,IDC_ARROW));
    redraw_body();
}

void Window::select(const Row& row,bool extending) {
    if (!extending) range_anchor_.reset();
    pending_result_=ResultAction::none;
    focus_=row;
    if (view() && view()->query.others_limit) {
        const auto i=view()->find_row(row.path);
        if (i<view()->row_count()) member_anchor_=i;
    }
    center_map_item(row);
    receipt_bar_=false;
    notice_.clear();
    redraw_body();
}

void Window::extend_selection(const Row& row) {
    const auto* v=view();
    if (!v) return;
    const auto target=v->find_row(row.path);
    if (target>=v->row_count()) return;
    if (!range_anchor_) range_anchor_=focus_.value_or(row);
    auto first=v->find_row(range_anchor_->path);
    if (first<v->row_count()) {
        const auto actual=v->row_at(first);
        if (actual.id!=range_anchor_->id || actual.volume_serial!=range_anchor_->volume_serial ||
            actual.kind!=range_anchor_->kind) first=v->row_count();
    }
    if (first==v->row_count()) { range_anchor_=row; first=target; }
    marks_.select_range(*v,(std::min)(first,target),(std::max)(first,target)+1);
    selection_changed();
    select(row,true);
}

bool Window::results_current() const {
    const auto* v=view();
    return v && v->query.filter==query_.filter && v->query.ranking==query_.ranking &&
        v->query.sort==query_.sort && v->query.others_limit==query_.others_limit &&
        v->location==query_.location;
}

void Window::select_results(ResultAction action) {
    const auto* v=view();
    if (!results_current()) {
        if (action==ResultAction::all && pending_result_!=action) {
            focus_.reset();
            marks_.clear();
            selection_changed();
            redraw_body();
        }
        pending_result_=action;
        return;
    }
    pending_result_=ResultAction::none;
    if (action==ResultAction::all) {
        marks_.select_all(*v);
        selection_changed();
        focus_.reset();
        range_anchor_.reset();
        receipt_bar_=false;
        notice_.clear();
        if (marks_.empty()) toast(L"当前列表没有可选项目");
        else redraw_body();
    } else if (v->row_count()) {
        scroll_=0;
        select(v->row_at(0));
    } else if (frame_.scanning) pending_result_=action;
}

void Window::reveal_row(std::size_t index) {
    const auto top=static_cast<float>(index)*item_height_;
    if (top<scroll_) scroll(top);
    else if (top+item_height_>scroll_+list_box_.h) scroll(top+item_height_-list_box_.h);
    if (view() && view()->query.others_limit) member_anchor_=index;
}

void Window::activate(const Row& row) {
    if (row.kind==Kind::folder) navigate(row.path);
    else if (row.kind==Kind::file) {
        if (view() && !view()->query.ranking && parent_of(row.path)==view()->location) show_item(row);
        else navigate(parent_of(row.path),row.path);
    }
    else {
        navigate(row.aggregate_parent,{},row.others_limit,row.kind==Kind::shared);
        if (row.kind==Kind::shared) toast(L"同一文件有多条路径，容量仅在共同目录计入一次。");
    }
}

void Window::show_item(const Row& row) {
    if (row.path.empty() || shell_action_!=FolderAction::idle) return;
    shell_action_=FolderAction::locate;
    picker_->submit(shell_action_,row.path);
}

void Window::copy(bool selection) {
    if (selection && !marks_.empty()) {
        start_copy(marks_,L"已复制 "+count_text(marks_.size())+L" 条路径");
        return;
    }
    if (!focus_ && !view()) return;
    const auto& path = focus_ ? focus_->path : view()->location;
    if (path.empty()) return;
    try { toast(clipboard_.single(hwnd_,path),Icon::copy,true); }
    catch (...) { toast(L"无法分配剪贴板空间",Icon::warning); }
}

void Window::start_copy(Clipboard::Source source, std::wstring notice) {
    try {
        clipboard_.request(hwnd_,std::move(source),std::move(notice));
        notice_.clear();
        redraw_status();
    } catch (...) { toast(L"无法启动复制任务",Icon::warning); }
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
        L"Ctrl + L 输入目录路径    Ctrl + O 选择目录    Ctrl + F 筛选\n"
        L"筛选示例    *.zip >100 MiB    或    \"project files\" >=10MB\n"
        L"按 Enter 或 ↓ 选中首项，Esc 清空筛选。悬停查看完整路径。\n\n"
        L"双击目录进入，Alt + ← / → 后退或前进，Backspace 回到上层。\n"
        L"在树图上滚轮缩放，Ctrl + 加号或减号调整比例，点百分比或 Ctrl + 0 恢复全图。\n"
        L"放大后按住中键拖动或点「平移」。放大窗口或向右拖分隔线也能显示更多项目。\n"
        L"点「其他项目」查看明细，图上滚轮翻屏，Ctrl + 滚轮缩放，右侧滚动查看列表。\n"
        L"拖动翻页条或按 Page Up / Down 翻屏，Home / End 跳到首尾。\n"
        L"F5 重新扫描根目录，Shift + F5 刷新当前子树。\n\n"
        L"点色块上的方框可勾选。打开「图上多选」后，点色块即可增减，Esc 退出。\n"
        L"拖动框选可见项，Shift 拖框追加。已展开的目录请点标题上的方框。\n"
        L"Ctrl 拖框或打开「框内反选」后拖框，框内逐项切换勾选，框外不变。\n"
        L"Ctrl + Shift 拖框或打开「只取消」，只取消框内的勾选。取消整个目录请框住标题。\n"
        L"拖动时绿色为选中，橙色为取消。Esc 取消拖动，Ctrl + Z 撤销最近一次框选。\n"
        L"列表里 Shift + 单击或方向键连续选择，Ctrl + 单击或空格跨目录勾选。\n"
        L"Ctrl + A 选中全部匹配行（含屏幕外的行，排行最多 100 项）。\n"
        L"Ctrl + C 复制路径或完整清单，Esc 清空选择或取消预览。\n"
        L"Delete 预览回收，Shift + Delete 预览永久删除。永久删除不可撤销。\n"
        L"Ctrl + H 打开清理记录。拖动页码旁的滑条快速翻页，F3 查看异常。",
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
    hide_tip();
    const auto caption = [](Part p) {
        return p==Part::close || p==Part::minimize || p==Part::maximize;
    };
    const bool panel = modal() && !caption(hover_.part) && !caption(h.part);
    const bool footer_only=hover_.bounds.y>=height_-53 && h.bounds.y>=height_-53;
    const bool body_only=(hover_.part==Part::empty || hover_.bounds.y>=64) &&
                         (h.part==Part::empty || h.bounds.y>=64);
    hover_=std::move(h);
    const auto part=hover_.part;
    if (part==Part::list_item || part==Part::mark || part==Part::tile || part==Part::group_entry ||
        part==Part::tile_mark || part==Part::manifest_row || part==Part::address) SetTimer(hwnd_,tip_timer,550,nullptr);
    const auto hand=part!=Part::empty && part!=Part::scroll && part!=Part::manifest_row;
    SetCursor(LoadCursorW(nullptr,part==Part::map_horizontal?IDC_SIZEWE:part==Part::map_vertical?IDC_SIZENS:
        hand_mode_ && map_box_.contains(x,y)?IDC_SIZEALL:
        part==Part::divider?IDC_SIZEWE:part==Part::map_area?IDC_CROSS:hand?IDC_HAND:IDC_ARROW));
    if (panel || footer_only) redraw_status();
    else if (body_only) redraw_body();
    else redraw();
}

void Window::scroll(float offset) {
    const auto next=std::clamp(offset,0.f,max_scroll_);
    if (next==scroll_) return;
    hide_tip();
    member_anchor_.reset();
    const bool linked=hover_.part!=Part::empty && hover_.part!=Part::scroll;
    scroll_=next;
    hover_={};
    if (linked) redraw();
    else redraw_list();
}

void Window::context(POINT screen) {
    if (!view() || modal()) return;
    const bool keyboard=screen.x==-1 && screen.y==-1;
    if (keyboard) screen=below(hwnd_,{list_box_.x,list_box_.y,0,16},scale_);
    auto pt=screen;
    ScreenToClient(hwnd_, &pt);
    auto h=hit(pt.x/scale_,pt.y/scale_);
    if (keyboard) {
        h={};
        if (focus_) {
            h.part=Part::list_item;
            h.row=*focus_;
            for (const auto& visible:hits_) {
                if (visible.part==Part::list_item && visible.row.path==focus_->path) {
                    screen=below(hwnd_,visible.bounds,scale_);
                    break;
                }
            }
        }
    }
    if ((h.part==Part::tile && h.row.kind==Kind::others) || h.part==Part::group_entry) {
        auto menu=CreatePopupMenu();
        menu_item(menu,1,h.part==Part::group_entry?L"在其他项目中定位":L"查看其他项目明细");
        if (popup(menu,screen)==1) {
            if (h.part==Part::group_entry) navigate(parent_of(h.row.path),h.row.path,h.index);
            else activate(h.row);
        }
        return;
    }
    const bool item=(h.part==Part::tile||h.part==Part::tile_mark||h.part==Part::list_item||h.part==Part::mark) &&
        (h.row.kind==Kind::file||h.row.kind==Kind::folder);
    const auto target=item?h.row:view()->trail.back();
    if (item) select(target);
    auto m=CreatePopupMenu();
    if (item) {
        if (target.kind==Kind::folder || view()->query.ranking || parent_of(target.path)!=view()->location)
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
    else if (action==4) {
        try { toast(clipboard_.single(hwnd_,target.path),Icon::copy,true); }
        catch (...) { toast(L"无法分配剪贴板空间",Icon::warning); }
    }
    else if (action==5) rescan_here();
    else if (action==6 || action==7)
        prepare_cleanup(action==6?cleanup::Mode::recycle:cleanup::Mode::permanent, false, batch?nullptr:&target);
}

void Window::click(const Hit& h, bool twice, bool ctrl, bool shift) {
    if (cleanup_click(h.part)) return;
    // A short drag may resolve to a click. Never add an item in subtract mode.
    if ((h.part==Part::tile || h.part==Part::tile_mark || h.part==Part::group_entry) &&
        !h.row.path.empty() && drag_mode((ctrl?MK_CONTROL:0)|(shift?MK_SHIFT:0))==MapMode::subtract) {
        if (marks_.contains(h.row)) toggle(h.row);
        return;
    }
    switch(h.part) {
    case Part::address: begin_address(); break;
    case Part::submit_address: submit_address(); break;
    case Part::cancel_address: end_address(); break;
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
        if ((query_.sort==SortBy::allocated)==(h.part==Part::allocated)) break;
        filter_origin_.reset();
        query_.sort=h.part==Part::allocated ? SortBy::allocated:SortBy::logical;
        request(); break;
    case Part::current: case Part::ranking:
        if (!query_.others_limit && query_.ranking==(h.part==Part::ranking)) break;
        filter_origin_.reset();
        query_.others_limit=0;
        query_.ranking=h.part==Part::ranking;
        focus_.reset();
        request(); break;
    case Part::previous_members: case Part::next_members:
        page_members(h.part==Part::next_members?1:-1);
        break;
    case Part::first_members: jump_members(0); break;
    case Part::last_members: jump_members(none); break;
    case Part::map_groups: browse_groups(h.bounds); break;
    case Part::zoom_in: case Part::zoom_out: case Part::zoom_fit:
        zoom_map(h.part==Part::zoom_fit?0:viewport_.level+(h.part==Part::zoom_in?1:-1),
                 map_box_.cx(),map_box_.cy());
        break;
    case Part::pan_map:
        if (viewport_.level) {
            hand_mode_=!hand_mode_;
            if (hand_mode_) map_mode_=MapMode::replace;
            hover_={};
            redraw_body();
        }
        break;
    case Part::undo_map: undo_map_selection(); break;
    case Part::search:
        SetFocus(edit_);
        break;
    case Part::clear_search:
        clear_search(); SetFocus(edit_); break;
    case Part::clear_selection:
        marks_.clear(); selection_changed(); focus_.reset(); range_anchor_.reset(); redraw_body(); break;
    case Part::copy: copy(!marks_.empty()); break;
    case Part::locate: if (focus_) show_item(*focus_); break;
    case Part::mark: if (shift) extend_selection(h.row); else toggle(h.row); break;
    case Part::map_multi: case Part::map_invert: case Part::map_subtract: {
        hand_mode_=false;
        const auto mode=h.part==Part::map_multi ? MapMode::append :
                        h.part==Part::map_invert ? MapMode::invert : MapMode::subtract;
        map_mode_=map_mode_==mode ? MapMode::replace : mode;
        if (map_mode_!=MapMode::replace) { focus_.reset(); range_anchor_.reset(); }
        notice_.clear();
        hover_={};
        redraw_body();
        break;
    }
    case Part::map_area:
        focus_.reset(); range_anchor_.reset(); redraw_body(); break;
    case Part::tile_mark: toggle_map_item(h.row); break;
    case Part::group_entry:
        if (map_mode_!=MapMode::replace || ctrl) toggle_map_item(h.row);
        else if (view()) navigate(parent_of(h.row.path),h.row.path,h.index);
        break;
    case Part::list_item: case Part::tile:
        if (h.part==Part::tile && !h.row.path.empty() && (map_mode_!=MapMode::replace || ctrl)) toggle_map_item(h.row);
        else if (shift && (h.part==Part::list_item || (view() && view()->query.others_limit))) extend_selection(h.row);
        else if (twice) { stable_until_=0; activate(h.row); }
        else if (ctrl) toggle(h.row);
        else if (h.row.kind==Kind::others||h.row.kind==Kind::shared) activate(h.row);
        else {
            stable_until_=GetTickCount64()+GetDoubleClickTime();
            select(h.row);
            if (h.part==Part::tile && view() && view()->query.others_limit)
                reveal_row(map_layout_.visible.first+h.index);
        }
        break;
    default: break;
    }
}

bool Window::key(WPARAM code) {
    const bool ctrl=GetKeyState(VK_CONTROL)<0;
    const bool alt=GetKeyState(VK_MENU)<0;
    const bool shift=GetKeyState(VK_SHIFT)<0;
    if (pan_) {
        if (code==VK_ESCAPE) end_pan(true);
        return true;
    }
    if (map_drag_) {
        if (code==VK_ESCAPE) { cancel_map_drag(); return true; }
        if (code==VK_SHIFT || code==VK_CONTROL || code==VK_MENU) return false;
        cancel_map_drag();
    }
    if (modal()) {
        if (code==VK_ESCAPE) close_panel();
        else if (code==VK_HOME) go_to_page(0);
        else if (code==VK_END) go_to_page(none);
        else if (code==VK_F3) next_problem();
        else if (code==VK_NEXT || code==VK_RIGHT) turn_page(1);
        else if (code==VK_PRIOR || code==VK_LEFT) turn_page(-1);
        else if (code=='C' && ctrl) copy_manifest();
        else if (code==VK_F4 && alt) return false;
        return true;
    }
    if (code==VK_ESCAPE && hand_mode_) { hand_mode_=false; hover_={}; redraw_body(); return true; }
    if (code==VK_ESCAPE && busy()) { task_->progress.cancel=true; redraw_body(); return true; }
    if (code==VK_ESCAPE && map_mode_!=MapMode::replace) { map_mode_=MapMode::replace; redraw_body(); return true; }
    if (code==VK_F1) { help(); return true; }
    if (code=='L' && ctrl) { begin_address(); return true; }
    if (code=='H' && ctrl) {
        if (receipt_ && !busy()) show_receipt();
        else toast(busy()?L"清理任务仍在进行中":L"本次运行还没有清理记录",Icon::details,true);
        return true;
    }
    if (code=='O' && ctrl) { choose(); return true; }
    if (code==VK_F5) {
        if (!frame_.scanning) {
            if(GetKeyState(VK_SHIFT)<0) rescan_here(); else refresh();
        }
        return true;
    }
    if (code==VK_ESCAPE) {
        pending_result_=ResultAction::none;
        if (!filter_.empty()) clear_search();
        else if (focus_||!marks_.empty()) {
            focus_.reset(); range_anchor_.reset(); marks_.clear(); selection_changed(); redraw_body();
        }
        else if (frame_.scanning) refresh();
        return true;
    }
    if(!view()) return false;
    if (ctrl && !alt && code=='Z') { undo_map_selection(); return true; }
    if (ctrl && !alt && (code=='0' || code==VK_NUMPAD0 || code==VK_ADD ||
        code==VK_SUBTRACT || code==VK_OEM_PLUS || code==VK_OEM_MINUS)) {
        const auto step=code==VK_ADD || code==VK_OEM_PLUS?1:-1;
        zoom_map(code=='0' || code==VK_NUMPAD0?0:viewport_.level+step,map_box_.cx(),map_box_.cy());
        return true;
    }
    if (code==VK_DELETE) {
        prepare_cleanup(GetKeyState(VK_SHIFT)<0 ? cleanup::Mode::permanent : cleanup::Mode::recycle);
        return true;
    }
    if (code=='A' && ctrl) {
        if (filter_!=query_.filter) apply_search();
        select_results(ResultAction::all);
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
    if (code==VK_SPACE && focus_) { const auto item=*focus_; toggle(item,true); return true; }
    if (code==VK_TAB) { SetFocus(edit_); return true; }
    if (!shift && (code==VK_PRIOR || code==VK_NEXT) && view()->query.others_limit) {
        page_members(code==VK_NEXT?1:-1);
        return true;
    }
    if (!shift && !focus_ && (code==VK_PRIOR || code==VK_NEXT)) {
        scroll(scroll_+(code==VK_PRIOR?-1:1)*list_box_.h*.9f);
        return true;
    }
    const auto count=view()->row_count();
    if (count && (code==VK_DOWN || code==VK_UP || code==VK_HOME || code==VK_END ||
                  code==VK_PRIOR || code==VK_NEXT)) {
        auto i=code==VK_HOME?std::size_t{0}:
            (std::min)(count-1,static_cast<std::size_t>(std::round(scroll_/item_height_)));
        if (code==VK_END) i=count-1;
        else if (code!=VK_HOME && focus_) {
            const auto match=view()->find_row(focus_->path);
            if (match!=count) {
                i=match;
                if(code==VK_UP && i) --i;
                if(code==VK_DOWN && i+1<count) ++i;
                const auto step=view()->query.others_limit?map_layout_.visible.page_size:
                    static_cast<std::size_t>(std::round(list_box_.h/item_height_));
                if (code==VK_NEXT) i=(std::min)(count-1,i+step);
                if (code==VK_PRIOR) i=i>step?i-step:0;
            }
        }
        const auto row=view()->row_at(i);
        if (shift) extend_selection(row);
        else select(row);
        reveal_row(i);
        return true;
    }
    return false;
}

} // namespace spacesprint::ui
