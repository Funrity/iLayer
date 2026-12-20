package com.ilayer

import org.json.JSONArray
import org.json.JSONObject

enum class Severity { INFO, WARNING, BLOCKER }

data class Fact(val label: String, val value: String)

data class Finding(val severity: Severity, val text: String)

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
                )
            },
            log = o.optJSONArray("log").strings(),
            rawJson = json,
        )
    }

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
