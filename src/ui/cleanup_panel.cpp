#include "window.hpp"

#include <algorithm>
#include <cmath>
#include <string>

namespace spacesprint::ui {
namespace {
constexpr Color red = 0xba374b, amber = 0x9f591b;

}

bool Window::cleanup_footer() {
    auto& c = canvas_;
    const auto y = height_-53, center = y+26.5f;
    if (busy()) {
        const bool preparing = action_ == Action::preparing;
        const bool cancelled = task_->progress.cancel.load();
        const auto progress = task_->progress.processed.load();
        const auto& plan = task_->plan;
        const bool permanent = !preparing && plan.mode == cleanup::Mode::permanent;
        const auto color = permanent ? red : teal;
        const std::uint64_t total = preparing ? task_->selection_count :
            permanent ? plan.paths+plan.folders : plan.eligible;
        const bool finishing = !preparing && total && progress >= total;
        const auto title = cancelled ? L"正在停止后续任务…" : preparing ? L"正在核对选项与文件身份…" :
            finishing ? L"正在核对操作结果…" :
            permanent ? L"正在永久删除" : L"正在移入回收站";
        c.icon(preparing?Icon::list:permanent?Icon::erase:Icon::bin,34,center,21,color);
        c.text(title,{56,y+4,210,24},14,ink,600);
        c.text(compact_path(task_->root,29),{56,y+26,210,23},12,muted);
        if (total) {
            const Box track{272,center-3,width_-640,6};
            c.fill(track,0xe5ecee,3);
            const auto percent = (std::min)(1.f,static_cast<float>(progress)/static_cast<float>(total));
            c.fill({track.x,track.y,track.w*percent,6},color,3);
            c.text(count_text(progress)+L" / "+count_text(total),{track.right()+14,y,192,53},14,ink,500);
        }
        const Box stop{width_-141,y+9,119,35};
        if (!cancelled && !finishing) {
            c.fill(stop,hover_.part==Part::stop_cleanup ? 0xdbecea:0xedf4f4,6);
            c.icon(Icon::stop,stop.x+20,center,16,teal);
            c.text(L"停止任务",{stop.x+38,stop.y,80,35},14,teal,600);
            add(stop,Part::stop_cleanup);
        }
        return true;
    }
    if (!receipt_bar_ || !receipt_) return false;
    const auto& r = *receipt_;
    const bool any_error = r.failed || r.cancelled;
    const auto color = any_error ? amber : teal;
    const bool permanent = r.mode==cleanup::Mode::permanent;
    const auto title = (permanent?L"已永久删除 ":L"已移入回收站 ")+count_text(r.succeeded)+L" 项";
    std::wstring sub = time_text(r.elapsed_ms);
    if (r.failed) sub += L"   ·   失败 "+count_text(r.failed)+L" 项";
    if (r.cancelled) sub += L"   ·   未完成 "+count_text(r.cancelled)+L" 项";
    if (syncing_receipt_) sub += L"   ·   正在刷新占用…";
    else if (occupied_after_!=unknown)
        sub += L"   ·   扫描范围 "+size_text(occupied_before_)+L" → "+size_text(occupied_after_);
    else sub += L"   ·   本次未能核对占用";
    sub += L"   ·   卷可用空间 "+size_change(r.free_before,r.free_after);
    c.fill({0,y+1,width_,52},any_error?0xfff7ec:0xedf9f5);
    c.icon(any_error?Icon::warning:Icon::check,35,center,21,color,2);
    const float w = c.width(title,15,600)+8;
    c.text(title,{54,y,w,53},15,color,600);
    c.text(sub,{w+65,y,width_-w-265,53},13.5f,ink,400);
    const Box detail{width_-182,y+9,112,35};
    c.fill(detail,hover_.part==Part::receipt ? 0xcdece3:paper,6);
    c.border(detail.inset(.5f),0xc7e3db,6);
    c.text(L"查看结果",detail,14,teal,600,Align::center);
    add(detail,Part::receipt);
    small_button({width_-59,y+9,34,35},Part::dismiss,Icon::clear,L"收起清理结果",true);
    return true;
}

Box Window::panel_bounds() const {
    const float w = (std::min)(784.f,width_-72.f);
    const float h = (std::min)(555.f,height_-48.f);
    return {(width_-w)*.5f,(height_-h)*.5f,w,h};
}

void Window::cleanup_panel(bool interior) {
    auto& c = canvas_;
    const bool preview = action_==Action::preview;
    const auto* plan = preview ? &task_->plan : nullptr;
    const auto* report = preview ? nullptr : &*receipt_;
    const bool permanent = (preview?plan->mode:report->mode)==cleanup::Mode::permanent;
    const auto count = preview ? plan->items.size() : report->items.size();
    const auto active = preview ? plan->eligible : report->succeeded;
    const bool has_problem=preview ? plan->eligible<count : report->failed || report->cancelled;
    const bool retry = report && has_problem && report->root==root_;
    const auto color = preview ? (permanent?red:teal) : (has_problem ? amber:teal);
    const auto background = preview && permanent ? 0xffeff0u : !preview && has_problem ? 0xfff3e4u : 0xdff5edu;
    const auto icon = preview ? (permanent?Icon::erase:Icon::bin) : (has_problem?Icon::warning:Icon::check);
    const auto b = panel_bounds();
    const auto w = b.w;
    const auto x=b.x+28, y=b.y, right=b.right()-28, inner=w-56;
    std::erase_if(hits_, [](const Hit& target) {
        return target.part!=Part::close && target.part!=Part::minimize && target.part!=Part::maximize;
    });
    if (!interior) {
        c.fill({0,0,width_,height_},0x0a2836,0,.49f);
        c.fill({b.x-3,b.y+6,b.w+6,b.h+3},0x092134,18,.13f);
    }
    c.fill(b,paper,15);
    c.fill({x,y+24,48,48},background,12);
    c.icon(icon,x+24,y+48,27,color,1.8f);
    const auto title = preview ?
        (active ? (permanent?L"永久删除 ":L"移入回收站  ·  ")+count_text(active)+L" 项"+(permanent?L"？":L"")
                : std::wstring(L"没有可处理的项目")) :
        std::wstring(permanent?L"永久删除结果":L"回收站处理结果");
    c.text(title,{x+63,y+18,inner-116,35},22,ink,650);
    if (report && report->root!=root_) {
        c.text(compact_path(report->root,42),{x+300,y+19,inner-350,32},13,muted,500,Align::right);
    }
    std::wstring subtitle;
    if (preview) {
        subtitle = permanent ? L"跳过回收站，删除后无法撤销。请核对下方路径。" :
                               L"文件可从系统回收站还原。不能回收的项目会报告失败。";
        if (plan->collapsed) subtitle += L"   已合并 "+count_text(plan->collapsed)+L" 个重复项";
    } else {
        subtitle = L"顶层项目    成功 "+count_text(report->succeeded)+L" 项    ·    失败 "+count_text(report->failed)+
            L" 项    ·    未完成 "+count_text(report->cancelled)+L" 项";
    }
    c.text(subtitle,{x+63,y+51,inner-93,25},13.5f,permanent && preview?red:muted,500);
    small_button({right-31,y+21,34,34},Part::dismiss,Icon::clear,L"关闭",true);

    const Box summary{x,y+91,inner,76};
    c.fill(summary,0xf2f6f7,9);
    const float col=inner/4;
    const auto metric = [&](int index,const wchar_t* name,const std::wstring& text,Color fg=ink) {
        const auto left=x+index*col;
        if (index) c.line(left,summary.y+15,left,summary.bottom()-15,0xd8e3e5);
        c.text(name,{left+17,summary.y+9,col-26,22},12.5f,muted);
        c.text(text,{left+17,summary.y+31,col-26,35},18,fg,600);
    };
    if (preview) {
        metric(0,L"文件路径",count_text(plan->paths));
        metric(1,L"目录",count_text(plan->folders));
        metric(2,L"已选分配大小",size_text(plan->allocated));
        metric(3,permanent?L"预计释放上限":L"已知仍共享",
            size_text(permanent?plan->allocated-plan->shared:plan->shared),color);
    } else {
        metric(0,L"操作耗时",time_text(report->elapsed_ms));
        metric(1,L"刷新耗时",syncing_receipt_?L"刷新中":occupied_after_==unknown?L"未核对":
            time_text(static_cast<double>(refreshed_ms_)));
        metric(2,L"扫描范围占用变化",size_change(occupied_before_,occupied_after_));
        metric(3,L"卷可用空间变化",size_change(report->free_before,report->free_after),color);
    }

    const auto row_top = y+211;
    const auto list_bottom = b.bottom()-127;
    const auto row_h=43.f;
    const auto first_visible=page_*per_page_;
    per_page_=static_cast<std::size_t>((std::max)(1.f,std::floor((list_bottom-row_top)/row_h)));
    page_=problem_.value_or(first_visible)/per_page_;
    const auto pages=(std::max)(std::size_t{1},(count+per_page_-1)/per_page_);
    page_=(std::min)(page_,pages-1);
    auto subject = L"处理清单  ·  "+count_text(count)+L" 项";
    if (preview && plan->eligible<count) subject+=L"    跳过 "+count_text(count-plan->eligible)+L" 项";
    const float nav_width=pages>1?329.f:0.f;
    c.text(subject,{x,y+174,inner-nav_width-(has_problem?118.f:0.f),36},14,ink,600);
    if (has_problem) {
        const Box jump{right-nav_width-112,y+178,105,28};
        c.fill(jump,hover_.part==Part::next_problem?0xffe4bd:0xfff3e4,5);
        c.text(L"下一处异常  F3",jump,12.5f,amber,600,Align::center);
        add(jump,Part::next_problem);
    }
    if (pages>1) {
        const Box track{right-315,y+181,124,22};
        const auto progress=static_cast<float>(page_)/static_cast<float>(pages-1);
        c.fill({track.x,track.cy()-2,track.w,4},0xdde9e9,2);
        c.fill({track.x,track.cy()-2,track.w*progress,4},teal,2);
        c.circle(track.x+track.w*progress,track.cy(),hover_.part==Part::page_track?6.f:5.f,teal);
        add(track,Part::page_track,L"拖动快速翻页  ·  Home / End 跳到首尾",pages);
        small_button({right-176,y+178,28,28},Part::previous_page,Icon::previous,L"上一页",page_>0);
        small_button({right-26,y+178,28,28},Part::next_page,Icon::next,L"下一页",page_+1<pages);
        c.text(count_text(page_+1)+L" / "+count_text(pages),{right-148,y+174,122,36},13,muted,500,Align::center);
    }
    for (auto i=page_*per_page_;i<(std::min)(count,(page_+1)*per_page_);++i) {
        const auto top=row_top+static_cast<float>(i%per_page_)*row_h;
        const auto directory = preview ? plan->items[i].directory : report->items[i].target.directory;
        const auto status = preview ? HRESULT_FROM_WIN32(plan->items[i].error) : report->items[i].status;
        const bool ok = status==S_OK;
        std::wstring state;
        if (!ok) {
            state = cleanup::reason(status);
            if (!preview && report->items[i].applied)
                state = L"已处理 "+count_text(report->items[i].applied)+L" 项  ·  "+state;
        }
        else if (preview) state = directory ? count_text(plan->items[i].paths)+L" 个文件" : L"文件";
        else state = permanent?L"已永久删除":L"已移入回收站";
        const auto state_width=(std::min)((std::max)(107.f,c.width(state,13,500)+5),295.f);
        const auto path_width=inner-state_width-52;
        const Box line{x,top,inner,row_h};
        if (problem_==i) c.fill(line,0xfff1dc,5);
        else if (hover_.part==Part::manifest_row && hover_.index==i) c.fill(line,0xf2f8f7,5);
        c.line(x,top,right,top,0xe5edef);
        c.icon(directory?Icon::folder:Icon::file,x+11,top+row_h/2,19,ok?teal:amber,1.5f);
        auto name=preview ? plan->path(plan->items[i]) : report->items[i].target.path;
        if (!preview && !ok && !report->items[i].problem_path.empty()) name=report->items[i].problem_path;
        add(line,Part::manifest_row,name+L"\n"+state,i);
        if (c.width(name,14,500)>path_width)
            name=compact_path(name,static_cast<std::size_t>(path_width/8.f));
        c.text(name,{x+31,top,path_width,row_h},14,ink,500);
        c.text(state,{right-state_width,top,state_width,row_h},13,ok?(preview?muted:teal):red,500,Align::right);
    }

    const auto bottom=b.bottom();
    std::wstring line1,line2;
    if (preview) {
        line1 = permanent ? L"只删除已核对的清单内容。文件被替换、占用或新文件使目录非空时，将保留并报告。" :
                            L"按整个目录移入回收站，包括隐藏项和操作时目录内的新增项目。";
        line2 = permanent ? L"已知仍共享 "+size_text(plan->shared)+L"。范围外硬链接或未关闭的句柄可能使实际释放量更小。" :
                            L"回收站仍占用磁盘空间，清理后会重新统计所选扫描范围。";
        if (plan->unknown_sizes) line2+=L"   "+count_text(plan->unknown_sizes)+L" 项大小未知。";
    } else {
        line1 = occupied_after_!=unknown ? L"扫描范围的分配大小从 "+size_text(occupied_before_)+L" 变为 "+size_text(occupied_after_)+L"。" :
            syncing_receipt_?L"正在重新统计受影响的目录。":L"无法核对最新占用，请重新扫描。";
        line2 = L"卷可用空间是操作前后实测差值，可能受其他程序写入、回收站或仍存在的链接影响。";
    }
    c.text(line1,{x,bottom-122,inner,22},13,ink,500);
    c.text(line2,{x,bottom-101,inner,22},13,muted);
    c.line(b.x,bottom-70,b.right(),bottom-70,stroke);

    const Box copy{x,bottom-54,124,37};
    if (hover_.part==Part::copy_manifest) c.fill(copy,0xecf6f4,6);
    c.icon(Icon::copy,copy.x+12,copy.cy(),17,teal);
    const bool copying = clipboard_.pending() && clipboard_.manifest();
    const bool copied = notice_==L"已复制完整清单";
    c.text(copying?L"正在复制…":copied?L"已复制清单":L"复制完整清单",{x+29,copy.y,109,copy.h},13.5f,teal,600);
    if (!copying && !copied && clipboard_.manifest() && !notice_.empty())
        c.text(notice_,{copy.right()+5,copy.y,inner-copy.w-294,copy.h},13,amber);
    add(copy,Part::copy_manifest);
    const bool confirm = preview && active;
    const Box back{right-((confirm||retry)?273.f:100.f),bottom-54,100,37};
    c.fill(back,hover_.part==Part::dismiss ? 0xe8eff1:paper,6);
    c.border(back.inset(.5f),0xbccfd4,6);
    c.text(preview?L"取消":L"完成",back,14,ink,600,Align::center);
    add(back,Part::dismiss);
    if (confirm || retry) {
        const Box ok{right-160,bottom-54,160,37};
        const auto action=confirm ? Part::confirm_cleanup : Part::retry;
        const auto accent=retry?teal:color;
        c.fill(ok,hover_.part==action?mix(accent,navy,.18f):accent,6);
        c.text(retry?L"重新预览未完成项":permanent?L"确认永久删除":L"确认移入回收站",
               ok,14,paper,600,Align::center);
        add(ok,action);
    }
}
} // namespace spacesprint::ui
