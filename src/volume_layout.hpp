#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace spacesprint::layout {

struct Name {
    std::uint64_t parent;
    std::wstring text;
};

struct Record {
    std::uint64_t id;
    std::uint32_t attributes;
    std::uint64_t logical;
    std::uint64_t allocated;
    bool size_known;
    std::vector<Name> names;
};

struct Status {
    std::uint32_t error;
    std::uint64_t records;
    std::wstring stage;
};

// A successful probe means the read-only volume handle could be opened.
Status probe(wchar_t drive_letter);

// The callback receives file records with their original NTFS file references.
// Returning false stops enumeration. Status::records counts accepted records.
Status enumerate(wchar_t drive_letter, const std::function<bool(Record&&)>& consume);

}  // namespace spacesprint::layout
