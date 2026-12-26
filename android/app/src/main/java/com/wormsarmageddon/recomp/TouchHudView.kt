package com.wormsarmageddon.recomp

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RectF
import android.graphics.Typeface
import android.view.HapticFeedbackConstants
import android.view.MotionEvent
import android.view.View
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.min

/**
 * Multi-touch translucent Worms Armageddon HUD overlay.
 * - Hidden in frontend menus (shows only compact top-right settings button).
 * - Auto-appears during in-game matches with independent multi-touch D-pad,
 *   hold-to-charge FIRE button, JUMP, BACKFLIP, WEAPONS right-click toggle,
 *   WORM switch (Tab), FUSE cycle (1-5), CAM Pan/Tap toggle, and PAUSE (Esc).
 * - Passes through all untouched screen areas directly to the game surface
 *   so weapon panel clicks, teleport, airstrike, and camera pan work naturally.
 */
class TouchHudView(
    context: Context,
    private val cb: Callbacks
) : View(context) {

    interface Callbacks {
        fun onKeyState(vk: Int, down: Boolean)
        fun onTapKey(vk: Int)
        fun onToggleWeaponPanel()
        fun onToggleCamMode(panMode: Boolean)
        fun onOpenSettings()
    }

    companion object {
        const val VK_BACK = 0x08
        const val VK_TAB = 0x09
        const val VK_RETURN = 0x0D
        const val VK_ESCAPE = 0x1B
        const val VK_SPACE = 0x20
        const val VK_LEFT = 0x25
        const val VK_UP = 0x26
        const val VK_RIGHT = 0x27
        const val VK_DOWN = 0x28
    }

    var inMatch: Boolean = false
        set(value) {
            if (field != value) {
                field = value
                if (!value) releaseAllHeldKeys()
                invalidate()
            }
        }

    var onMainMenu: Boolean = false
        set(value) {
            if (field != value) {
                field = value
                invalidate()
            }
        }

    var versionCredit: String = "v3.8.1 · xnote12"

    private val logoRect = RectF()
    private val stampRect = RectF()
    private val creditRect = RectF()

    fun updateLogoRect(left: Float, top: Float, right: Float, bottom: Float) {
        if (abs(logoRect.left - left) > 0.5f || abs(logoRect.top - top) > 0.5f ||
            abs(logoRect.right - right) > 0.5f || abs(logoRect.bottom - bottom) > 0.5f
        ) {
            logoRect.set(left, top, right, bottom)
            invalidate()
        }
    }

    var hudEnabled: Boolean = true
        set(value) {
            if (field != value) {
                field = value
                if (!value) releaseAllHeldKeys()
                invalidate()
            }
        }

    var hudAlpha: Float = 0.72f
        set(value) {
            field = value.coerceIn(0.30f, 0.95f)
            invalidate()
        }

    var camPanMode: Boolean = false
        set(value) {
            field = value
            invalidate()
        }

    private var currentFuse = 3

    private val density = resources.displayMetrics.density
    private fun dp(v: Float): Float = v * density

    private data class CircleBtn(
        val id: String,
        val label: String,
        val vk: Int,
        val isAccent: Boolean = false,
        val isHold: Boolean = true,
        var cx: Float = 0f,
        var cy: Float = 0f,
        var r: Float = 0f,
        var pointerId: Int = MotionEvent.INVALID_POINTER_ID
    )

    private data class PillBtn(
        val id: String,
        var label: String,
        val rect: RectF = RectF(),
        var pointerId: Int = MotionEvent.INVALID_POINTER_ID
    )

    // Left D-pad geometry & active state
    private var dpadCx = 0f
    private var dpadCy = 0f
    private var dpadR = 0f
    private var dpadPointerId = MotionEvent.INVALID_POINTER_ID
    private var activeDpadVk = 0

    // Right action cluster
    private val btnFire = CircleBtn("fire", "FIRE", VK_SPACE, isAccent = true, isHold = true)
    private val btnWeapons = CircleBtn("wpn", "WPN", 0, isAccent = false, isHold = false)
    private val btnJump = CircleBtn("jump", "JUMP", VK_RETURN, isAccent = false, isHold = true)
    private val btnFlip = CircleBtn("flip", "FLIP", VK_BACK, isAccent = false, isHold = true)
    private val actionButtons = listOf(btnFire, btnWeapons, btnJump, btnFlip)

    // Top bar pills
    private val pillWorm = PillBtn("worm", "WORM")
    private val pillFuse = PillBtn("fuse", "FUSE 3s")
    private val pillCam = PillBtn("cam", "TAP")
    private val pillPause = PillBtn("pause", "MENU")
    private val pillSettings = PillBtn("settings", "SET")
    private val matchPills = listOf(pillWorm, pillFuse, pillCam, pillPause, pillSettings)

    // Paints
    private val fillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
    private val strokePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = dp(1.5f)
    }
    private val labelPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.WHITE
        textAlign = Paint.Align.CENTER
        typeface = Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD)
    }
    private val arrowPath = Path()

    private fun layoutControls(w: Int, h: Int) {
        if (w <= 0 || h <= 0) return
        val wf = w.toFloat()
        val hf = h.toFloat()
        val safeSide = dp(20f)
        val safeTop = dp(12f)
        val safeBottom = dp(18f)

        // Left D-pad
        dpadR = min(dp(80f), hf * 0.22f)
        dpadCx = safeSide + dpadR + dp(4f)
        dpadCy = hf - safeBottom - dpadR

        // Right cluster (ergonomic thumb arc)
        val fireR = min(dp(38f), hf * 0.105f)
        val secR = fireR * 0.78f
        val smallR = fireR * 0.70f

        btnFire.r = fireR
        btnFire.cx = wf - safeSide - fireR - dp(6f)
        btnFire.cy = hf - safeBottom - fireR - dp(6f)

        btnWeapons.r = secR
        btnWeapons.cx = btnFire.cx - fireR - secR - dp(12f)
        btnWeapons.cy = btnFire.cy + dp(6f)

        btnJump.r = secR
        btnJump.cx = btnFire.cx - dp(6f)
        btnJump.cy = btnFire.cy - fireR - secR - dp(14f)

        btnFlip.r = smallR
        btnFlip.cx = btnWeapons.cx - dp(4f)
        btnFlip.cy = btnJump.cy + dp(14f)

        // Top utility strip
        val pillH = dp(38f)
        val gap = dp(8f)
        val setW = dp(52f)
        pillSettings.rect.set(wf - safeSide - setW, safeTop, wf - safeSide, safeTop + pillH)

        val pW = dp(64f)
        val fW = dp(76f)
        val cW = dp(60f)
        val wW = dp(66f)
        val totalCenterW = wW + fW + cW + pW + gap * 3f
        var x = (wf - totalCenterW) * 0.5f
        if (x + totalCenterW > pillSettings.rect.left - dp(10f)) {
            x = pillSettings.rect.left - dp(10f) - totalCenterW
        }
        pillWorm.rect.set(x, safeTop, x + wW, safeTop + pillH); x += wW + gap
        pillFuse.rect.set(x, safeTop, x + fW, safeTop + pillH); x += fW + gap
        pillCam.rect.set(x, safeTop, x + cW, safeTop + pillH); x += cW + gap
        pillPause.rect.set(x, safeTop, x + pW, safeTop + pillH)
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        super.onSizeChanged(w, h, oldw, oldh)
        layoutControls(w, h)
    }

    private fun a(baseAlpha: Int): Int = (baseAlpha * hudAlpha).toInt().coerceIn(0, 255)

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        val showFull = inMatch && hudEnabled

        // Always draw compact top-right settings pill (subtle in menus)
        drawPill(canvas, pillSettings, active = false, menuMode = !showFull)

        if (!inMatch && onMainMenu) {
            drawMainMenuVersionCredit(canvas)
            if (!logoRect.isEmpty) {
                drawAndroidLogoStamp(canvas)
            }
        }

        if (!showFull) return

        pillCam.label = if (camPanMode) "PAN" else "TAP"
        pillFuse.label = "FUSE ${currentFuse}s"
        drawPill(canvas, pillWorm, active = false, menuMode = false)
        drawPill(canvas, pillFuse, active = false, menuMode = false)
        drawPill(canvas, pillCam, active = camPanMode, menuMode = false)
        drawPill(canvas, pillPause, active = false, menuMode = false)

        drawDpad(canvas)
        for (btn in actionButtons) drawCircleButton(canvas, btn)
    }

    private fun drawPill(canvas: Canvas, pill: PillBtn, active: Boolean, menuMode: Boolean) {
        val pressed = pill.pointerId != MotionEvent.INVALID_POINTER_ID
        val radius = dp(19f)
        val alphaMul = if (menuMode) 0.55f else 1.0f

        canvas.save()
        if (pressed) {
            canvas.scale(0.96f, 0.96f, pill.rect.centerX(), pill.rect.centerY())
        }
        fillPaint.color = when {
            pressed -> Color.argb((210 * hudAlpha * alphaMul).toInt(), 255, 196, 0)
            active -> Color.argb((190 * hudAlpha * alphaMul).toInt(), 46, 125, 50)
            else -> Color.argb((155 * hudAlpha * alphaMul).toInt(), 17, 21, 30)
        }
        canvas.drawRoundRect(pill.rect, radius, radius, fillPaint)

        strokePaint.color = when {
            active -> Color.argb((230 * hudAlpha * alphaMul).toInt(), 129, 199, 132)
            else -> Color.argb((160 * hudAlpha * alphaMul).toInt(), 255, 255, 255)
        }
        canvas.drawRoundRect(pill.rect, radius, radius, strokePaint)

        labelPaint.textSize = dp(11.5f)
        labelPaint.color = if (pressed) Color.BLACK else Color.argb((240 * alphaMul).toInt(), 255, 255, 255)
        val ty = pill.rect.centerY() - (labelPaint.descent() + labelPaint.ascent()) * 0.5f
        canvas.drawText(pill.label, pill.rect.centerX(), ty, labelPaint)
        canvas.restore()
    }

    private fun drawMainMenuVersionCredit(canvas: Canvas) {
        if (pillSettings.rect.isEmpty) return
        val verText = "v3.8.1"
        val dotText = " · "
        val authorText = "xnote12"

        labelPaint.textSize = dp(11.5f)
        labelPaint.fontFeatureSettings = "tnum"
        val verW = labelPaint.measureText(verText)
        val dotW = labelPaint.measureText(dotText)
        val authW = labelPaint.measureText(authorText)
        val padH = dp(12f)
        val totalW = verW + dotW + authW + padH * 2f
        val gap = dp(8f)

        creditRect.set(
            pillSettings.rect.left - gap - totalW,
            pillSettings.rect.top,
            pillSettings.rect.left - gap,
            pillSettings.rect.bottom
        )
        val radius = creditRect.height() * 0.5f

        fillPaint.color = Color.argb(145, 13, 17, 25)
        canvas.drawRoundRect(creditRect, radius, radius, fillPaint)
        strokePaint.strokeWidth = dp(1.1f)
        strokePaint.color = Color.argb(115, 255, 255, 255)
        canvas.drawRoundRect(creditRect, radius, radius, strokePaint)
        strokePaint.strokeWidth = dp(1.5f)

        val ty = creditRect.centerY() - (labelPaint.descent() + labelPaint.ascent()) * 0.5f
        var x = creditRect.left + padH
        labelPaint.textAlign = Paint.Align.LEFT

        labelPaint.color = Color.argb(235, 240, 244, 248)
        canvas.drawText(verText, x, ty, labelPaint)
        x += verW

        labelPaint.color = Color.argb(180, 61, 220, 132)
        canvas.drawText(dotText, x, ty, labelPaint)
        x += dotW

        labelPaint.color = Color.argb(225, 255, 235, 59)
        canvas.drawText(authorText, x, ty, labelPaint)

        labelPaint.textAlign = Paint.Align.CENTER
        labelPaint.fontFeatureSettings = null
    }

    private fun drawAndroidLogoStamp(canvas: Canvas) {
        val lh = logoRect.height().coerceAtLeast(dp(44f))
        val badgeH = (lh * 0.255f).coerceIn(dp(18f), dp(30f))
        val padX = badgeH * 0.36f
        val bugSize = badgeH * 0.58f
        val iconGap = badgeH * 0.22f

        labelPaint.textSize = badgeH * 0.56f
        labelPaint.letterSpacing = 0.08f
        val textW = labelPaint.measureText("ANDROID")
        val badgeW = padX + bugSize + iconGap + textW + padX

        // Tucked neatly into the open upper-right shoulder right beside the red WORMS bar
        // and directly above the right end of ARMAGEDDON, matching the -5 degree stencil tilt!
        val cx = logoRect.right - badgeW * 0.46f
        val cy = logoRect.top + lh * 0.29f

        canvas.save()
        canvas.rotate(-5.0f, cx, cy)

        stampRect.set(cx - badgeW * 0.5f, cy - badgeH * 0.5f, cx + badgeW * 0.5f, cy + badgeH * 0.5f)
        val r = badgeH * 0.20f

        // Crisp drop shadow
        fillPaint.color = Color.argb(185, 0, 0, 0)
        canvas.drawRoundRect(
            stampRect.left + dp(1.5f), stampRect.top + dp(2f),
            stampRect.right + dp(1.5f), stampRect.bottom + dp(2f),
            r, r, fillPaint
        )

        // Outer jet-black military stencil border + vibrant Android green plate
        fillPaint.color = Color.rgb(10, 14, 18)
        canvas.drawRoundRect(
            stampRect.left - dp(1.8f), stampRect.top - dp(1.8f),
            stampRect.right + dp(1.8f), stampRect.bottom + dp(1.8f),
            r + dp(1.2f), r + dp(1.2f), fillPaint
        )
        fillPaint.color = Color.rgb(61, 220, 132) // #3DDC84 Android green
        canvas.drawRoundRect(stampRect, r, r, fillPaint)

        // Subtle dark inner stencil frame
        val inset = dp(1.8f)
        strokePaint.strokeWidth = dp(1.0f)
        strokePaint.color = Color.argb(190, 10, 18, 14)
        canvas.drawRoundRect(
            stampRect.left + inset, stampRect.top + inset,
            stampRect.right - inset, stampRect.bottom - inset,
            (r - inset * 0.5f).coerceAtLeast(dp(1f)),
            (r - inset * 0.5f).coerceAtLeast(dp(1f)),
            strokePaint
        )
        strokePaint.strokeWidth = dp(1.5f)

        // Custom vector Android Bugdroid head (crisp at any DPI)
        val bx = stampRect.left + padX + bugSize * 0.5f
        val by = stampRect.centerY() + bugSize * 0.24f
        val br = bugSize * 0.44f

        // Antennae
        strokePaint.color = Color.rgb(11, 16, 14)
        strokePaint.strokeWidth = (bugSize * 0.11f).coerceAtLeast(dp(1.0f))
        strokePaint.strokeCap = Paint.Cap.ROUND
        canvas.drawLine(bx - br * 0.46f, by - br * 0.78f, bx - br * 0.78f, by - br * 1.26f, strokePaint)
        canvas.drawLine(bx + br * 0.46f, by - br * 0.78f, bx + br * 0.78f, by - br * 1.26f, strokePaint)
        strokePaint.strokeCap = Paint.Cap.BUTT
        strokePaint.strokeWidth = dp(1.5f)

        // Dome
        fillPaint.color = Color.rgb(11, 16, 14)
        canvas.drawArc(bx - br, by - br, bx + br, by + br, 180f, 180f, true, fillPaint)

        // Eyes (cut out in Android green)
        fillPaint.color = Color.rgb(61, 220, 132)
        val eyeR = (br * 0.16f).coerceAtLeast(dp(0.9f))
        canvas.drawCircle(bx - br * 0.40f, by - br * 0.36f, eyeR, fillPaint)
        canvas.drawCircle(bx + br * 0.40f, by - br * 0.36f, eyeR, fillPaint)

        // Bold stencil "ANDROID" lettering
        labelPaint.color = Color.rgb(11, 16, 14)
        labelPaint.textAlign = Paint.Align.LEFT
        val tx = stampRect.left + padX + bugSize + iconGap
        val ty = stampRect.centerY() - (labelPaint.descent() + labelPaint.ascent()) * 0.5f
        canvas.drawText("ANDROID", tx, ty, labelPaint)

        labelPaint.textAlign = Paint.Align.CENTER
        labelPaint.letterSpacing = 0f
        canvas.restore()
    }

    private fun drawDpad(canvas: Canvas) {
        fillPaint.color = Color.argb(a(125), 14, 18, 26)
        canvas.drawCircle(dpadCx, dpadCy, dpadR, fillPaint)
        strokePaint.color = Color.argb(a(150), 255, 255, 255)
        canvas.drawCircle(dpadCx, dpadCy, dpadR, strokePaint)

        strokePaint.color = Color.argb(a(70), 255, 255, 255)
        canvas.drawCircle(dpadCx, dpadCy, dpadR * 0.28f, strokePaint)

        val off = dpadR * 0.62f
        val tri = dpadR * 0.22f
        drawDirArrow(canvas, dpadCx - off, dpadCy, -1f, 0f, tri, activeDpadVk == VK_LEFT)
        drawDirArrow(canvas, dpadCx + off, dpadCy, 1f, 0f, tri, activeDpadVk == VK_RIGHT)
        drawDirArrow(canvas, dpadCx, dpadCy - off, 0f, -1f, tri, activeDpadVk == VK_UP)
        drawDirArrow(canvas, dpadCx, dpadCy + off, 0f, 1f, tri, activeDpadVk == VK_DOWN)

        labelPaint.textSize = dp(8.5f)
        labelPaint.color = Color.argb(a(180), 220, 226, 236)
        canvas.drawText("AIM", dpadCx, dpadCy - dpadR * 0.30f, labelPaint)
    }

    private fun drawDirArrow(canvas: Canvas, cx: Float, cy: Float, dx: Float, dy: Float, sz: Float, active: Boolean) {
        if (active) {
            fillPaint.color = Color.argb(a(225), 255, 214, 0)
            canvas.drawCircle(cx, cy, sz * 1.45f, fillPaint)
        }
        arrowPath.reset()
        val px = -dy
        val py = dx
        arrowPath.moveTo(cx + dx * sz, cy + dy * sz)
        arrowPath.lineTo(cx - dx * sz * 0.7f + px * sz * 0.85f, cy - dy * sz * 0.7f + py * sz * 0.85f)
        arrowPath.lineTo(cx - dx * sz * 0.7f - px * sz * 0.85f, cy - dy * sz * 0.7f - py * sz * 0.85f)
        arrowPath.close()
        fillPaint.color = if (active) Color.argb(245, 16, 18, 22) else Color.argb(a(230), 255, 255, 255)
        canvas.drawPath(arrowPath, fillPaint)
    }

    private fun drawCircleButton(canvas: Canvas, btn: CircleBtn) {
        val pressed = btn.pointerId != MotionEvent.INVALID_POINTER_ID
        canvas.save()
        if (pressed) {
            canvas.scale(0.96f, 0.96f, btn.cx, btn.cy)
        }
        fillPaint.color = when {
            btn.isAccent && pressed -> Color.argb(a(245), 255, 112, 67)
            btn.isAccent -> Color.argb(a(195), 216, 67, 21)
            pressed -> Color.argb(a(220), 255, 214, 0)
            else -> Color.argb(a(145), 17, 21, 30)
        }
        canvas.drawCircle(btn.cx, btn.cy, btn.r, fillPaint)

        strokePaint.color = when {
            btn.isAccent -> Color.argb(a(235), 255, 204, 188)
            pressed -> Color.argb(245, 255, 241, 118)
            else -> Color.argb(a(175), 255, 255, 255)
        }
        canvas.drawCircle(btn.cx, btn.cy, btn.r, strokePaint)

        labelPaint.textSize = if (btn.isAccent) dp(14f) else dp(11.5f)
        labelPaint.color = if (!btn.isAccent && pressed) Color.BLACK else Color.WHITE
        val ty = btn.cy - (labelPaint.descent() + labelPaint.ascent()) * 0.5f
        canvas.drawText(btn.label, btn.cx, ty, labelPaint)
        canvas.restore()
    }

    private fun resolveDpadKey(x: Float, y: Float): Int {
        val dx = x - dpadCx
        val dy = y - dpadCy
        val dist = hypot(dx, dy)
        if (dist < dpadR * 0.18f) return 0
        return if (abs(dx) > abs(dy)) {
            if (dx < 0f) VK_LEFT else VK_RIGHT
        } else {
            if (dy < 0f) VK_UP else VK_DOWN
        }
    }

    private fun setDpadKey(newVk: Int) {
        if (activeDpadVk == newVk) return
        if (activeDpadVk != 0) cb.onKeyState(activeDpadVk, false)
        activeDpadVk = newVk
        if (activeDpadVk != 0) cb.onKeyState(activeDpadVk, true)
    }

    fun releaseAllHeldKeys() {
        setDpadKey(0)
        dpadPointerId = MotionEvent.INVALID_POINTER_ID
        for (btn in actionButtons) {
            if (btn.pointerId != MotionEvent.INVALID_POINTER_ID) {
                if (btn.isHold && btn.vk != 0) cb.onKeyState(btn.vk, false)
                btn.pointerId = MotionEvent.INVALID_POINTER_ID
            }
        }
        for (p in matchPills) p.pointerId = MotionEvent.INVALID_POINTER_ID
    }

    private fun hitPill(pill: PillBtn, x: Float, y: Float): Boolean {
        val pad = dp(6f)
        return x >= pill.rect.left - pad && x <= pill.rect.right + pad &&
            y >= pill.rect.top - pad && y <= pill.rect.bottom + pad
    }

    override fun onTouchEvent(event: MotionEvent): Boolean {
        val showFull = inMatch && hudEnabled
        val action = event.actionMasked
        val idx = event.actionIndex
        val pid = event.getPointerId(idx)
        val x = event.getX(idx)
        val y = event.getY(idx)

        when (action) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                if (hitPill(pillSettings, x, y)) {
                    pillSettings.pointerId = pid
                    performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
                    invalidate()
                    return true
                }
                if (!showFull) return false

                for (pill in matchPills) {
                    if (pill !== pillSettings && hitPill(pill, x, y)) {
                        pill.pointerId = pid
                        performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
                        invalidate()
                        return true
                    }
                }

                for (btn in actionButtons) {
                    if (hypot(x - btn.cx, y - btn.cy) <= btn.r * 1.18f) {
                        btn.pointerId = pid
                        performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
                        if (btn.isHold && btn.vk != 0) {
                            cb.onKeyState(btn.vk, true)
                        }
                        invalidate()
                        return true
                    }
                }

                if (dpadPointerId == MotionEvent.INVALID_POINTER_ID &&
                    hypot(x - dpadCx, y - dpadCy) <= dpadR * 1.18f
                ) {
                    dpadPointerId = pid
                    setDpadKey(resolveDpadKey(x, y))
                    performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
                    invalidate()
                    return true
                }
                return false
            }

            MotionEvent.ACTION_MOVE -> {
                var handled = false
                if (dpadPointerId != MotionEvent.INVALID_POINTER_ID) {
                    val pIdx = event.findPointerIndex(dpadPointerId)
                    if (pIdx >= 0) {
                        val nk = resolveDpadKey(event.getX(pIdx), event.getY(pIdx))
                        if (nk != activeDpadVk) {
                            setDpadKey(nk)
                            invalidate()
                        }
                        handled = true
                    }
                }
                if (actionButtons.any { it.pointerId != MotionEvent.INVALID_POINTER_ID } ||
                    matchPills.any { it.pointerId != MotionEvent.INVALID_POINTER_ID }
                ) {
                    handled = true
                }
                return handled
            }

            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP, MotionEvent.ACTION_CANCEL -> {
                var handled = false
                if (action == MotionEvent.ACTION_CANCEL) {
                    releaseAllHeldKeys()
                    invalidate()
                    return true
                }
                if (pid == dpadPointerId) {
                    dpadPointerId = MotionEvent.INVALID_POINTER_ID
                    setDpadKey(0)
                    handled = true
                }
                for (btn in actionButtons) {
                    if (btn.pointerId == pid) {
                        btn.pointerId = MotionEvent.INVALID_POINTER_ID
                        if (btn.isHold && btn.vk != 0) {
                            cb.onKeyState(btn.vk, false)
                        } else if (btn.id == "wpn") {
                            cb.onToggleWeaponPanel()
                        }
                        handled = true
                    }
                }
                for (pill in matchPills) {
                    if (pill.pointerId == pid) {
                        pill.pointerId = MotionEvent.INVALID_POINTER_ID
                        if (hitPill(pill, x, y)) {
                            when (pill.id) {
                                "settings" -> cb.onOpenSettings()
                                "worm" -> cb.onTapKey(VK_TAB)
                                "fuse" -> {
                                    currentFuse = if (currentFuse >= 5) 1 else currentFuse + 1
                                    cb.onTapKey('0'.code + currentFuse)
                                }
                                "cam" -> {
                                    camPanMode = !camPanMode
                                    cb.onToggleCamMode(camPanMode)
                                }
                                "pause" -> cb.onTapKey(VK_ESCAPE)
                            }
                        }
                        handled = true
                    }
                }
                if (handled) invalidate()
                return handled
            }
        }
        return false
    }
}
