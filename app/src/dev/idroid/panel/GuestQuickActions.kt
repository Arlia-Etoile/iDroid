// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel

import android.annotation.SuppressLint
import android.app.Dialog
import android.content.Context
import android.content.Intent
import android.content.SharedPreferences
import android.graphics.Canvas
import android.graphics.Paint
import android.media.MediaRouter2
import android.net.ConnectivityManager
import android.net.NetworkCapabilities
import android.os.Build
import android.os.SystemClock
import android.view.Gravity
import android.view.HapticFeedbackConstants
import android.view.MotionEvent
import android.view.View
import android.view.ViewGroup.LayoutParams.MATCH_PARENT
import android.view.ViewGroup.LayoutParams.WRAP_CONTENT
import android.widget.Button
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.Toast
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.toArgb
import dev.idroid.panel.ui.GlassTier
import dev.idroid.panel.ui.Palette
import dev.idroid.panel.ui.dp
import dev.idroid.panel.ui.label
import dev.idroid.panel.ui.name
import dev.idroid.panel.ui.pressed
import dev.idroid.panel.ui.shape
import kotlin.concurrent.thread

/** What the running system can be told without its gestures: a panel of buttons over it, and the button that opens it. */
internal class GuestQuickActions(private val activity: MainActivity, private val panel: PanelView) {
    private val prefs = activity.getSharedPreferences("panel", Context.MODE_PRIVATE)
    private val changed = SharedPreferences.OnSharedPreferenceChangeListener { _, key ->
        if (key == QuickButton.ENABLED) updateButton()
    }
    private var floating: QuickButton? = null
    private var active = false
    private var dialog: Dialog? = null
    private var restarting = false

    fun setActive(active: Boolean) {
        this.active = active
        if (active) prefs.registerOnSharedPreferenceChangeListener(changed)
        else {
            prefs.unregisterOnSharedPreferenceChangeListener(changed)
            close()
        }
        updateButton()
    }

    private fun updateButton() {
        val show = active && !restarting && dialog == null && prefs.getBoolean(QuickButton.ENABLED, false)
        if (show && floating == null) {
            floating = QuickButton(activity, prefs, ::show, panel::home)
                .also { it.attach(activity.findViewById(android.R.id.content)) }
        }
        floating?.visibility = if (show) View.VISIBLE else View.GONE
    }

    private fun close() {
        dialog?.dismiss()
        dialog = null
    }

    fun show() {
        if (restarting || dialog?.isShowing == true) return
        val shown = Board()
        dialog = shown
        shown.setOnDismissListener {
            if (it === dialog) dialog = null
            updateButton()
        }
        shown.show()
        updateButton()
    }

    private fun unavailable() = Toast.makeText(activity, R.string.nav_unavailable, Toast.LENGTH_SHORT).show()

    private fun guest(command: Char) {
        if (!Installer.quickAction(activity, command.code.toByte())) unavailable()
    }

    private fun mediaOutput() {
        try {
            if (Build.VERSION.SDK_INT >= 34 && MediaRouter2.getInstance(activity).showSystemOutputSwitcher()) return
        } catch (_: SecurityException) {
            // The system may restrict the picker.
        }
        unavailable()
    }

