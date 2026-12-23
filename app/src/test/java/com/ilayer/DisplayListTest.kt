package com.ilayer

import java.nio.ByteBuffer
import java.nio.ByteOrder
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class DisplayListTest {
    private fun header(): ByteBuffer = ByteBuffer.allocate(256).order(ByteOrder.LITTLE_ENDIAN).apply {
        putInt(0x4C444C49)
        putInt(1)
        putFloat(390f)
        putFloat(844f)
    }

    @Test
    fun parsesAllOperations() {
        val b = header()
        b.put(1); repeat(5) { b.putFloat(it.toFloat()) }; b.putInt(0xFF112233.toInt())
        b.put(4); repeat(5) { b.putFloat(1f) }
        val text = "Hi \u00e9".toByteArray(Charsets.UTF_8)
        b.put(3); repeat(5) { b.putFloat(2f) }; b.putInt(0xFF000000.toInt())
        b.put(1); b.put(2); b.put(3); b.put(0); b.putInt(text.size); b.put(text)
        b.put(5)
        val bytes = ByteArray(b.position()).also { b.flip(); b.get(it) }
        val list = DisplayList.parse(bytes)
        assertNotNull(list)
        assertEquals(390f, list!!.widthPt, 0f)
        assertEquals(4, list.ops.size)
        val fill = list.ops[0] as DrawOp.Fill
        assertEquals(0xFF112233.toInt(), fill.argb)
        val t = list.ops[2] as DrawOp.Text
        assertEquals("Hi \u00e9", t.text)
        assertTrue(t.bold)
        assertEquals(2, t.align)
        assertEquals(3, t.maxLines)
        assertEquals(DrawOp.Unclip, list.ops[3])
    }

    @Test
    fun honoursOffsetAndRejectsGarbage() {
        val b = header()
        val bytes = ByteArray(b.position() + 3).also { b.flip(); b.get(it, 3, b.limit()) }
        assertNotNull(DisplayList.parse(bytes, 3))
        assertNull(DisplayList.parse(ByteArray(4)))
        val bad = header().also { it.put(9) }
        assertNull(DisplayList.parse(ByteArray(bad.position()).also { bad.flip(); bad.get(it) }))
    }
}
