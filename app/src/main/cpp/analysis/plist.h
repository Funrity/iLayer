// Property list parsing (XML and binary "bplist00"), enough to read
// Info.plist, BuildManifest.plist and Restore.plist.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ilayer::analysis {

struct Plist {
    enum class Type { Null, Bool, Int, Real, String, Data, Date, Array, Dict };

    Type type = Type::Null;
    bool boolean = false;
    int64_t integer = 0;
    double real = 0;
    std::string text;  // String, Data (raw bytes) and Date (ISO text or seconds)
    std::vector<Plist> items;          // Array items, or Dict values
    std::vector<std::string> keys;     // Dict keys (parallel to `items`)

    bool isDict() const { return type == Type::Dict; }
    bool isArray() const { return type == Type::Array; }

    // Dict lookup; nullptr if this is not a dict or the key is missing.
    const Plist* get(std::string_view key) const;

    // Typed accessors with defaults, tolerant of missing keys / wrong types.
    std::string stringOr(std::string_view key, std::string fallback = {}) const;
    int64_t intOr(std::string_view key, int64_t fallback = 0) const;
    bool boolOr(std::string_view key, bool fallback = false) const;
};

// Auto-detects XML vs binary. Returns false and sets *error on malformed input.
bool parsePlist(const uint8_t* data, size_t size, Plist& out, std::string* error);

}  // namespace ilayer::analysis
