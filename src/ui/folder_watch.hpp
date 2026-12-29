#pragma once

#include <Windows.h>

#include <memory>
#include <set>
#include <string>

namespace spacesprint::ui {

inline constexpr UINT folders_changed = WM_APP + 44;

struct FolderChanges {
    std::set<std::wstring> parents;
    std::size_t path_units = 0;
    bool overflow = false;
    bool renamed = false;
    DWORD error = 0;
    bool ready = false;
    void lose_paths();
    void add(std::wstring parent);
};

class FolderWatch {
public:
    explicit FolderWatch(HWND window);
    ~FolderWatch();

    // Each call replaces the previous subscription. An empty path stops it.
    void watch(std::wstring absolute_root);
    // An overflow requires a root refresh. A nonzero error ends the subscription.
    FolderChanges take();

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace spacesprint::ui
