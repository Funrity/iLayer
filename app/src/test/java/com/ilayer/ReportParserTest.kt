package com.ilayer

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class ReportParserTest {

    // Shape produced by the native analyzer (analysis/report.cpp).
    private val json = """
        {"kind":"ipsw","cancelled":false,"title":"iOS 12.1 (16B92)","subtitle":"iPhone11,4",
         "facts":[{"label":"Device","value":"iPhone11,4"}],
         "findings":[{"severity":"warning","text":"careful"},{"severity":"blocker","text":"stop"},{"severity":"info","text":"fyi"}],
         "candidates":[
           {"title":"simpled","subtitle":"launchd: com.test","path":"/usr/libexec/simpled","kind":"daemon","arch":"arm64",
            "requiresStage":3,"requirement":"libSystem only","dylibCount":1,"blockers":[],"notes":["n1"]},
           {"title":"enc","subtitle":"","path":"/usr/libexec/enc","kind":"tool","arch":"arm64",
            "requiresStage":3,"requirement":"","dylibCount":1,"blockers":["FairPlay"],"notes":[]}],
         "log":["line 1"]}
    """.trimIndent()

    @Test
    fun parsesAllSections() {
        val r = ReportParser.parse(json)
        assertEquals("ipsw", r.kind)
        assertFalse(r.cancelled)
        assertEquals("iOS 12.1 (16B92)", r.title)
        assertEquals(listOf(Fact("Device", "iPhone11,4")), r.facts)
        assertEquals(
            listOf(Severity.WARNING, Severity.BLOCKER, Severity.INFO),
            r.findings.map { it.severity },
        )
        assertTrue(r.hasBlocker)
        assertEquals(2, r.candidates.size)
        assertEquals(3, r.candidates[0].requiresStage)
        assertTrue(r.candidates[0].usable)
        assertFalse(r.candidates[1].usable)
        assertEquals(listOf("n1"), r.candidates[0].notes)
        assertEquals(listOf("line 1"), r.log)
        assertEquals(null, r.candidates[0].detail)
        assertEquals(json, r.rawJson)
    }

    @Test
    fun parsesMachODetailAndImportStats() {
        val detailJson = """
            {"kind":"ipa","candidates":[{"title":"Demo","path":"/x","kind":"app","arch":"arm64e","requiresStage":6,
              "detail":{"valid":true,"error":"","arch":"arm64e","fileType":"executable","flags":["PIE"],
                "loadCommandCount":15,"loadCommandBytes":1040,"loadCommands":["LC_SYMTAB"],"uuid":"A0A1","sourceVersion":"1.2.3.0.0",
                "platform":"iOS","minOs":"12.0","sdk":"12.1","hasEntry":true,"entryOffset":2048,"stackSize":0,
                "encrypted":false,"hasCodeSignature":true,"codeSignatureSize":1024,"chainedFixups":false,"dyldInfo":true,"textSize":256,
                "segments":[{"name":"__TEXT","vmAddr":4294967296,"vmSize":16384,"fileOff":0,"fileSize":4096,"prot":"r-x",
                  "sections":[{"name":"__text","size":256}]}],
                "dylibs":[{"name":"/usr/lib/libSystem.B.dylib","kind":"load"}],"rpaths":[],
                "symbolsRead":true,"symbolCount":7,"undefinedCount":6,
                "imports":[{"library":"/usr/lib/libSystem.B.dylib","count":2,"sample":["_malloc","_dispatch_async"]}],
                "importedClasses":["NSObject"],"importedClassCount":1,"hasObjc":true,"hasSwift":false,
                "objcClassCount":2,"objcCategoryCount":0,"objcProtocolCount":0,"objcSelectorCount":3,
                "objcClassNames":["AppDelegate"],"notes":[]}}],
             "importStats":[{"name":"_malloc","kind":"function","apps":5}]}
        """.trimIndent()
        val r = ReportParser.parse(detailJson)
        val d = r.candidates[0].detail!!
        assertTrue(d.valid)
        assertEquals("arm64e", d.arch)
        assertEquals(4294967296L, d.segments[0].vmAddr)
        assertEquals("__text", d.segments[0].sections[0].name)
        assertEquals(listOf("_malloc", "_dispatch_async"), d.imports[0].sample)
        assertEquals(1, d.importedClassCount)
        assertEquals(listOf(ImportStat("_malloc", "function", 5)), r.importStats)
    }

    @Test
    fun toleratesMissingFields() {
        val r = ReportParser.parse("{}")
        assertEquals("unknown", r.kind)
        assertTrue(r.candidates.isEmpty())
        assertTrue(r.findings.isEmpty())
    }

    @Test(expected = org.json.JSONException::class)
    fun rejectsInvalidJson() {
        ReportParser.parse("not json")
    }

    @Test
    fun parsesProgress() {
        val p = ReportParser.parseProgress("0.250|Scanning /usr/libexec")
        assertEquals(0.25f, p.fraction, 0.0001f)
        assertEquals("Scanning /usr/libexec", p.stage)
        assertEquals(1f, ReportParser.parseProgress("7|x").fraction, 0f)   // clamped
        assertEquals(0f, ReportParser.parseProgress("garbage").fraction, 0f)
        assertEquals("a|b", ReportParser.parseProgress("0.5|a|b").stage)
    }
}
