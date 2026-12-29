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

struct CleanupTask {
    cleanup::Progress progress;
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
    HWND hwnd_{}, edit_{};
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
    struct HistoryEntry { Query query; float scroll = 0; };
    std::vector<HistoryEntry> history_;
    std::optional<float> restore_scroll_;
    std::size_t position_ = 0;
    std::vector<Hit> hits_;
    Hit hover_, press_;
    std::optional<Row> focus_;
    Selection marks_;
    std::wstring filter_;
    std::wstring caption_;
    std::wstring notice_;
    std::wstring reveal_;
    Box search_box_{}, list_box_{}, thumb_{}, track_{};
    float scroll_ = 0, max_scroll_ = 0;
    float item_height_ = 62;
    float drag_y_ = 0, drag_scroll_ = 0;
    bool dragging_ = false, down_ = false, tracking_ = false, editing_ = false;
    bool awaiting_ = false, menu_ = false;
    ULONGLONG stable_until_ = 0;
    ULONGLONG started_ = 0;
    ULONGLONG notice_until_ = 0;
    int paint_failures_ = 0;
    bool choosing_ = false, closing_ = false, watching_ = true, starting_watch_ = false;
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
    bool receipt_bar_ = false;
    std::uint64_t occupied_before_ = unknown, occupied_after_ = unknown;
    std::chrono::steady_clock::time_point completed_at_{};
    double refreshed_ms_ = 0;

    const View* view() const { return frame_.view.get(); }
    void redraw();
    void redraw_body();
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
    void open(std::wstring path, bool reload = false);
    void refresh();
    void rescan_here();
    void accept();
    void request();
    void navigate(std::wstring path, std::wstring reveal = {}, std::size_t others_limit = 0,
                  bool shared = false);
    void move_history(int delta);
    void up();
    void select(const Row& row);
    void selection_changed();
    void toggle(const Row& row);
    void activate(const Row& row);
    void show_item(const Row& row);
    void copy(bool selection);
    void start_copy(Clipboard::Source source, std::wstring notice);
    void toast(std::wstring text, bool status_only = false);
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
    void click(const Hit& hit, bool twice, bool ctrl);
    void scroll(float offset);
    void paint(HDC dc, const RECT* dirty = nullptr);
    void header();
    void toolbar();
    void map_panel(Box bounds, const MemberSlice& members);
    void list_panel(Box bounds, MemberSlice& members);
    void footer();
    bool modal() const { return action_ == Action::preview || action_ == Action::receipt; }
    bool busy() const { return action_ == Action::preparing || action_ == Action::running; }
    void prepare_cleanup(cleanup::Mode mode, bool retry = false, const Row* only = nullptr);
    void confirm_cleanup();
    void cleanup_done();
    void close_panel();
    void show_receipt();
    void copy_manifest();
    void turn_page(int delta);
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