    private fun network(): String {
        val service = activity.getSystemService(ConnectivityManager::class.java)
        val now = service.getNetworkCapabilities(service.activeNetwork) ?: return activity.getString(R.string.nav_offline)
        val transport = when {
            now.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) -> "Wi-Fi"
            now.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR) -> activity.getString(R.string.nav_mobile)
            now.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET) -> activity.getString(R.string.nav_ethernet)
            else -> activity.getString(R.string.nav_network)
        }
        val checked = now.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED)
        return listOfNotNull(
            transport, "VPN".takeIf { now.hasTransport(NetworkCapabilities.TRANSPORT_VPN) },
            activity.getString(if (checked) R.string.nav_online else R.string.nav_limited),
        ).joinToString(" · ")
    }

    private fun restart() {
        if (restarting) return
        restarting = true
        close()
        val app = activity.applicationContext
        thread(name = "restart guest") {
            Kernel.restartPhone(app)
            activity.runOnUiThread { if (!activity.isFinishing && !activity.isDestroyed) activity.recreate() }
        }
    }

    private fun confirmRestart(both: Boolean) {
        Dialogs.danger(
            Dialogs.builder(activity).setMessage(if (both) R.string.companion_restart else R.string.nav_confirm_restart)
                .setNegativeButton(android.R.string.cancel, null)
                .setPositiveButton(android.R.string.ok) { _, _ -> restart() }.show(),
        )
    }

    /** The panel, which lets the picture behind it through where Android blurs that. */
    private inner class Board : Dialog(activity, R.style.Idroid_Dialog_Transparent) {
        private val palette = Dialogs.palette(activity)

        init {
            setTitle(R.string.nav_title)
            val blurs = Build.VERSION.SDK_INT >= 31 && GlassTier.of(activity) != GlassTier.SOLID &&
                activity.windowManager.isCrossWindowBlurEnabled
            val rows = column().apply { setPadding(dp(14), dp(14), dp(14), dp(14)) }
            rows.addView(Network())
            for (row in actions().chunked(4)) rows.addView(LinearLayout(activity).apply {
                isBaselineAligned = false
                for (tile in row) addView(tile, LinearLayout.LayoutParams(0, WRAP_CONTENT, 1f))
                // The ones of a row that is not full stand below the others.
                if (row.size < 4) addView(View(activity), LinearLayout.LayoutParams(0, 0, 4f - row.size))
            }, below(12))
            if (WatchActivity.available(activity)) rows.addView(pair(
                Wide(R.drawable.nav_watch, Device.WATCH.kind, activity.getString(R.string.companion_open)).to {
                    activity.unpinIfPinned()
                    activity.startActivity(Intent(activity, WatchActivity::class.java))
                },
                Wide(R.drawable.nav_remote, activity.getString(R.string.companion_remote)).to {
                    CompanionRemote.show(activity, Device.WATCH)
                },
            ), below(14))
            rows.addView(pair(
                Wide(R.drawable.nav_settings, activity.getString(R.string.settings_title)).to {
                    activity.unpinIfPinned()
                    activity.startActivity(Intent(activity, SettingsActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
                },
                HoldToRestart(),
            ), below(10))
            setContentView(ScrollView(activity).apply {
                isVerticalScrollBarEnabled = false
                addView(rows)
            })
            window?.apply {
                setBackgroundDrawable(shape(if (blurs) palette.glass.copy(alpha = .66f) else palette.solidGlass, dp(34))
                    .apply { setStroke(dp(1), palette.separator.toArgb()) })
                if (blurs) setBackgroundBlurRadius(dp(28))
                val room = activity.resources.configuration.screenWidthDp - 32
                setLayout(dp(room.coerceAtMost(344)), WRAP_CONTENT)
                addFlags(android.view.WindowManager.LayoutParams.FLAG_DIM_BEHIND)
                setDimAmount(.2f)
            }
        }

        private fun actions() = listOfNotNull(
            Tile(R.drawable.ic_tray_back, R.string.nav_back).to {
                if (panel.backStart(0f, panel.height / 2f)) panel.backEnd(true)
            },
            Tile(R.drawable.ic_tray_switcher, R.string.nav_switcher).to(panel::appSwitcher),
            Tile(R.drawable.nav_control, R.string.nav_control, says = R.string.nav_control_hint).to { guest('C') }.apply {
                setOnLongClickListener {
                    close()
                    guest('N')
                    true
                }
            },
            Tile(R.drawable.nav_assist, R.string.nav_assist, says = R.string.nav_enable_assist).to { guest('E') },
            Tile(R.drawable.nav_wifi, R.string.nav_wifi).to { guest('W') },
            Tile(R.drawable.nav_location, R.string.nav_location).to { guest('L') },
            if (Build.VERSION.SDK_INT < 34) null
            else Tile(R.drawable.nav_output, R.string.nav_output).to(::mediaOutput),
            activity.isScreenPinned.let { on ->
                Tile(R.drawable.nav_pin, if (on) R.string.nav_unpin else R.string.nav_pin, on).to(activity::toggleScreenPin)
            },
        )

        private fun <T : View> T.to(action: () -> Unit) = apply {
            setOnClickListener {
                close()
                action()
            }
        }

        private fun dp(value: Int) = activity.dp(value)

        private fun column() = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }

        private fun below(top: Int) = LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT).apply { topMargin = dp(top) }

        /** Two of one width, and as high as the higher one. */
        private fun pair(first: View, second: View) = LinearLayout(activity).apply {
            addView(first, LinearLayout.LayoutParams(0, MATCH_PARENT, 1f).apply { marginEnd = dp(5) })
            addView(second, LinearLayout.LayoutParams(0, MATCH_PARENT, 1f).apply { marginStart = dp(5) })
        }

        private fun icon(of: Int, color: Color) = ImageView(activity).apply {
            setImageResource(of)
            setColorFilter(color.toArgb())
            scaleType = ImageView.ScaleType.CENTER
        }

        /** How Android is connected, which is how the system in here is. */
        private inner class Network : FrameLayout(activity) {
            private val words = label(activity, null, 13f, 18f, 500, palette.secondary)
            private val refresh = object : Runnable {
                override fun run() {
                    words.text = "Android · " + network()
                    postDelayed(this, 2000)
                }
            }

            init {
                addView(words, LayoutParams(WRAP_CONTENT, WRAP_CONTENT, Gravity.CENTER_HORIZONTAL))
            }

            override fun onAttachedToWindow() {
                super.onAttachedToWindow()
                refresh.run()
            }

            override fun onDetachedFromWindow() {
                removeCallbacks(refresh)
                super.onDetachedFromWindow()
            }
        }

        /** A round button with its name below; [on]: what it does is in effect. */
        private inner class Tile(icon: Int, name: Int, on: Boolean = false, says: Int = name) : LinearLayout(activity) {
            init {
                orientation = VERTICAL
                gravity = Gravity.CENTER_HORIZONTAL
                setPadding(dp(2), dp(4), dp(2), dp(4))
                contentDescription = activity.getString(says)
                addView(icon(icon, if (on) Color.White else palette.ink).apply {
                    background = pressed(palette, shape(if (on) Palette.Action else palette.fill, dp(28)))
                    isDuplicateParentStateEnabled = true
                }, LayoutParams(dp(56), dp(56)))
                addView(name(activity, activity.getString(name), 12f, 15f, 400, palette.ink).apply {
                    gravity = Gravity.CENTER_HORIZONTAL
                    textAlignment = TEXT_ALIGNMENT_CENTER
                }, LayoutParams(MATCH_PARENT, WRAP_CONTENT).apply { topMargin = dp(6) })
            }

            override fun getAccessibilityClassName(): CharSequence = Button::class.java.name
        }

        /** A button of half the width, with its name in it. */
        private open inner class Wide(
            icon: Int, name: CharSequence, says: CharSequence = name, ink: Color = palette.ink,
        ) : LinearLayout(activity) {
            init {
                gravity = Gravity.CENTER
                contentDescription = says
                minimumHeight = dp(52)
                setPadding(dp(14), dp(7), dp(14), dp(7))
                background = pressed(palette, shape(palette.fill, dp(26)))
                addView(icon(icon, ink), LayoutParams(dp(24), dp(24)))
                addView(name(activity, name, 14f, 18f, 600, ink),
                    LayoutParams(WRAP_CONTENT, WRAP_CONTENT).apply { marginStart = dp(8) })
            }

            override fun getAccessibilityClassName(): CharSequence = Button::class.java.name
        }

        /** It fills while it is held. Release, leaving it, a second finger or closing the panel cancels that. */
        @SuppressLint("ClickableViewAccessibility")
        private inner class HoldToRestart : Wide(
            R.drawable.nav_restart, Device.current(activity).words(activity.getString(R.string.nav_restart)), ink = palette.danger,
        ) {
            private val paint = Paint().apply { color = palette.danger.copy(alpha = .28f).toArgb() }
            private var since = 0L
            private val fire = Runnable {
                if (since == 0L || !isShown) return@Runnable
                cancel()
                performHapticFeedback(HapticFeedbackConstants.LONG_PRESS)
                if (Kernel.companionRunning(activity)) confirmRestart(true) else restart()
            }

            init {
                background = shape(palette.fill, dp(26))
                clipToOutline = true
                // Keyboard and accessibility users confirm in a dialog instead of holding the screen.
                setOnClickListener { confirmRestart(Kernel.companionRunning(activity)) }
            }

            private fun cancel() {
                since = 0
                removeCallbacks(fire)
                invalidate()
            }

            override fun onDetachedFromWindow() {
                cancel()
                super.onDetachedFromWindow()
            }

            override fun onTouchEvent(event: MotionEvent): Boolean {
                when (event.actionMasked) {
                    MotionEvent.ACTION_DOWN -> {
                        since = SystemClock.uptimeMillis()
                        postDelayed(fire, HOLD_MS)
                        invalidate()
                    }
                    MotionEvent.ACTION_MOVE ->
                        if (event.x < 0 || event.y < 0 || event.x >= width || event.y >= height) cancel()
                    else -> cancel()
                }
                return true
            }

            override fun dispatchDraw(canvas: Canvas) {
                if (since != 0L) {
                    val done = width * ((SystemClock.uptimeMillis() - since).toFloat() / HOLD_MS).coerceAtMost(1f)
                    val start = if (layoutDirection == LAYOUT_DIRECTION_RTL) width - done else 0f
                    canvas.drawRect(start, 0f, start + done, height.toFloat(), paint)
                    postInvalidateOnAnimation()
                }
                super.dispatchDraw(canvas)
            }
        }
    }

    companion object {
        const val ACTION = "dev.idroid.panel.GUEST_QUICK_ACTIONS"
        private const val HOLD_MS = 1500L
    }
}
