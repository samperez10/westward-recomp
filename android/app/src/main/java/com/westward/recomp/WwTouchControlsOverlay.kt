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
import kotlin.math.sin

/**
 * Western-styled simultaneous RTS touch controls for Westward on Android:
 *  - Bottom-Left: Compass-dial 8-way Camera Pad (drives native [cam+0x84..0x87] scroll flags
 *    completely independently of the touch cursor so you can scout/pan AND tap/lasso-select
 *    settlers simultaneously!).
 *  - Bottom-Right: Compact wooden-plaque action buttons:
 *      - R-CLK (cancel building placement / right-click order)
 *      - SHIFT (hold for multi-select / group orders)
 *
 * Smart HUD alignment:
 *  - In FIT 4:3 mode on widescreen phones, controls nestle inside the left/right black margins
 *    (0% overlap with the 800x600 game screen).
 *  - In FILL mode (or narrow 4:3 displays), controls shift above Westward's bottom wooden HUD
 *    bar (~30% up from bottom) and go translucent when idle so MENU/MAP/TASKS/BUILD/TOOLS and
 *    the in-game Compass are never obstructed.
 */
class WwTouchControlsOverlay(
    context: Context,
    private val onCameraPad: (Int) -> Unit,
    private val onRightClickTap: () -> Unit,
    private val onRightClickHoldChanged: (Boolean) -> Unit,
    private val onShiftHoldChanged: (Boolean) -> Unit
) : FrameLayout(context) {

    private var aspectFill = false
    private val cameraPad: CompassPadView
    private val rightStack: LinearLayout
    private val btnRightClick: WesternActionButton
    private val btnShift: WesternActionButton

    private fun dp(v: Float): Float =
        TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, resources.displayMetrics)

    private fun dpInt(v: Float): Int = dp(v).toInt()

    init {
        isClickable = false
        isFocusable = false
        isMotionEventSplittingEnabled = true
        visibility = View.GONE

        cameraPad = CompassPadView(context) { mask -> onCameraPad(mask) }
        addView(cameraPad, LayoutParams(dpInt(104f), dpInt(104f), Gravity.START or Gravity.BOTTOM))

        rightStack = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER_HORIZONTAL
            isMotionEventSplittingEnabled = true
        }

        btnShift = WesternActionButton(
            context = context,
            label = "SHIFT",
            iconKind = WesternActionButton.IconKind.GROUP_SHIFT,
            onHoldChanged = { held -> onShiftHoldChanged(held) },
            onQuickTap = null
        )
        btnRightClick = WesternActionButton(
            context = context,
            label = "R-CLK",
            iconKind = WesternActionButton.IconKind.RIGHT_CLICK,
            onHoldChanged = { held -> onRightClickHoldChanged(held) },
            onQuickTap = { onRightClickTap() }
        )

        val btnSz = dpInt(54f)
        rightStack.addView(btnShift, LinearLayout.LayoutParams(btnSz, btnSz).apply {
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

    fun resetAll() {
        cameraPad.reset()
        btnShift.reset()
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
            // Nestle symmetrically inside the left & right black pillarboxes, aligned with bottom HUD
            val leftCenter = ((sideMarginPx - padSizePx) * 0.5f).toInt().coerceAtLeast(dpInt(8f))
            val rightCenter = ((sideMarginPx - btnSizePx) * 0.5f).toInt().coerceAtLeast(dpInt(8f))
            val hudBaseMargin = dpInt(20f)
            padLp.marginStart = leftCenter
            padLp.bottomMargin = hudBaseMargin
            rightLp.marginEnd = rightCenter
            rightLp.bottomMargin = hudBaseMargin
        } else {
            // FILL mode (or 4:3 tablet): align cleanly ABOVE Westward's bottom wooden HUD bar (~28% height)
            // so MENU, MAP, TASKS, COMPASS, BUILD, and TOOLS remain 100% uncovered!
            val aboveHudMargin = (vh * 0.30f).toInt().coerceAtLeast(dpInt(108f))
            padLp.marginStart = dpInt(14f)
            padLp.bottomMargin = aboveHudMargin
            rightLp.marginEnd = dpInt(14f)
            rightLp.bottomMargin = aboveHudMargin
        }

        cameraPad.layoutParams = padLp
        cameraPad.idleAlpha = idleAlpha
        cameraPad.alpha = idleAlpha

        (btnShift.layoutParams as LinearLayout.LayoutParams).apply {
            width = btnSizePx
            height = btnSizePx
            bottomMargin = dpInt(10f)
        }
        (btnRightClick.layoutParams as LinearLayout.LayoutParams).apply {
            width = btnSizePx
            height = btnSizePx
        }
        btnShift.idleAlpha = idleAlpha
        btnShift.alpha = idleAlpha
        btnRightClick.idleAlpha = idleAlpha
        btnRightClick.alpha = idleAlpha
        rightStack.layoutParams = rightLp
        requestLayout()
    }

    /**
     * Frontier-wood & brass compass-rose 8-way camera pad.
     * Emits bitmask: bit0=Left, bit1=Right, bit2=Up, bit3=Down.
     */
    private class CompassPadView(
        context: Context,
        private val onMaskChanged: (Int) -> Unit
    ) : View(context) {

        var idleAlpha: Float = 0.85f
        private var activePtrId = MotionEvent.INVALID_POINTER_ID
        private var knobNx = 0f
        private var knobNy = 0f
        private var lastMask = 0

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
            alpha = idleAlpha
            if (lastMask != 0) {
                lastMask = 0
                onMaskChanged(0)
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

            val dead = 0.20f
            var mask = 0
            if (dist / maxR > dead) {
                // Smooth 8-way octant mapping (360 deg / 8 = 45 deg sectors)
                val deg = Math.toDegrees(ang)
                if (deg > -157.5 && deg < -22.5) mask = mask or 4   // UP
                if (deg > 22.5 && deg < 157.5)   mask = mask or 8   // DOWN
                if (deg > -67.5 && deg < 67.5)   mask = mask or 2   // RIGHT
                if (deg > 112.5 || deg < -112.5) mask = mask or 1   // LEFT
            }
            if (mask != lastMask) {
                lastMask = mask
                onMaskChanged(mask)
            }
            invalidate()
        }

        override fun onDraw(canvas: Canvas) {
            val cx = width * 0.5f
            val cy = height * 0.5f
            val r = min(cx, cy) - 4f
            if (r <= 4f) return

            // Outer wooden dial + brass bezel
            canvas.drawCircle(cx, cy, r, bgPaint)
            canvas.drawCircle(cx, cy, r * 0.72f, innerRingPaint)
            canvas.drawCircle(cx, cy, r, borderPaint)

            // 4 cardinal Western compass arrowheads (highlight active directions)
            val tip = r * 0.86f
            val base = r * 0.69f
            val half = r * 0.13f
            drawTri(canvas, cx, cy - tip, cx - half, cy - base, cx + half, cy - base, (lastMask and 4) != 0)
            drawTri(canvas, cx, cy + tip, cx - half, cy + base, cx + half, cy + base, (lastMask and 8) != 0)
            drawTri(canvas, cx - tip, cy, cx - base, cy - half, cx - base, cy + half, (lastMask and 1) != 0)
            drawTri(canvas, cx + tip, cy, cx + base, cy - half, cx + base, cy + half, (lastMask and 2) != 0)

            // Draggable brass-rimmed thumb puck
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
     * Frontier wooden-plaque action button with crisp vector icon matching Westward's HUD.
     */
    private class WesternActionButton(
        context: Context,
        private val label: String,
        private val iconKind: IconKind,
        private val onHoldChanged: (Boolean) -> Unit,
        private val onQuickTap: (() -> Unit)?
    ) : View(context) {

        enum class IconKind { GROUP_SHIFT, RIGHT_CLICK }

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
            when (iconKind) {
                IconKind.GROUP_SHIFT -> {
                    // Double lasso / group-add boxes
                    canvas.drawRect(cx - s, iy - s * 0.85f, cx + s * 0.35f, iy + s * 0.45f, iconStroke)
                    canvas.drawRect(cx - s * 0.35f, iy - s * 0.25f, cx + s, iy + s * 1.0f, iconStroke)
                }
                IconKind.RIGHT_CLICK -> {
                    // Crisp Cancel / Right-Click cross inside circle
                    canvas.drawCircle(cx, iy, s * 1.05f, iconStroke)
                    val d = s * 0.48f
                    canvas.drawLine(cx - d, iy - d, cx + d, iy + d, iconStroke)
                    canvas.drawLine(cx + d, iy - d, cx - d, iy + d, iconStroke)
                }
            }

            textPaint.textSize = h * 0.20f
            canvas.drawText(label, cx, h * 0.84f, textPaint)
        }
    }
}
