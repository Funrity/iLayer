package com.ilayer

import org.json.JSONArray
import org.json.JSONObject

enum class Severity { INFO, WARNING, BLOCKER }

data class Fact(val label: String, val value: String)

data class Finding(val severity: Severity, val text: String)

data class SectionInfo(val name: String, val size: Long)

data class SegmentInfo(
    val name: String,
    val vmAddr: Long,
    val vmSize: Long,
    val fileSize: Long,
    val prot: String,
    val sections: List<SectionInfo>,
)

data class DylibInfo(val name: String, val kind: String)

data class ImportGroup(val library: String, val count: Int, val sample: List<String>)

/** Stage 2: what one Mach-O binary is made of and what it needs (see macho_detail.h). */
data class MachODetail(
    val valid: Boolean,
    val error: String,
    val arch: String,
    val fileType: String,
    val flags: List<String>,
    val loadCommandCount: Int,
    val loadCommands: List<String>,
    val uuid: String,
    val sourceVersion: String,
    val platform: String,
    val minOs: String,
    val sdk: String,
    val hasEntry: Boolean,
    val entryOffset: Long,
    val encrypted: Boolean,
    val hasCodeSignature: Boolean,
    val chainedFixups: Boolean,
    val dyldInfo: Boolean,
    val textSize: Long,
    val segments: List<SegmentInfo>,
    val dylibs: List<DylibInfo>,
    val rpaths: List<String>,
    val symbolsRead: Boolean,
    val symbolCount: Int,
    val undefinedCount: Int,
    val imports: List<ImportGroup>,
    val importedClasses: List<String>,
    val importedClassCount: Int,
    val hasObjc: Boolean,
    val hasSwift: Boolean,
    val swiftTypeCount: Int = 0,
    val swiftProtocolCount: Int = 0,
    val objcClassCount: Int,
    val objcCategoryCount: Int,
    val objcProtocolCount: Int,
    val objcSelectorCount: Int,
    val objcClassNames: List<String>,
    val notes: List<String>,
)

/** How many analyzed programs import a function or an Objective-C class. */
data class ImportStat(val name: String, val kind: String, val apps: Int)

/** Something in the analyzed file that a later stage could try to run. */
data class Candidate(
    val title: String,
    val subtitle: String,
    val path: String,
    val kind: String,
    val arch: String,
    /** First roadmap stage that could run it (3..8); 0 = not a usable Mach-O. */
    val requiresStage: Int,
    val requirement: String,
    val dylibCount: Int,
    val blockers: List<String>,
    val notes: List<String>,
    val detail: MachODetail? = null,
) {
    val usable: Boolean get() = blockers.isEmpty()
}

data class AnalysisReport(
    /** "ipa", "ipsw" or "unknown". */
    val kind: String,
    val cancelled: Boolean,
    val title: String,
    val subtitle: String,
    val facts: List<Fact>,
    val findings: List<Finding>,
    val candidates: List<Candidate>,
    val importStats: List<ImportStat>,
    val log: List<String>,
    val rawJson: String,
) {
    val hasBlocker: Boolean get() = findings.any { it.severity == Severity.BLOCKER }
}

data class AnalysisProgress(val fraction: Float, val stage: String)

/** Parses the JSON produced by the native analyzer (see report.cpp). */
object ReportParser {
    fun parse(json: String): AnalysisReport {
        val o = JSONObject(json)
        return AnalysisReport(
            kind = o.optString("kind", "unknown"),
            cancelled = o.optBoolean("cancelled", false),
            title = o.optString("title"),
            subtitle = o.optString("subtitle"),
            facts = o.optJSONArray("facts").objects().map { Fact(it.optString("label"), it.optString("value")) },
            findings = o.optJSONArray("findings").objects().map {
                Finding(
                    when (it.optString("severity")) {
                        "blocker" -> Severity.BLOCKER
                        "warning" -> Severity.WARNING
                        else -> Severity.INFO
                    },
                    it.optString("text"),
                )
            },
            candidates = o.optJSONArray("candidates").objects().map {
                Candidate(
                    title = it.optString("title"),
                    subtitle = it.optString("subtitle"),
                    path = it.optString("path"),
                    kind = it.optString("kind"),
                    arch = it.optString("arch"),
                    requiresStage = it.optInt("requiresStage"),
                    requirement = it.optString("requirement"),
                    dylibCount = it.optInt("dylibCount"),
                    blockers = it.optJSONArray("blockers").strings(),
                    notes = it.optJSONArray("notes").strings(),
                    detail = it.optJSONObject("detail")?.let(::parseDetail),
                )
            },
            importStats = o.optJSONArray("importStats").objects().map {
                ImportStat(it.optString("name"), it.optString("kind"), it.optInt("apps"))
            },
            log = o.optJSONArray("log").strings(),
            rawJson = json,
        )
    }

