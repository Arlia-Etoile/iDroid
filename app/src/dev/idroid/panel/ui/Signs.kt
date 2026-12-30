// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel.ui

import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.size
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.drawBehind
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.StrokeJoin
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.graphics.drawscope.withTransform
import androidx.compose.ui.graphics.vector.PathParser
import androidx.compose.ui.platform.LocalLayoutDirection
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.LayoutDirection

/** iDroid's own line drawings, on a square of 24. [turns]: points the other way where text runs right to left. */
enum class Signs(internal val path: String, internal val weight: Float, internal val turns: Boolean = false) {
    Back("M14.5 5 7.500 12l7 7", 2.3f, turns = true),
    Check("m5 12.500 4.500 4.500L19 7.500", 2.6f),
    UpDown("m8 9.500 4-4 4 4M8 14.500l4 4 4-4", 2.1f),
}

@Composable
fun Sign(sign: Signs, size: Dp, color: Color, modifier: Modifier = Modifier) {
    val path = remember(sign) { PathParser().parsePathString(sign.path).toPath() }
    val flip = sign.turns && LocalLayoutDirection.current == LayoutDirection.Rtl
    Spacer(
        modifier.size(size).drawBehind {
            val scale = this.size.width / 24
            withTransform({
                scale(if (flip) -scale else scale, scale, androidx.compose.ui.geometry.Offset.Zero)
                if (flip) translate(-24f, 0f)
            }) {
                drawPath(path, color, style = Stroke(sign.weight, cap = StrokeCap.Round, join = StrokeJoin.Round))
            }
        },
    )
}
