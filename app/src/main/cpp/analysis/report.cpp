#include "report.h"

#include <cstdio>

namespace ilayer::analysis {

std::string jsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else if (c < 0x80) {
                    out.push_back(static_cast<char>(c));
                } else {
                    // Keep valid UTF-8 sequences, replace stray bytes: file names
                    // inside archives are not guaranteed to be UTF-8.
                    size_t need = (c >= 0xF0) ? 3 : (c >= 0xE0) ? 2 : (c >= 0xC2) ? 1 : 0;
                    bool valid = need > 0 && c < 0xF5 && i + need < s.size() + 0;
                    for (size_t k = 1; valid && k <= need; ++k) {
                        valid = i + k < s.size() && (static_cast<unsigned char>(s[i + k]) & 0xC0) == 0x80;
                    }
                    if (valid) {
                        out.append(s, i, need + 1);
                        i += need;
                    } else {
                        out += "\\ufffd";
                    }
                }
        }
    }
    return out;
}

namespace {

void str(std::string& o, const char* key, const std::string& v) {
    o += '"';
    o += key;
    o += "\":\"";
    o += jsonEscape(v);
    o += '"';
}

void strArray(std::string& o, const char* key, const std::vector<std::string>& v) {
    o += '"';
    o += key;
    o += "\":[";
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) o += ',';
        o += '"' + jsonEscape(v[i]) + '"';
    }
    o += ']';
}

const char* severityName(Severity s) {
    switch (s) {
        case Severity::Info: return "info";
        case Severity::Warning: return "warning";
        case Severity::Blocker: return "blocker";
    }
    return "info";
}

}  // namespace

std::string AnalysisReport::toJson() const {
    std::string o = "{";
    str(o, "kind", kind);
    o += ",\"cancelled\":";
    o += cancelled ? "true" : "false";
    o += ',';
    str(o, "title", title);
    o += ',';
    str(o, "subtitle", subtitle);

    o += ",\"facts\":[";
    for (size_t i = 0; i < facts.size(); ++i) {
        if (i) o += ',';
        o += '{';
        str(o, "label", facts[i].label);
        o += ',';
        str(o, "value", facts[i].value);
        o += '}';
    }
    o += "],\"findings\":[";
    for (size_t i = 0; i < findings.size(); ++i) {
        if (i) o += ',';
        o += '{';
        str(o, "severity", severityName(findings[i].severity));
        o += ',';
        str(o, "text", findings[i].text);
        o += '}';
    }
    o += "],\"candidates\":[";
    for (size_t i = 0; i < candidates.size(); ++i) {
        const Candidate& c = candidates[i];
        if (i) o += ',';
        o += '{';
        str(o, "title", c.title);
        o += ',';
        str(o, "subtitle", c.subtitle);
        o += ',';
        str(o, "path", c.path);
        o += ',';
        str(o, "kind", c.kind);
        o += ',';
        str(o, "arch", c.arch);
        o += ",\"requiresStage\":" + std::to_string(c.requiresStage) + ',';
        str(o, "requirement", c.requirement);
        o += ",\"dylibCount\":" + std::to_string(c.dylibCount) + ',';
        strArray(o, "blockers", c.blockers);
        o += ',';
        strArray(o, "notes", c.notes);
        o += '}';
    }
    o += "],";
    strArray(o, "log", log);
    o += '}';
    return o;
}

}  // namespace ilayer::analysis
