#pragma once

#include "canvas.hpp"
#include "clipboard.hpp"
#include "components.hpp"
#include "folder_picker.hpp"
#include "folder_watch.hpp"
#include "scan_session.hpp"
#include "../cleanup.hpp"

#include <Windows.h>

#include <cstddef>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace spacesprint::ui {

inline constexpr UINT cleanup_ready = WM_APP + 46;
inline constexpr UINT_PTR live_timer = 6, cleanup_timer = 7, close_timer = 8;
inline constexpr UINT_PTR sync_timer = 9;
inline constexpr UINT_PTR tip_timer = 5;

struct CleanupTask {
    cleanup::Progress progress;
    std::wstring root;
    std::size_t selection_count = 0;
    cleanup::Plan plan;
    cleanup::Report result;
    std::wstring failure;
    std::jthread worker;
};

class Window {
public:
    int run(HINSTANCE instance, int show, std::wstring root);

private:
    HWND hwnd_{}, edit_{}, address_{}, tooltip_{};
    HFONT font_{};
    HINSTANCE instance_{};
    float scale_ = 1, width_ = 0, height_ = 0;
    Canvas canvas_;
    std::unique_ptr<ScanSession> session_;
    std::unique_ptr<FolderPicker> picker_;
    std::unique_ptr<FolderWatch> watcher_;
    Frame frame_;
    Query query_;
    std::wstring root_;
    std::vector<std::wstring> recent_;
    bool entering_path_ = false, discard_resolution_ = false;
    std::wstring tip_text_;
    struct HistoryEntry {
        Query query;
        float first_row = 0;
        std::optional<float> unfiltered;
        MapViewport viewport;
        std::optional<std::size_t> member;
    };
    std::vector<HistoryEntry> history_;
    std::optional<float> restore_scroll_;
    std::size_t position_ = 0;
    std::vector<Hit> hits_;
    Hit hover_, press_;
    std::optional<Row> focus_, range_anchor_;
    enum class ResultAction { none, first, all };
    ResultAction pending_result_ = ResultAction::none;
    std::optional<float> filter_origin_;
    Selection marks_;
    MapMode map_mode_ = MapMode::replace;
    std::optional<MapDrag> map_drag_;
    Box map_box_{};
    MapLayout map_layout_;
    MapViewport viewport_;
    struct PanDrag { MapViewport origin; float start_x, start_y; bool middle; Part grip; };
    std::optional<PanDrag> pan_;
    std::optional<Selection> undo_marks_;
    std::optional<std::size_t> member_anchor_;
    bool hand_mode_=false, restore_map_=false;
    int zoom_wheel_=0, member_wheel_=0;
    std::wstring filter_;
    std::wstring caption_;
    std::wstring notice_;
    Icon notice_icon_ = Icon::details;
    std::wstring address_error_;
    std::wstring reveal_;
    Box address_box_{}, search_box_{}, list_box_{}, thumb_{}, track_{}, list_panel_box_{};
    float scroll_ = 0, max_scroll_ = 0;
    float item_height_ = 62;
    float drag_y_ = 0, drag_scroll_ = 0;
    float preferred_list_width_ = 0, divider_grab_ = 0;
    bool resizing_list_ = false;
    bool dragging_ = false, down_ = false, tracking_ = false, editing_ = false;
    bool awaiting_ = false, menu_ = false;
    ULONGLONG stable_until_ = 0;
    ULONGLONG started_ = 0;
    ULONGLONG notice_until_ = 0;
    int paint_failures_ = 0;
    FolderAction shell_action_ = FolderAction::idle;
    bool closing_ = false, watching_ = true, starting_watch_ = false;
    bool updating_ = false, updating_rename_ = false, syncing_receipt_ = false, updating_receipt_ = false;
    bool show_sync_ = false;
    std::wstring last_sync_;
    DWORD watch_error_ = 0;
    ULONGLONG dirty_since_ = 0, dirty_last_ = 0;
    FolderChanges dirty_;

    enum class Action { idle, preparing, preview, running, receipt };
    Action action_ = Action::idle;
    std::shared_ptr<CleanupTask> task_;
    std::shared_ptr<const cleanup::Report> receipt_;
    Clipboard clipboard_;
    std::size_t page_ = 0, per_page_ = 1;
    std::optional<std::size_t> problem_;
    int page_wheel_ = 0;
    bool receipt_bar_ = false;
    std::uint64_t occupied_before_ = unknown, occupied_after_ = unknown;
    std::chrono::steady_clock::time_point completed_at_{};
    double refreshed_ms_ = 0;

