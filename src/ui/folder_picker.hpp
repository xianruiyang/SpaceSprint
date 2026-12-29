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

enum class FolderAction { idle, choose, resolve, locate };

// A long-lived STA owns the Shell dialog. Its COM objects never cross threads.
class FolderPicker {
public:
    explicit FolderPicker(HWND owner);
    ~FolderPicker();
    void submit(FolderAction action, std::wstring path = {});
    void dismiss();
    PickedFolder take();
private:
    HWND owner_;
    HANDLE wake_{};
    std::atomic_bool stop_{false};
    std::atomic<DWORD> tid_{0};
    std::mutex mutex_;
    FolderAction action_ = FolderAction::idle;
    std::wstring path_;
    PickedFolder result_;
    std::thread worker_;
    void run();
};
} // namespace spacesprint::ui
