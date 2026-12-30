// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel

import android.content.Context
import android.content.Intent
import android.content.SharedPreferences
import android.content.res.Configuration
import android.graphics.drawable.ColorDrawable
import android.os.Build
import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.SystemBarStyle
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.selection.selectable
import androidx.compose.foundation.selection.selectableGroup
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.toArgb
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.unit.dp
import dev.idroid.panel.ui.ActionBar
import dev.idroid.panel.ui.AlertButton
import dev.idroid.panel.ui.ChoiceItem
import dev.idroid.panel.ui.CustomItem
import dev.idroid.panel.ui.GlassTier
import dev.idroid.panel.ui.IdroidTheme
import dev.idroid.panel.ui.LocalGlassTier
import dev.idroid.panel.ui.LocalOverlay
import dev.idroid.panel.ui.LocalPalette
import dev.idroid.panel.ui.Option
import dev.idroid.panel.ui.Page
import dev.idroid.panel.ui.Palette
import dev.idroid.panel.ui.Section
import dev.idroid.panel.ui.SectionCard
import dev.idroid.panel.ui.Sign
import dev.idroid.panel.ui.Signs
import dev.idroid.panel.ui.Slider
import dev.idroid.panel.ui.SwitchItem
import dev.idroid.panel.ui.Text
import dev.idroid.panel.ui.Type
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import kotlin.concurrent.thread
import kotlin.math.roundToInt

/**
 * The settings' page of the display and graphics: the app's look and its window's brightness,
 * which change at once, and what iOS is drawn with, which most of the time takes a boot
 * ([BootedSettings]).
 */
class DisplayActivity : ComponentActivity() {
    private lateinit var model: String
    private var focus: String? = null

    /** Counts what may have changed a setting: the page is made anew from what is stored. */
    private var revision by mutableIntStateOf(0)
    private var look by mutableIntStateOf(ThemePrefs.SYSTEM)

    /** Once shown a switch stays while the page does, so that a tap by mistake can be taken back. */
    private var offersCpu = false
    private var offersImmersive = false