    const View* view() const { return frame_.view.get(); }
    void redraw();
    void redraw_body();
    void redraw_list();
    RECT list_rect() const;
    RECT map_rect() const;
    RECT progress_rect() const;
    Box panel_bounds() const;
    RECT status_rect() const;
    void redraw_status();
    void update_caption();
    void start_scan(Index subtree = none, bool automatic = false, std::vector<std::wstring> changes = {});
    void arm_watch();
    void watch_event();
    void toggle_watch();
    void queue_change(std::wstring path);
    void sync_changes(bool immediate = false);
    void sync_complete();
    void describe_change(const Usage& before, const Usage& after);
    void init();
    void layout_edit();
    void set_font();
    void set_search(std::wstring value);
    void search_changed();
    void apply_search(bool focus_result = false);
    void clear_search();
    void begin_address(std::wstring path = {});
    void end_address();
    void submit_address();
    void resolve_path(std::wstring path, bool from_edit);
    void hide_tip();
    void show_tip();
    void open(std::wstring path, bool reload = false);
    void refresh();
    void rescan_here();
    void accept();
    void request();
    void navigate(std::wstring path, std::wstring reveal = {}, std::size_t others_limit = 0,
                  bool shared = false);
    void move_history(int delta);
    void up();
    void select(const Row& row, bool extending = false);
    void extend_selection(const Row& row);
    void select_results(ResultAction action);
    bool results_current() const;
    void reveal_row(std::size_t index);
    void page_members(int delta);
    void seek_members(float x);
    void jump_members(std::size_t page);
    void member_bar();
    void map_wheel(float x, float y, int delta, WPARAM keys);
    void zoom_map(int level, float x, float y);
    void center_map_item(const Row& row);
    void reset_map_view();
    float map_controls(float right);
    void browse_groups(Box button);
    void map_scrollbars();
    void start_pan(float x,float y,bool middle, Part grip=Part::map_area);
    void move_pan(float x,float y);
    void end_pan(bool cancel);
    void undo_map_selection();
    void selection_changed();
    void toggle(const Row& row, bool keep_cursor = false);
    void toggle_map_item(const Row& row);
    MapMode drag_mode(WPARAM keys) const;
    void move_map_drag(float x, float y, WPARAM keys);
    void finish_map_drag();
    void cancel_map_drag();
    void draw_map_drag();
    void activate(const Row& row);
    void show_item(const Row& row);
    void copy(bool selection);
    void start_copy(Clipboard::Source source, std::wstring notice);
    void toast(std::wstring text, Icon icon = Icon::details, bool status_only = false);
    void choose();
    void picker_done();
    void sources(const Box& box);
    void context(POINT screen);
    void crumbs(const Box& box);
    void details();
    void help();
    UINT popup(HMENU menu, POINT point);
    bool key(WPARAM code);
    Hit hit(float x, float y) const;
    void hover(float x, float y);
    void click(const Hit& hit, bool twice, bool ctrl, bool shift = false);
    void scroll(float offset);
    void paint(HDC dc, const RECT* dirty = nullptr);
    void header();
    void progress_line();
    void toolbar();
    void map_panel(Box bounds);
    void map_contents();
    void list_panel(Box bounds);
    void footer();
    bool modal() const { return action_ == Action::preview || action_ == Action::receipt; }
    bool busy() const { return action_ == Action::preparing || action_ == Action::running; }
    void prepare_cleanup(cleanup::Mode mode, bool retry = false, const Row* only = nullptr);
    void confirm_cleanup();
    void cleanup_done();
    void close_panel();
    void show_receipt();
    void copy_manifest();
    void go_to_page(std::size_t page);
    void seek_page(float x);
    void turn_page(int delta);
    void next_problem();
    void cleanup_panel(bool interior = false);
    bool cleanup_footer();
    bool cleanup_click(Part part);
    void start_page();
    void logo(float x, float y, float size);
    void add(Box box, Part part, std::wstring hint = {}, std::size_t index = 0);
    void small_button(Box box, Part part, Icon icon, std::wstring hint, bool enabled);
    LRESULT message(UINT message, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK dispatch(HWND hwnd, UINT message, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK edit_proc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp,
                                      UINT_PTR id, DWORD_PTR data);
};

} // namespace spacesprint::ui
