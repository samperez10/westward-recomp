package com.westward.recomp

import android.app.AlertDialog
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.res.AssetManager
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Color
import android.graphics.Typeface
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.util.TypedValue
import android.view.Gravity
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.View
import android.view.WindowManager
import android.view.inputmethod.InputMethodManager
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.TextView
import android.widget.Toast
import androidx.activity.OnBackPressedCallback
import androidx.appcompat.app.AppCompatActivity
import androidx.core.view.ViewCompat
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import java.io.File
import java.util.concurrent.CountDownLatch
import java.util.concurrent.atomic.AtomicInteger
import kotlin.math.hypot

class MainActivity : AppCompatActivity(), SurfaceHolder.Callback {

    companion object {
        init {
            System.loadLibrary("westward")
        }

        private const val STATE_IME_VISIBLE = 1 shl 0
        private const val STATE_IME_NUMERIC = 1 shl 1
        private const val STATE_QUIT        = 1 shl 2
        private const val STATE_IN_GAME     = 1 shl 3
        private const val STATE_FIRST_FRAME = 1 shl 5

        private const val PREFS_NAME = "westward_prefs"
        private const val PREF_ASPECT_FILL = "aspect_fill"
        private const val PREF_TOUCH_PAD = "touch_pad_enabled"
        private const val PREF_MUTED = "muted"

        private const val BTN_LEFT  = 1
        private const val BTN_RIGHT = 2

        private const val TWO_FINGER_TAP_MAX_MS = 260L
        private const val TWO_FINGER_TAP_SLOP_PX = 28f
        private const val STALL_WATCHDOG_MS = 8000L
    }

    private lateinit var gameView: GameSurfaceView
    private lateinit var touchControls: WwTouchControlsOverlay
    private lateinit var quickMenu: WwQuickMenuOverlay
    private var splashOverlay: View? = null
    private val mainHandler = Handler(Looper.getMainLooper())

    private var touchPadEnabled = true
    private var shiftHeld = false
    private var rclickHeld = false
    private var imeShown = false
    private var activityPaused = false
    private var fatalShown = false
    private var stallDialogShowing = false
    private var lastObservedFrame = -1L
    private var lastFrameAdvanceMs = 0L

    // Multi-touch gesture state machine for Westward:
    //   - Left-Thumb Compass Pad        -> Independent 8-way camera exploration ([cam+0x84..0x87])
    //   - 1-finger tap/drag on screen   -> Native Left-Mouse (click, order, lasso box-select, sliders)
    //   - Right-side R-CLK / SHIFT btns -> Cancel/Right-Click & Multi-Select Shift modifier
    //   - 2-finger drag                 -> Bonus direct Right-Mouse camera pan
    //   - 2-finger quick tap            -> Shift + Right-Click (group move selected settlers)
    private enum class GestureMode { IDLE, ONE_FINGER_LMB, ONE_FINGER_RMB, TWO_FINGER_PENDING, TWO_FINGER_PAN }
    private var gestureMode = GestureMode.IDLE
    private var primaryPtrId = MotionEvent.INVALID_POINTER_ID
    private var lastX = 0f
    private var lastY = 0f
    private var twoDownTime = 0L
    private var twoMidStartX = 0f
    private var twoMidStartY = 0f

