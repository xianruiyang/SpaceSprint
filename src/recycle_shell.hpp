#pragma once

#include <windows.h>

#include <cstddef>
#include <functional>
#include <span>
#include <string>

namespace spacesprint::cleanup { struct Progress; }

namespace spacesprint::detail {

struct RecycleTarget {
    std::wstring path;
    bool whole_tree;
};

void recycle_shell(HWND owner, std::span<const RecycleTarget> targets, cleanup::Progress& progress,
                   const std::function<DWORD(std::size_t)>& validate,
                   const std::function<void(std::size_t, HRESULT, const std::wstring&)>& report);

} // namespace spacesprint::detail
