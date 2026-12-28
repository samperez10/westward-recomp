package com.westward.recomp

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RectF
import android.util.TypedValue
import android.view.Gravity
import android.view.MotionEvent
import android.view.View
import android.widget.FrameLayout
import android.widget.LinearLayout
import kotlin.math.atan2
import kotlin.math.cos
import kotlin.math.hypot
import kotlin.math.min
import kotlin.math.roundToInt
import kotlin.math.sin

/**
 * Western-styled simultaneous RTS touch controls for Westward on Android:
 *  - Bottom-Left: 360-degree analog Compass Camera Pad (pans [cam+0x30/0x34] directly with
 *    zero cursor arrow hijacking, completely independent of right-hand drag/lasso/orders!).
 *  - Bottom-Right: Two compact wooden-plaque action buttons grounded in Westward's RTS controls:
 *      - ORDER: Tap once to arm (lights gold -> next map tap sends selected settler(s) there
 *               via native Shift+Right-Click and auto-disarms), OR hold + tap for rapid orders!
 *      - R-CLK: Quick tap cancels building placement/tools; hold + drag performs right-click drag.
 *
 * Shown strictly during active town gameplay (never on intro splash logos, Main Menu, or World Map).
 */
class WwTouchControlsOverlay(
    context: Context,
    private val onCameraPadVec: (Int, Int) -> Unit,
    private val onOrderModeChanged: (armed: Boolean, held: Boolean) -> Unit,
    private val onRightClickTap: () -> Unit,
    private val onRightClickHoldChanged: (Boolean) -> Unit
) : FrameLayout(context) {

    private var aspectFill = false
    private val cameraPad: CompassPadView
    private val rightStack: LinearLayout
    private val btnOrder: OrderActionButton
    private val btnRightClick: WesternActionButton

    private fun dp(v: Float): Float =
        TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, resources.displayMetrics)

    private fun dpInt(v: Float): Int = dp(v).toInt()

    init {
        isClickable = false
        isFocusable = false
        isMotionEventSplittingEnabled = true
        visibility = View.GONE

        cameraPad = CompassPadView(context) { dx, dy -> onCameraPadVec(dx, dy) }
        addView(cameraPad, LayoutParams(dpInt(104f), dpInt(104f), Gravity.START or Gravity.BOTTOM))

        rightStack = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER_HORIZONTAL
            isMotionEventSplittingEnabled = true
        }

        btnOrder = OrderActionButton(
            context = context,
            onModeChanged = { armed, held -> onOrderModeChanged(armed, held) }
        )
        btnRightClick = WesternActionButton(
            context = context,
            label = "R-CLK",
            onHoldChanged = { held -> onRightClickHoldChanged(held) },
            onQuickTap = { onRightClickTap() }
        )

        val btnSz = dpInt(54f)
        rightStack.addView(btnOrder, LinearLayout.LayoutParams(btnSz, btnSz).apply {
            bottomMargin = dpInt(10f)
        })
        rightStack.addView(btnRightClick, LinearLayout.LayoutParams(btnSz, btnSz))
        addView(
            rightStack,
            LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT, Gravity.END or Gravity.BOTTOM)
        )
    }

    fun updateLayoutForAspect(fill: Boolean) {
        aspectFill = fill
        applyAlignedLayout(width, height)
    }

    fun disarmOrderIfOneShot() {
        btnOrder.disarmIfOneShot()
    }

    fun resetAll() {
        cameraPad.reset()
        btnOrder.reset()
        btnRightClick.reset()
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        super.onSizeChanged(w, h, oldw, oldh)
        applyAlignedLayout(w, h)
    }

    private fun applyAlignedLayout(vw: Int, vh: Int) {
        if (vw <= 0 || vh <= 0) return

        val gameW = min(vw.toFloat(), vh * (4f / 3f))
        val sideMarginPx = if (aspectFill) 0f else (vw - gameW) * 0.5f
        val inPillarbox = !aspectFill && sideMarginPx >= dp(88f)

        val padSizePx = if (inPillarbox) {
            min(dp(112f), sideMarginPx - dp(12f)).toInt().coerceAtLeast(dpInt(84f))
        } else {
            dpInt(92f)
        }
        val btnSizePx = if (inPillarbox) dpInt(58f) else dpInt(52f)
        val idleAlpha = if (inPillarbox) 0.92f else 0.72f

        val padLp = cameraPad.layoutParams as LayoutParams
        padLp.width = padSizePx
        padLp.height = padSizePx
        val rightLp = rightStack.layoutParams as LayoutParams

        if (inPillarbox) {
            val leftCenter = ((sideMarginPx - padSizePx) * 0.5f).toInt().coerceAtLeast(dpInt(8f))
            val rightCenter = ((sideMarginPx - btnSizePx) * 0.5f).toInt().coerceAtLeast(dpInt(8f))
            val hudBaseMargin = dpInt(20f)
            padLp.marginStart = leftCenter
            padLp.bottomMargin = hudBaseMargin
            rightLp.marginEnd = rightCenter
            rightLp.bottomMargin = hudBaseMargin
        } else {
            // FILL mode (or 4:3 tablet): sit cleanly above Westward's bottom wooden HUD bar
            val aboveHudMargin = (vh * 0.30f).toInt().coerceAtLeast(dpInt(108f))
            padLp.marginStart = dpInt(14f)
            padLp.bottomMargin = aboveHudMargin
            rightLp.marginEnd = dpInt(14f)
            rightLp.bottomMargin = aboveHudMargin
        }

        cameraPad.layoutParams = padLp
        cameraPad.idleAlpha = idleAlpha
        cameraPad.alpha = idleAlpha

        (btnOrder.layoutParams as LinearLayout.LayoutParams).apply {
            width = btnSizePx
            height = btnSizePx
            bottomMargin = dpInt(10f)
        }
        (btnRightClick.layoutParams as LinearLayout.LayoutParams).apply {
            width = btnSizePx
            height = btnSizePx
        }
        btnOrder.idleAlpha = idleAlpha
        btnOrder.refreshAlpha()
        btnRightClick.idleAlpha = idleAlpha
        btnRightClick.alpha = idleAlpha
        rightStack.layoutParams = rightLp
        requestLayout()
    }

    /**
     * Frontier-wood & brass 360-degree analog compass camera pad.
     * Emits normalized fixed-point vector (dx, dy) in -1000..+1000.
     */
    private class CompassPadView(
        context: Context,
        private val onVecChanged: (Int, Int) -> Unit
    ) : View(context) {

        var idleAlpha: Float = 0.85f
        private var activePtrId = MotionEvent.INVALID_POINTER_ID
        private var knobNx = 0f
        private var knobNy = 0f
        private var lastDx = 0
        private var lastDy = 0
        private var litMask = 0

        private val bgPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#CC2F1B0D")
            style = Paint.Style.FILL
        }
        private val innerRingPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#55C89B54")
            style = Paint.Style.STROKE
            strokeWidth = 2f
        }
        private val borderPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#E6C89B54")
            style = Paint.Style.STROKE
            strokeWidth = 4f
        }
        private val arrowPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#B8F7E9CE")
            style = Paint.Style.FILL
        }
        private val arrowActivePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#FFFFD670")
            style = Paint.Style.FILL
        }
        private val knobFillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#EE6E4322")
            style = Paint.Style.FILL
        }
        private val knobRimPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#FFF0C97A")
            style = Paint.Style.STROKE
            strokeWidth = 3.5f
        }
        private val arrowPath = Path()

        fun reset() {
            activePtrId = MotionEvent.INVALID_POINTER_ID
            knobNx = 0f
            knobNy = 0f
            litMask = 0
            alpha = idleAlpha
            if (lastDx != 0 || lastDy != 0) {
                lastDx = 0
                lastDy = 0
                onVecChanged(0, 0)
            }
            invalidate()
        }

        override fun onTouchEvent(ev: MotionEvent): Boolean {
            when (ev.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    activePtrId = ev.getPointerId(0)
                    alpha = 1.0f
                    updateFromPoint(ev.x, ev.y)
                    return true
                }
                MotionEvent.ACTION_MOVE -> {
                    val idx = ev.findPointerIndex(activePtrId)
                    if (idx >= 0) updateFromPoint(ev.getX(idx), ev.getY(idx))
                    return true
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                    reset()
                    return true
                }
                MotionEvent.ACTION_POINTER_UP -> {
                    val idx = ev.actionIndex
                    if (ev.getPointerId(idx) == activePtrId) reset()
                    return true
                }
            }
            return true
        }

        private fun updateFromPoint(x: Float, y: Float) {
            val cx = width * 0.5f
            val cy = height * 0.5f
            val maxR = min(cx, cy) * 0.62f
            if (maxR <= 1f) return
            val dx = x - cx
            val dy = y - cy
            val dist = hypot(dx.toDouble(), dy.toDouble()).toFloat()
            val clamped = min(dist, maxR)
            val ang = atan2(dy.toDouble(), dx.toDouble())
            knobNx = if (dist > 0.5f) ((cos(ang) * clamped) / maxR).toFloat() else 0f
            knobNy = if (dist > 0.5f) ((sin(ang) * clamped) / maxR).toFloat() else 0f

            val dead = 0.16f
            val norm = (clamped / maxR).coerceIn(0f, 1f)
            var outDx = 0
            var outDy = 0
            var mask = 0
            if (norm > dead) {
                val mag = ((norm - dead) / (1f - dead)).coerceIn(0f, 1f)
                outDx = (cos(ang) * mag * 1000.0).roundToInt().coerceIn(-1000, 1000)
                outDy = (sin(ang) * mag * 1000.0).roundToInt().coerceIn(-1000, 1000)
                val deg = Math.toDegrees(ang)
                if (deg > -157.5 && deg < -22.5) mask = mask or 4   // UP
                if (deg > 22.5 && deg < 157.5)   mask = mask or 8   // DOWN
                if (deg > -67.5 && deg < 67.5)   mask = mask or 2   // RIGHT
                if (deg > 112.5 || deg < -112.5) mask = mask or 1   // LEFT
            }
            litMask = mask
            if (outDx != lastDx || outDy != lastDy) {
                lastDx = outDx
                lastDy = outDy
                onVecChanged(outDx, outDy)
            }
            invalidate()
        }

        override fun onDraw(canvas: Canvas) {
            val cx = width * 0.5f
            val cy = height * 0.5f
            val r = min(cx, cy) - 4f
            if (r <= 4f) return

            canvas.drawCircle(cx, cy, r, bgPaint)
            canvas.drawCircle(cx, cy, r * 0.72f, innerRingPaint)
            canvas.drawCircle(cx, cy, r, borderPaint)

            val tip = r * 0.86f
            val base = r * 0.69f
            val half = r * 0.13f
            drawTri(canvas, cx, cy - tip, cx - half, cy - base, cx + half, cy - base, (litMask and 4) != 0)
            drawTri(canvas, cx, cy + tip, cx - half, cy + base, cx + half, cy + base, (litMask and 8) != 0)
            drawTri(canvas, cx - tip, cy, cx - base, cy - half, cx - base, cy + half, (litMask and 1) != 0)
            drawTri(canvas, cx + tip, cy, cx + base, cy - half, cx + base, cy + half, (litMask and 2) != 0)

            val travel = r * 0.56f
            val kx = cx + knobNx * travel
            val ky = cy + knobNy * travel
            val kr = r * 0.34f
            canvas.drawCircle(kx, ky, kr, knobFillPaint)
            canvas.drawCircle(kx, ky, kr, knobRimPaint)
            canvas.drawCircle(kx, ky, kr * 0.25f, arrowActivePaint)
        }

        private fun drawTri(
            c: Canvas, x1: Float, y1: Float, x2: Float, y2: Float, x3: Float, y3: Float, active: Boolean
        ) {
            arrowPath.reset()
            arrowPath.moveTo(x1, y1)
            arrowPath.lineTo(x2, y2)
            arrowPath.lineTo(x3, y3)
            arrowPath.close()
            c.drawPath(arrowPath, if (active) arrowActivePaint else arrowPaint)
        }
    }

    /**
     * ORDER button (Westward native Shift + Right-Click remote move order):
     *  - Quick tap toggles armed (lights gold) -> next map tap orders selected settlers there & auto-disarms.
     *  - Hold keeps order mode active while held (for rapid multi-tap orders) and clears on release.
     */
    private class OrderActionButton(
        context: Context,
        private val onModeChanged: (armed: Boolean, held: Boolean) -> Unit
    ) : View(context) {

        var idleAlpha: Float = 0.85f
        private var armed = false
        private var held = false
        private var downTimeMs = 0L
        private val rect = RectF()

        private val bgIdle = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#D83B2412")
            style = Paint.Style.FILL
        }
        private val bgActive = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#F09C6720")
            style = Paint.Style.FILL
        }
        private val borderIdle = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#E0C89B54")
            style = Paint.Style.STROKE
            strokeWidth = 3.5f
        }
        private val borderActive = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#FFFFE082")
            style = Paint.Style.STROKE
            strokeWidth = 4.5f
        }
        private val iconStroke = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#FFF7E9CE")
            style = Paint.Style.STROKE
            strokeWidth = 3.4f
            strokeCap = Paint.Cap.ROUND
            strokeJoin = Paint.Join.ROUND
        }
        private val textPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#FFF7E9CE")
            textAlign = Paint.Align.CENTER
            isFakeBoldText = true
        }

        fun refreshAlpha() {
            alpha = if (armed || held) 1.0f else idleAlpha
        }

        fun disarmIfOneShot() {
            if (armed && !held) {
                armed = false
                refreshAlpha()
                onModeChanged(false, false)
                invalidate()
            }
        }

        fun reset() {
            if (armed || held) {
                armed = false
                held = false
                refreshAlpha()
                onModeChanged(false, false)
                invalidate()
            }
        }

        override fun onTouchEvent(ev: MotionEvent): Boolean {
            when (ev.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    held = true
                    downTimeMs = ev.eventTime
                    refreshAlpha()
                    onModeChanged(armed, true)
                    invalidate()
                    return true
                }
                MotionEvent.ACTION_UP -> {
                    val wasQuick = (ev.eventTime - downTimeMs) <= 260L
                    held = false
                    armed = if (wasQuick) !armed else false
                    refreshAlpha()
                    onModeChanged(armed, false)
                    invalidate()
                    return true
                }
                MotionEvent.ACTION_CANCEL -> {
                    held = false
                    refreshAlpha()
                    onModeChanged(armed, false)
                    invalidate()
                    return true
                }
            }
            return true
        }

        override fun onDraw(canvas: Canvas) {
            val w = width.toFloat()
            val h = height.toFloat()
            if (w <= 4f || h <= 4f) return
            val pad = 3f
            val radius = w * 0.24f
            val active = armed || held
            rect.set(pad, pad, w - pad, h - pad)
            canvas.drawRoundRect(rect, radius, radius, if (active) bgActive else bgIdle)
            canvas.drawRoundRect(rect, radius, radius, if (active) borderActive else borderIdle)

            // Crisp Western target-crosshair icon (Send Settlers Here)
            val cx = w * 0.5f
            val iy = h * 0.38f
            val r = w * 0.19f
            canvas.drawCircle(cx, iy, r * 0.88f, iconStroke)
            canvas.drawLine(cx, iy - r * 1.25f, cx, iy - r * 0.45f, iconStroke)
            canvas.drawLine(cx, iy + r * 0.45f, cx, iy + r * 1.25f, iconStroke)
            canvas.drawLine(cx - r * 1.25f, iy, cx - r * 0.45f, iy, iconStroke)
            canvas.drawLine(cx + r * 0.45f, iy, cx + r * 1.25f, iy, iconStroke)

            textPaint.textSize = h * 0.19f
            canvas.drawText("ORDER", cx, h * 0.84f, textPaint)
        }
    }

    /**
     * Frontier wooden-plaque R-CLK / Cancel button matching Westward's HUD.
     */
    private class WesternActionButton(
        context: Context,
        private val label: String,
        private val onHoldChanged: (Boolean) -> Unit,
        private val onQuickTap: (() -> Unit)?
    ) : View(context) {

        var idleAlpha: Float = 0.85f
        private var pressed = false
        private var downTimeMs = 0L
        private val rect = RectF()

        private val bgIdle = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#D83B2412")
            style = Paint.Style.FILL
        }
        private val bgActive = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#F0946224")
            style = Paint.Style.FILL
        }
        private val borderIdle = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#E0C89B54")
            style = Paint.Style.STROKE
            strokeWidth = 3.5f
        }
        private val borderActive = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#FFFFE082")
            style = Paint.Style.STROKE
            strokeWidth = 4.5f
        }
        private val iconStroke = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#FFF7E9CE")
            style = Paint.Style.STROKE
            strokeWidth = 3.6f
            strokeCap = Paint.Cap.ROUND
            strokeJoin = Paint.Join.ROUND
        }
        private val textPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#FFF7E9CE")
            textAlign = Paint.Align.CENTER
            isFakeBoldText = true
        }

        fun reset() {
            if (pressed) {
                pressed = false
                alpha = idleAlpha
                onHoldChanged(false)
                invalidate()
            }
        }

        override fun onTouchEvent(ev: MotionEvent): Boolean {
            when (ev.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    pressed = true
                    downTimeMs = ev.eventTime
                    alpha = 1.0f
                    onHoldChanged(true)
                    invalidate()
                    return true
                }
                MotionEvent.ACTION_UP -> {
                    val wasQuick = (ev.eventTime - downTimeMs) <= 240L
                    reset()
                    if (wasQuick) onQuickTap?.invoke()
                    return true
                }
                MotionEvent.ACTION_CANCEL -> {
                    reset()
                    return true
                }
            }
            return true
        }

        override fun onDraw(canvas: Canvas) {
            val w = width.toFloat()
            val h = height.toFloat()
            if (w <= 4f || h <= 4f) return
            val pad = 3f
            val radius = w * 0.24f
            rect.set(pad, pad, w - pad, h - pad)
            canvas.drawRoundRect(rect, radius, radius, if (pressed) bgActive else bgIdle)
            canvas.drawRoundRect(rect, radius, radius, if (pressed) borderActive else borderIdle)

            val cx = w * 0.5f
            val iy = h * 0.38f
            val s = w * 0.19f
            canvas.drawCircle(cx, iy, s * 1.05f, iconStroke)
            val d = s * 0.48f
            canvas.drawLine(cx - d, iy - d, cx + d, iy + d, iconStroke)
            canvas.drawLine(cx + d, iy - d, cx - d, iy + d, iconStroke)

            textPaint.textSize = h * 0.20f
            canvas.drawText(label, cx, h * 0.84f, textPaint)
        }
    }
}
