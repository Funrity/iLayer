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

void num(std::string& o, const char* key, uint64_t v) {
    o += '"';
    o += key;
    o += "\":" + std::to_string(v);
}

void boolean(std::string& o, const char* key, bool v) {
    o += '"';
    o += key;
    o += v ? "\":true" : "\":false";
}

void detailJson(std::string& o, const MachODetail& d) {
    o += '{';
    boolean(o, "valid", d.valid); o += ',';
    str(o, "error", d.error); o += ',';
    str(o, "arch", d.arch); o += ',';
    str(o, "fileType", d.fileType); o += ',';
    strArray(o, "flags", d.flags); o += ',';
    num(o, "loadCommandCount", d.loadCommandCount); o += ',';
    num(o, "loadCommandBytes", d.loadCommandBytes); o += ',';
    strArray(o, "loadCommands", d.loadCommands); o += ',';
    str(o, "uuid", d.uuid); o += ',';
    str(o, "sourceVersion", d.sourceVersion); o += ',';
    str(o, "platform", d.platform); o += ',';
    str(o, "minOs", d.minOs); o += ',';
    str(o, "sdk", d.sdk); o += ',';
    boolean(o, "hasEntry", d.hasEntry); o += ',';
    num(o, "entryOffset", d.entryOffset); o += ',';
    num(o, "stackSize", d.stackSize); o += ',';
    boolean(o, "encrypted", d.encrypted); o += ',';
    boolean(o, "hasCodeSignature", d.hasCodeSignature); o += ',';
    num(o, "codeSignatureSize", d.codeSignatureSize); o += ',';
    boolean(o, "chainedFixups", d.chainedFixups); o += ',';
    boolean(o, "dyldInfo", d.dyldInfo); o += ',';
    num(o, "textSize", d.textSize); o += ',';
    o += "\"segments\":[";
    for (size_t i = 0; i < d.segments.size(); ++i) {
        const auto& g = d.segments[i];
        if (i) o += ',';
        o += '{';
        str(o, "name", g.name); o += ',';
        num(o, "vmAddr", g.vmAddr); o += ',';
        num(o, "vmSize", g.vmSize); o += ',';
        num(o, "fileOff", g.fileOff); o += ',';
        num(o, "fileSize", g.fileSize); o += ',';
        str(o, "prot", g.prot); o += ',';
        o += "\"sections\":[";
        for (size_t k = 0; k < g.sections.size(); ++k) {
            if (k) o += ',';
            o += '{';
            str(o, "name", g.sections[k].name); o += ',';
            num(o, "size", g.sections[k].size);
            o += '}';
        }
        o += "]}";
    }
    o += "],\"dylibs\":[";
    for (size_t i = 0; i < d.dylibs.size(); ++i) {
        if (i) o += ',';
        o += '{';
        str(o, "name", d.dylibs[i].name); o += ',';
        str(o, "kind", d.dylibs[i].kind);
        o += '}';
    }
    o += "],";
    strArray(o, "rpaths", d.rpaths); o += ',';
    boolean(o, "symbolsRead", d.symbolsRead); o += ',';
    num(o, "symbolCount", d.symbolCount); o += ',';
    num(o, "undefinedCount", d.undefinedCount); o += ',';
    o += "\"imports\":[";
    for (size_t i = 0; i < d.imports.size(); ++i) {
        if (i) o += ',';
        o += '{';
        str(o, "library", d.imports[i].library); o += ',';
        num(o, "count", d.imports[i].count); o += ',';
        strArray(o, "sample", d.imports[i].sample);
        o += '}';
    }
    o += "],";
    strArray(o, "importedClasses", d.importedClasses); o += ',';
    num(o, "importedClassCount", d.importedClassCount); o += ',';
    boolean(o, "hasObjc", d.hasObjc); o += ',';
    boolean(o, "hasSwift", d.hasSwift); o += ',';
    num(o, "swiftTypeCount", d.swiftTypeCount); o += ',';
    num(o, "swiftProtocolCount", d.swiftProtocolCount); o += ',';
    strArray(o, "swiftLibs", d.swiftLibs); o += ',';
    num(o, "objcClassCount", d.objcClassCount); o += ',';
    num(o, "objcCategoryCount", d.objcCategoryCount); o += ',';
    num(o, "objcProtocolCount", d.objcProtocolCount); o += ',';
    num(o, "objcSelectorCount", d.objcSelectorCount); o += ',';
    strArray(o, "objcClassNames", d.objcClassNames); o += ',';
    strArray(o, "notes", d.notes);
    o += '}';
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
        if (c.detail) {
            o += ",\"detail\":";
            detailJson(o, *c.detail);
        }
        o += '}';
    }
    o += "],\"importStats\":[";
    for (size_t i = 0; i < importStats.size(); ++i) {
        if (i) o += ',';
        o += '{';
        str(o, "name", importStats[i].name); o += ',';
        str(o, "kind", importStats[i].kind); o += ',';
        num(o, "apps", static_cast<uint64_t>(importStats[i].apps));
        o += '}';
    }
    o += "],";
    strArray(o, "log", log);
    o += '}';
    return o;
}

}  // namespace ilayer::analysis
