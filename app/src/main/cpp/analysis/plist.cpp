#include "plist.h"

#include <cstdlib>
#include <cstring>

#include "bytes.h"

namespace ilayer::analysis {

const Plist* Plist::get(std::string_view key) const {
    if (type != Type::Dict) return nullptr;
    for (size_t i = 0; i < keys.size() && i < items.size(); ++i) {
        if (keys[i] == key) return &items[i];
    }
    return nullptr;
}

std::string Plist::stringOr(std::string_view key, std::string fallback) const {
    const Plist* v = get(key);
    return (v && v->type == Type::String) ? v->text : fallback;
}

int64_t Plist::intOr(std::string_view key, int64_t fallback) const {
    const Plist* v = get(key);
    if (!v) return fallback;
    if (v->type == Type::Int) return v->integer;
    if (v->type == Type::Real) return static_cast<int64_t>(v->real);
    return fallback;
}

bool Plist::boolOr(std::string_view key, bool fallback) const {
    const Plist* v = get(key);
    return (v && v->type == Type::Bool) ? v->boolean : fallback;
}

namespace {

constexpr int kMaxDepth = 64;

void fail(std::string* error, const std::string& message) {
    if (error) *error = message;
}

void appendUtf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

// ---------------------------------------------------------------- XML ------

class XmlParser {
public:
    XmlParser(const char* data, size_t size) : p_(data), end_(data + size) {}

    bool parse(Plist& out, std::string* error) {
        skipMisc();
        if (!startsWith("<plist")) return err(error, "not an XML property list");
        // Skip the <plist ...> tag (it may carry a version attribute).
        while (p_ < end_ && *p_ != '>') ++p_;
        if (p_ >= end_) return err(error, "unterminated <plist> tag");
        const bool selfClosed = p_[-1] == '/';
        ++p_;
        if (selfClosed) {
            out = Plist{};
            return true;
        }
        skipMisc();
        if (!parseValue(out, 0, error)) return false;
        return true;
    }

private:
    const char* p_;
    const char* end_;

    static bool err(std::string* e, const char* m) {
        fail(e, m);
        return false;
    }

    bool startsWith(const char* s) const {
        const size_t n = std::strlen(s);
        return static_cast<size_t>(end_ - p_) >= n && std::memcmp(p_, s, n) == 0;
    }

    void skipSpace() {
        while (p_ < end_ && (*p_ == ' ' || *p_ == '\t' || *p_ == '\n' || *p_ == '\r')) ++p_;
    }

    // Skips whitespace, <?xml ?>, <!DOCTYPE ...> and comments.
    void skipMisc() {
        for (;;) {
            skipSpace();
            if (startsWith("<?")) {
                skipPast("?>");
            } else if (startsWith("<!--")) {
                skipPast("-->");
            } else if (startsWith("<!")) {
                while (p_ < end_ && *p_ != '>') ++p_;
                if (p_ < end_) ++p_;
            } else {
                return;
            }
        }
    }

    void skipPast(const char* terminator) {
        const size_t n = std::strlen(terminator);
        while (p_ < end_ && static_cast<size_t>(end_ - p_) >= n && std::memcmp(p_, terminator, n) != 0) ++p_;
        p_ = (static_cast<size_t>(end_ - p_) >= n) ? p_ + n : end_;
    }

    // Reads "<name>" / "<name/>" / "</name>"; returns the tag name.
    bool readTag(std::string& name, bool& closing, bool& selfClosing) {
        skipMisc();
        if (p_ >= end_ || *p_ != '<') return false;
        ++p_;
        closing = false;
        selfClosing = false;
        if (p_ < end_ && *p_ == '/') {
            closing = true;
            ++p_;
        }
        name.clear();
        while (p_ < end_ && *p_ != '>' && *p_ != '/' && *p_ != ' ' && *p_ != '\t' && *p_ != '\n' &&
               *p_ != '\r') {
            name.push_back(*p_++);
        }
        while (p_ < end_ && *p_ != '>') {
            if (*p_ == '/') selfClosing = true;
            ++p_;
        }
        if (p_ >= end_) return false;
        ++p_;  // '>'
        return true;
    }

