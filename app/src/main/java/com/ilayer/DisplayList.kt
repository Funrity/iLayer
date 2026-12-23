package com.ilayer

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
}

/** A frame published by the native UIKit (format: see ui/ui_host.h). */
class DisplayList(val widthPt: Float, val heightPt: Float, val ops: List<DrawOp>) {
    companion object {
        private const val MAGIC = 0x4C444C49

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
