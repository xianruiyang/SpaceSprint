#include "recycle_shell.hpp"
#include "cleanup.hpp"

#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <sherrors.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <memory>

namespace spacesprint::detail {
namespace {

using Microsoft::WRL::ComPtr;
using Validator = std::function<DWORD(std::size_t)>;

constexpr HRESULT cancelled = HRESULT_FROM_WIN32(ERROR_CANCELLED);
constexpr std::size_t batch_size = 128;

bool user_cancelled(HRESULT status) {
    return status == cancelled || status == COPYENGINE_E_USER_CANCELLED;
}

struct Apartment {
    const HRESULT status = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    ~Apartment() {
        if (SUCCEEDED(status)) CoUninitialize();
    }
};

struct FreeShellString {
    void operator()(wchar_t* value) const { CoTaskMemFree(value); }
};

std::unique_ptr<wchar_t, FreeShellString> shell_name(IShellItem& item, SIGDN form) {
    PWSTR value = nullptr;
    if (FAILED(item.GetDisplayName(form, &value))) return {};
    return std::unique_ptr<wchar_t, FreeShellString>(value);
}

struct Receipt {
    ComPtr<IShellItem> recycled;
    HRESULT status = E_PENDING;
    bool started = false;
    bool counted = false;

    void count(cleanup::Progress& progress) noexcept {
        if (counted) return;
        counted = true;
        progress.processed.fetch_add(1, std::memory_order_relaxed);
    }
};

struct BatchState {
    bool vetoed = false;
    bool stopped = false;
    bool item_failed = false;
};

HRESULT validate_item(const Validator& validate, std::size_t index) noexcept {
    try {
        return HRESULT_FROM_WIN32(validate(index));
    } catch (...) {
        return E_FAIL;
    }
}

// A filesystem folder can recycle a whole tree through its Shell transfer
// provider. Resolve both ends before committing. Only a binding failure is
// safe to hand back to IFileOperation; never replay an attempted transfer.
bool recycle_tree(IShellItem& item, const Validator& validate, std::size_t index,
                  cleanup::Progress& progress, Receipt& receipt) {
    ComPtr<IShellItem> parent, bin;
    ComPtr<ITransferSource> source;
    if (FAILED(item.GetParent(parent.GetAddressOf())) ||
        FAILED(parent->BindToHandler(nullptr, BHID_Transfer, IID_PPV_ARGS(source.GetAddressOf()))))
        return false;

    PIDLIST_ABSOLUTE id = nullptr;
    if (FAILED(SHGetKnownFolderIDList(FOLDERID_RecycleBinFolder, KF_FLAG_DEFAULT, nullptr, &id)))
        return false;
    const auto bound = SHCreateItemFromIDList(id, IID_PPV_ARGS(bin.GetAddressOf()));
    CoTaskMemFree(id);
    if (FAILED(bound)) return false;

    if (const auto checked = validate_item(validate, index); FAILED(checked)) {
        receipt.status = checked;
    } else if (progress.cancel.load(std::memory_order_relaxed)) {
        receipt.status = cancelled;
    } else {
        receipt.started = true;
        const auto result = source->RecycleItem(&item, bin.Get(), TSF_DELETE_RECYCLE_IF_POSSIBLE,
                                                receipt.recycled.GetAddressOf());
        if (user_cancelled(result)) {
            progress.cancel = true;
            receipt.status = cancelled;
        } else if ((result == S_OK || result == COPYENGINE_S_DONT_PROCESS_CHILDREN) && receipt.recycled) {
            receipt.status = S_OK;
        } else {
            // A pending/ignored operation or missing destination is not a receipt.
            receipt.status = FAILED(result) && result != E_PENDING ? result : E_UNEXPECTED;
        }
    }
    if (receipt.status != cancelled) receipt.count(progress);
    return true;
}

class DeleteSink final : public IFileOperationProgressSink {
public:
    DeleteSink(std::size_t index, IShellItem* item, cleanup::Progress& progress,
               const Validator& validate, BatchState& batch, Receipt& receipt)
        : index_(index), item_(item), progress_(progress), validate_(validate),
          batch_(batch), receipt_(receipt) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (iid != __uuidof(IUnknown) && iid != __uuidof(IFileOperationProgressSink))
            return E_NOINTERFACE;
        *object = static_cast<IFileOperationProgressSink*>(this);
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG remaining = --references_;
        if (!remaining) delete this;
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE PreDeleteItem(DWORD flags, IShellItem* item) override {
        if (progress_.cancel.load(std::memory_order_relaxed)) {
            batch_.stopped = true;
            if (!receipt_.started && receipt_.status == E_PENDING) receipt_.status = cancelled;
            return cancelled;
        }

        if (!is_top_level(item)) return veto(E_UNEXPECTED);
        if ((flags & TSF_DELETE_RECYCLE_IF_POSSIBLE) == 0)
            return veto(COPYENGINE_E_RECYCLE_FORCE_NUKE);

        // The Shell can resolve the name again after this callback. Keep identity
        // validation here, as close to the operation as the API permits.
        if (const auto checked = validate_item(validate_, index_); FAILED(checked)) return veto(checked);

        if (progress_.cancel.load(std::memory_order_relaxed)) {
            batch_.stopped = true;
            if (!receipt_.started && receipt_.status == E_PENDING) receipt_.status = cancelled;
            return cancelled;
        }

        receipt_.started = true;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE PostDeleteItem(DWORD, IShellItem* item, HRESULT status,
                                             IShellItem* recycled) override {
        if (user_cancelled(status) && !batch_.vetoed) {
            batch_.stopped = true;
            progress_.cancel = true;
        }

        if (!receipt_.started || !is_top_level(item) || receipt_.recycled ||
            (batch_.vetoed && receipt_.status != E_PENDING))
            return S_OK;

        if (SUCCEEDED(status) && recycled) {
            receipt_.recycled = recycled;
            receipt_.status = S_OK;
        } else {
            batch_.item_failed = true;
            receipt_.status = FAILED(status) ? status : E_UNEXPECTED;
            if (user_cancelled(status)) receipt_.status = cancelled;
        }
        // A large batch can stay inside PerformOperations for many seconds.
        // Publish the individual completion now, keeping Shell objects on this STA.
        receipt_.count(progress_);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE StartOperations() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE FinishOperations(HRESULT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreRenameItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostRenameItem(DWORD, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PreNewItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostNewItem(DWORD, IShellItem*, LPCWSTR, LPCWSTR, DWORD, HRESULT, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE UpdateProgress(UINT, UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE ResetTimer() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PauseTimer() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE ResumeTimer() override { return S_OK; }

private:
    bool is_top_level(IShellItem* item) const {
        if (!item) return false;
        if (item == item_.Get()) return true;
        int order = 0;
        return SUCCEEDED(item_->Compare(item, SICHINT_CANONICAL, &order)) && order == 0;
    }

    HRESULT veto(HRESULT status) {
        batch_.vetoed = true;
        if (!receipt_.recycled) receipt_.status = status;
        return status;
    }

    std::atomic<ULONG> references_{1};
    const std::size_t index_;
    const ComPtr<IShellItem> item_;
    cleanup::Progress& progress_;
    const Validator& validate_;
    BatchState& batch_;
    Receipt& receipt_;
};

HRESULT make_operation(HWND owner, ComPtr<IFileOperation>& operation) {
    HRESULT status = CoCreateInstance(__uuidof(FileOperation), nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(operation.GetAddressOf()));
    if (SUCCEEDED(status) && owner) status = operation->SetOwnerWindow(owner);
    if (SUCCEEDED(status)) {
        // Confirmation is handled by the caller. Preserve the Shell's warning
        // if recycling is unavailable, and don't request an elevation prompt.
        status = operation->SetOperationFlags(FOFX_RECYCLEONDELETE | FOFX_ADDUNDORECORD |
                                             FOF_NOCONFIRMATION | FOF_WANTNUKEWARNING |
                                             FOF_NOERRORUI | FOF_NO_CONNECTED_ELEMENTS | FOF_SILENT);
    }
    return status;
}

} // namespace

void recycle_shell(HWND owner, std::span<const RecycleTarget> targets, cleanup::Progress& progress,
                   const std::function<DWORD(std::size_t)>& validate,
                   const std::function<void(std::size_t, HRESULT, const std::wstring&)>& report) {
    const Apartment apartment;
    auto& cancel = progress.cancel;
    bool stopped = false;

    for (std::size_t first = 0; first < targets.size(); first += batch_size) {
        const auto count = (std::min)(batch_size, targets.size() - first);
        std::array<Receipt, batch_size> receipts;

        // A veto from our sink stops this IFileOperation. Start a fresh one
        // for untouched entries only, preserving earlier successes and failures.
        for (;;) {
            stopped = stopped || cancel.load(std::memory_order_relaxed);
            if (stopped || FAILED(apartment.status)) break;

            BatchState batch;
            ComPtr<IFileOperation> operation;
            HRESULT status = make_operation(owner, operation);
            if (FAILED(status)) {
                for (std::size_t offset = 0; offset < count; ++offset) {
                    if (receipts[offset].status == E_PENDING) receipts[offset].status = status;
                }
                break;
            }

            bool queued = false;
            for (std::size_t offset = 0; offset < count; ++offset) {
                if (cancel.load(std::memory_order_relaxed)) {
                    stopped = true;
                    break;
                }
                Receipt& receipt = receipts[offset];
                if (receipt.status != E_PENDING) continue;

                const std::size_t index = first + offset;
                ComPtr<IShellItem> item;
                const auto& target = targets[index];
                status = SHCreateItemFromParsingName(target.path.c_str(), nullptr,
                                                     IID_PPV_ARGS(item.GetAddressOf()));
                if (SUCCEEDED(status)) {
                    const auto name = shell_name(*item.Get(), SIGDN_FILESYSPATH);
                    if (!name || target.path != name.get())
                        status = HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
                }
                if (SUCCEEDED(status) && target.whole_tree &&
                    recycle_tree(*item.Get(), validate, index, progress, receipt)) {
                    if (cancel.load(std::memory_order_relaxed)) {
                        stopped = true;
                        break;
                    }
                    continue;
                }
                if (SUCCEEDED(status)) {
                    ComPtr<IFileOperationProgressSink> sink;
                    sink.Attach(new DeleteSink(index, item.Get(), progress, validate, batch, receipt));
                    status = operation->DeleteItem(item.Get(), sink.Get());
                }

                if (FAILED(status)) receipt.status = status;
                else queued = true;
            }

            if (!queued || stopped) break;
            const HRESULT performed = operation->PerformOperations();
            BOOL aborted = FALSE;
            const HRESULT checked = operation->GetAnyOperationsAborted(&aborted);
            stopped = batch.stopped || cancel.load(std::memory_order_relaxed) ||
                      (!batch.vetoed && (user_cancelled(performed) ||
                       (SUCCEEDED(checked) && aborted &&
                        (performed == E_ABORT || (SUCCEEDED(performed) && !batch.item_failed)))));

            if (stopped) cancel = true;
            bool retry_untouched = false;
            for (std::size_t offset = 0; offset < count; ++offset) {
                Receipt& receipt = receipts[offset];
                if (receipt.status != E_PENDING) continue;
                if (receipt.started) {
                    // Without a matching PostDeleteItem, the disposition is unknown.
                    receipt.status = E_UNEXPECTED;
                } else if (stopped) {
                    receipt.status = cancelled;
                } else if (batch.vetoed) {
                    retry_untouched = true;
                } else {
                    receipt.status = FAILED(performed) ? performed :
                                     FAILED(checked) ? checked : E_UNEXPECTED;
                }
            }
            if (!retry_untouched) break;
        }

        for (std::size_t offset = 0; offset < count; ++offset) {
            Receipt& receipt = receipts[offset];
            if (receipt.status == E_PENDING)
                receipt.status = stopped ? cancelled : apartment.status;
            std::wstring name;
            if (receipt.recycled) {
                auto value = shell_name(*receipt.recycled.Get(), SIGDN_FILESYSPATH);
                if (!value) value = shell_name(*receipt.recycled.Get(), SIGDN_DESKTOPABSOLUTEPARSING);
                if (value) name = value.get();
            }
            if (receipt.status != cancelled) receipt.count(progress);
            report(first + offset, receipt.status, name);
        }
    }
}

} // namespace spacesprint::detail