    // Text up to the closing tag "</name>" with entities decoded.
    bool readText(const std::string& name, std::string& out) {
        out.clear();
        const std::string closeTag = "</" + name;
        while (p_ < end_) {
            if (*p_ == '<') {
                if (startsWith(closeTag.c_str())) {
                    while (p_ < end_ && *p_ != '>') ++p_;
                    if (p_ < end_) ++p_;
                    return true;
                }
                if (startsWith("<![CDATA[")) {
                    p_ += 9;
                    while (p_ < end_ && !startsWith("]]>")) out.push_back(*p_++);
                    if (p_ < end_) p_ += 3;
                    continue;
                }
                return false;  // unexpected nested tag
            }
            if (*p_ == '&') {
                const char* semi = p_;
                while (semi < end_ && *semi != ';' && semi - p_ < 12) ++semi;
                if (semi >= end_ || *semi != ';') return false;
                const std::string ent(p_ + 1, semi);
                if (ent == "lt") out.push_back('<');
                else if (ent == "gt") out.push_back('>');
                else if (ent == "amp") out.push_back('&');
                else if (ent == "quot") out.push_back('"');
                else if (ent == "apos") out.push_back('\'');
                else if (!ent.empty() && ent[0] == '#') {
                    const bool hex = ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X');
                    const unsigned long cp = std::strtoul(ent.c_str() + (hex ? 2 : 1), nullptr, hex ? 16 : 10);
                    if (cp == 0 || cp > 0x10FFFF) return false;
                    appendUtf8(out, static_cast<uint32_t>(cp));
                } else {
                    return false;
                }
                p_ = semi + 1;
                continue;
            }
            out.push_back(*p_++);
        }
        return false;
    }

    static int b64(int c) {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    }

    static std::string decodeBase64(const std::string& in) {
        std::string out;
        uint32_t acc = 0;
        int bits = 0;
        for (const char c : in) {
            const int v = b64(static_cast<unsigned char>(c));
            if (v < 0) continue;  // whitespace, padding
            acc = (acc << 6) | static_cast<uint32_t>(v);
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                out.push_back(static_cast<char>((acc >> bits) & 0xFF));
            }
        }
        return out;
    }

    bool parseValue(Plist& out, int depth, std::string* error) {
        if (depth > kMaxDepth) return err(error, "property list is nested too deeply");
        std::string name;
        bool closing = false;
        bool selfClosing = false;
        if (!readTag(name, closing, selfClosing) || closing) return err(error, "malformed XML property list");

        out = Plist{};
        if (name == "true" || name == "false") {
            out.type = Plist::Type::Bool;
            out.boolean = name == "true";
            return true;
        }
        if (name == "dict") {
            out.type = Plist::Type::Dict;
            if (selfClosing) return true;
            for (;;) {
                skipMisc();
                if (startsWith("</dict")) {
                    std::string n;
                    bool c, s;
                    return readTag(n, c, s);
                }
                std::string keyTag;
                bool c = false, s = false;
                if (!readTag(keyTag, c, s) || c || keyTag != "key") return err(error, "expected <key> in <dict>");
                std::string key;
                if (!s && !readText("key", key)) return err(error, "malformed <key>");
                Plist value;
                if (!parseValue(value, depth + 1, error)) return false;
                out.keys.push_back(std::move(key));
                out.items.push_back(std::move(value));
            }
        }
        if (name == "array") {
            out.type = Plist::Type::Array;
            if (selfClosing) return true;
            for (;;) {
                skipMisc();
                if (startsWith("</array")) {
                    std::string n;
                    bool c, s;
                    return readTag(n, c, s);
                }
                Plist value;
                if (!parseValue(value, depth + 1, error)) return false;
                out.items.push_back(std::move(value));
            }
        }

        std::string text;
        if (!selfClosing && !readText(name, text)) return err(error, "malformed XML property list value");
        if (name == "string") {
            out.type = Plist::Type::String;
            out.text = std::move(text);
        } else if (name == "integer") {
            out.type = Plist::Type::Int;
            out.integer = static_cast<int64_t>(std::strtoll(text.c_str(), nullptr, 0));
        } else if (name == "real") {
            out.type = Plist::Type::Real;
            out.real = std::strtod(text.c_str(), nullptr);
        } else if (name == "data") {
            out.type = Plist::Type::Data;
            out.text = decodeBase64(text);
        } else if (name == "date") {
            out.type = Plist::Type::Date;
            out.text = std::move(text);
        } else {
            return err(error, "unknown XML property list element");
        }
        return true;
    }
};

// ------------------------------------------------------------- binary ------

class BinaryParser {
public:
    BinaryParser(const uint8_t* data, size_t size) : d_(data), n_(size) {}