    private val uiPollRunnable = object : Runnable {
        override fun run() {
            val st = nativeGetUiState()
            if ((st and STATE_QUIT) != 0 && !fatalShown) {
                finish()
                return
            }
            if ((st and STATE_FIRST_FRAME) != 0 && splashOverlay != null) {
                val sp = splashOverlay
                splashOverlay = null
                sp?.animate()?.alpha(0f)?.setDuration(240)?.withEndAction {
                    sp.visibility = View.GONE
                }?.start()
            }
            val wantIme = (st and STATE_IME_VISIBLE) != 0
            val wantNum = (st and STATE_IME_NUMERIC) != 0
            if (wantIme != imeShown || (wantIme && gameView.numericMode != wantNum)) {
                imeShown = wantIme
                gameView.numericMode = wantNum
                if (wantIme) showSoftKeyboard() else hideSoftKeyboard()
            }
            val showPad = touchPadEnabled && (st and STATE_IN_GAME) != 0 && !imeShown
            val wantVis = if (showPad) View.VISIBLE else View.GONE
            if (touchControls.visibility != wantVis) {
                if (wantVis != View.VISIBLE) touchControls.resetAll()
                touchControls.visibility = wantVis
            }

            // Lightweight 8s stall watchdog (only after first frame, while active & unpaused)
            if ((st and STATE_FIRST_FRAME) != 0 && !activityPaused && !fatalShown && !stallDialogShowing) {
                val fc = nativeGetFrameCount()
                val now = SystemClock.uptimeMillis()
                if (fc < 0L) {
                    // -2 = inside modal MessageBoxA; reset timer cleanly
                    lastFrameAdvanceMs = now
                } else if (fc != lastObservedFrame) {
                    lastObservedFrame = fc
                    lastFrameAdvanceMs = now
                } else if (lastFrameAdvanceMs > 0L && (now - lastFrameAdvanceMs) >= STALL_WATCHDOG_MS) {
                    stallDialogShowing = true
                    showStallDialog(nativeGetStallInfo())
                }
            }
            mainHandler.postDelayed(this, 80)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        WindowCompat.setDecorFitsSystemWindows(window, false)

        val prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        val savedAspectFill = prefs.getBoolean(PREF_ASPECT_FILL, false) // Default: FIT 4:3 (non-stretched)
        val savedTouchPad = prefs.getBoolean(PREF_TOUCH_PAD, true)
        val savedMuted = prefs.getBoolean(PREF_MUTED, false)
        touchPadEnabled = savedTouchPad
        nativeSetAspectFill(savedAspectFill)
        nativeSetMuted(savedMuted)

        val root = FrameLayout(this).apply {
            isMotionEventSplittingEnabled = true
        }
        gameView = GameSurfaceView(this).apply {
            holder.addCallback(this@MainActivity)
            onImeChar = { ch -> nativeChar(ch) }
            onImeKey = { vk, down -> nativeKey(vk, down) }
            onImeDone = { hideSoftKeyboard() }
            setOnTouchListener { _, ev -> handleTouchEvent(ev) }
            setOnGenericMotionListener { _, ev -> handleGenericMotion(ev) }
        }
        root.addView(gameView, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT,
            FrameLayout.LayoutParams.MATCH_PARENT
        ))

        touchControls = WwTouchControlsOverlay(
            context = this,
            onCameraPad = { mask -> nativeSetCameraPad(mask) },
            onRightClickTap = {
                val cx = if (lastX > 0f) lastX else gameView.width * 0.5f
                val cy = if (lastY > 0f) lastY else gameView.height * 0.5f
                nativeMouseButton(BTN_RIGHT, true, cx, cy, shiftHeld)
                nativeMouseButton(BTN_RIGHT, false, cx, cy, shiftHeld)
            },
            onRightClickHoldChanged = { held -> rclickHeld = held },
            onShiftHoldChanged = { held ->
                shiftHeld = held
                nativeKey(0x10, held)
            }
        ).apply {
            updateLayoutForAspect(savedAspectFill)
        }
        root.addView(touchControls, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT,
            FrameLayout.LayoutParams.MATCH_PARENT
        ))

