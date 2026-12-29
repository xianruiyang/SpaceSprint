#include "folder_picker.hpp"
#include "../internal.hpp"

#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <stdexcept>
#include <system_error>
#include <utility>

namespace spacesprint::ui {
namespace {
using Microsoft::WRL::ComPtr;
ComPtr<IFileOpenDialog> make_picker() {
    ComPtr<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(dialog.GetAddressOf())))) return {};
    FILEOPENDIALOGOPTIONS flags{};
    if (FAILED(dialog->GetOptions(&flags)) ||
        FAILED(dialog->SetOptions(flags | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST |
                                  FOS_NOCHANGEDIR | FOS_DONTADDTORECENT))) return {};
    dialog->SetTitle(L"选择要分析的目录");
    dialog->SetOkButtonLabel(L"开始扫描");
    return dialog;
}

PickedFolder pick(IFileOpenDialog* dialog, HWND owner) {
    PickedFolder result;
    result.status = dialog ? dialog->Show(owner) : E_FAIL;
    if (FAILED(result.status)) return result;
    ComPtr<IShellItem> chosen;
    result.status = dialog->GetResult(chosen.GetAddressOf());
    if (FAILED(result.status)) return result;
    PWSTR raw{};
    result.status = chosen->GetDisplayName(SIGDN_FILESYSPATH, &raw);
    if (SUCCEEDED(result.status) && raw) result.path.assign(raw);
    CoTaskMemFree(raw);
    return result;
}

PickedFolder resolve(std::wstring path) {
    try {
        path = detail::absolute_path(path);
        const auto attrs = GetFileAttributesW(detail::extended_path(path).c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) return {HRESULT_FROM_WIN32(GetLastError()), {}};
        if (!(attrs & FILE_ATTRIBUTE_DIRECTORY)) return {HRESULT_FROM_WIN32(ERROR_DIRECTORY), {}};
        return {S_OK, std::move(path)};
    } catch (const std::system_error& error) {
        return {HRESULT_FROM_WIN32(error.code().value()), {}};
    } catch (const std::invalid_argument&) {
        return {E_INVALIDARG, {}};
    }
}

PickedFolder locate(const std::wstring& path) {
    PIDLIST_ABSOLUTE item{};
    auto hr = SHParseDisplayName(path.c_str(),nullptr,&item,0,nullptr);
    if (SUCCEEDED(hr)) {
        hr = SHOpenFolderAndSelectItems(item,0,nullptr,0);
        CoTaskMemFree(item);
    }
    return {hr, {}};
}
} // namespace

FolderPicker::FolderPicker(HWND owner) : owner_(owner), wake_(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {
    if (!wake_) throw std::runtime_error("Cannot create picker event");
    try { worker_ = std::thread(&FolderPicker::run, this); }
    catch (...) { CloseHandle(wake_); throw; }
}

FolderPicker::~FolderPicker() {
    stop_ = true;
    SetEvent(wake_);
    dismiss();
    worker_.join();
    CloseHandle(wake_);
}

void FolderPicker::submit(FolderAction action, std::wstring path) {
    {
        std::lock_guard guard(mutex_);
        action_ = action;
        path_ = std::move(path);
    }
    SetEvent(wake_);
}

void FolderPicker::dismiss() {
    if (worker_.joinable()) CancelSynchronousIo(worker_.native_handle());
    const auto tid = tid_.load();
    if (!tid) return;
    EnumThreadWindows(tid, [](HWND w, LPARAM parent) -> BOOL {
        if (GetWindow(w, GW_OWNER) == reinterpret_cast<HWND>(parent)) PostMessageW(w, WM_CLOSE, 0, 0);
        return TRUE;
    }, reinterpret_cast<LPARAM>(owner_));
}

PickedFolder FolderPicker::take() {
    std::lock_guard guard(mutex_);
    return std::exchange(result_, {});
}

void FolderPicker::run() {
    tid_ = GetCurrentThreadId();
    const auto com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    // Let the Shell remember the last folder. Resolving the current scan path
    // on each click can block indefinitely on unavailable or remote folders.
    auto dialog = SUCCEEDED(com) ? make_picker() : ComPtr<IFileOpenDialog>{};
    while (!stop_) {
        const auto wait = MsgWaitForMultipleObjects(1, &wake_, FALSE, INFINITE, QS_ALLINPUT);
        if (stop_ || wait == WAIT_FAILED) break;
        if (wait == WAIT_OBJECT_0) {
            FolderAction action;
            std::wstring path;
            {
                std::lock_guard guard(mutex_);
                action = std::exchange(action_,FolderAction::idle);
                path = std::move(path_);
            }
            PickedFolder chosen;
            try {
                if (action==FolderAction::resolve) chosen = resolve(std::move(path));
                else if (action==FolderAction::locate) chosen = locate(path);
                else if (action==FolderAction::choose) chosen = pick(dialog.Get(), owner_);
            }
            catch (...) { chosen.status = E_FAIL; }
            {
                std::lock_guard guard(mutex_);
                result_ = std::move(chosen);
            }
            PostMessageW(owner_, folder_picked, 0, 0);
            if (action==FolderAction::choose) {
                dialog.Reset();
                if (!stop_ && SUCCEEDED(com)) dialog = make_picker();
            }
        } else {
            MSG message{};
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
        }
    }
    dialog.Reset();
    if (SUCCEEDED(com)) CoUninitialize();
    tid_ = 0;
}
} // namespace spacesprint::ui
