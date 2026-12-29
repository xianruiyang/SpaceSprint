#pragma once

#include <Windows.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>

namespace spacesprint::ui {

inline constexpr UINT folder_picked = WM_APP + 45;

struct PickedFolder {
    HRESULT status = E_PENDING;
    std::wstring path;
};

// A long-lived STA owns the Shell dialog. Its COM objects never cross threads.
class FolderPicker {
public:
    explicit FolderPicker(HWND owner);
    ~FolderPicker();
    void show();
    void dismiss();
    PickedFolder take();
private:
    HWND owner_;
    HANDLE wake_{};
    std::atomic_bool stop_{false};
    std::atomic<DWORD> tid_{0};
    std::mutex mutex_;
    PickedFolder result_;
    std::thread worker_;
    void run();
};
} // namespace spacesprint::ui
