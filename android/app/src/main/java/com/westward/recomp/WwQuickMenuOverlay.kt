package com.westward.recomp

import android.content.Context
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.os.Handler
import android.os.Looper
import android.util.TypedValue
import android.view.Gravity
import android.view.MotionEvent
import android.view.View
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.TextView

/**
 * Minimal, unobtrusive right-edge Quick Menu for Westward on Android.
 * Contains ONLY essential controls (no manual keyboard button; IME is automatic via UIEditBox hooks):
 *   1. Display: FIT 4:3 / FILL
 *   2. Touch Pad: ON / OFF
 *   3. Audio: ON / MUTED
 *   4. Back / Menu (ESC)
 *   5. Exit Game
 */
class WwQuickMenuOverlay(
    context: Context,
    initialAspectFill: Boolean = false,
    initialTouchPad: Boolean = true,
    initialMuted: Boolean = false,
    private val onToggleAspect: (Boolean) -> Unit,
    private val onToggleTouchPad: (Boolean) -> Unit,
    private val onToggleMute: (Boolean) -> Unit,
    private val onSendEscape: () -> Unit,
    private val onRequestExit: () -> Unit
) : FrameLayout(context) {

    private var aspectFill = initialAspectFill
    private var touchPadEnabled = initialTouchPad
    private var muted = initialMuted
    private var expanded = false

    private val handler = Handler(Looper.getMainLooper())
    private lateinit var tabView: TextView
    private lateinit var drawerView: LinearLayout
    private lateinit var btnAspect: TextView
    private lateinit var btnTouchPad: TextView
    private lateinit var btnMute: TextView

    private val fadeTabRunnable = Runnable {
        if (!expanded) tabView.animate().alpha(0.32f).setDuration(350).start()
    }

    private fun dp(v: Int): Int =
        TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v.toFloat(), resources.displayMetrics).toInt()

    init {
        isClickable = false
        isFocusable = false

        // Warm frontier-wood + parchment palette matching Westward's HUD
        val woodDark = Color.parseColor("#E63B2412")
        val goldBorder = Color.parseColor("#FFC89B54")
        val parchmentText = Color.parseColor("#FFF7E9CE")

        // Right-edge collapsible pull tab
        tabView = TextView(context).apply {
            text = "‹"
            setTextColor(parchmentText)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 20f)
            typeface = Typeface.DEFAULT_BOLD
            gravity = Gravity.CENTER
            background = GradientDrawable().apply {
                setColor(woodDark)
                setStroke(dp(1), goldBorder)
                cornerRadii = floatArrayOf(
                    dp(12).toFloat(), dp(12).toFloat(), 0f, 0f,
                    0f, 0f, dp(12).toFloat(), dp(12).toFloat()
                )
            }
            setOnClickListener { toggleDrawer() }
        }
        val tabLp = LayoutParams(dp(28), dp(64)).apply {
            gravity = Gravity.END or Gravity.CENTER_VERTICAL
        }
        addView(tabView, tabLp)

        // Expanded floating drawer
        drawerView = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            visibility = View.GONE
            setPadding(dp(12), dp(12), dp(12), dp(12))
            background = GradientDrawable().apply {
                setColor(Color.parseColor("#F02E1B0E"))
                setStroke(dp(2), goldBorder)
                cornerRadius = dp(12).toFloat()
            }
            // Swallow touches inside drawer so they don't pass through to the game
            setOnTouchListener { _, _ -> true }
        }

        val header = TextView(context).apply {
            text = "WESTWARD"
            setTextColor(goldBorder)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f)
            typeface = Typeface.DEFAULT_BOLD
            letterSpacing = 0.12f
            gravity = Gravity.CENTER
            setPadding(0, 0, 0, dp(8))
        }
        drawerView.addView(header)

        btnAspect = makeItem(if (aspectFill) "Display: FILL" else "Display: FIT 4:3") {
            aspectFill = !aspectFill
            btnAspect.text = if (aspectFill) "Display: FILL" else "Display: FIT 4:3"
            onToggleAspect(aspectFill)
        }
        btnTouchPad = makeItem(if (touchPadEnabled) "Touch Pad: ON" else "Touch Pad: OFF") {
            touchPadEnabled = !touchPadEnabled
            btnTouchPad.text = if (touchPadEnabled) "Touch Pad: ON" else "Touch Pad: OFF"
            onToggleTouchPad(touchPadEnabled)
        }
        btnMute = makeItem(if (muted) "Audio: MUTED" else "Audio: ON") {
            muted = !muted
            btnMute.text = if (muted) "Audio: MUTED" else "Audio: ON"
            onToggleMute(muted)
        }
        val btnEsc = makeItem("Menu / Back (ESC)") {
            closeDrawer()
            onSendEscape()
        }
        val btnExit = makeItem("Exit Game", Color.parseColor("#FF7A281E")) {
            closeDrawer()
            onRequestExit()
        }

        drawerView.addView(btnAspect)
        drawerView.addView(btnTouchPad)
        drawerView.addView(btnMute)
        drawerView.addView(btnEsc)
        drawerView.addView(btnExit)

        val drawerLp = LayoutParams(dp(196), LayoutParams.WRAP_CONTENT).apply {
            gravity = Gravity.END or Gravity.CENTER_VERTICAL
            marginEnd = dp(34)
        }
        addView(drawerView, drawerLp)

        scheduleFade()
    }

    private fun makeItem(
        label: String,
        bgColor: Int = Color.parseColor("#CC5A371C"),
        onClick: () -> Unit
    ): TextView {
        return TextView(context).apply {
            text = label
            setTextColor(Color.parseColor("#FFF7E9CE"))
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f)
            typeface = Typeface.DEFAULT_BOLD
            gravity = Gravity.CENTER
            setPadding(dp(10), dp(9), dp(10), dp(9))
            background = GradientDrawable().apply {
                setColor(bgColor)
                setStroke(dp(1), Color.parseColor("#99D9AF6B"))
                cornerRadius = dp(8).toFloat()
            }
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply {
                bottomMargin = dp(6)
            }
            setOnClickListener { onClick() }
        }
    }

    fun isExpanded(): Boolean = expanded

    fun closeDrawer() {
        if (!expanded) return
        expanded = false
        drawerView.visibility = View.GONE
        tabView.text = "‹"
        scheduleFade()
    }

    private fun toggleDrawer() {
        handler.removeCallbacks(fadeTabRunnable)
        expanded = !expanded
        tabView.alpha = 1.0f
        if (expanded) {
            tabView.text = "›"
            drawerView.visibility = View.VISIBLE
        } else {
            tabView.text = "‹"
            drawerView.visibility = View.GONE
            scheduleFade()
        }
    }

    private fun scheduleFade() {
        handler.removeCallbacks(fadeTabRunnable)
        handler.postDelayed(fadeTabRunnable, 3000)
    }

    override fun onTouchEvent(event: MotionEvent): Boolean {
        if (expanded && event.actionMasked == MotionEvent.ACTION_DOWN) {
            closeDrawer()
            return true
        }
        return false
    }
}
