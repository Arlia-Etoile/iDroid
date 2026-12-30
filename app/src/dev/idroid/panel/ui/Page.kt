// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel.ui

import androidx.activity.compose.BackHandler
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.slideInVertically
import androidx.compose.animation.slideOutVertically
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.asPaddingValues
import androidx.compose.foundation.layout.calculateEndPadding
import androidx.compose.foundation.layout.calculateStartPadding
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawing
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalLayoutDirection
import androidx.compose.ui.semantics.clearAndSetSemantics
import androidx.compose.ui.semantics.heading
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import com.kyant.backdrop.backdrops.layerBackdrop
import com.kyant.backdrop.backdrops.rememberLayerBackdrop

val LocalOverlay = staticCompositionLocalOf<Overlay> { error("no Page") }

/** A list stretched over a tablet reads worse than one with margins. */
private val COLUMN = 600.dp
private val BAR = 62.dp

/**
 * One screen of settings: a column that scrolls under a glass back button and the title, a glass
 * [bar] at the bottom while there is one, and over it all what an [Overlay] shows.
 */
@Composable
fun Page(
    title: String,
    back: String,
    onBack: () -> Unit,
    bar: (@Composable () -> Unit)? = null,
    content: @Composable ColumnScope.() -> Unit,
) {
    val palette = LocalPalette.current
    val backdrop = rememberLayerBackdrop()
    val overlay = remember { Overlay() }
    var barHeight by remember { mutableIntStateOf(0) }
    val insets = WindowInsets.safeDrawing.asPaddingValues()
    val direction = LocalLayoutDirection.current
    val top = insets.calculateTopPadding()
    val sides = Modifier.padding(
        start = insets.calculateStartPadding(direction) + 16.dp,
        end = insets.calculateEndPadding(direction) + 16.dp,
    )
    CompositionLocalProvider(LocalBackdrop provides backdrop, LocalOverlay provides overlay) {
        Box(Modifier.fillMaxSize().background(palette.background)) {
            Box(
                Modifier.fillMaxSize()
                    .then(if (overlay.open) Modifier.clearAndSetSemantics { } else Modifier),
            ) {
                Box(Modifier.fillMaxSize().layerBackdrop(backdrop).background(palette.background)) {
                    Column(
                        Modifier.fillMaxSize().verticalScroll(rememberScrollState()).then(sides)
                            .padding(
                                top = top + BAR,
                                bottom = insets.calculateBottomPadding() + 32.dp + if (bar == null) 0.dp
                                    else with(LocalDensity.current) { barHeight.toDp() },
                            ),
                        horizontalAlignment = Alignment.CenterHorizontally,
                    ) {
                        Column(
                            Modifier.widthIn(max = COLUMN).fillMaxWidth(),
                            verticalArrangement = Arrangement.spacedBy(22.dp),
                            content = content,
                        )
                    }
                    Box(
                        Modifier.fillMaxWidth().height(top + BAR).background(
                            Brush.verticalGradient(
                                0f to palette.background,
                                .7f to palette.background.copy(alpha = .92f),
                                1f to palette.background.copy(alpha = 0f),
                            ),
                        ),
                    )
                }
                Box(Modifier.padding(top = top).then(sides).fillMaxWidth().height(52.dp)) {
                    GlassButton(Signs.Back, back, Modifier.align(Alignment.CenterStart), onBack)
                    Text(
                        title,
                        Modifier.align(Alignment.Center).padding(horizontal = 56.dp).semantics { heading() },
                        Type.headline, align = TextAlign.Center, maxLines = 1,
                    )
                }
                AnimatedVisibility(
                    bar != null,
                    Modifier.align(Alignment.BottomCenter).onSizeChanged { barHeight = it.height }.then(sides)
                        .padding(bottom = insets.calculateBottomPadding() + 12.dp).widthIn(max = COLUMN),
                    enter = slideInVertically { it * 2 } + fadeIn(),
                    exit = slideOutVertically { it * 2 } + fadeOut(),
                ) {
                    // Kept while it slides away, when there is none any more.
                    val last = remember { arrayOfNulls<@Composable () -> Unit>(1) }
                    if (bar != null) last[0] = bar
                    last[0]?.invoke()
                }
            }
            OverlayHost(overlay)
        }
    }
    BackHandler(overlay.open) { overlay.dismiss() }
}