    private fun parseDetail(d: JSONObject): MachODetail = MachODetail(
        valid = d.optBoolean("valid"),
        error = d.optString("error"),
        arch = d.optString("arch"),
        fileType = d.optString("fileType"),
        flags = d.optJSONArray("flags").strings(),
        loadCommandCount = d.optInt("loadCommandCount"),
        loadCommands = d.optJSONArray("loadCommands").strings(),
        uuid = d.optString("uuid"),
        sourceVersion = d.optString("sourceVersion"),
        platform = d.optString("platform"),
        minOs = d.optString("minOs"),
        sdk = d.optString("sdk"),
        hasEntry = d.optBoolean("hasEntry"),
        entryOffset = d.optLong("entryOffset"),
        encrypted = d.optBoolean("encrypted"),
        hasCodeSignature = d.optBoolean("hasCodeSignature"),
        chainedFixups = d.optBoolean("chainedFixups"),
        dyldInfo = d.optBoolean("dyldInfo"),
        textSize = d.optLong("textSize"),
        segments = d.optJSONArray("segments").objects().map { g ->
            SegmentInfo(
                name = g.optString("name"),
                vmAddr = g.optLong("vmAddr"),
                vmSize = g.optLong("vmSize"),
                fileSize = g.optLong("fileSize"),
                prot = g.optString("prot"),
                sections = g.optJSONArray("sections").objects().map { SectionInfo(it.optString("name"), it.optLong("size")) },
            )
        },
        dylibs = d.optJSONArray("dylibs").objects().map { DylibInfo(it.optString("name"), it.optString("kind")) },
        rpaths = d.optJSONArray("rpaths").strings(),
        symbolsRead = d.optBoolean("symbolsRead"),
        symbolCount = d.optInt("symbolCount"),
        undefinedCount = d.optInt("undefinedCount"),
        imports = d.optJSONArray("imports").objects().map {
            ImportGroup(it.optString("library"), it.optInt("count"), it.optJSONArray("sample").strings())
        },
        importedClasses = d.optJSONArray("importedClasses").strings(),
        importedClassCount = d.optInt("importedClassCount"),
        hasObjc = d.optBoolean("hasObjc"),
        hasSwift = d.optBoolean("hasSwift"),
        swiftTypeCount = d.optInt("swiftTypeCount"),
        swiftProtocolCount = d.optInt("swiftProtocolCount"),
        objcClassCount = d.optInt("objcClassCount"),
        objcCategoryCount = d.optInt("objcCategoryCount"),
        objcProtocolCount = d.optInt("objcProtocolCount"),
        objcSelectorCount = d.optInt("objcSelectorCount"),
        objcClassNames = d.optJSONArray("objcClassNames").strings(),
        notes = d.optJSONArray("notes").strings(),
    )

    /** Parses "0.250|Scanning /usr/libexec". Never throws. */
    fun parseProgress(raw: String): AnalysisProgress {
        val bar = raw.indexOf('|')
        if (bar < 0) return AnalysisProgress(0f, raw)
        val fraction = raw.substring(0, bar).toFloatOrNull()?.coerceIn(0f, 1f) ?: 0f
        return AnalysisProgress(fraction, raw.substring(bar + 1))
    }

    private fun JSONArray?.objects(): List<JSONObject> =
        if (this == null) emptyList() else (0 until length()).mapNotNull { optJSONObject(it) }

    private fun JSONArray?.strings(): List<String> =
        if (this == null) emptyList() else (0 until length()).map { optString(it) }
}
