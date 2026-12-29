#pragma once

#include "view_model.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace spacesprint::ui {

// Published as immutable data. A selection can keep these exact names and
// identities across navigation without pinning any live scanner buffers.
struct DirectRows {
    struct Item {
        Bytes size;
        FileId id;
        std::size_t offset;
        Index length;
        Index folder = none;
    };
    struct Counts { std::uint64_t files, folders, errors; };
    std::uint64_t volume = 0;
    SortBy sort = SortBy::allocated;
    std::wstring location;
    std::shared_ptr<const std::wstring> names;
    std::vector<Item> items;
    std::vector<Counts> folders;
    std::vector<bool> aliases;
    // Index only local names. A sparse update reuses the base name table
    // and maps both sets of local positions to the current display order.
    std::vector<Index> lookup;
    std::shared_ptr<const DirectRows> base;
    std::vector<Index> order, positions;

    std::size_t size() const { return base ? order.size() : items.size(); }
    const DirectRows& resolve(std::size_t& i) const {
        if (!base) return *this;
        i = order.at(i);
        if (i < base->items.size()) return *base;
        i -= base->items.size();
        return *this;
    }

    std::wstring_view name(std::size_t i) const {
        const auto& item = items[i];
        return std::wstring_view(*names).substr(item.offset, item.length);
    }

    std::wstring_view visible_name(std::size_t i) const {
        const auto& pool = resolve(i);
        return pool.name(i);
    }

    const Item& visible_item(std::size_t i) const {
        const auto& pool = resolve(i);
        return pool.items[i];
    }

    // Only a direct child in this exact directory can be in the selection.
    std::wstring_view leaf(std::wstring_view path) const {
        if (!path.starts_with(location)) return {};
        path.remove_prefix(location.size());
        if (!location.ends_with(L'\\')) {
            if (!path.starts_with(L'\\')) return {};
            path.remove_prefix(1);
        }
        return path;
    }

    std::size_t slot_for(std::wstring_view value) const {
        const auto mask = lookup.size()-1;
        auto slot = std::hash<std::wstring_view>{}(value) & mask;
        while (lookup[slot] != none && name(lookup[slot]) != value)
            slot = (slot+1) & mask;
        return slot;
    }

    Index find(std::wstring_view value) const {
        if (value.empty()) return none;
        if (size() >= none) {
            for (std::size_t i = 0; i < size() && i < none; ++i)
                if (visible_name(i) == value) return static_cast<Index>(i);
            return none;
        }
        const auto local = lookup.empty() ? none : lookup[slot_for(value)];
        if (!base) return local;
        if (local != none) return positions[base->items.size() + local];
        const auto old = base->find(value);
        return old == none ? none : positions[old];
    }
};

} // namespace spacesprint::ui
