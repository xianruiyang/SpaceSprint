#include "window.hpp"

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cwchar>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace spacesprint::ui {
namespace {
constexpr float margin = 22.f;
constexpr float gap = 16.f;
constexpr float bar_height = 64.f;

Box map_content_bounds(Box panel, bool others) {
    const float pager=others?40.f:0.f;
    return {panel.x+14,panel.y+66+pager,panel.w-28,panel.h-81-pager};
}

std::wstring short_status(const Frame& frame) {
    if (!frame.error.empty()) return frame.view?L"刷新失败":L"扫描失败";
    if (frame.scanning) return frame.local?L"正在刷新":L"扫描中";
    if (frame.cancelled) return frame.local?L"局部刷新已停止":L"已停止";
    if (frame.incomplete) return L"部分结果";
    if (frame.automatic) return L"已同步";
    return frame.local?L"局部刷新完成":L"扫描完成";
}

std::wstring detail_text(const Row& r, std::wstring_view path) {
    if (r.kind==Kind::shared) return L"共享硬链接   ·   多条路径引用同一文件";
    if (r.kind==Kind::others) return L"其他项目   ·   单击查看 "+count_text(r.members)+L" 项";
    if (r.kind==Kind::folder) {
        auto s=count_text(r.files)+L" 个文件  ·  "+count_text(r.folders)+L" 个目录";
        if (r.errors) s+=L"  ·  "+count_text(r.errors)+L" 项未读取";
        return s;
    }
    auto parent=relative_parent(r,path);
    return r.alias ? L"共享文件  ·  "+parent : parent;
}
}

void Window::add(Box box, Part part, std::wstring hint, std::size_t index) {
    hits_.push_back({box,part,{},index,std::move(hint)});
}

void Window::small_button(Box b, Part p, Icon icon, std::wstring hint, bool enabled) {
    if (enabled) {
        if (hover_.part==p) canvas_.fill(b,0xe1edee,6);
        add(b,p,std::move(hint));
    }
    canvas_.icon(icon,b.cx(),b.cy(),20,enabled ? 0x355361 : 0xacbdc4);
}

void Window::logo(float x,float y,float size) {
    auto& c=canvas_;
    const auto u=size/32;
    c.fill({x,y,14*u,32*u},0x5adcb3,3*u);
    c.fill({x+17*u,y,15*u,18*u},0xb9f1d8,3*u);
    c.fill({x+17*u,y+21*u,15*u,11*u},0x69bcea,3*u);
}

void Window::header() {
    auto& c=canvas_;
    c.fill({0,0,width_,bar_height},navy);
    logo(margin+2,17,30);
    const bool compact=width_<1100;
    c.text(L"SpaceSprint",{margin+43,0,145,62},compact?18.f:22.f,paper,650);
    const float start=compact?195.f:239.f;
    c.line(start-22,16,start-22,48,0x37515c);
    const float end=width_-(compact?151.f:175.f);
    const float pick_w=compact?44.f:114.f, scan_w=compact?42.f:115.f;
    const float location_w=(std::min)(530.f,end-start-pick_w-12-(root_.empty()?0.f:scan_w+131.f));
    const bool checking=shell_action_==FolderAction::resolve;
    address_box_={start,13,end-start-152,38};
    if (entering_path_) {
        c.fill(address_box_,paper,7);
        c.border(address_box_.inset(1),address_error_.empty()?mint:0xffb465,7,2);
        c.icon(Icon::folder,start+21,32,20,teal);
        add(address_box_,Part::address,L"粘贴文件夹路径，按 Enter 扫描，Esc 取消");
        const Box go{end-142,13,99,38};
        c.fill(go,hover_.part==Part::submit_address?0x8cface:mint,7);
        c.text(checking?L"检查中…":L"开始扫描",go,14,navy,600,Align::center);
        add(go,Part::submit_address,L"扫描输入的目录  ·  Enter");
        const Box cancel{end-38,13,38,38};
        if (hover_.part==Part::cancel_address) c.fill(cancel,0x305461,7);
        c.icon(Icon::clear,cancel.cx(),cancel.cy(),18,paper);
        add(cancel,Part::cancel_address,L"取消输入  ·  Esc");
    } else {
        const Box root_box{start,13,location_w,38};
        c.fill(root_box,hover_.part==Part::address ? 0x305461 : 0x223f4d,7);
        c.border(root_box.inset(.5f),0x3b5965,7);
        const Box dropdown{root_box.right()-38,13,38,38};
        if (hover_.part==Part::sources) c.fill(dropdown.inset(1),0x355563,6);
        c.icon(Icon::disk,root_box.x+21,32,21,0xcce4e8,1.5f);
        const auto location=root_.empty()?L"输入路径或选择磁盘":compact_path(root_,static_cast<std::size_t>((location_w-84)/7.6f));
        c.text(location,{root_box.x+40,12,location_w-84,39},15,0xe5f0f3,500);
        c.line(dropdown.x,22,dropdown.x,42,0x45616d);
        c.icon(Icon::down,dropdown.cx(),32,17,0xb5ced5,1.6f);
        add({start,13,location_w-38,38},Part::address,L"输入或粘贴目录路径  ·  Ctrl + L");
        add(dropdown,Part::sources,L"选择磁盘或本次打开的目录");
        const Box pick{root_box.right()+12,13,pick_w,38};
        c.fill(pick,hover_.part==Part::choose?0x8cface:mint,7);
        c.icon(Icon::browse,pick.x+22,31.5f,20,navy,1.6f);
        if (!compact) c.text(checking?L"检查中…":shell_action_==FolderAction::choose?L"打开中…":L"选择目录",
            {pick.x+38,12,pick.w-39,39},15,navy,600);
        add(pick,Part::choose,L"选择要扫描的文件夹  ·  Ctrl + O");
    }
    if (!entering_path_ && !root_.empty()) {
        const Box again{start+location_w+pick_w+22,13,scan_w,38};
        if (hover_.part==Part::scan) c.fill(again,0x2d4c59,7);
        c.border(again.inset(.5f),0x51707d,7);
        c.icon(frame_.scanning?Icon::stop:Icon::refresh,again.x+21,32,19,0xdef1f3);
        if (!compact) c.text(frame_.scanning?L"停止扫描":L"重新扫描",{again.x+38,12,again.w-39,39},15,paper,500);
        add(again,Part::scan,frame_.scanning ? L"取消后续读取，保留已扫描结果" : L"重新扫描根目录  ·  F5");
        const Box live{again.right()+13,14,108,36};
        const bool active=watching_ && !watch_error_ && !starting_watch_;
        const auto color=active?mint:watch_error_?0xffcc8au:0xb6c8d2u;
        const auto label=watch_error_?L"重新连接":!watching_?L"已暂停":
            frame_.cancelled?L"等待重扫":starting_watch_?L"连接中":L"实时更新";
        if (hover_.part==Part::watch) c.fill(live,0x264853,6);
        c.circle(live.x+16,live.cy(),7,mix(navy,color,.18f));
        c.circle(live.x+16,live.cy(),3.6f,color);
        c.text(label,{live.x+30,live.y,76,live.h},14,color,500);
        add(live,Part::watch,active?L"自动跟踪资源管理器中的增删、重命名和大小变化。单击暂停。":
                                   L"点击重新连接并同步目录内容");
    }
    const auto system = [&](Part p,Icon ico,float offset) {
        const Box b{width_-offset,0,46,63};
        if (hover_.part==p) c.fill(b,p==Part::close ? 0xd83c45:0x2a4956);
        c.icon(ico,b.cx(),b.cy(),17,paper,1.25f);
        add(b,p);
    };
    system(Part::minimize,Icon::minimize,138);
    system(Part::maximize,IsZoomed(hwnd_)?Icon::restore:Icon::maximize,92);
    system(Part::close,Icon::close,46);
    progress_line();
}

void Window::progress_line() {
    if (frame_.scanning) {
        auto& c=canvas_;
        const auto travel = static_cast<float>((GetTickCount64()-started_)%1800)/1800;
        c.clip({0,60,width_,4});
        c.fill({0,61,width_,3},0x2d515b);
        c.fill({travel*width_*1.26f-width_*.26f,61,width_*.26f,3},mint,1);
        c.unclip();
    }
}

void Window::toolbar() {
    auto& c=canvas_;
    constexpr float top=76, h=35;
    if (entering_path_ && !address_error_.empty()) {
        c.icon(Icon::warning,address_box_.x+20,top+17,18,0x9f591b);
        c.text(address_error_,{address_box_.x+39,top,address_box_.w-39,h},14,0x9f591b,500);
        return;
    }
    const auto* v=view();
    small_button({margin-3,top,32,h},Part::back,Icon::previous,L"后退  ·  Alt + ←",v && position_>0);
    small_button({margin+31,top,32,h},Part::next,Icon::next,L"前进  ·  Alt + →",v && position_+1<history_.size());
    small_button({margin+65,top,32,h},Part::up,Icon::up,L"上一级  ·  Backspace",
                 v && (v->trail.size()>1 || v->query.others_limit));
    c.line(131,82,131,105,0xd3dee1);
    auto status=show_sync_ ? L"正在同步" : short_status(frame_);
    const auto elapsed=frame_.scanning ? static_cast<double>(GetTickCount64()-started_) : v ? v->elapsed_ms:0;
    auto stat_text=frame_.scanning ?
        count_text(frame_.processed)+L" 个文件" : time_text(elapsed);
    if (frame_.automatic && !show_sync_ && frame_.error.empty() && !last_sync_.empty())
        stat_text=last_sync_;
    if (v && !frame_.scanning && (v->total.errors||v->total.reparse))
        stat_text+=L"  ·  跳过 "+count_text(v->total.reparse+v->total.errors);
    const auto label_w=c.width(status,14,600);
    const auto value_w=(std::min)(c.width(stat_text,14),(std::max)(0.f,width_-label_w-(v?766.f:405.f)));
    const Box stat{width_-margin-65-label_w-value_w,top,65+label_w+value_w,h};
    const auto status_color=frame_.incomplete || frame_.cancelled || !frame_.error.empty()?0xa5611du:teal;
    if (hover_.part==Part::details) c.fill(stat,0xe3eef0,6);
    if (v) add(stat,Part::details,frame_.automatic && !last_sync_.empty() ?
        L"当前目录最近一次统计变化  " + last_sync_ + L"    ·    点击查看扫描详情" : L"查看扫描详情和跳过项");
    c.circle(stat.x+11,stat.cy(),4,status_color);
    c.text(status,{stat.x+23,top,label_w+3,h},14,status_color,600);
    c.text(stat_text,{stat.x+label_w+34,top,value_w+3,h},14,muted);
    if (v) c.icon(Icon::details,stat.right()-11,stat.cy(),17,muted,1.4f);
    if (!v) {
        c.text(root_,{148,top,stat.x-164,h},15,ink,600);
        return;
    }
    float x=147;
    const bool refresh_here=v->directory && !frame_.scanning && !frame_.cancelled;
    const auto end=map_controls(stat.x-14)-(refresh_here ? 42.f:10.f);
    c.icon(Icon::folder,x+10,top+16,21,teal,1.6f);
    x+=29;
    const auto n=v->trail.size();
    std::vector<float> lengths;
    lengths.reserve(n);
    for (const auto& entry:v->trail)
        lengths.push_back((std::min)(c.width(entry.name,15,600)+16,235.f));
    std::size_t begin=n-1;
    float used=lengths.back();
    while (begin && used+lengths[begin-1]+20+(begin>1?52:0)<end-x) {
        --begin;
        used+=lengths[begin]+20;
    }
    if (begin) {
        const Box jump{x,top,32,h};
        if (hover_.part==Part::ancestors) c.fill(jump,0xe0ebed,5);
        c.icon(Icon::menu,x+16,top+17,19,muted);
        add(jump,Part::ancestors,L"浏览路径层级");
        c.icon(Icon::chevron,x+41,top+17,14,muted);
        x+=52;
    }
    for (std::size_t i=begin;i<n;++i) {
        const auto& r=v->trail[i];
        const Box b{x,top,(std::min)(lengths[i],end-x),h};
        const bool last=i+1==n;
        if (!last) {
            if (hover_.part==Part::crumb && hover_.index==i) c.fill(b,0xe1edee,5);
            hits_.push_back({b,Part::crumb,r,i,L"返回 "+r.path});
        }
        c.text(r.name,{x+6,top,b.w-11,h},15,last?ink:0x4a6673,last?600:400);
        x+=b.w;
        if (!last) { c.icon(Icon::chevron,x+10,top+17,14,0x8da3ac,1.4f); x+=20; }
    }
    if (refresh_here) small_button({x+3,top+2,30,31},Part::local,Icon::refresh,
                                  L"仅重新扫描当前目录  ·  Shift + F5",true);
}

void Window::map_panel(Box b) {
    auto& c=canvas_;
    const auto& v=*view();
    c.fill(b,paper,12);
    c.border(b.inset(.5f),stroke,12);
    const float x=b.x+20;
    const auto y=b.y+18;
    const bool others=v.query.others_limit!=0;
    const auto value=size_text(others ? v.member_bytes : quantity(v.scope.unique,v.query.sort));
    const auto width=c.width(value,28,650);
    const float right=b.right()-18;
    const bool tight=b.w<560;
    const float seg_w=b.w>670 ? 91.f:tight ? 47.f:72.f;
    const Box seg{right-2*seg_w-6,y,2*seg_w+6,36};
    c.fill(seg,0xeef3f5,7);
    const auto segment=[&](float p,Part part,const wchar_t* text,bool active) {
        const Box s{p,y+3,seg_w,30};
        if (active) { c.fill(s,paper,5); c.border(s.inset(.5f),0xd5e0e3,5); }
        else if(hover_.part==part) c.fill(s,0xe0ecee,5);
        c.text(text,s,13,active ? teal:muted,active?600:400,Align::center);
        add(s,part,part==Part::allocated?L"按文件系统分配的大小排列":L"按文件逻辑长度排列");
    };
    segment(seg.x+3,Part::allocated,tight?L"分配":L"分配大小",v.query.sort==SortBy::allocated);
    segment(seg.x+3+seg_w,Part::logical,tight?L"逻辑":L"逻辑大小",v.query.sort==SortBy::logical);
    const auto detail_x=x+width+15;
    const float button_w=b.w>=740 ? 94.f:tight ? 44.f:71.f;
    const float subtract_w=b.w>=740 ? 82.f:58.f;
    const Box subtract{seg.x-subtract_w-10,y,subtract_w,36};
    const Box invert{subtract.x-button_w-5,y,button_w,36};
    const Box multi{invert.x-button_w-5,y,button_w,36};
    const auto mode_button=[&](Box bounds,Part part,MapMode mode,const wchar_t* label,const wchar_t* hint) {
        const bool on=map_mode_==mode;
        const bool removing=mode==MapMode::subtract;
        const auto accent=removing?0x99460b:teal;
        const auto fg=on?paper:accent;
        add(bounds,part,hint);
        const auto bg=removing?(hover_.part==part?0xffe3c1:0xfff1df):(hover_.part==part?0xd6eee7:0xeaf6f2);
        c.fill(bounds,on?accent:bg,6);
        if (bounds.w>80) {
            const Box mark{bounds.x+10,y+10,16,16};
            c.border(mark.inset(.75f),fg,3,1.5f);
            if (mode==MapMode::append) c.icon(Icon::check,mark.cx(),mark.cy(),13,fg,1.8f);
            else if (removing) c.line(mark.cx()-4,mark.cy(),mark.cx()+4,mark.cy(),fg,1.8f);
            else c.fill({mark.x+3,mark.y+3,5,10},fg,1);
            bounds.x+=23; bounds.w-=23;
        }
        c.text(label,bounds,13,fg,600,Align::center);
    };
    mode_button(multi,Part::map_multi,MapMode::append,button_w>60?L"图上多选":L"多选",
        map_mode_==MapMode::append?L"退出图上多选，保留勾选  ·  Esc":L"单击色块增减，拖框追加  ·  Shift 拖框追加");
    mode_button(invert,Part::map_invert,MapMode::invert,button_w>60?L"框内反选":L"反选",
        map_mode_==MapMode::invert?L"退出框内反选，保留勾选  ·  Esc":L"拖框切换框内每一项，框外不变  ·  Ctrl 拖框反选");
    mode_button(subtract,Part::map_subtract,MapMode::subtract,L"只取消",
        map_mode_==MapMode::subtract?L"退出只取消模式，保留其余勾选  ·  Esc":L"只取消框内已勾选的项目  ·  Ctrl + Shift 拖框");
    const auto detail_w=multi.x-detail_x-6;
    auto files=others ? std::wstring(L"其他项目") : count_text(v.scope.paths)+L" 个文件";
    auto folders=others ? count_text(v.matches)+(v.query.filter.empty()?L" 项":L" 项匹配") :
                          count_text(v.scope.folders)+L" 个目录";
    const bool stacked=detail_w<108;
    if (stacked) c.text(value,{x,y-8,multi.x-x-6,31},23,ink,650);
    else c.text(value,{x,y-4,width+4,42},28,ink,650);
    if (stacked) {
        if (!others) {
            files=count_text(v.scope.paths)+L" 文件";
            folders=count_text(v.scope.folders)+L" 目录";
        }
        c.text(files+L" · "+folders,{x,y+20,multi.x-x-6,21},12,muted);
    } else if (c.width(files+L"  ·  "+folders,14)<detail_w) {
        c.text(files+L"  ·  "+folders,{detail_x,y+1,detail_w,37},14,muted);
    } else {
        c.text(files,{detail_x,y-1,detail_w,20},12,muted);
        c.text(folders,{detail_x,y+17,detail_w,20},12,muted);
    }
    const auto& members=map_layout_.visible;
    const auto drawing=map_box_;
    if (others) member_bar();
    if (!members.tiles.empty()) {
        map_contents();
    } else {
        c.fill(drawing.inset(2),0xf5f8f9,8);
        c.icon(Icon::folder,drawing.cx(),drawing.cy()-37,44,0x89aaa9,2);
        const bool empty=!v.scope.paths && !v.scope.folders;
        auto msg=others && !v.query.filter.empty()?L"没有匹配的项目":
            frame_.scanning?L"正在统计目录大小…":others?L"此图块已无其他项目":v.scope.errors?L"此目录未能完整读取":
            empty ? L"此目录为空" : L"当前口径下没有独占空间";
        c.text(msg,{drawing.x,drawing.cy()-5,drawing.w,30},17,ink,600,Align::center);
        if (!frame_.scanning && !others) {
            const Box current{drawing.cx()-86,drawing.cy()+38,172,36};
            c.fill(current,0xe1f3ee,6);
            c.text(L"查看目录明细",current,14,teal,600,Align::center);
            add(current,Part::current);
        }
    }
}

void Window::map_contents() {
    add(map_box_,Part::map_area,hand_mode_?L"拖动平移  ·  Esc 返回框选":
        L"拖动框选  ·  Ctrl 反选  ·  Shift 追加  ·  Ctrl + Shift 只取消");
    draw_treemap(canvas_,*view(),map_layout_.visible,map_box_,hits_,hover_,focus_?focus_->path:std::wstring{},
                 marks_,map_drag_ && map_drag_->active?map_drag_->mode:map_mode_,viewport_,
                 map_drag_?&*map_drag_:nullptr);
    map_scrollbars();
    if (map_drag_ && map_drag_->active) draw_map_drag();
}

void Window::draw_map_drag() {
    const auto& drag=*map_drag_;
    const bool subtract=drag.mode==MapMode::subtract;
    auto& c=canvas_;
    c.clip(map_box_);
    std::size_t count=0,removed=0,retained=0;
    for (const auto& h:hits_) {
        const auto effect=drag.effect(h,marks_);
        if (effect==MapDrag::Effect::none) continue;
        if (effect==MapDrag::Effect::unmark) ++removed; else ++count;
        const bool keep=drag.mode==MapMode::replace && marks_.contains(h.row);
        if (keep) ++retained;
        draw_map_effect(c,h,effect,!keep);
    }
    auto box=drag.area;
    box.w=(std::max)(1.f,box.w);
    box.h=(std::max)(1.f,box.h);
    c.fill(box,subtract?0xffb14d:0x28d6b0,0,subtract?.08f:.14f);
    c.border(box,paper,0,3);
    c.border(box,subtract?0x99460b:teal,0,1.5f);
    const bool replace=drag.mode==MapMode::replace && count;
    const auto after=replace ? count : marks_.size()+count-removed;
    auto label=subtract ? L"取消 "+count_text(removed)+L" 项" : drag.mode==MapMode::invert ?
        L"反选   +"+count_text(count)+L"   −"+count_text(removed) :
        (drag.mode==MapMode::append?L"追加 ":L"框选 ")+count_text(count)+L" 项";
    if (replace && !marks_.empty()) {
        label=L"替换   +"+count_text(count-retained)+L"   −"+count_text(marks_.size()-retained);
    }
    if (!count && !removed) label=L"未改变勾选";
    if (!replace || !marks_.empty()) label+=L"   ·   松开后 "+count_text(after)+L" 项";
    const float w=c.width(label,13,600)+24;
    const auto edge_x=drag.start_x==box.x ? box.right() : box.x;
    const auto edge_y=drag.start_y==box.y ? box.bottom() : box.y;
    const float x=edge_x+w+12>map_box_.right()?edge_x-w-10:edge_x+10;
    const float y=edge_y+42>map_box_.bottom()?edge_y-40:edge_y+10;
    const Box badge{(std::max)(map_box_.x,x),(std::max)(map_box_.y,y),w,30};
    c.fill(badge,subtract?0x853b08:navy,6);
    c.text(label,badge,13,paper,600,Align::center);
    c.unclip();
}

void Window::list_panel(Box b) {
    auto& c=canvas_;
    const auto& v=*view();
    const bool ranking=v.query.ranking;
    const bool others=v.query.others_limit!=0;
    c.fill(b,paper,12);
    c.border(b.inset(.5f),stroke,12);
    const auto tab=[&](float x,float width,Part action,const wchar_t* name,Icon icon,bool active) {
        const Box bounds{x,b.y+3,width,48};
        const auto fg=active ? ink : hover_.part==action ? teal:muted;
        c.icon(icon,x+11,b.y+27,19,active?teal:fg,1.7f);
        c.text(name,{x+28,b.y+2,width-21,49},16,fg,active?650:400);
        if (active) c.fill({x,b.y+51,width,3},teal,1.5f);
        add(bounds,action,action==Part::ranking ? L"当前目录及子目录中最大的 100 个文件":L"直属文件夹和文件，包含空目录");
    };
    c.line(b.x+1,b.y+53,b.right()-1,b.y+53,stroke);
    tab(b.x+17,112,Part::ranking,L"大文件排行",Icon::list,ranking);
    tab(b.x+152,96,Part::current,L"当前目录",Icon::folder,!ranking && !others);
    c.text(ranking && v.matches>v.row_count()?L"前 100 项":count_text(v.matches)+L" 项",
        {b.x+251,b.y+2,b.w-269,49},13,muted,400,Align::right);

    search_box_={b.x+16,b.y+68,b.w-32,36};
    const bool active=GetFocus()==edit_;
    c.fill(search_box_,paper,6);
    c.border(search_box_.inset(.5f),active?teal:0xcddade,6,active?1.6f:1);
    c.icon(Icon::search,search_box_.x+18,search_box_.cy(),18,muted,1.55f);
    add(search_box_,Part::search,L"多个条件用空格分隔  ·  Ctrl + F");
    if (!filter_.empty()) {
        const Box x{search_box_.right()-33,search_box_.y,32,36};
        c.icon(Icon::clear,x.cx(),x.cy(),16,hover_.part==Part::clear_search?teal:muted);
        add(x,Part::clear_search,L"清空筛选  ·  Esc");
    } else {
        c.text(L"/",{search_box_.right()-32,search_box_.y,28,36},15,0x8397a0,500,Align::center);
    }
    if (others) {
        c.text(L"其他项目",{b.x+20,b.y+109,76,31},14,teal,650);
        c.text(L"滚动浏览全部",{b.x+94,b.y+109,b.w-228,31},12,muted);
    } else c.text(ranking?L"文件名 / 所在目录":L"名称 / 内容",{b.x+20,b.y+109,b.w-154,31},12,muted);
    c.text(v.query.sort==SortBy::allocated?L"分配大小":L"逻辑大小",
        {b.right()-130,b.y+109,91,31},12,muted,500,Align::right);
    c.icon(Icon::arrow_down,b.right()-27,b.y+124.5f,14,muted,1.55f);
    list_box_={b.x+6,b.y+140,b.w-12,b.h-149};
    const float capacity=(std::max)(1.f,std::floor(list_box_.h/55.f));
    const auto new_height=list_box_.h/capacity;
    if (new_height!=item_height_ && item_height_>0) scroll_=scroll_/item_height_*new_height;
    item_height_=new_height;
    const auto count=v.row_count();
    const auto total=static_cast<float>(count)*item_height_;
    max_scroll_=(std::max)(0.f,total-list_box_.h);
    scroll_=std::clamp(scroll_,0.f,max_scroll_);
    const auto first=static_cast<std::size_t>(others?std::round(scroll_/item_height_):scroll_/item_height_);
    if (others) {
        const auto rows=static_cast<std::size_t>(capacity);
        const auto step=MapLayout::page_capacity(map_box_,rows);
        // The list scrolls continuously. A directly targeted row wins over
        // its first visible neighbor when the list straddles two map pages.
        if (member_anchor_ && (*member_anchor_<first || *member_anchor_>=first+rows || *member_anchor_>=count))
            member_anchor_.reset();
        const auto anchor=member_anchor_.value_or(count && first+rows>=count?count-1:first);
        map_layout_.show_members(frame_.view,viewport_.layout(map_box_),anchor,step);
    }
    if (!count) {
        const auto y=list_box_.cy();
        c.icon(Icon::search,b.cx(),y-40,35,0x94acb5,2.1f);
        c.text(v.query.filter.empty()? (frame_.scanning ? L"等待文件数据…" : others ? L"此图块已无其他项目" : L"此处没有文件") : L"没有匹配的项目",
            {b.x,y-9,b.w,28},16,ink,600,Align::center);
        if (!v.query.filter.empty()) {
            const Box clear{b.cx()-55,y+27,110,34};
            c.fill(clear,0xe4f4ee,5);
            c.text(L"清空筛选",clear,14,teal,600,Align::center);
            add(clear,Part::clear_search);
        }
        return;
    }
    c.clip(list_box_);
    // Snap only the displayed group slice. Keep the raw scroll distance so
    // high-resolution wheel events and scrollbar drags continue to accumulate.
    const auto end=others?(std::min)(count,first+static_cast<std::size_t>(capacity)):count;
    const auto highest=quantity(v.row_at(0).size,v.query.sort);
    for (auto i=first;i<end;++i) {
        const float y=list_box_.y+(others?static_cast<float>(i-first)*item_height_:
            static_cast<float>(i)*item_height_-scroll_);
        if (y>=list_box_.bottom()-.1f) break;
        auto r=v.row_at(i);
        const Box row{list_box_.x+1,y,list_box_.w-6,item_height_};
        const auto top=(std::max)(y,list_box_.y), bottom=(std::min)(row.bottom(),list_box_.bottom());
        const bool hot=(hover_.part==Part::list_item||hover_.part==Part::mark)&&hover_.row.path==r.path;
        const bool focused=focus_ && focus_->path==r.path;
        const bool marked=marks_.contains(r);
        const bool on_map=hover_.part==Part::tile || hover_.part==Part::tile_mark || hover_.part==Part::group_entry;
        const bool parent_hot=on_map && hover_.row.kind==Kind::folder && within(r.path,hover_.row.path);
        const bool file_hot=on_map && hover_.row.path==r.path;
        const auto base=others?group_color(i):path_color(map_layout_.visible.tiles,r);
        if (focused || marked || hot || file_hot || parent_hot) {
            c.fill(row.inset(1),focused || marked ? 0xe1f4ed : mix(base,paper,hot?.905f:.947f),6);
            if(focused) c.fill({row.x+2,y+8,3,row.h-16},teal,1.5f);
        } else if(i>first) c.line(b.x+18,y,b.right()-19,y,0xeff3f5);
        hits_.push_back({{row.x,top,row.w,bottom-top},Part::list_item,r,i,{}});
        const Box number{b.x+14,row.cy()-14,28,28};
        if (marked||hot) {
            c.fill(number.inset(5),marked ? teal:paper,4);
            c.border(number.inset(5.5f),marked?teal:0x98b2b5,3.5f,1.2f);
            if (marked) c.icon(Icon::check,number.cx(),number.cy(),16,paper,2);
            hits_.push_back({{number.x,top,number.w,bottom-top},Part::mark,r,i,L"加入或移出选择"});
        } else if (ranking) {
            const auto tag=(i<9?L"0"+std::to_wstring(i+1):std::to_wstring(i+1));
            c.text(tag,number,13,i<3?teal:0x8499a4,600,Align::center);
        } else c.icon(r.kind==Kind::folder?Icon::folder:Icon::file,number.cx(),number.cy(),21,base);
        const float left=b.x+53;
        const float right=b.right()-21;
        const float bar_width= (std::min)(88.f, b.w*.22f);
        const auto name_w=right-left-bar_width-13;
        c.text(r.name,{left,row.cy()-23,name_w,24},14.5f,ink,600);
        auto sub=detail_text(r,v.location);
        if (others) {
            const auto number_text=L"第 "+count_text(i+1)+L" 项";
            sub=r.kind==Kind::folder?number_text+L"  ·  "+sub:number_text;
        }
        c.text(compact_path(sub,static_cast<std::size_t>(name_w/6.6f)),
               {left,row.cy()+1,name_w,21},12.5f,muted);
        const auto amount=quantity(r.size,v.query.sort);
        c.text(size_text(amount),{right-bar_width-8,row.cy()-22,bar_width+8,23},14,ink,600,Align::right);
        c.fill({right-bar_width,row.cy()+10,bar_width,4},0xe7eef0,2);
        if (highest && highest!=unknown && amount && amount!=unknown) {
            const auto len=(std::max)(3.f,static_cast<float>(static_cast<double>(amount)/static_cast<double>(highest))*bar_width);
            c.fill({right-bar_width,row.cy()+10,len,4},base,2);
        }
    }
    c.unclip();
    if (max_scroll_>.5f) {
        track_={b.right()-11,list_box_.y,10,list_box_.h};
        const auto height=(std::max)(32.f,list_box_.h*list_box_.h/total);
        thumb_={track_.x,track_.y+(track_.h-height)*scroll_/max_scroll_,track_.w,height};
        c.fill({thumb_.x+2,thumb_.y,5,thumb_.h},dragging_||hover_.part==Part::scroll?0x78969e:0xc0cfd5,3);
        add(track_,Part::scroll);
    }
}

void Window::footer() {
    auto& c=canvas_;
    const float y=height_-53;
    c.fill({0,y,width_,53},paper);
    c.line(0,y+.5f,width_,y+.5f,stroke);
    if (cleanup_footer()) return;
    const auto center=y+26.5f;
    float right=width_-margin;
    const auto control=[&](Part part,Icon icon,const std::wstring& name,float w) {
        const Box box{right-w,y+10,w,33};
        if (hover_.part==part) c.fill(box,0xe7f2f0,5);
        c.icon(icon,box.x+15,center,17,teal,1.5f);
        c.text(name,{box.x+30,box.y,w-30,box.h},13,teal,600);
        add(box,part);
        right-=w+7;
    };
    if (view()) {
        const bool ready=(focus_ || !marks_.empty()) && frame_.snapshot;
        const auto action=[&](Part part,Icon icon,const wchar_t* text,float w,bool danger) {
            const Box bounds{right-w,y+9,w,35};
            const bool hot=hover_.part==part;
            const Color fg=!ready?0x8ca0a9:danger?0xb23649:paper;
            c.fill(bounds,!ready?0xf3f6f7:danger?(hot?0xffe2e4:0xfff5f5):(hot?0x076052:teal),6);
            if (!ready || danger) c.border(bounds.inset(.5f),ready?0xf3c9ca:0xdce5e9,6);
            c.icon(icon,bounds.x+19,bounds.cy(),18,fg,1.45f);
            c.text(text,{bounds.x+34,bounds.y,w-35,bounds.h},14,fg,600);
            if (ready) add(bounds,part,danger?L"预览永久删除  ·  Shift + Delete  ·  无法撤销":L"预览移入系统回收站  ·  Delete");
            right-=w+9;
        };
        action(Part::permanent,Icon::erase,L"永久删除",103,true);
        action(Part::recycle,Icon::bin,L"移入回收站",119,false);
        right-=6;
    }
    if (!marks_.empty()) {
        control(Part::clear_selection,Icon::clear,L"清空",65);
        control(Part::copy,Icon::copy,L"复制所选路径",119);
        c.text(L"已选 "+count_text(marks_.size())+L" 项",{right-120,y,110,53},14,teal,600,Align::right);
        right-=128;
    } else if (focus_) {
        control(Part::locate,Icon::locate,L"资源管理器",105);
        control(Part::copy,Icon::copy,L"复制路径",91);
    } else {
        control(Part::help,Icon::details,L"使用帮助",92);
    }
    if (receipt_) control(Part::receipt,Icon::list,L"清理记录",95);
    std::wstring label;
    Color color=muted;
    Icon symbol=Icon::details;
    if (!modal() && clipboard_.pending()) {
        label=clipboard_.manifest()?L"正在复制清单…":L"正在复制所选路径…";
        color=teal; symbol=Icon::copy;
    } else if (!modal() && !notice_.empty()) {
        label=notice_; symbol=notice_icon_; color=symbol==Icon::warning?0x9f591b:teal;
    } else if (!modal() && (hand_mode_ || pan_)) {
        label=L"平移树图    ·    拖动查看其他区域    ·    Esc 退出    ·    Ctrl + 0 恢复全图";
        color=teal;
    } else if (!modal() && hover_.part==Part::tile_mark) {
        label=marks_.contains(hover_.row)?L"取消勾选  ·  ":L"勾选  ·  ";
        label+=hover_.row.name;
        color=teal;
    } else if (!modal() && !hover_.hint.empty()) {
        label=hover_.hint;
    } else if (view()) {
        const auto* active=(hover_.part==Part::tile||hover_.part==Part::list_item) ? &hover_.row :
            focus_ ? &*focus_:nullptr;
        if (active) {
            symbol=active->kind==Kind::file?Icon::file:Icon::folder;
            auto size=size_text(quantity(active->size,view()->query.sort));
            const auto cap=(std::max)(20.f,(right-188)/7.8f);
            label=(active->path.empty() ? detail_text(*active,view()->location) :
                   compact_path(active->path,static_cast<std::size_t>(cap)))+L"    ·    "+size;
            color=ink;
        } else {
            label=map_mode_==MapMode::subtract ? (right<420?L"只取消勾选 · Esc 退出":L"只取消    ·    点选或拖框取消勾选    ·    框住标题取消目录勾选    ·    Esc 退出") :
                map_mode_==MapMode::invert ? (right<370?L"拖框反选 · Esc 退出":L"框内反选    ·    绿色 ＋ 选中    ·    橙色 − 取消    ·    Esc 退出") :
                map_mode_==MapMode::append ? (right<370?L"拖框追加 · Ctrl 反选":L"图上多选    ·    拖框追加    ·    Ctrl 拖框反选    ·    Esc 退出") :
                right<310 ? L"Ctrl 拖框反选 · Shift 追加" :
                view()->query.others_limit ? L"图上滚轮翻屏    ·    Ctrl + 滚轮缩放    ·    右侧滚动浏览全部" :
                viewport_.level ? L"滚轮缩放    ·    中键拖动平移    ·    Ctrl + 0 恢复全图    ·    左键框选" :
                L"滚轮缩放    ·    拖动框选    ·    Ctrl 反选    ·    Shift 追加    ·    Ctrl + Shift 只取消";
            symbol=Icon::crosshair;
        }
    } else label=L"拖入文件夹开始扫描    ·    执行清理前会显示确认清单";
    c.icon(symbol,margin+10,center,19,color,1.5f);
    c.text(label,{margin+29,y,right-margin-40,53},13.5f,color,400);
}

void Window::start_page() {
    auto& c=canvas_;
    const auto left=width_*.5f-305;
    const auto top=height_*.48f-123;
    const Box panel{left,top,610,255};
    c.fill(panel,paper,14);
    c.border(panel.inset(.5f),stroke,14);
    const bool failed=!frame_.error.empty();
    c.fill({panel.cx()-30,top+28,60,60},failed?0xffeddc:0xe1f5ef,15);
    c.icon(failed?Icon::warning:Icon::folder,panel.cx(),top+58,33,failed?0xa35922:teal,2);
    const auto title=failed?L"无法扫描此目录":frame_.scanning?L"正在读取目录…":L"查看哪些文件占用了空间";
    c.text(title,{left,top+94,610,40},24,ink,650,Align::center);
    auto note=failed?frame_.error:frame_.scanning?compact_path(root_,70):
        L"拖入文件夹，或按 Ctrl + L 粘贴目录路径";
    c.text(note,{left+20,top+132,570,29},15,muted,400,Align::center);
    if (!frame_.scanning) {
        const Box pick{left+157,top+182,145,43};
        const Box disk{left+314,top+182,138,43};
        c.fill(pick,hover_.part==Part::choose?0x066856:teal,7);
        c.icon(Icon::folder,pick.x+25,pick.cy(),20,paper);
        c.text(L"选择文件夹",{pick.x+44,pick.y,96,pick.h},15,paper,600);
        add(pick,Part::choose,L"选择要扫描的文件夹  ·  Ctrl + O");
        c.fill(disk,hover_.part==Part::sources?0xe1eeee:paper,7);
        c.border(disk,0xbad0d3,7);
        c.text(L"选择磁盘",{disk.x+8,disk.y,95,disk.h},15,teal,600,Align::center);
        c.icon(Icon::down,disk.right()-25,disk.cy(),17,teal);
        add(disk,Part::sources,L"选择本地磁盘");
    }
}

void Window::paint(HDC dc, const RECT* dirty) {
    RECT client{};
    GetClientRect(hwnd_,&client);
    if (client.right<=0 || client.bottom<=0 || !dc || IsIconic(hwnd_)) return;
    width_=client.right/scale_;
    height_=client.bottom/scale_;
    // Copy notifications, progress and paging change only an opaque area.
    // If any other damage has coalesced with that request, paint normally.
    if (dirty && !hits_.empty()) {
        if (((map_drag_ && map_drag_->active) || pan_) && view() && !modal()) {
            const auto area=map_rect();
            if (EqualRect(dirty,&area)) {
                // Reuse the full map page, including items below the list viewport.
                std::erase_if(hits_,[](const Hit& h) {
                    return h.part==Part::map_horizontal || h.part==Part::map_vertical ||
                        h.part==Part::map_area || h.part==Part::tile ||
                        h.part==Part::tile_mark || h.part==Part::group_entry;
                });
                canvas_.begin(dc,area,scale_);
                canvas_.fill(map_box_.inset(viewport_.level?-12.f:-2.f),paper);
                map_contents();
                canvas_.end();
                return;
            }
        }
        const auto list_area=list_rect();
        if (view() && !modal() && !view()->query.others_limit && EqualRect(dirty,&list_area)) {
            // A wheel/drag step changes only list rows and their hit targets.
            // The map, breadcrumb trail and footer retain their last frame.
            const auto b=list_panel_box_;
            std::erase_if(hits_,[&](const Hit& h){ return b.contains(h.bounds.cx(),h.bounds.cy()); });
            canvas_.begin(dc,list_area,scale_);
            list_panel(b);
            canvas_.end();
            return;
        }
        const auto progress_area=progress_rect();
        if (frame_.scanning && !modal() && EqualRect(dirty,&progress_area)) {
            std::erase_if(hits_,[](const Hit& h){ return h.bounds.y>=64 && h.bounds.y<118; });
            canvas_.begin(dc,progress_area,scale_);
            canvas_.fill({0,60,width_,4},navy);
            progress_line();
            if (view() || !address_error_.empty()) toolbar();
            canvas_.end();
            return;
        }
        const auto area = status_rect();
        if (EqualRect(dirty,&area)) {
            canvas_.begin(dc,area,scale_);
            if (modal()) cleanup_panel(true);
            else {
                std::erase_if(hits_,[&](const Hit& hit){ return hit.bounds.y >= height_-53; });
                footer();
            }
            canvas_.end();
            return;
        }
    }
    hits_.clear();
    canvas_.begin(dc,client,scale_);
    header();
    if (view()) {
        const auto default_width=std::clamp(width_*.338f,348.f,530.f);
        const float right_w=preferred_list_width_>0?std::clamp(preferred_list_width_,348.f,
            (std::max)(348.f,width_-2*margin-gap-450.f)):default_width;
        const float body_height=height_-126-71;
        const Box map{margin,124,width_-2*margin-gap-right_w,body_height};
        map_box_=map_content_bounds(map,view()->query.others_limit!=0);
        if (!view()->query.others_limit) map_layout_.fit(*view(),viewport_.layout(map_box_));
        list_panel_box_={map.right()+gap,map.y,right_w,body_height};
        const Box divider{map.right()+1,map.y,gap-2,body_height};
        const bool hot=resizing_list_ || hover_.part==Part::divider;
        if (hot) canvas_.fill({divider.cx()-1,divider.y+12,2,divider.h-24},0xb5d8d2,1);
        canvas_.fill({divider.cx()-2,divider.cy()-22,4,44},hot?teal:0xbccfd5,2);
        add(divider,Part::divider,L"拖动调整列表宽度，双击恢复默认宽度");
        list_panel(list_panel_box_);
        toolbar();
        map_panel(map);
    } else {
        map_layout_={};
        if (!address_error_.empty()) toolbar();
        start_page();
    }
    footer();
    if (modal()) cleanup_panel();
    canvas_.end();
    layout_edit();
}

} // namespace spacesprint::ui