        // Clean dark Western loading splash (never stretches on any aspect ratio)
        val splash = buildStartupSplash()
        splashOverlay = splash
        root.addView(splash, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT,
            FrameLayout.LayoutParams.MATCH_PARENT
        ))

        quickMenu = WwQuickMenuOverlay(
            context = this,
            initialAspectFill = savedAspectFill,
            initialTouchPad = savedTouchPad,
            initialMuted = savedMuted,
            onToggleAspect = { fill ->
                prefs.edit().putBoolean(PREF_ASPECT_FILL, fill).apply()
                nativeSetAspectFill(fill)
                touchControls.updateLayoutForAspect(fill)
            },
            onToggleTouchPad = { enabled ->
                touchPadEnabled = enabled
                if (!enabled) touchControls.resetAll()
                prefs.edit().putBoolean(PREF_TOUCH_PAD, enabled).apply()
            },
            onToggleMute = { muted ->
                prefs.edit().putBoolean(PREF_MUTED, muted).apply()
                nativeSetMuted(muted)
            },
            onSendEscape = {
                nativeKey(0x1B, true)
                nativeKey(0x1B, false)
            },
            onRequestExit = { confirmExitDialog() }
        )
        root.addView(quickMenu, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT,
            FrameLayout.LayoutParams.MATCH_PARENT
        ))

        setContentView(root)
        applyImmersiveMode()

        // Track Android IME inset height so GLES2 pans the active UIEditBox cleanly above keyboard
        ViewCompat.setOnApplyWindowInsetsListener(root) { _, insets ->
            val imeBottom = insets.getInsets(WindowInsetsCompat.Type.ime()).bottom
            nativeSetImeInset(imeBottom)
            insets
        }

        // Back button: close quick menu if open; send ESC in-game; confirm exit on Main Menu
        onBackPressedDispatcher.addCallback(this, object : OnBackPressedCallback(true) {
            override fun handleOnBackPressed() {
                if (quickMenu.isExpanded()) {
                    quickMenu.closeDrawer()
                    return
                }
                if (imeShown) {
                    hideSoftKeyboard()
                    nativeKey(0x1B, true)
                    nativeKey(0x1B, false)
                    return
                }
                val st = nativeGetUiState()
                if ((st and STATE_IN_GAME) != 0) {
                    nativeKey(0x1B, true)
                    nativeKey(0x1B, false)
                } else {
                    confirmExitDialog()
                }
            }
        })

        val saveDir = File(filesDir, "saves").apply { mkdirs() }
        nativeStart(assets, saveDir.absolutePath)
        mainHandler.post(uiPollRunnable)
    }

    private fun buildStartupSplash(): View {
        val container = FrameLayout(this).apply {
            setBackgroundColor(Color.parseColor("#120B05"))
            isClickable = true
        }
        val col = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER
        }
        val dp = resources.displayMetrics.density
        val logo = ImageView(this).apply {
            setImageResource(R.drawable.ic_ww_fg)
            scaleType = ImageView.ScaleType.FIT_CENTER
        }
        col.addView(logo, LinearLayout.LayoutParams((184 * dp).toInt(), (184 * dp).toInt()))
        val label = TextView(this).apply {
            text = "Loading Westward..."
            setTextColor(Color.parseColor("#FFF7E9CE"))
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 15f)
            typeface = Typeface.DEFAULT_BOLD
            setPadding(0, (6 * dp).toInt(), 0, (12 * dp).toInt())
        }
        col.addView(label)
        val spinner = ProgressBar(this).apply {
            isIndeterminate = true
        }
        col.addView(spinner, LinearLayout.LayoutParams((28 * dp).toInt(), (28 * dp).toInt()))
        container.addView(col, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.WRAP_CONTENT,
            FrameLayout.LayoutParams.WRAP_CONTENT,
            Gravity.CENTER
        ))
        return container
    }

    private fun applyImmersiveMode() {
        val ctrl = WindowInsetsControllerCompat(window, window.decorView)
        ctrl.systemBarsBehavior = WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        ctrl.hide(WindowInsetsCompat.Type.systemBars())
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) applyImmersiveMode()
    }

    override fun onResume() {
        super.onResume()
        activityPaused = false
        lastFrameAdvanceMs = SystemClock.uptimeMillis()
        nativeSetPaused(false)
        applyImmersiveMode()
    }

    override fun onPause() {
        activityPaused = true
        releaseAllGestures()
        touchControls.resetAll()
        nativeSetPaused(true)
        super.onPause()
    }

    override fun onDestroy() {
        mainHandler.removeCallbacks(uiPollRunnable)
        nativeShutdown()
        super.onDestroy()
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        nativeSetSurface(holder.surface)
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        nativeSetSurface(holder.surface)
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        nativeSetSurface(null)
    }

    // ---- Hardware Mouse / Trackpad / Stylus Hover & Scroll ----

    private fun handleGenericMotion(ev: MotionEvent): Boolean {
        if ((ev.source and InputDevice.SOURCE_CLASS_POINTER) == 0) return false
        return when (ev.actionMasked) {
            MotionEvent.ACTION_HOVER_MOVE, MotionEvent.ACTION_HOVER_ENTER -> {
                nativeMouseMove(ev.x, ev.y, true)
                true
            }
            MotionEvent.ACTION_HOVER_EXIT -> {
                nativeMouseMove(ev.x, ev.y, false)
                true
            }
            MotionEvent.ACTION_SCROLL -> {
                val vscroll = ev.getAxisValue(MotionEvent.AXIS_VSCROLL)
                if (vscroll != 0f) {
                    nativeMouseWheel((vscroll * 120f).toInt(), ev.x, ev.y)
                    true
                } else false
            }
            else -> false
        }
    }

    // ---- Multi-Touch Westward Gesture Controller ----

    private fun handleTouchEvent(ev: MotionEvent): Boolean {
        if (quickMenu.isExpanded() && ev.actionMasked == MotionEvent.ACTION_DOWN) {
            quickMenu.closeDrawer()
            return true
        }

        // Physical mouse attached over USB/Bluetooth: pass buttons directly 1:1
        if (ev.getToolType(0) == MotionEvent.TOOL_TYPE_MOUSE) {
            return handleHardwareMouseTouch(ev)
        }

        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                primaryPtrId = ev.getPointerId(0)
                lastX = ev.x
                lastY = ev.y
                if (rclickHeld) {
                    gestureMode = GestureMode.ONE_FINGER_RMB
                    nativeMouseMove(lastX, lastY, true)
                    nativeMouseButton(BTN_RIGHT, true, lastX, lastY, shiftHeld)
                } else {
                    gestureMode = GestureMode.ONE_FINGER_LMB
                    nativeMouseMove(lastX, lastY, true)
                    nativeMouseButton(BTN_LEFT, true, lastX, lastY, shiftHeld)
                }
            }

            MotionEvent.ACTION_POINTER_DOWN -> {
                if (ev.pointerCount == 2) {
                    // Cleanly cancel any active 1-finger button before entering 2-finger gesture
                    if (gestureMode == GestureMode.ONE_FINGER_LMB) {
                        nativeMouseButton(BTN_LEFT, false, lastX, lastY, shiftHeld)
                    } else if (gestureMode == GestureMode.ONE_FINGER_RMB) {
                        nativeMouseButton(BTN_RIGHT, false, lastX, lastY, shiftHeld)
                    }
                    val mx = (ev.getX(0) + ev.getX(1)) * 0.5f
                    val my = (ev.getY(0) + ev.getY(1)) * 0.5f
                    twoMidStartX = mx
                    twoMidStartY = my
                    lastX = mx
                    lastY = my
                    twoDownTime = SystemClock.uptimeMillis()
                    gestureMode = GestureMode.TWO_FINGER_PENDING
                    nativeMouseMove(mx, my, true)
                }
            }

            MotionEvent.ACTION_MOVE -> {
                when (gestureMode) {
                    GestureMode.ONE_FINGER_LMB, GestureMode.ONE_FINGER_RMB -> {
                        val idx = ev.findPointerIndex(primaryPtrId)
                        if (idx >= 0) {
                            lastX = ev.getX(idx)
                            lastY = ev.getY(idx)
                            nativeMouseMove(lastX, lastY, true)
                        }
                    }
                    GestureMode.TWO_FINGER_PENDING -> {
                        if (ev.pointerCount >= 2) {
                            val mx = (ev.getX(0) + ev.getX(1)) * 0.5f
                            val my = (ev.getY(0) + ev.getY(1)) * 0.5f
                            if (hypot((mx - twoMidStartX).toDouble(), (my - twoMidStartY).toDouble()) > TWO_FINGER_TAP_SLOP_PX) {
                                // Transition into smooth Right-Mouse-Drag camera pan
                                gestureMode = GestureMode.TWO_FINGER_PAN
                                nativeMouseButton(BTN_RIGHT, true, twoMidStartX, twoMidStartY, false)
                                nativeMouseMove(mx, my, true)
                            }
                            lastX = mx
                            lastY = my
                        }
                    }
                    GestureMode.TWO_FINGER_PAN -> {
                        if (ev.pointerCount >= 2) {
                            val mx = (ev.getX(0) + ev.getX(1)) * 0.5f
                            val my = (ev.getY(0) + ev.getY(1)) * 0.5f
                            lastX = mx
                            lastY = my
                            nativeMouseMove(mx, my, true)
                        }
                    }
                    GestureMode.IDLE -> {}
                }
            }

            MotionEvent.ACTION_POINTER_UP -> {
                if (gestureMode == GestureMode.TWO_FINGER_PENDING) {
                    val dt = SystemClock.uptimeMillis() - twoDownTime
                    if (dt <= TWO_FINGER_TAP_MAX_MS) {
                        // Quick 2-finger tap = Shift + Right-Click (group move settlers)
                        nativeMouseMove(twoMidStartX, twoMidStartY, true)
                        nativeMouseButton(BTN_RIGHT, true, twoMidStartX, twoMidStartY, true)
                        nativeMouseButton(BTN_RIGHT, false, twoMidStartX, twoMidStartY, true)
                    }
                    gestureMode = GestureMode.IDLE
                    nativeMouseMove(lastX, lastY, false)
                } else if (gestureMode == GestureMode.TWO_FINGER_PAN && ev.pointerCount <= 2) {
                    nativeMouseButton(BTN_RIGHT, false, lastX, lastY, false)
                    gestureMode = GestureMode.IDLE
                    nativeMouseMove(lastX, lastY, false)
                }
            }

            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                releaseAllGestures()
            }
        }
        return true
    }

    private fun handleHardwareMouseTouch(ev: MotionEvent): Boolean {
        val x = ev.x
        val y = ev.y
        val shift = (ev.metaState and KeyEvent.META_SHIFT_ON) != 0
        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                val btn = if ((ev.buttonState and MotionEvent.BUTTON_SECONDARY) != 0) BTN_RIGHT else BTN_LEFT
                nativeMouseMove(x, y, true)
                nativeMouseButton(btn, true, x, y, shift)
            }
            MotionEvent.ACTION_MOVE -> nativeMouseMove(x, y, true)
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                nativeMouseButton(BTN_LEFT, false, x, y, shift)
                nativeMouseButton(BTN_RIGHT, false, x, y, shift)
                nativeMouseMove(x, y, false)
            }
        }
        return true
    }

    private fun releaseAllGestures() {
        when (gestureMode) {
            GestureMode.ONE_FINGER_LMB -> nativeMouseButton(BTN_LEFT, false, lastX, lastY, shiftHeld)
            GestureMode.ONE_FINGER_RMB, GestureMode.TWO_FINGER_PAN ->
                nativeMouseButton(BTN_RIGHT, false, lastX, lastY, shiftHeld)
            else -> {}
        }
        gestureMode = GestureMode.IDLE
        primaryPtrId = MotionEvent.INVALID_POINTER_ID
        nativeMouseMove(lastX, lastY, false)
    }

    // ---- Hardware Keyboard Forwarding ----

    override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean {
        if (keyCode == KeyEvent.KEYCODE_VOLUME_UP || keyCode == KeyEvent.KEYCODE_VOLUME_DOWN) {
            return super.onKeyDown(keyCode, event)
        }
        val vk = androidKeyToVk(keyCode)
        if (vk != 0) {
            nativeKey(vk, true)
            val u = event.unicodeChar
            if (u in 0x20..0x7E) nativeChar(u)
            return true
        }
        return super.onKeyDown(keyCode, event)
    }

    override fun onKeyUp(keyCode: Int, event: KeyEvent): Boolean {
        val vk = androidKeyToVk(keyCode)
        if (vk != 0) {
            nativeKey(vk, false)
            return true
        }
        return super.onKeyUp(keyCode, event)
    }

    private fun androidKeyToVk(kc: Int): Int = when (kc) {
        KeyEvent.KEYCODE_DPAD_UP -> 0x26
        KeyEvent.KEYCODE_DPAD_DOWN -> 0x28
        KeyEvent.KEYCODE_DPAD_LEFT -> 0x25
        KeyEvent.KEYCODE_DPAD_RIGHT -> 0x27
        KeyEvent.KEYCODE_SPACE -> 0x20
        KeyEvent.KEYCODE_ENTER, KeyEvent.KEYCODE_NUMPAD_ENTER -> 0x0D
        KeyEvent.KEYCODE_DEL -> 0x08
        KeyEvent.KEYCODE_ESCAPE -> 0x1B
        KeyEvent.KEYCODE_SHIFT_LEFT, KeyEvent.KEYCODE_SHIFT_RIGHT -> 0x10
        KeyEvent.KEYCODE_CTRL_LEFT, KeyEvent.KEYCODE_CTRL_RIGHT -> 0x11
        in KeyEvent.KEYCODE_A..KeyEvent.KEYCODE_Z -> 0x41 + (kc - KeyEvent.KEYCODE_A)
        in KeyEvent.KEYCODE_0..KeyEvent.KEYCODE_9 -> 0x30 + (kc - KeyEvent.KEYCODE_0)
        else -> 0
    }

    // ---- Automatic IME helpers ----

    private fun showSoftKeyboard() {
        gameView.requestFocus()
        val imm = getSystemService(Context.INPUT_METHOD_SERVICE) as InputMethodManager
        imm.restartInput(gameView)
        imm.showSoftInput(gameView, InputMethodManager.SHOW_IMPLICIT)
    }

    private fun hideSoftKeyboard() {
        val imm = getSystemService(Context.INPUT_METHOD_SERVICE) as InputMethodManager
        imm.hideSoftInputFromWindow(gameView.windowToken, 0)
        applyImmersiveMode()
    }

    private fun confirmExitDialog() {
        AlertDialog.Builder(this)
            .setTitle("Exit Westward?")
            .setMessage("Save your town progress from the in-game menu before exiting.")
            .setPositiveButton("Exit") { _, _ ->
                nativeShutdown()
                finish()
            }
            .setNegativeButton("Cancel") { _, _ -> applyImmersiveMode() }
            .setOnCancelListener { applyImmersiveMode() }
            .show()
    }

    // ---- Called from JNI (game thread) ----

    @Suppress("unused")
    fun decodeImageFallback(bytes: ByteArray): IntArray? {
        return try {
            val opts = BitmapFactory.Options().apply { inPreferredConfig = Bitmap.Config.ARGB_8888 }
            val bmp = BitmapFactory.decodeByteArray(bytes, 0, bytes.size, opts) ?: return null
            val w = bmp.width
            val h = bmp.height
            val out = IntArray(w * h + 2)
            out[0] = w
            out[1] = h
            bmp.getPixels(out, 2, w, 0, 0, w, h)
            bmp.recycle()
            out
        } catch (_: Throwable) {
            null
        }
    }

    @Suppress("unused")
    fun showMessageBox(title: String, message: String, flags: Int): Int {
        // Win32 MB_TYPE mask (low nibble): 0=OK, 1=OKCANCEL, 4=YESNO
        val mbType = flags and 0x0F
        val result = AtomicInteger(1) // IDOK
        val latch = CountDownLatch(1)
        mainHandler.post {
            if (isFinishing || isDestroyed) {
                latch.countDown()
                return@post
            }
            val b = AlertDialog.Builder(this)
                .setTitle(title.ifBlank { "Westward" })
                .setMessage(message)
                .setCancelable(false)
            when (mbType) {
                4 -> { // MB_YESNO -> IDYES=6, IDNO=7
                    b.setPositiveButton("Yes") { _, _ -> result.set(6); latch.countDown(); applyImmersiveMode() }
                    b.setNegativeButton("No")  { _, _ -> result.set(7); latch.countDown(); applyImmersiveMode() }
                }
                1 -> { // MB_OKCANCEL -> IDOK=1, IDCANCEL=2
                    b.setPositiveButton("OK")     { _, _ -> result.set(1); latch.countDown(); applyImmersiveMode() }
                    b.setNegativeButton("Cancel") { _, _ -> result.set(2); latch.countDown(); applyImmersiveMode() }
                }
                else -> {
                    b.setPositiveButton("OK") { _, _ -> result.set(1); latch.countDown(); applyImmersiveMode() }
                }
            }
            b.show()
        }
        try { latch.await() } catch (_: InterruptedException) {}
        return result.get()
    }

    @Suppress("unused")
    fun showFatalError(message: String) {
        fatalShown = true
        mainHandler.post {
            if (isFinishing || isDestroyed) return@post
            AlertDialog.Builder(this)
                .setTitle("Westward Runtime Error")
                .setMessage(message)
                .setCancelable(false)
                .setNeutralButton("Copy Info") { _, _ ->
                    copyDiagnosticText(message)
                    finish()
                }
                .setPositiveButton("Exit") { _, _ -> finish() }
                .show()
        }
    }

    private fun showStallDialog(info: String) {
        if (isFinishing || isDestroyed) return
        AlertDialog.Builder(this)
            .setTitle("Game Appears Frozen")
            .setMessage("No new frames for 8s.\n\n$info")
            .setCancelable(true)
            .setNeutralButton("Copy Info") { _, _ ->
                copyDiagnosticText(info)
                stallDialogShowing = false
                lastFrameAdvanceMs = SystemClock.uptimeMillis()
                applyImmersiveMode()
            }
            .setNegativeButton("Wait") { _, _ ->
                stallDialogShowing = false
                lastFrameAdvanceMs = SystemClock.uptimeMillis()
                applyImmersiveMode()
            }
            .setPositiveButton("Exit") { _, _ ->
                nativeShutdown()
                finish()
            }
            .setOnCancelListener {
                stallDialogShowing = false
                lastFrameAdvanceMs = SystemClock.uptimeMillis()
                applyImmersiveMode()
            }
            .show()
    }

    private fun copyDiagnosticText(text: String) {
        val cm = getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager
        cm?.setPrimaryClip(ClipData.newPlainText("Westward Error", text))
        Toast.makeText(this, "Copied error info to clipboard", Toast.LENGTH_SHORT).show()
    }

    // ---- Native JNI declarations ----
    private external fun nativeStart(assets: AssetManager, saveDir: String)
    private external fun nativeSetSurface(surface: Surface?)
    private external fun nativeSetPaused(paused: Boolean)
    private external fun nativeSetAspectFill(fill: Boolean)
    private external fun nativeSetMuted(muted: Boolean)
    private external fun nativeSetImeInset(px: Int)
    private external fun nativeMouseMove(vx: Float, vy: Float, touching: Boolean)
    private external fun nativeMouseButton(btn: Int, down: Boolean, vx: Float, vy: Float, shift: Boolean)
    private external fun nativeMouseWheel(delta: Int, vx: Float, vy: Float)
    private external fun nativeKey(vk: Int, down: Boolean)
    private external fun nativeChar(ch: Int)
    private external fun nativeSetCameraPad(mask: Int)
    private external fun nativeGetFrameCount(): Long
    private external fun nativeGetStallInfo(): String
    private external fun nativeGetUiState(): Int
    private external fun nativeShutdown()
}