    override fun attachBaseContext(base: Context) =
        super.attachBaseContext(AppLanguage.wrap(ThemePrefs.wrap(base)))

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        model = Device.current(this).model
        look = ThemePrefs.mode(this)
        if (savedInstanceState == null) focus = intent.getStringExtra(SettingsActivity.EXTRA_FOCUS)
        WindowBrightness.apply(this)
        setContent {
            val dark = dark(look)
            LaunchedEffect(dark) { bars(dark) }
            IdroidTheme(dark) {
                CompositionLocalProvider(LocalGlassTier provides remember(revision) { GlassTier.of(this) }) { Display() }
            }
        }
    }

    override fun onResume() {
        super.onResume()
        WindowBrightness.apply(this)
        when {
            isFinishing -> {}
            AppLanguage.needsRefresh(this) -> recreate()
            // Another iPhone, iPad or Mac than the one whose settings these are.
            Device.current(this).model != model -> finish()
            else -> {
                changed()
                thread(name = "display-renderer") {
                    if (Kernel.recallCpuDisplay(this)) runOnUiThread {
                        if (!isDestroyed && !isFinishing) changed()
                    }
                }
            }
        }
    }

    private fun changed() {
        look = ThemePrefs.mode(this)
        revision++
    }

    /** The system's own light or dark is the application's: this activity's is [ThemePrefs.wrap]'s. */
    private fun dark(mode: Int) = when (mode) {
        ThemePrefs.LIGHT -> false
        ThemePrefs.DARK -> true
        else -> applicationContext.resources.configuration.uiMode and
            Configuration.UI_MODE_NIGHT_MASK == Configuration.UI_MODE_NIGHT_YES
    }

    private fun bars(dark: Boolean) {
        val clear = android.graphics.Color.TRANSPARENT
        val style = SystemBarStyle.auto(clear, clear) { dark }
        enableEdgeToEdge(style, style)
        window.setBackgroundDrawable(
            ColorDrawable((if (dark) Palette.Dark else Palette.Light).background.toArgb()),
        )
    }

    @Composable
    private fun Display() {
        val sections = remember(revision) { sections() }
        var waiting by remember { mutableIntStateOf(0) }
        LaunchedEffect(revision) {
            waiting = withContext(Dispatchers.IO) { BootedSettings.waiting(applicationContext) }
        }
        val bar: @Composable () -> Unit = {
            val overlay = LocalOverlay.current
            ActionBar(
                resources.getQuantityString(R.plurals.settings_waiting, waiting.coerceAtLeast(1), waiting.coerceAtLeast(1)),
                words(R.string.settings_waiting_detail),
                getString(R.string.settings_waiting_restart),
            ) {
                val system = Device.current(this).system
                if (DownloadService.running() || Installer.busy()) {
                    overlay.alert(
                        getString(R.string.settings_serial_restart, system),
                        getString(R.string.settings_device_busy), AlertButton(getString(android.R.string.ok)),
                    )
                } else overlay.alert(
                    getString(R.string.settings_serial_restart, system),
                    getString(R.string.settings_waiting_restart_detail, system),
                    AlertButton(getString(R.string.update_later)),
                    AlertButton(getString(R.string.settings_waiting_restart), danger = true, onClick = ::restart),
                )
            }
        }
        Page(getString(R.string.settings_cat_display), getString(R.string.back), ::finish, bar.takeIf { waiting > 0 }) {
            sections.forEach { SectionCard(it, focus) }
        }
    }

    private fun restart() {
        val app = applicationContext
        thread(name = "restart guest") {
            Kernel.restart(app)
            runOnUiThread {
                startActivity(
                    Intent(app, MainActivity::class.java)
                        .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_CLEAR_TASK),
                )
                finish()
            }
        }
    }

    // ---- what is on the page ----

    private fun sections(): List<Section> = buildList {
        val device = Device.current(this@DisplayActivity)
        add(appearance())
        if (device == Device.PHONE) phone()
        add(brightness(device))
        if (device == Device.MAC) add(mac())
        graphics(device)
    }

    private fun appearance() = Section(
        header = getString(R.string.settings_appearance),
        items = buildList {
            add(CustomItem(getString(R.string.settings_theme)) { Themes() })
            add(SwitchItem(getString(R.string.theme_system), look == ThemePrefs.SYSTEM) { follow ->
                choose(if (follow) ThemePrefs.SYSTEM else if (dark(look)) ThemePrefs.DARK else ThemePrefs.LIGHT)
            })
            // Of use to the pages that are not drawn by dev.idroid.panel.ui yet.
            if (Build.VERSION.SDK_INT >= 31) add(
                SwitchItem(getString(R.string.settings_color_style), ThemePrefs.monet(this@DisplayActivity)) {
                    ThemePrefs.setMonet(this@DisplayActivity, it)
                    changed()
                },
            )
        },
    )

    private fun choose(mode: Int) {
        ThemePrefs.setMode(this, mode)
        changed()
    }

    private fun MutableList<Section>.phone() {
        val c = this@DisplayActivity
        val prefs = getSharedPreferences(PhoneDisplay.PREFS, MODE_PRIVATE)
        val panel = getSharedPreferences("panel", MODE_PRIVATE)
        val now = Device.phoneDisplay(c)
        val widths = listOf(PhoneDisplay.AUTO, PhoneDisplay.IPHONE_14) + PhoneDisplay.WIDTHS.toList()
        val scales = listOf(PhoneDisplay.AUTO, 2, 3)
        val islands = listOf("off", "activities", "always")
        val auto = option(R.string.phone_points_auto, 0, "", 0).label
        fun points(n: Int) = getString(R.string.phone_points_short, n)
        add(Section(
            header = getString(R.string.phone_display),
            items = listOf(
                ChoiceItem(
                    getString(R.string.phone_zoom),
                    when (now.requestedWidth) {
                        PhoneDisplay.AUTO -> "$auto · ${points(fit(now).points)}"
                        PhoneDisplay.IPHONE_14 -> "iPhone 14"
                        else -> points(now.points)
                    },
                    { widths.map { width(it, now) } },
                    widths.indexOf(now.requestedWidth),
                    note = getString(R.string.phone_zoom_detail),
                ) { prefs.edit().putInt(PhoneDisplay.WIDTH, widths[it]).apply(); changed() },
                ChoiceItem(
                    getString(R.string.phone_quality),
                    if (now.quality == PhoneDisplay.AUTO) "$auto · ${now.scale}×" else "${now.scale}×",
                    {
                        scales.map {
                            val at = Device.phoneDisplay(c, now.requestedWidth, it)
                            Option(if (it == PhoneDisplay.AUTO) "$auto · ${at.scale}×" else "$it×", at.mode().replace('x', '×'))
                        }
                    },
                    scales.indexOf(now.quality),
                ) { prefs.edit().putInt(PhoneDisplay.SCALE, scales[it]).apply(); changed() },
                islands.indexOf(panel.getString(Kernel.DYNAMIC_ISLAND, "off")).coerceAtLeast(0).let { at ->
                    val names = listOf(
                        R.string.settings_dynamic_island_off, R.string.settings_dynamic_island_activities,
                        R.string.settings_dynamic_island_always,
                    ).map(::getString)
                    ChoiceItem(
                        getString(R.string.settings_dynamic_island), names[at], { names.map { Option(it) } }, at,
                    ) { panel.edit().putString(Kernel.DYNAMIC_ISLAND, islands[it]).apply(); changed() }
                },
            ),
        ))
        fun switch(title: Int, footer: Int, store: SharedPreferences, key: String) = add(Section(
            footer = getString(footer),
            items = listOf(SwitchItem(getString(title), store.getBoolean(key, false)) {
                store.edit().putBoolean(key, it).apply()
                changed()
            }),
        ))
        offersImmersive = offersImmersive || Device.offersImmersive(c)
        if (offersImmersive)
            switch(R.string.phone_immersive, R.string.phone_immersive_detail, prefs, PhoneDisplay.IMMERSIVE)
        now.pixelPerfectWidth(Gpu.cpuDisplay(c))?.let { width ->
            add(Section(
                footer = getString(R.string.phone_pixel_perfect_detail),
                items = listOf(SwitchItem(
                    getString(R.string.phone_pixel_perfect), prefs.getBoolean(PhoneDisplay.PIXEL_PERFECT, false),
                ) { enabled ->
                    val edit = prefs.edit().putBoolean(PhoneDisplay.PIXEL_PERFECT, enabled)
                    if (enabled && width != now.requestedWidth) edit.putInt(PhoneDisplay.WIDTH, width)
                    edit.apply()
                    changed()
                }),
            ))
        }
        switch(R.string.settings_lock_screen, R.string.settings_lock_screen_detail, panel, LockScreen.LOCK_PREF)
    }

    /** What Auto makes of this screen: on the CPU at 2x, whatever the quality above says (Kernel.boot). */
    private fun fit(now: PhoneDisplay): PhoneDisplay =
        now.autoWidth(Gpu.cpuDisplay(this))

    /** A width of the interface size's menu. */
    private fun width(requested: Int, now: PhoneDisplay): Option {
        if (requested == PhoneDisplay.IPHONE_14) return option(R.string.phone_points_iphone14)
        if (requested != PhoneDisplay.AUTO) {
            val native = Device.phoneDisplay(this, requested, 3).nativeFit()
            return Option(
                getString(R.string.phone_points_short, requested),
                if (native) option(R.string.phone_points_native, requested).detail else null,
            )
        }
        val fit = fit(now)
        if (Gpu.cpuDisplay(this)) return option(R.string.phone_points_auto_cpu, fit.points, fit.mode())
        return option(
            when (fit.autoFit()) {
                PhoneDisplay.AutoFit.NATIVE -> R.string.phone_points_auto_native
                PhoneDisplay.AutoFit.FITS -> R.string.phone_points_auto
                PhoneDisplay.AutoFit.MIN_WIDTH -> R.string.phone_points_auto_min
                else -> R.string.phone_points_auto_fallback
            },
            fit.points, fit.mode(), fit.scale,
        )
    }

    /** A text of the form "name · what it means", in its two parts. */
    private fun option(text: Int, vararg args: Any): Option {
        val parts = getString(text, *args).split(" · ", limit = 2)
        return Option(parts[0], parts.getOrNull(1))
    }

    private fun brightness(device: Device) = Section(
        header = getString(R.string.panel_brightness),
        footer = getString(R.string.panel_guest_detail).takeIf { device == Device.PHONE },
        items = buildList {
            add(SwitchItem(getString(R.string.panel_brightness_follow), WindowBrightness.follows(this@DisplayActivity)) {
                WindowBrightness.follow(this@DisplayActivity, it)
                changed()
            })
            add(CustomItem(getString(R.string.panel_brightness)) { Brightness() })
            if (device == Device.PHONE) {
                val prefs = getSharedPreferences("panel", MODE_PRIVATE)
                add(SwitchItem(getString(R.string.panel_guest), prefs.getBoolean(WindowBrightness.GUEST, false)) {
                    prefs.edit().putBoolean(WindowBrightness.GUEST, it).apply()
                    MainActivity.refreshBrightnessFromPrefs()
                    changed()
                })
            }
        },
    )

    private fun mac(): Section {
        val c = this
        // The monitor of a computer decides both while iDroid shows macOS there.
        val elsewhere = getString(R.string.settings_mac_resolution_desktop_override)
            .takeIf { MacDesktopPrefs.load(c).enabled }
        val turned = Device.MacOrientation.current(c)
        val orientations = Device.MacOrientation.entries
        val (w, h, dpi) = Device.macLocalDisplayMetrics(c)
        val caps = MacDesktop.localResolutionChoiceCaps(
            Device.MacResolutionCap.entries.map { it.maxWidth }.toIntArray(), w, h, dpi,
        )
        val cap = MacDesktop.selectedLocalResolutionIndex(caps, Device.MacResolutionCap.current(c).maxWidth, w, h, dpi)
        val sizes = caps.map {
            val (x, y) = MacDesktop.resolveLocalGeometry(it, w, h, dpi, turned == Device.MacOrientation.PORTRAIT)
            Option(if (it == 0) getString(R.string.settings_mac_resolution_auto_detail, "$x×$y") else "$x×$y")
        }
        return Section(
            header = getString(R.string.phone_display),
            footer = getString(R.string.settings_mac_resolution_help),
            items = listOf(
                ChoiceItem(
                    getString(R.string.settings_mac_orientation), elsewhere ?: getString(turned.label),
                    { orientations.map { Option(getString(it.label)) } }, turned.ordinal, enabled = elsewhere == null,
                ) { orientations[it].save(c); changed() },
                ChoiceItem(
                    getString(R.string.settings_mac_resolution), elsewhere ?: sizes[cap].label, { sizes }, cap,
                    enabled = elsewhere == null,
                ) { Device.MacResolutionCap.fromMaxWidth(caps[it]).save(c); changed() },
            ),
        )
    }

    private fun MutableList<Section>.graphics(device: Device) {
        val c = this@DisplayActivity
        val cpuDisplay = Gpu.cpuDisplay(c)
        val modes = Gpu.RefreshMode.supported(c, device, cpuDisplay)
        val refresh = Gpu.RefreshMode.effective(Gpu.RefreshMode.selected(c, device), modes, cpuDisplay)
        add(Section(listOf(
            ChoiceItem(
                getString(R.string.settings_refresh), getString(refresh.label),
                { modes.map { Option(getString(it.label), getString(it.detail)) } }, modes.indexOf(refresh),
            ) { modes[it].save(c); changed() },
            SwitchItem(getString(R.string.settings_performance), PerformanceOverlay.enabled(c)) {
                PerformanceOverlay.setEnabled(c, it)
                changed()
            },
        )))
        // Chosen in the guide, where the GPU could not draw for iOS: turned off from here.
        val cpu = Gpu.cpuChosen(c)
        offersCpu = offersCpu || cpu
        if (offersCpu) add(Section(
            // What it takes on an iPhone: 2x (Kernel.boot) and Reduce Transparency
            // (Locales.reduceTransparency); the quality above stays the GPU's.
            footer = if (device == Device.PHONE) getString(R.string.settings_cpu_rendering_lighter)
                else words(R.string.settings_cpu_rendering_detail),
            items = listOf(
                SwitchItem(getString(R.string.settings_cpu_rendering), cpu) { Gpu.chooseCpu(c, it); changed() },
            ),
        ))
        if (!Gpu.carriesBundledDriver(c)) return
        val drivers = Gpu.driverModes(c)
        val driver = drivers.indexOf(Gpu.DriverMode.current(c)).coerceAtLeast(0)
        add(Section(
            header = getString(R.string.settings_advanced_graphics),
            items = listOf(
                ChoiceItem(
                    getString(R.string.settings_gpu_driver), getString(drivers[driver].label),
                    { drivers.map { Option(getString(it.label)) } }, driver,
                ) { drivers[it].save(c); changed() },
            ),
        ))
        if (!Gpu.carriesTurnip(c)) return
        val turnip = Gpu.TurnipMode.current(c)
        add(Section(
            footer = getString(R.string.settings_turnip_help),
            items = listOf(
                ChoiceItem(
                    getString(R.string.settings_turnip_mode), getString(turnip.label),
                    { Gpu.TurnipMode.entries.map { Option(getString(it.label)) } }, turnip.ordinal,
                ) { Gpu.TurnipMode.entries[it].save(c); changed() },
            ),
        ))
    }

    /** A text about the iPhone, for the device that this is. */
    private fun words(text: Int) = Device.current(this).words(getString(text)).toString()

    // ---- what only this page draws ----

    @Composable
    private fun Brightness() {
        var level by remember(revision) { mutableIntStateOf(WindowBrightness.level(this)) }
        Slider(
            getString(R.string.panel_brightness), level / 100f, enabled = !WindowBrightness.follows(this),
            Modifier.padding(horizontal = 16.dp, vertical = 4.dp),
        ) {
            level = (it * 100).roundToInt()
            WindowBrightness.level(this, level)
        }
    }

    @Composable
    private fun Themes() = Row(
        Modifier.fillMaxWidth().selectableGroup().padding(horizontal = 16.dp, vertical = 16.dp),
        Arrangement.SpaceEvenly,
    ) {
        val dark = dark(look)
        Thumbnail(getString(R.string.theme_light), Palette.Light, !dark) { choose(ThemePrefs.LIGHT) }
        Thumbnail(getString(R.string.theme_dark), Palette.Dark, dark) { choose(ThemePrefs.DARK) }
    }

    /** The settings in small, in one of the two looks. */
    @Composable
    private fun Thumbnail(name: String, colors: Palette, on: Boolean, onClick: () -> Unit) {
        val palette = LocalPalette.current
        Column(
            Modifier.clip(RoundedCornerShape(20.dp)).selectable(on, role = Role.RadioButton, onClick = onClick)
                .padding(horizontal = 14.dp, vertical = 6.dp),
            Arrangement.spacedBy(8.dp), Alignment.CenterHorizontally,
        ) {
            Column(
                Modifier.size(62.dp, 104.dp).clip(RoundedCornerShape(14.dp)).background(colors.background)
                    .border(1.dp, palette.separator, RoundedCornerShape(14.dp)).padding(7.dp, 12.dp),
                Arrangement.spacedBy(6.dp),
            ) {
                Box(Modifier.size(26.dp, 5.dp).clip(CircleShape).background(colors.ink))
                for (height in listOf(22, 34)) Box(
                    Modifier.fillMaxWidth().height(height.dp).clip(RoundedCornerShape(6.dp)).background(colors.card),
                ) {
                    Box(Modifier.offset(6.dp, 8.dp).size(18.dp, 4.dp).clip(CircleShape).background(colors.separator))
                    Box(
                        Modifier.align(Alignment.TopEnd).offset((-6).dp, 7.dp).size(10.dp, 6.dp)
                            .clip(CircleShape).background(if (height == 22) Palette.On else Palette.Action),
                    )
                }
            }
            Text(name, style = Type.subhead)
            Box(
                Modifier.size(22.dp).clip(CircleShape)
                    .then(
                        if (on) Modifier.background(Palette.Action)
                        else Modifier.border(1.5.dp, palette.secondary, CircleShape),
                    ),
                Alignment.Center,
            ) { if (on) Sign(Signs.Check, 15.dp, Color.White) }
        }
    }
}
