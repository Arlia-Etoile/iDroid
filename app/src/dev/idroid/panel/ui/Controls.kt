// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel.ui

import androidx.compose.animation.animateColorAsState
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.animation.core.spring
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.Orientation
import androidx.compose.foundation.gestures.draggable
import androidx.compose.foundation.gestures.rememberDraggableState
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.drawBehind
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.drawscope.DrawScope
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalLayoutDirection
import androidx.compose.ui.semantics.ProgressBarRangeInfo
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.disabled
import androidx.compose.ui.semantics.progressBarRangeInfo
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.semantics.setProgress
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.LayoutDirection
import androidx.compose.ui.unit.dp

/** A round button of glass with a sign on it, called [label] where it is read out. */
@Composable
fun GlassButton(sign: Signs, label: String, modifier: Modifier = Modifier, onClick: () -> Unit) = Box(
    modifier.size(44.dp).glass(CircleShape).clickable(role = Role.Button, onClick = onClick)
        .semantics { contentDescription = label },
    Alignment.Center,
) { Sign(sign, 21.dp, LocalPalette.current.ink) }

@Composable
fun CapsuleButton(
    label: String,
    modifier: Modifier = Modifier,
    fill: Color = Palette.Action,
    ink: Color = Color.White,
    onClick: () -> Unit,
) = Box(
    modifier.heightIn(min = 48.dp).clip(RoundedCornerShape(24.dp)).background(fill)
        .clickable(role = Role.Button, onClick = onClick).padding(horizontal = 20.dp, vertical = 8.dp),
    Alignment.Center,
) { Text(label, style = Type.button, color = ink, align = TextAlign.Center) }

/** The bar of glass at a page's bottom: what waits, and the one button that settles it. */
@Composable
fun ActionBar(title: String, detail: String, action: String, onAction: () -> Unit) = Row(
    Modifier.fillMaxWidth().glass(RoundedCornerShape(32.dp))
        .padding(start = 20.dp, top = 8.dp, end = 8.dp, bottom = 8.dp),
    horizontalArrangement = Arrangement.spacedBy(12.dp),
    verticalAlignment = Alignment.CenterVertically,
) {
    Column(Modifier.weight(1f)) {
        Text(title, style = Type.section)
        Text(detail, style = Type.footnote)
    }
    CapsuleButton(action, onClick = onAction)
}

/** The picture of a switch. The row it stands in is what is tapped and read out. */
@Composable
fun Toggle(on: Boolean, enabled: Boolean = true) {
    val off = LocalPalette.current.fill
    val at by animateFloatAsState(if (on) 1f else 0f, spring(.8f, 600f), label = "knob")
    val track by animateColorAsState(if (on) Palette.On else off, label = "track")
    val rtl = LocalLayoutDirection.current == LayoutDirection.Rtl
    Box(
        Modifier.size(58.dp, 28.dp).drawBehind {
            drawCapsule(track.copy(alpha = track.alpha * if (enabled) 1f else .45f), Offset.Zero, size)
            val gap = 2.dp.toPx()
            val knob = Size(36.dp.toPx(), size.height - 2 * gap)
            val run = size.width - knob.width - 2 * gap
            drawKnob(Offset(gap + run * if (rtl) 1 - at else at, gap), knob)
        },
    )
}

/** A value between 0 and 1, called [label] where it is read out. */
@Composable
fun Slider(label: String, value: Float, enabled: Boolean, modifier: Modifier = Modifier, onChange: (Float) -> Unit) {
    val palette = LocalPalette.current
    val rtl = LocalLayoutDirection.current == LayoutDirection.Rtl
    val latest by rememberUpdatedState(value)
    val change by rememberUpdatedState(onChange)
    var width by remember { mutableFloatStateOf(1f) }
    var held by remember { mutableFloatStateOf(0f) }
    val drag = rememberDraggableState { pixels ->
        held += (if (rtl) -pixels else pixels) / width
        change(held.coerceIn(0f, 1f))
    }
    Box(
        modifier.fillMaxWidth().height(44.dp)
            .semantics {
                contentDescription = label
                progressBarRangeInfo = ProgressBarRangeInfo(value, 0f..1f)
                if (enabled) setProgress { change(it.coerceIn(0f, 1f)); true } else disabled()
            }
            .draggable(drag, Orientation.Horizontal, enabled, onDragStarted = { held = latest })
            .onSizeChanged { width = (it.width - 38f * it.height / 44f).coerceAtLeast(1f) }
            .drawBehind {
                val knob = Size(38.dp.toPx(), 24.dp.toPx())
                val line = 6.dp.toPx()
                val y = (size.height - line) / 2
                val x = (size.width - knob.width) * if (rtl) 1 - value else value
                val fade = if (enabled) 1f else .45f
                drawCapsule(palette.fill, Offset(0f, y), Size(size.width, line))
                val filled = x + knob.width / 2
                drawCapsule(
                    Palette.Action.copy(alpha = fade), Offset(if (rtl) filled else 0f, y),
                    Size(if (rtl) size.width - filled else filled, line),
                )
                drawKnob(Offset(x, (size.height - knob.height) / 2), knob)
            },
    )
}

private fun DrawScope.drawCapsule(color: Color, at: Offset, size: Size) =
    drawRoundRect(color, at, size, CornerRadius(size.height / 2))

/** White on either theme, with a shade that lifts it from a white card. */
private fun DrawScope.drawKnob(at: Offset, size: Size) {
    for (i in 3 downTo 1) {
        val grow = i * .7f.dp.toPx()
        drawCapsule(
            Color.Black.copy(alpha = .045f), Offset(at.x - grow, at.y - grow + 1.dp.toPx()),
            Size(size.width + 2 * grow, size.height + 2 * grow),
        )
    }
    drawCapsule(Color.White, at, size)
}