    bool parse(Plist& out, std::string* error) {
        if (n_ < 8 + 32) return fail_(error, "binary property list is too small");
        const uint8_t* t = d_ + n_ - 32;
        offSize_ = t[6];
        refSize_ = t[7];
        numObjects_ = be64(t + 8);
        const uint64_t top = be64(t + 16);
        tableOff_ = be64(t + 24);
        if (offSize_ < 1 || offSize_ > 8 || refSize_ < 1 || refSize_ > 8) return fail_(error, "bad bplist trailer");
        if (numObjects_ == 0 || numObjects_ > n_ || top >= numObjects_) return fail_(error, "bad bplist object count");
        if (tableOff_ > n_ || numObjects_ * offSize_ > n_ - tableOff_) return fail_(error, "bad bplist offset table");
        return parseObject(top, out, 0, error);
    }

private:
    const uint8_t* d_;
    size_t n_;
    uint8_t offSize_ = 0, refSize_ = 0;
    uint64_t numObjects_ = 0, tableOff_ = 0;

    static bool fail_(std::string* e, const char* m) {
        fail(e, m);
        return false;
    }

    uint64_t readUint(const uint8_t* p, unsigned size) const {
        uint64_t v = 0;
        for (unsigned i = 0; i < size; ++i) v = (v << 8) | p[i];
        return v;
    }

    // Reads the length nibble (with the 0xF extension) of a collection/string.
    bool readLength(uint64_t& pos, uint8_t marker, uint64_t& len) const {
        len = marker & 0x0F;
        if (len != 0x0F) return true;
        if (pos >= n_) return false;
        const uint8_t m = d_[pos++];
        if ((m & 0xF0) != 0x10) return false;
        const unsigned size = 1u << (m & 0x0F);
        if (size > 8 || pos + size > n_) return false;
        len = readUint(d_ + pos, size);
        pos += size;
        return true;
    }

