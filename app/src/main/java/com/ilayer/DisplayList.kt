package com.ilayer

import android.graphics.Bitmap
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import java.nio.ByteBuffer
import java.nio.ByteOrder

/** One drawing command of a UIKit frame. Coordinates are points, absolute within the screen. */
sealed interface DrawOp {
    data class Fill(val x: Float, val y: Float, val w: Float, val h: Float, val radius: Float, val argb: Int) : DrawOp
    data class Stroke(val x: Float, val y: Float, val w: Float, val h: Float, val radius: Float, val width: Float, val argb: Int) : DrawOp
    data class Text(
        val x: Float, val y: Float, val w: Float, val h: Float,
        val size: Float, val argb: Int, val bold: Boolean, val align: Int, val maxLines: Int, val text: String,
    ) : DrawOp
    data class Clip(val x: Float, val y: Float, val w: Float, val h: Float, val radius: Float) : DrawOp
    data object Unclip : DrawOp
    data class Image(val id: Int, val x: Float, val y: Float, val w: Float, val h: Float, val alpha: Float) : DrawOp
    data class Shadow(
        val x: Float, val y: Float, val w: Float, val h: Float, val radius: Float,
        val blur: Float, val dx: Float, val dy: Float, val argb: Int,
    ) : DrawOp
}

/** A frame published by the native UIKit (format: see ui/ui_host.h). */
class DisplayList(val widthPt: Float, val heightPt: Float, val ops: List<DrawOp>) {
    companion object {
        private const val MAGIC = 0x4C444C49

        /** Images delivered by the native UIKit, by id; filled while parsing so a dropped frame loses nothing. */
        val bitmaps: MutableMap<Int, ImageBitmap> = java.util.concurrent.ConcurrentHashMap()

        /** Parses a frame; [offset] skips the 8 byte sequence number the JNI layer prepends. Null if malformed. */
        fun parse(data: ByteArray, offset: Int = 0): DisplayList? {
            if (data.size - offset < 16) return null
            val b = ByteBuffer.wrap(data, offset, data.size - offset).order(ByteOrder.LITTLE_ENDIAN)
            if (b.getInt() != MAGIC || b.getInt() != 1) return null
            val w = b.getFloat()
            val h = b.getFloat()
            val ops = ArrayList<DrawOp>()
            try {
                while (b.hasRemaining()) {
                    when (b.get().toInt()) {
                        1 -> ops += DrawOp.Fill(b.getFloat(), b.getFloat(), b.getFloat(), b.getFloat(), b.getFloat(), b.getInt())
                        2 -> ops += DrawOp.Stroke(b.getFloat(), b.getFloat(), b.getFloat(), b.getFloat(), b.getFloat(), b.getFloat(), b.getInt())
                        3 -> {
                            val x = b.getFloat(); val y = b.getFloat(); val tw = b.getFloat(); val th = b.getFloat()
                            val size = b.getFloat(); val argb = b.getInt()
                            val bold = b.get().toInt() != 0
                            val align = b.get().toInt()
                            val lines = b.get().toInt() and 0xFF
                            b.get()
                            val n = b.getInt()
                            if (n < 0 || n > b.remaining()) return null
                            val bytes = ByteArray(n)
                            b.get(bytes)
                            ops += DrawOp.Text(x, y, tw, th, size, argb, bold, align, lines, String(bytes, Charsets.UTF_8))
                        }
                        4 -> ops += DrawOp.Clip(b.getFloat(), b.getFloat(), b.getFloat(), b.getFloat(), b.getFloat())
                        5 -> ops += DrawOp.Unclip
                        6 -> {
                            val id = b.getInt(); val iw = b.getInt(); val ih = b.getInt()
                            val count = iw.toLong() * ih.toLong()
                            if (iw <= 0 || ih <= 0 || count * 4 > b.remaining()) return null
                            if (bitmaps.containsKey(id)) {
                                b.position(b.position() + (count * 4).toInt())
                            } else {
                                val px = IntArray(count.toInt())
                                b.asIntBuffer().get(px)
                                b.position(b.position() + (count * 4).toInt())
                                if (bitmaps.size > 64) bitmaps.clear()
                                bitmaps[id] = Bitmap.createBitmap(px, iw, ih, Bitmap.Config.ARGB_8888).asImageBitmap()
                            }
                        }
                        7 -> {
                            val x = b.getFloat(); val y = b.getFloat(); val iw = b.getFloat(); val ih = b.getFloat()
                            val al = b.getFloat(); val id = b.getInt()
                            ops += DrawOp.Image(id, x, y, iw, ih, al)
                        }
                        8 -> ops += DrawOp.Shadow(
                            b.getFloat(), b.getFloat(), b.getFloat(), b.getFloat(), b.getFloat(),
                            b.getFloat(), b.getFloat(), b.getFloat(), b.getInt(),
                        )
                        else -> return null
                    }
                }
            } catch (e: java.nio.BufferUnderflowException) {
                return null
            }
            return DisplayList(w, h, ops)
        }
    }
}
