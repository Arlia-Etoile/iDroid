// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel.ui

import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.tween
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.relocation.BringIntoViewRequester
import androidx.compose.foundation.relocation.bringIntoViewRequester
import androidx.compose.foundation.selection.toggleable
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.drawWithContent
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.layout.boundsInWindow
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.heading
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.IntSize
import androidx.compose.ui.unit.dp
import kotlinx.coroutines.delay

/** One setting. The page that shows it says what it is; this package says what it looks like. */
sealed interface Item {
    /** What the search on the settings' first page finds it by. */
    val title: String
}

/** On or off. */
class SwitchItem(override val title: String, val on: Boolean, val onChange: (Boolean) -> Unit) : Item

/**
 * One of [options], from a menu that asks for them as it opens, with a [note] on all of them above.
 * One not [enabled] shows its [value] alone.
 */
class ChoiceItem(
    override val title: String,
    val value: String,
    val options: () -> List<Option>,
    val selected: Int,
    val note: String? = null,
    val enabled: Boolean = true,
    val onPick: (Int) -> Unit,
) : Item

/** What is neither: drawn by the page. */
class CustomItem(override val title: String, val content: @Composable () -> Unit) : Item

/**
 * Rows that belong together. The rows have a title and a value only: what does not go without
 * saying is the [footer], in a sentence or two, and a row that needs one of its own is a section.
 */
class Section(val items: List<Item>, val header: String? = null, val footer: String? = null)

private val CARD = RoundedCornerShape(26.dp)

/** A card of rows with its name above and what is to know of them below. [focus]: the title of a row to point out. */
@Composable
fun SectionCard(section: Section, focus: String? = null) = Column(Modifier.fillMaxWidth()) {
    val palette = LocalPalette.current
    section.header?.let {
        Text(
            it, Modifier.padding(start = 16.dp, end = 16.dp, bottom = 8.dp).semantics { heading() },
            Type.section, palette.secondary,
        )
    }
    Column(Modifier.fillMaxWidth().clip(CARD).background(palette.card)) {
        section.items.forEachIndexed { i, item ->
            if (i > 0) Box(
                Modifier.padding(start = 16.dp, end = 16.dp).fillMaxWidth().height(1.dp)
                    .background(palette.separator),
            )
            Pointed(item.title == focus) {
                when (item) {
                    is SwitchItem -> SwitchRow(item)
                    is ChoiceItem -> ChoiceRow(item)
                    is CustomItem -> item.content()
                }
            }
        }
    }
    section.footer?.let {
        Text(it, Modifier.padding(start = 16.dp, end = 16.dp, top = 8.dp), Type.footnote, palette.secondary)
    }
}

/** Brings a row that was searched for into view and tints it twice. */
@Composable
private fun Pointed(wanted: Boolean, row: @Composable () -> Unit) {
    if (!wanted) return row()
    val request = remember { BringIntoViewRequester() }
    val tint = remember { Animatable(0f) }
    var size by remember { mutableStateOf(IntSize.Zero) }
    val margin = with(LocalDensity.current) { 180.dp.toPx() }
    LaunchedEffect(Unit) {
        delay(250)
        // Clear of the header and of a bar at the bottom.
        request.bringIntoView(Rect(0f, -margin, size.width.toFloat(), size.height + margin))
        repeat(2) {
            tint.animateTo(1f, tween(320))
            tint.animateTo(0f, tween(480))
        }
    }
    Box(
        Modifier.bringIntoViewRequester(request).onSizeChanged { size = it }.drawWithContent {
            drawContent()
            if (tint.value > 0) drawRect(Palette.Action, alpha = .22f * tint.value)
        },
    ) { row() }
}

@Composable
private fun SwitchRow(item: SwitchItem) = Row(
    Modifier.fillMaxWidth().heightIn(min = 52.dp)
        .toggleable(item.on, role = Role.Switch, onValueChange = item.onChange)
        .padding(horizontal = 16.dp, vertical = 10.dp),
    horizontalArrangement = Arrangement.spacedBy(12.dp),
    verticalAlignment = Alignment.CenterVertically,
) {
    Text(item.title, Modifier.weight(1f))
    Toggle(item.on)
}

@Composable
private fun ChoiceRow(item: ChoiceItem) {
    val overlay = LocalOverlay.current
    val palette = LocalPalette.current
    var place by remember { mutableStateOf(Rect.Zero) }
    // The value beside the title, or below it where the two need more than the row has.
    FlowRow(
        Modifier.fillMaxWidth().heightIn(min = 52.dp)
            .onGloballyPositioned { place = it.boundsInWindow() }
            .clickable(item.enabled, role = Role.DropdownList) {
                overlay.menu(item.title, place, item.options(), item.selected, item.note, item.onPick)
            }
            .alpha(if (item.enabled) 1f else .5f)
            .padding(horizontal = 16.dp, vertical = 10.dp),
        horizontalArrangement = Arrangement.SpaceBetween,
        verticalArrangement = Arrangement.spacedBy(2.dp, Alignment.CenterVertically),
        itemVerticalAlignment = Alignment.CenterVertically,
    ) {
        Text(item.title, Modifier.padding(end = 12.dp))
        Row(
            horizontalArrangement = Arrangement.spacedBy(4.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(item.value, Modifier.weight(1f, fill = false), color = palette.secondary)
            if (item.enabled) Sign(Signs.UpDown, 17.dp, palette.secondary)
        }
    }
}