    bool parseObject(uint64_t index, Plist& out, int depth, std::string* error) {
        if (depth > kMaxDepth) return fail_(error, "binary property list is nested too deeply");
        if (index >= numObjects_) return fail_(error, "bplist object reference out of range");
        uint64_t pos = readUint(d_ + tableOff_ + index * offSize_, offSize_);
        if (pos >= n_ - 32) return fail_(error, "bplist object offset out of range");
        const uint8_t marker = d_[pos++];
        const uint8_t hi = marker & 0xF0;
        out = Plist{};

        switch (hi) {
            case 0x00:
                if (marker == 0x08 || marker == 0x09) {
                    out.type = Plist::Type::Bool;
                    out.boolean = marker == 0x09;
                }
                return true;
            case 0x10: {
                const unsigned size = 1u << (marker & 0x0F);
                if (size > 8 || pos + size > n_) return fail_(error, "bad bplist integer");
                out.type = Plist::Type::Int;
                out.integer = static_cast<int64_t>(readUint(d_ + pos, size));
                return true;
            }
            case 0x20: {
                const unsigned size = 1u << (marker & 0x0F);
                if ((size != 4 && size != 8) || pos + size > n_) return fail_(error, "bad bplist real");
                out.type = Plist::Type::Real;
                if (size == 4) {
                    const uint32_t bits = static_cast<uint32_t>(readUint(d_ + pos, 4));
                    float f;
                    std::memcpy(&f, &bits, 4);
                    out.real = f;
                } else {
                    const uint64_t bits = readUint(d_ + pos, 8);
                    std::memcpy(&out.real, &bits, 8);
                }
                return true;
            }
            case 0x30: {
                if (pos + 8 > n_) return fail_(error, "bad bplist date");
                const uint64_t bits = readUint(d_ + pos, 8);
                double seconds;
                std::memcpy(&seconds, &bits, 8);
                out.type = Plist::Type::Date;
                out.text = std::to_string(seconds);
                return true;
            }
            case 0x40:
            case 0x50:
            case 0x60: {
                uint64_t len;
                if (!readLength(pos, marker, len)) return fail_(error, "bad bplist length");
                const uint64_t bytes = (hi == 0x60) ? len * 2 : len;
                if (pos > n_ || bytes > n_ - pos) return fail_(error, "bplist string out of range");
                if (hi == 0x40) {
                    out.type = Plist::Type::Data;
                    out.text.assign(reinterpret_cast<const char*>(d_ + pos), static_cast<size_t>(bytes));
                } else if (hi == 0x50) {
                    out.type = Plist::Type::String;
                    out.text.assign(reinterpret_cast<const char*>(d_ + pos), static_cast<size_t>(bytes));
                } else {
                    out.type = Plist::Type::String;
                    for (uint64_t i = 0; i < len; ++i) {
                        uint32_t u = be16(d_ + pos + i * 2);
                        if (u >= 0xD800 && u < 0xDC00 && i + 1 < len) {
                            const uint32_t lo = be16(d_ + pos + (i + 1) * 2);
                            if (lo >= 0xDC00 && lo < 0xE000) {
                                u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                                ++i;
                            }
                        }
                        appendUtf8(out.text, u);
                    }
                }
                return true;
            }
            case 0x80: {  // UID
                const unsigned size = (marker & 0x0F) + 1u;
                if (size > 8 || pos + size > n_) return fail_(error, "bad bplist uid");
                out.type = Plist::Type::Int;
                out.integer = static_cast<int64_t>(readUint(d_ + pos, size));
                return true;
            }
            case 0xA0:
            case 0xD0: {
                uint64_t len;
                if (!readLength(pos, marker, len)) return fail_(error, "bad bplist length");
                const bool dict = hi == 0xD0;
                const uint64_t refs = dict ? len * 2 : len;
                if (len > n_ || pos > n_ || refs * refSize_ > n_ - pos) return fail_(error, "bplist collection out of range");
                out.type = dict ? Plist::Type::Dict : Plist::Type::Array;
                for (uint64_t i = 0; i < len; ++i) {
                    if (dict) {
                        Plist key;
                        if (!parseObject(readUint(d_ + pos + i * refSize_, refSize_), key, depth + 1, error)) return false;
                        out.keys.push_back(key.type == Plist::Type::String ? std::move(key.text) : std::string());
                    }
                    const uint64_t valueRef = readUint(d_ + pos + ((dict ? len : 0) + i) * refSize_, refSize_);
                    Plist value;
                    if (!parseObject(valueRef, value, depth + 1, error)) return false;
                    out.items.push_back(std::move(value));
                }
                return true;
            }
            default:
                return fail_(error, "unsupported bplist object type");
        }
    }
};

}  // namespace

bool parsePlist(const uint8_t* data, size_t size, Plist& out, std::string* error) {
    if (size >= 8 && std::memcmp(data, "bplist00", 8) == 0) {
        return BinaryParser(data, size).parse(out, error);
    }
    // Skip a UTF-8 BOM if present.
    if (size >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF) {
        data += 3;
        size -= 3;
    }
    return XmlParser(reinterpret_cast<const char*>(data), size).parse(out, error);
}

}  // namespace ilayer::analysis
