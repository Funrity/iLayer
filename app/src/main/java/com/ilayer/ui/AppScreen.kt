package com.ilayer.ui

import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.RoundRect
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.Path
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.graphics.drawscope.drawIntoCanvas
import androidx.compose.ui.graphics.nativeCanvas
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.drawText
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.rememberTextMeasurer
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Constraints
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import com.ilayer.DisplayList
import com.ilayer.DrawOp
import com.ilayer.RuntimeBridge
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.withContext

/** Full screen window that shows the frames of a running UIKit program and forwards touches to it. */
@Composable
fun AppScreen(onStop: () -> Unit) {
    Dialog(
        onDismissRequest = {},
        properties = DialogProperties(usePlatformDefaultWidth = false, decorFitsSystemWindows = false, dismissOnBackPress = false, dismissOnClickOutside = false),
    ) {
        AppCanvas(onStop)
    }
}

@Composable
private fun AppCanvas(onStop: () -> Unit) {
    var frame by remember { mutableStateOf<DisplayList?>(null) }
    val measurer = rememberTextMeasurer()
    val density = LocalDensity.current

    LaunchedEffect(Unit) {
        var seq = 0L
        while (true) {
            val bytes = withContext(Dispatchers.Default) { RuntimeBridge.uiFrame(seq) }
            if (bytes != null && bytes.size > 8) {
                var s = 0L
                for (i in 7 downTo 0) s = (s shl 8) or (bytes[i].toLong() and 0xFF)
                seq = s
                DisplayList.parse(bytes, 8)?.let { frame = it }
            }
            delay(16)
        }
    }

    Box(Modifier.fillMaxSize().background(Color.Black)) {
        Canvas(
            Modifier.fillMaxSize().pointerInput(frame?.widthPt) {
                val widthPt = frame?.widthPt ?: 390f
                val scale = size.width / widthPt
                awaitEachGesture {
                    val down = awaitFirstDown()
                    RuntimeBridge.uiTouch(0, down.position.x / scale, down.position.y / scale)
                    while (true) {
                        val change = awaitPointerEvent().changes.first()
                        if (change.pressed) {
                            RuntimeBridge.uiTouch(1, change.position.x / scale, change.position.y / scale)
                        } else {
                            RuntimeBridge.uiTouch(2, change.position.x / scale, change.position.y / scale)
                            break
                        }
                    }
                }
            },
        ) {
            val list = frame ?: return@Canvas
            val scale = size.width / list.widthPt
            var clips = 0
            for (op in list.ops) {
                when (op) {
                    is DrawOp.Fill -> drawRoundRect(
                        Color(op.argb), Offset(op.x * scale, op.y * scale), Size(op.w * scale, op.h * scale),
                        CornerRadius(op.radius * scale),
                    )
                    is DrawOp.Stroke -> drawRoundRect(
                        Color(op.argb), Offset(op.x * scale, op.y * scale), Size(op.w * scale, op.h * scale),
                        CornerRadius(op.radius * scale), style = Stroke(op.width * scale),
                    )
                    is DrawOp.Clip -> {
                        val path = Path().apply {
                            addRoundRect(
                                RoundRect(op.x * scale, op.y * scale, (op.x + op.w) * scale, (op.y + op.h) * scale, CornerRadius(op.radius * scale)),
                            )
                        }
                        drawContext.canvas.save()
                        drawContext.canvas.clipPath(path)
                        clips++
                    }
                    is DrawOp.Image -> DisplayList.bitmaps[op.id]?.let { bmp ->
                        drawImage(
                            bmp, dstOffset = androidx.compose.ui.unit.IntOffset((op.x * scale).toInt(), (op.y * scale).toInt()),
                            dstSize = androidx.compose.ui.unit.IntSize((op.w * scale).toInt().coerceAtLeast(1), (op.h * scale).toInt().coerceAtLeast(1)),
                            alpha = op.alpha.coerceIn(0f, 1f), filterQuality = androidx.compose.ui.graphics.FilterQuality.Medium,
                        )
                    }
                    is DrawOp.Shadow -> drawIntoCanvas { c ->
                        val paint = android.graphics.Paint(android.graphics.Paint.ANTI_ALIAS_FLAG)
                        paint.color = 0x01000000
                        paint.setShadowLayer(op.blur * scale, op.dx * scale, op.dy * scale, op.argb)
                        c.nativeCanvas.drawRoundRect(
                            op.x * scale, op.y * scale, (op.x + op.w) * scale, (op.y + op.h) * scale,
                            op.radius * scale, op.radius * scale, paint,
                        )
                    }
                    DrawOp.Unclip -> if (clips > 0) {
                        drawContext.canvas.restore()
                        clips--
                    }
                    is DrawOp.Text -> {
                        val wPx = (op.w * scale).toInt().coerceAtLeast(1)
                        val style = TextStyle(
                            color = Color(op.argb),
                            fontSize = with(density) { (op.size * scale).toSp() },
                            fontWeight = if (op.bold) FontWeight.Bold else FontWeight.Normal,
                            textAlign = when (op.align) {
                                1 -> TextAlign.Center
                                2 -> TextAlign.End
                                else -> TextAlign.Start
                            },
                        )
                        val layout = measurer.measure(
                            op.text, style,
                            overflow = TextOverflow.Ellipsis,
                            maxLines = if (op.maxLines == 0) Int.MAX_VALUE else op.maxLines,
                            constraints = Constraints(minWidth = wPx, maxWidth = wPx),
                        )
                        val top = op.y * scale + ((op.h * scale - layout.size.height) / 2f).coerceAtLeast(0f)
                        drawText(layout, topLeft = Offset(op.x * scale, top))
                    }
                }
            }
            repeat(clips) { drawContext.canvas.restore() }
        }
        FilledTonalButton(
            onClick = onStop,
            modifier = Modifier.align(Alignment.BottomCenter).navigationBarsPadding().padding(8.dp),
        ) { Text("Stop", fontSize = 12.sp) }
    }
}
