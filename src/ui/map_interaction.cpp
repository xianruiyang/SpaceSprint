#include "window.hpp"

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <utility>

namespace spacesprint::ui {
Box MapViewport::layout(Box viewport) const {
    return {viewport.x,viewport.y,viewport.w*factor(),viewport.h*factor()};
}

Box MapViewport::screen(Box cell,Box viewport) const {
    cell.x-=x*viewport.w;
    cell.y-=y*viewport.h;
    return cell;
}

void MapViewport::place(float left,float top) {
    x=std::clamp(left,0.f,factor()-1);
    y=std::clamp(top,0.f,factor()-1);
}

void Window::reset_map_view() {
    viewport_={};
    hand_mode_=false;
    zoom_wheel_=member_wheel_=0;
    member_anchor_.reset();
}

void Window::zoom_map(int level,float x,float y) {
    const auto* v=view();
    if (!v || down_ || map_box_.w<=0 || map_box_.h<=0 || map_layout_.visible.tiles.empty()) return;
    level=std::clamp(level,0,MapViewport::max_level);
    if (level==viewport_.level) return;
    hide_tip();
    const auto over=hit(x,y);
    const auto old=viewport_;
    const auto& box=map_box_;
    const float u=(x-box.x)/box.w, vpos=(y-box.y)/box.h;
    const bool anchor=over.part==Part::tile || over.part==Part::tile_mark || over.part==Part::group_entry;
    Box before{};
    if (anchor) {
        const auto* cell=map_layout_.find(over.row);
        before=cell?old.screen(cell->bounds,box):over.bounds;
    }
    viewport_.level=level;
    const float ratio=viewport_.factor()/old.factor();
    viewport_.place((old.x+u)*ratio-u,(old.y+vpos)*ratio-vpos);
    // Refit at the new pixel budget, not at the size of the screen crop.
    // A split can move an item. Pin its relative point when it survives.
    const auto bounds=viewport_.layout(box);
    if (v->query.others_limit) {
        const auto& page=map_layout_.visible;
        map_layout_.show_members(frame_.view,bounds,page.first,page.page_size);
    } else map_layout_.fit(*v,bounds);
    if (level && before.w>0 && before.h>0) {
        if (const auto* next=map_layout_.find(over.row)) {
            const auto b=next->bounds;
            viewport_.place((b.x+(x-before.x)*b.w/before.w-x)/box.w,
                            (b.y+(y-before.y)*b.h/before.h-y)/box.h);
        }
    }
    if (!level) hand_mode_=false;
    hover_={};
    redraw_body();
}

void Window::center_map_item(const Row& row) {
    if (!viewport_.level || !view() || map_box_.w<=0 || map_box_.h<=0) return;
    // The continuous list can straddle two pages. Resolve the selected page
    // before looking up an off-screen member in the enlarged chart.
    const auto step=map_layout_.visible.page_size;
    if (view()->query.others_limit && member_anchor_ && step)
        map_layout_.show_members(frame_.view,viewport_.layout(map_box_),*member_anchor_,step);
    const auto* cell=map_layout_.find(row);
    if (!cell) return;
    const bool nested=row.kind==Kind::folder && parent_of(row.path)!=view()->location;
    const auto b=cell->label_box(viewport_.screen(cell->bounds,map_box_),nested);
    // A click in the chart must not move its target out from under the mouse.
    if (cell->hit_box(b,map_box_).w) return;
    viewport_.place(viewport_.x+(b.cx()-map_box_.cx())/map_box_.w,
                    viewport_.y+(b.cy()-map_box_.cy())/map_box_.h);
    hover_={};
}

void Window::map_wheel(float x,float y,int delta,WPARAM keys) {
    if (down_ || !view()) return;
    const bool inside=map_box_.contains(x,y);
    const bool details=view()->query.others_limit!=0;
    const bool pager=details && x>=map_box_.x && x<map_box_.right() && y>=map_box_.y-40 && y<map_box_.y;
    if (!inside && !pager) {
        scroll(scroll_-static_cast<float>(delta)/WHEEL_DELTA*item_height_*3);
        return;
    }
    const bool paging=pager || (details && !(keys&MK_CONTROL));
    auto& wheel=paging?member_wheel_:zoom_wheel_;
    wheel+=delta;
    const auto steps=wheel/WHEEL_DELTA;
    wheel%=WHEEL_DELTA;
    if (!steps) return;
    if (paging) page_members(-steps);
    else zoom_map(viewport_.level+steps,x,y);
}

void Window::map_scrollbars() {
    if (!viewport_.level) return;
    const auto& box=map_box_;
    const auto factor=viewport_.factor();
    const auto strip=[&](Part axis,Box b,float offset) {
        const bool horizontal=axis==Part::map_horizontal;
        const bool hot=hover_.part==axis || (pan_ && pan_->grip==axis);
        const float thick=hot?6.f:4.f;
        const Box track=horizontal ? Box{b.x,b.cy()-thick/2,b.w,thick} :
                                     Box{b.cx()-thick/2,b.y,thick,b.h};
        auto thumb=track;
        if (horizontal) { thumb.w/=factor; thumb.x+=offset*thumb.w; }
        else { thumb.h/=factor; thumb.y+=offset*thumb.h; }
        canvas_.fill(track,0xe7eff0,thick/2);
        canvas_.fill(thumb,hot?teal:0x67a9a1,thick/2);
        add(b,axis,horizontal?L"左右拖动平移树图":L"上下拖动平移树图");
    };
    strip(Part::map_horizontal,{box.x,box.bottom()+1,box.w,12},viewport_.x);
    strip(Part::map_vertical,{box.right()+1,box.y,12,box.h},viewport_.y);
}

void Window::start_pan(float x,float y,bool middle,Part grip) {
    if (down_ || modal() || !view() || !viewport_.level ||
        (grip==Part::map_area && !map_box_.contains(x,y))) return;
    hide_tip();
    SetFocus(hwnd_);
    pan_=PanDrag{viewport_,x,y,middle,grip};
    const float unit_x=map_box_.w/viewport_.factor(), unit_y=map_box_.h/viewport_.factor();
    const float cx=map_box_.x+(viewport_.x+.5f)*unit_x;
    const float cy=map_box_.y+(viewport_.y+.5f)*unit_y;
    if (grip==Part::map_horizontal && std::abs(x-cx)>unit_x*.5f) pan_->start_x=cx;
    if (grip==Part::map_vertical && std::abs(y-cy)>unit_y*.5f) pan_->start_y=cy;
    hover_={};
    down_=true;
    SetCapture(hwnd_);
    SetCursor(LoadCursorW(nullptr,grip==Part::map_horizontal?IDC_SIZEWE:
        grip==Part::map_vertical?IDC_SIZENS:IDC_SIZEALL));
    move_pan(x,y);
    redraw_body();
}

void Window::move_pan(float x,float y) {
    if (!pan_) return;
    const auto old=viewport_;
    const float dx=(x-pan_->start_x)/map_box_.w, dy=(y-pan_->start_y)/map_box_.h;
    const auto& start=pan_->origin;
    if (pan_->grip==Part::map_horizontal) viewport_.place(start.x+dx*start.factor(),start.y);
    else if (pan_->grip==Part::map_vertical) viewport_.place(start.x,start.y+dy*start.factor());
    else viewport_.place(start.x-dx,start.y-dy);
    if (old.x==viewport_.x && old.y==viewport_.y) return;
    const auto rect=map_rect();
    InvalidateRect(hwnd_,&rect,FALSE);
}

void Window::end_pan(bool cancel) {
    if (!pan_) return;
    if (cancel) viewport_=pan_->origin;
    pan_.reset();
    down_=false;
    if (GetCapture()==hwnd_) ReleaseCapture();
    SetCursor(LoadCursorW(nullptr,hand_mode_?IDC_SIZEALL:IDC_ARROW));
    redraw_body();
}

void Window::undo_map_selection() {
    if (!undo_marks_) return;
    marks_=std::move(*undo_marks_);
    selection_changed();
    focus_.reset();
    range_anchor_.reset();
    hover_={};
    notice_.clear();
    redraw_body();
}

void Window::browse_groups(Box button) {
    const auto& groups=map_layout_.groups;
    if (!view() || groups.empty()) return;
    if (groups.size()==1) {
        activate(groups.front());
        return;
    }
    const auto menu=CreatePopupMenu();
    if (!menu) return;
    for (std::size_t i=0;i<groups.size();++i) {
        const auto& group=groups[i];
        auto name=group.aggregate_parent==view()->location ? std::wstring(L"当前目录") :
            group.aggregate_parent.substr(view()->location.size());
        if (!name.empty() && name.front()==L'\\') name.erase(0,1);
        name=compact_path(name,52);
        for (auto pos=name.find(L'&');pos!=name.npos;pos=name.find(L'&',pos+2)) name.insert(pos,1,L'&');
        const auto text=name+L"\t"+count_text(group.members)+L" 项   ·   "+
            size_text(quantity(group.size,view()->query.sort));
        AppendMenuW(menu,MF_STRING,i+1,text.c_str());
    }
    POINT pt{static_cast<LONG>(button.x*scale_),static_cast<LONG>(button.bottom()*scale_)};
    ClientToScreen(hwnd_,&pt);
    const auto id=popup(menu,pt);
    if (id && id<=groups.size()) activate(groups[id-1]);
}

float Window::map_controls(float right) {
    auto& c=canvas_;
    const bool groups=!view()->query.others_limit && !map_layout_.groups.empty();
    const bool tight=right<775;
    const auto group_width=groups?(tight?90.f:115.f):0.f;
    const auto undo_width=undo_marks_?(tight?73.f:91.f):0.f;
    const auto hand_width=tight?48.f:70.f;
    const float width=134+hand_width+group_width+undo_width;
    // Reserve the space on the left so a newly available Undo button or a
    // disappearing group does not move the zoom controls under a second click.
    const float dock=(std::min)(right,(std::max)(map_box_.right()+12,tight?665.f:745.f));
    const float left=dock-width;
    const Box zoom{left+group_width+undo_width,77,128,33};
    c.fill(zoom,paper,7);
    c.border(zoom.inset(.5f),stroke,7);
    const auto step=[&](bool in) {
        const float x=in?zoom.right()-33:zoom.x+1;
        const Box b{x,zoom.y+1,32,31};
        const auto part=in?Part::zoom_in:Part::zoom_out;
        const bool enabled=in?viewport_.level<MapViewport::max_level:viewport_.level>0;
        const auto fg=enabled?teal:0x9caeb6;
        if (enabled) {
            add(b,part,in?L"放大树图  ·  Ctrl + 加号":L"缩小树图  ·  Ctrl + 减号");
            if (hover_.part==part) c.fill(b,0xe2f5ef,6);
        }
        c.line(b.cx()-6,b.cy(),b.cx()+6,b.cy(),fg,1.8f);
        if (in) c.line(b.cx(),b.cy()-6,b.cx(),b.cy()+6,fg,1.8f);
    };
    step(false);
    step(true);
    const Box fit{zoom.x+33,zoom.y+1,62,31};
    if (hover_.part==Part::zoom_fit) c.fill(fit,0xe2f5ef,5);
    c.text(std::to_wstring(MapViewport::levels[viewport_.level])+L"%",fit,14,viewport_.level?teal:ink,600,Align::center);
    add(fit,Part::zoom_fit,L"单击恢复全图  ·  Ctrl + 0    |    在图上按 Ctrl 滚轮缩放");

    const Box hand{zoom.right()+6,zoom.y,hand_width,zoom.h};
    const auto fg=hand_mode_?paper:viewport_.level?teal:0x889ba5;
    c.fill(hand,hand_mode_?teal:hover_.part==Part::pan_map?0xe1f2ee:paper,7);
    c.border(hand.inset(.5f),hand_mode_?teal:stroke,7);
    const auto x=hand.x+18,y=hand.cy();
    if (!tight) for (const float d:{-1.f,1.f}) {
        c.line(x,y,x+8*d,y,fg,1.4f); c.line(x,y,x,y+8*d,fg,1.4f);
        for (const float a:{-1.f,1.f}) {
            c.line(x+8*d,y,x+5*d,y+a*3,fg,1.4f);
            c.line(x,y+8*d,x+a*3,y+5*d,fg,1.4f);
        }
    }
    c.text(L"平移",tight?hand:Box{hand.x+31,hand.y,36,hand.h},13,fg,600,Align::center);
    add(hand,Part::pan_map,hand_mode_?L"退出平移，恢复左键框选  ·  Esc":
        viewport_.level?L"用左键拖动树图  ·  也可以直接按住鼠标中键平移":L"放大树图后可以平移");
    if (groups) {
        const Box b{zoom.x-group_width,zoom.y,group_width-7,zoom.h};
        c.fill(b,hover_.part==Part::map_groups?0xd7ebe9:paper,7);
        c.border(b.inset(.5f),stroke,7);
        if (!tight) c.icon(Icon::grid,b.x+16,b.cy(),16,teal,1.5f);
        c.text(L"其他项目",{b.x+(tight?8:30),b.y,58,b.h},13,ink,600);
        const bool menu=map_layout_.groups.size()>1;
        c.icon(menu?Icon::down:Icon::chevron,b.right()-13,b.cy(),14,teal,1.6f);
        add(b,Part::map_groups,menu?L"选择要查看的目录分组":L"查看全部 "+
            count_text(map_layout_.groups.front().members)+L" 个合并项");
    }
    if (undo_marks_) {
        const Box b{left,zoom.y,undo_width-6,zoom.h};
        c.fill(b,hover_.part==Part::undo_map?0xd3ebe6:0xe3f3ef,7);
        c.text(L"撤销框选",b,13,teal,600,Align::center);
        add(b,Part::undo_map,L"恢复上一次框选前的勾选  ·  Ctrl + Z");
    }
    return left;
}

void Window::jump_members(std::size_t page) {
    const auto step=map_layout_.visible.page_size;
    if (!step || !view() || !view()->query.others_limit || !view()->row_count()) return;
    const auto index=(std::min)(page,(view()->row_count()-1)/step)*step;
    if (index==member_anchor_.value_or(map_layout_.visible.first) && !viewport_.level &&
        std::abs(scroll_-static_cast<float>(index)*item_height_)<.5f) return;
    focus_.reset();
    range_anchor_.reset();
    hide_tip();
    hover_={};
    viewport_={};
    hand_mode_=false;
    member_anchor_=index;
    scroll_=std::clamp(static_cast<float>(index)*item_height_,0.f,max_scroll_);
    redraw_body();
}

void Window::page_members(int delta) {
    const auto& page=map_layout_.visible;
    if (!page.page_size || !view() || !view()->query.others_limit || !view()->row_count()) return;
    const auto current=member_anchor_.value_or(page.first)/page.page_size;
    const auto last=(view()->row_count()-1)/page.page_size;
    const auto target=delta<0 ? current-(std::min)(current,static_cast<std::size_t>(-delta)) :
                                 (std::min)(current+static_cast<std::size_t>(delta),last);
    if (target!=current) jump_members(target);
}

void Window::seek_members(float x) {
    const auto& page=map_layout_.visible;
    if (!view() || !view()->row_count() || !page.page_size) return;
    const auto last=(view()->row_count()-1)/page.page_size;
    const auto fraction=std::clamp((x-press_.bounds.x-7)/(press_.bounds.w-14),0.f,1.f);
    jump_members(static_cast<std::size_t>(std::round(fraction*static_cast<double>(last))));
}

void Window::member_bar() {
    const auto& page=map_layout_.visible;
    const auto count=view()->row_count();
    const auto total=count?(count-1)/page.page_size+1:0;
    const auto current=total?page.first/page.page_size:0;
    auto& c=canvas_;
    const auto box=map_box_;
    const float top=box.y-40;
    const auto button=[&](float x,float w,Part part,Icon icon,const wchar_t* label,
                          const wchar_t* hint,bool enabled) {
        const Box b{x,top,w,30};
        const auto color=enabled?teal:0x9aabb3;
        c.fill(b,!enabled?0xf3f6f7:hover_.part==part?0xd2eee9:0xe8f5f2,6);
        const auto cx=w<50?b.cx():x+15;
        c.icon(icon,cx,b.cy(),16,color,1.6f);
        if (part==Part::first_members || part==Part::last_members) {
            const auto edge=cx+(part==Part::first_members?-7.f:7.f);
            c.line(edge,b.cy()-6,edge,b.cy()+6,color,1.6f);
        }
        if (w>=50) c.text(label,{x+27,top,w-29,30},13,color,600);
        if (enabled) add(b,part,hint);
    };
    button(box.x+2,69,Part::back,Icon::previous,L"返回",L"返回原来的树图位置  ·  Alt + ←",position_>0);
    if (!total) return;
    const auto w=box.w<570?33.f:76.f;
    const auto left=box.right()-80-2*w;
    button(left,32,Part::first_members,Icon::previous,L"",L"第一屏",current>0);
    button(left+37,w,Part::previous_members,Icon::previous,L"上一屏",L"上一屏  ·  Page Up",current>0);
    button(left+42+w,w,Part::next_members,Icon::next,L"下一屏",L"下一屏  ·  Page Down",current+1<total);
    button(left+47+2*w,32,Part::last_members,Icon::next,L"",L"最后一屏",current+1<total);
    const auto range=count_text(page.first+1)+L" – "+count_text(page.first+page.tiles.size())+L" / "+count_text(count);
    const auto text_w=(std::min)(left-box.x-92,c.width(range,13,600)+6);
    c.text(range,{box.x+83,top,text_w,30},13,ink,600);
    Box track{box.x+text_w+91,top,left-box.x-text_w-101,30};
    if (total>1 && track.w>84) {
        const auto progress=count_text(current+1)+L" / "+count_text(total)+L" 屏";
        const float caption=c.width(progress,13,500)+7;
        if (track.w>caption+115) {
            c.text(progress,{track.right()-caption,top,caption,30},13,muted,500,Align::right);
            track.w-=caption+12;
        }
        const auto dx=static_cast<float>(current)/static_cast<float>(total-1)*(track.w-14);
        c.fill({track.x+7,track.cy()-2,track.w-14,4},stroke,2);
        if (dx>0) c.fill({track.x+7,track.cy()-2,dx,4},teal,2);
        c.circle(track.x+7+dx,track.cy(),hover_.part==Part::member_track?7.f:5.5f,teal);
        add(track,Part::member_track,L"点击或拖动跳到指定屏  ·  在树图上滚动翻屏");
    }
}

} // namespace spacesprint::ui
