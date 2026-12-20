#include "analyzer.h"

#include <cstdio>
#include <exception>

namespace ilayer::analysis {

std::string humanSize(uint64_t bytes) {
    static const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double v = static_cast<double>(bytes);
    size_t u = 0;
    while (v >= 1024.0 && u + 1 < sizeof(units) / sizeof(units[0])) {
        v /= 1024.0;
        ++u;
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), u == 0 ? "%.0f %s" : "%.1f %s", v, units[u]);
    return buf;
}

AnalysisReport analyzeFile(SourcePtr source, const std::string& displayName, AnalysisContext& ctx) {
    AnalysisReport report;
    report.title = displayName;
    report.fact("File size", humanSize(source->size()));
    try {
        ctx.setStage("Reading archive index", 0.02);
        std::string error;
        auto zip = ZipArchive::open(source, &error);
        if (!zip) {
            report.kind = "unknown";
            report.block("Cannot open the file as a ZIP archive: " + error);
            report.info("iLayer accepts .ipa (app) and .ipsw (firmware) files, both of which are ZIP archives.");
            return report;
        }
        report.fact("Archive entries", std::to_string(zip->entries().size()));

        bool hasPayloadApp = false, hasManifest = false, hasKernel = false;
        for (const auto& e : zip->entries()) {
            if (e.name.rfind("Payload/", 0) == 0 && e.name.find(".app/") != std::string::npos) hasPayloadApp = true;
            if (e.name == "BuildManifest.plist" || e.name == "Restore.plist") hasManifest = true;
            if (e.name.rfind("kernelcache", 0) == 0) hasKernel = true;
        }

        if (hasPayloadApp) {
            report.kind = "ipa";
            analyzeIpa(*zip, report, ctx);
        } else if (hasManifest && hasKernel) {
            report.kind = "ipsw";
            analyzeIpsw(*zip, report, ctx);
        } else {
            report.kind = "unknown";
            report.block("The ZIP archive is neither an IPA (no Payload/*.app) nor an IPSW (no BuildManifest.plist with a kernelcache).");
            std::string names;
            for (size_t i = 0; i < zip->entries().size() && i < 8; ++i) {
                names += (i ? ", " : "") + zip->entries()[i].name;
            }
            report.info("First entries: " + names);
        }
        if (ctx.cancelled()) report.cancelled = true;
        ctx.setStage(report.cancelled ? "Cancelled" : "Done", 1.0);
    } catch (const std::exception& e) {
        report.block(std::string("Analysis stopped by an internal error: ") + e.what());
    } catch (...) {
        report.block("Analysis stopped by an unknown internal error.");
    }
    return report;
}

}  // namespace ilayer::analysis
