package com.wormsarmageddon.recomp

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RadialGradient
import android.graphics.RectF
import android.graphics.Shader
import android.graphics.Typeface
import android.os.SystemClock
import android.view.HapticFeedbackConstants
import android.view.MotionEvent
import android.view.View
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.min

/**
 * Clean, modern Worms Armageddon HUD & Main Menu branding overlay:
 * - Main Menu ONLY:
 *     1) Borderless drop-shadowed "v3.8.1 · xnote12" embedded directly inside the top-right
 *        corner of the actual 640x480 Main Menu viewport (matching Diner Dash 1 recomp).
 *     2) Tilted -5 deg #3DDC84 military stencil ANDROID badge + Bugdroid head beside the logo.
 * - Live Match ONLY (when hudEnabled == true):
 *     4 sleek translucent icon-first gunmetal orbs in the bottom-right ergonomic thumb arc:
 *       - FIRE (crosshair + live sweeping yellow-to-orange charge ring while held!)
 *       - WEAPONS (military weapon crate icon -> right-click weapon panel)
 *       - JUMP (upward jump arc icon -> Enter)
 *       - BACKFLIP (curved loop icon -> Backspace)
 *     ZERO boxy top HUD pills; left-hand movement uses RadialGamePad; settings live in the
 *     auto-fading right-edge WaQuickMenuOverlay drawer.
 * - Passes through all untouched screen areas directly to the game surface.
 */
class TouchHudView(
    context: Context,
    private val cb: Callbacks
) : View(context) {

    interface Callbacks {
        fun onKeyState(vk: Int, down: Boolean)
        fun onToggleWeaponPanel()
        fun onCloseWeaponPanel()
    }

    companion object {
        const val VK_BACK = 0x08
        const val VK_TAB = 0x09
        const val VK_RETURN = 0x0D
        const val VK_ESCAPE = 0x1B
        const val VK_SPACE = 0x20
        const val VK_HOME = 0x24
        const val VK_LEFT = 0x25
        const val VK_UP = 0x26
        const val VK_RIGHT = 0x27
        const val VK_DOWN = 0x28

        private const val CHARGE_FULL_MS = 1600f
    }

    var inMatch: Boolean = false
        set(value) {
            if (field != value) {
                field = value
                if (!value) {
                    weaponPanelOpen = false
                    releaseAllHeldKeys()
                }
                invalidate()
            }
        }

    var weaponPanelOpen: Boolean = false
        set(value) {
            if (field != value) {
                field = value
                if (value) releaseAllHeldKeys()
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

    var hudEnabled: Boolean = true
        set(value) {
            if (field != value) {
                field = value
                if (!value) releaseAllHeldKeys()
                invalidate()
            }
        }

    private val logoRect = RectF()
    private val vpRect = RectF()
    private val joyRect = RectF()
    private val stampRect = RectF()
    private val arcRect = RectF()

    fun updateJoystickRect(left: Float, top: Float, right: Float, bottom: Float) {
        if (abs(joyRect.left - left) > 0.5f || abs(joyRect.top - top) > 0.5f ||
            abs(joyRect.right - right) > 0.5f || abs(joyRect.bottom - bottom) > 0.5f
        ) {
            joyRect.set(left, top, right, bottom)
            invalidate()
        }
    }

    fun updateLogoRect(left: Float, top: Float, right: Float, bottom: Float) {
        if (abs(logoRect.left - left) > 0.5f || abs(logoRect.top - top) > 0.5f ||
            abs(logoRect.right - right) > 0.5f || abs(logoRect.bottom - bottom) > 0.5f
        ) {
            logoRect.set(left, top, right, bottom)
            invalidate()
        }
    }

    fun updateViewportRect(left: Float, top: Float, right: Float, bottom: Float) {
        if (abs(vpRect.left - left) > 0.5f || abs(vpRect.top - top) > 0.5f ||
            abs(vpRect.right - right) > 0.5f || abs(vpRect.bottom - bottom) > 0.5f
        ) {
            vpRect.set(left, top, right, bottom)
            invalidate()
        }
    }

    private val density = resources.displayMetrics.density
    private fun dp(v: Float): Float = v * density

    private enum class OrbKind { FIRE, WEAPONS, JUMP, BACKFLIP }

    private data class ActionOrb(
        val kind: OrbKind,
        val vk: Int,
        val isHold: Boolean,
        var cx: Float = 0f,
        var cy: Float = 0f,
        var r: Float = 0f,
        var pointerId: Int = MotionEvent.INVALID_POINTER_ID,
        var pressStartMs: Long = 0L
    )

    private val btnFire = ActionOrb(OrbKind.FIRE, VK_SPACE, isHold = true)
    private val btnWeapons = ActionOrb(OrbKind.WEAPONS, 0, isHold = false)
    private val btnJump = ActionOrb(OrbKind.JUMP, VK_RETURN, isHold = true)
    private val btnFlip = ActionOrb(OrbKind.BACKFLIP, VK_BACK, isHold = true)
    private val orbs = listOf(btnFire, btnWeapons, btnJump, btnFlip)

    // Compact close button shown ONLY when weaponPanelOpen == true (outside bottom-right weapon grid!)
    private var closeWeaponCx = 0f
    private var closeWeaponCy = 0f
    private var closeWeaponR = 0f
    private var closeWeaponPointerId = MotionEvent.INVALID_POINTER_ID

    private val fillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
    private val strokePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeCap = Paint.Cap.ROUND
        strokeJoin = Paint.Join.ROUND
    }
    private val iconPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeCap = Paint.Cap.ROUND
        strokeJoin = Paint.Join.ROUND
    }
    private val textPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        typeface = Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD)
    }
    private val iconPath = Path()

    private fun layoutControls(w: Int, h: Int) {
        if (w <= 0 || h <= 0) return
        val wf = w.toFloat()
        val hf = h.toFloat()
        val safeRight = dp(26f)
        val safeBottom = dp(20f)

        val fireR = min(dp(38f), hf * 0.105f)
        val secR = fireR * 0.78f
        val smallR = fireR * 0.70f

        btnFire.r = fireR
        btnFire.cx = wf - safeRight - fireR
        btnFire.cy = hf - safeBottom - fireR

        btnWeapons.r = secR
        btnWeapons.cx = btnFire.cx - fireR - secR - dp(12f)
        btnWeapons.cy = btnFire.cy + dp(6f)

        btnJump.r = secR
        btnJump.cx = btnFire.cx - dp(6f)
        btnJump.cy = btnFire.cy - fireR - secR - dp(14f)

        btnFlip.r = smallR
        btnFlip.cx = btnWeapons.cx - dp(2f)
        btnFlip.cy = btnJump.cy + dp(14f)

        closeWeaponR = dp(24f)
        closeWeaponCx = wf - dp(38f)
        closeWeaponCy = dp(38f)
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        super.onSizeChanged(w, h, oldw, oldh)
        layoutControls(w, h)
    }

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)

        if (!inMatch && onMainMenu) {
            drawEmbeddedMainMenuCredit(canvas)
            if (!logoRect.isEmpty) {
                drawAndroidLogoStamp(canvas)
            }
        }

        if (!inMatch || !hudEnabled) return

        // Crisp metallic bezel + Aim/Walk compass pips framing the bottom-left RadialGamePad
        if (!joyRect.isEmpty) {
            drawJoystickBezel(canvas)
        }

        // While the bottom-right weapon panel is open, auto-hide ALL 4 right orbs so every weapon
        // slot is 100% unobstructed, and show one clean close orb at the top-right corner!
        if (weaponPanelOpen) {
            drawCloseWeaponOrb(canvas)
            return
        }

        var animateFireCharge = false
        for (orb in orbs) {
            drawOrb(canvas, orb)
            if (orb.kind == OrbKind.FIRE && orb.pointerId != MotionEvent.INVALID_POINTER_ID) {
                animateFireCharge = true
            }
        }
        if (animateFireCharge) {
            postInvalidateOnAnimation()
        }
    }

    private fun drawJoystickBezel(canvas: Canvas) {
        val cx = joyRect.centerX()
        val cy = joyRect.centerY()
        val r = min(joyRect.width(), joyRect.height()) * 0.44f

        // Subtle outer gunmetal ring for crisp daytime/dark-map separation
        fillPaint.shader = null
        fillPaint.color = Color.argb(62, 12, 18, 26)
        canvas.drawCircle(cx, cy, r + dp(4f), fillPaint)

        strokePaint.strokeWidth = dp(1.5f)
        strokePaint.color = Color.argb(145, 210, 224, 245)
        canvas.drawCircle(cx, cy, r + dp(3f), strokePaint)

        // Compass pips: yellow ▲ ▼ (Aim crosshair) and pale-blue ◀ ▶ (Walk)
        val pipR = r + dp(10.5f)
        val pipSz = dp(3.8f)

        // Up / Down Aim pips (Worms radiation yellow)
        fillPaint.color = Color.argb(215, 255, 214, 0)
        iconPath.reset()
        iconPath.moveTo(cx, cy - pipR - pipSz)
        iconPath.lineTo(cx - pipSz, cy - pipR + pipSz * 0.6f)
        iconPath.lineTo(cx + pipSz, cy - pipR + pipSz * 0.6f)
        iconPath.close()
        canvas.drawPath(iconPath, fillPaint)

        iconPath.reset()
        iconPath.moveTo(cx, cy + pipR + pipSz)
        iconPath.lineTo(cx - pipSz, cy + pipR - pipSz * 0.6f)
        iconPath.lineTo(cx + pipSz, cy + pipR - pipSz * 0.6f)
        iconPath.close()
        canvas.drawPath(iconPath, fillPaint)

        // Left / Right Walk pips (crisp ice-white)
        fillPaint.color = Color.argb(185, 226, 236, 248)
        iconPath.reset()
        iconPath.moveTo(cx - pipR - pipSz, cy)
        iconPath.lineTo(cx - pipR + pipSz * 0.6f, cy - pipSz)
        iconPath.lineTo(cx - pipR + pipSz * 0.6f, cy + pipSz)
        iconPath.close()
        canvas.drawPath(iconPath, fillPaint)

        iconPath.reset()
        iconPath.moveTo(cx + pipR + pipSz, cy)
        iconPath.lineTo(cx + pipR - pipSz * 0.6f, cy - pipSz)
        iconPath.lineTo(cx + pipR - pipSz * 0.6f, cy + pipSz)
        iconPath.close()
        canvas.drawPath(iconPath, fillPaint)
    }

    private fun drawCloseWeaponOrb(canvas: Canvas) {
        val pressed = closeWeaponPointerId != MotionEvent.INVALID_POINTER_ID
        canvas.save()
        if (pressed) canvas.scale(0.94f, 0.94f, closeWeaponCx, closeWeaponCy)

        fillPaint.shader = null
        fillPaint.color = Color.argb(120, 0, 0, 0)
        canvas.drawCircle(closeWeaponCx, closeWeaponCy + dp(2f), closeWeaponR, fillPaint)

        fillPaint.color = if (pressed) Color.argb(235, 255, 214, 0) else Color.argb(215, 26, 33, 44)
        canvas.drawCircle(closeWeaponCx, closeWeaponCy, closeWeaponR, fillPaint)

        strokePaint.strokeWidth = dp(1.6f)
        strokePaint.color = if (pressed) Color.rgb(255, 245, 160) else Color.argb(210, 255, 214, 0)
        canvas.drawCircle(closeWeaponCx, closeWeaponCy, closeWeaponR - dp(0.8f), strokePaint)

        iconPaint.color = if (pressed) Color.rgb(17, 21, 26) else Color.argb(245, 248, 250, 252)
        iconPaint.strokeWidth = dp(2.2f)
        val arm = closeWeaponR * 0.34f
        canvas.drawLine(closeWeaponCx - arm, closeWeaponCy - arm, closeWeaponCx + arm, closeWeaponCy + arm, iconPaint)
        canvas.drawLine(closeWeaponCx + arm, closeWeaponCy - arm, closeWeaponCx - arm, closeWeaponCy + arm, iconPaint)

        canvas.restore()
    }

    /**
     * Borderless, crisp drop-shadowed "v3.8.1 · xnote12" embedded directly inside the top-right
     * corner of the actual 640x480 Main Menu game screen viewport (matching Diner Dash 1 recomp).
     */
    private fun drawEmbeddedMainMenuCredit(canvas: Canvas) {
        val rightEdge = if (!vpRect.isEmpty) vpRect.right else width.toFloat()
        val topEdge = if (!vpRect.isEmpty) vpRect.top else 0f
        if (rightEdge <= 0f) return

        val verText = "v3.8.1"
        val dotText = " · "
        val authorText = "xnote12"

        textPaint.textSize = dp(12f)
        textPaint.letterSpacing = 0.02f
        textPaint.fontFeatureSettings = "tnum"
        textPaint.textAlign = Paint.Align.LEFT

        val verW = textPaint.measureText(verText)
        val dotW = textPaint.measureText(dotText)
        val authW = textPaint.measureText(authorText)
        val totalW = verW + dotW + authW

        val x0 = rightEdge - dp(12f) - totalW
        val baseline = topEdge + dp(10f) - textPaint.ascent()

        // Crisp 1dp drop shadow for effortless legibility over the Worms menu backdrop
        val shDx = dp(1.2f)
        val shDy = dp(1.4f)
        textPaint.color = Color.argb(215, 0, 0, 0)
        canvas.drawText(verText + dotText + authorText, x0 + shDx, baseline + shDy, textPaint)

        var x = x0
        textPaint.color = Color.argb(242, 240, 244, 248)
        canvas.drawText(verText, x, baseline, textPaint)
        x += verW

        textPaint.color = Color.argb(235, 61, 220, 132) // #3DDC84 Android green dot
        canvas.drawText(dotText, x, baseline, textPaint)
        x += dotW

        textPaint.color = Color.argb(242, 255, 214, 0) // #FFD600 Worms radiation yellow
        canvas.drawText(authorText, x, baseline, textPaint)

        textPaint.letterSpacing = 0f
        textPaint.fontFeatureSettings = null
    }

    /**
     * Tilted -5 degree military stencil ANDROID badge + vector Bugdroid head on the Main Menu logo.
     * Nudged slightly right so it cleanly clears the "S" in WORMS.
     */
    private fun drawAndroidLogoStamp(canvas: Canvas) {
        val lh = logoRect.height().coerceAtLeast(dp(44f))
        val badgeH = (lh * 0.25f).coerceIn(dp(18f), dp(29f))
        val padX = badgeH * 0.34f
        val bugSize = badgeH * 0.56f
        val iconGap = badgeH * 0.20f

        textPaint.textSize = badgeH * 0.54f
        textPaint.letterSpacing = 0.08f
        textPaint.textAlign = Paint.Align.LEFT
        val textW = textPaint.measureText("ANDROID")
        val badgeW = padX + bugSize + iconGap + textW + padX

        // Nudged cleanly right past the red WORMS bar so it never clips the "S"
        var cx = logoRect.right - badgeW * 0.14f
        val maxRight = (if (!vpRect.isEmpty) vpRect.right else width.toFloat()) - dp(8f)
        if (cx + badgeW * 0.5f > maxRight) {
            cx = maxRight - badgeW * 0.5f
        }
        val cy = logoRect.top + lh * 0.27f

        canvas.save()
        canvas.rotate(-5.0f, cx, cy)

        stampRect.set(cx - badgeW * 0.5f, cy - badgeH * 0.5f, cx + badgeW * 0.5f, cy + badgeH * 0.5f)
        val r = badgeH * 0.20f

        // Drop shadow
        fillPaint.shader = null
        fillPaint.color = Color.argb(185, 0, 0, 0)
        canvas.drawRoundRect(
            stampRect.left + dp(1.5f), stampRect.top + dp(2f),
            stampRect.right + dp(1.5f), stampRect.bottom + dp(2f),
            r, r, fillPaint
        )

        // Outer jet-black stencil outline + #3DDC84 Android green plate
        fillPaint.color = Color.rgb(10, 14, 18)
        canvas.drawRoundRect(
            stampRect.left - dp(1.8f), stampRect.top - dp(1.8f),
            stampRect.right + dp(1.8f), stampRect.bottom + dp(1.8f),
            r + dp(1.2f), r + dp(1.2f), fillPaint
        )
        fillPaint.color = Color.rgb(61, 220, 132)
        canvas.drawRoundRect(stampRect, r, r, fillPaint)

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

        // Vector Android Bugdroid head
        val bx = stampRect.left + padX + bugSize * 0.5f
        val by = stampRect.centerY() + bugSize * 0.24f
        val br = bugSize * 0.44f

        strokePaint.color = Color.rgb(11, 16, 14)
        strokePaint.strokeWidth = (bugSize * 0.11f).coerceAtLeast(dp(1.0f))
        canvas.drawLine(bx - br * 0.46f, by - br * 0.78f, bx - br * 0.78f, by - br * 1.26f, strokePaint)
        canvas.drawLine(bx + br * 0.46f, by - br * 0.78f, bx + br * 0.78f, by - br * 1.26f, strokePaint)

        fillPaint.color = Color.rgb(11, 16, 14)
        canvas.drawArc(bx - br, by - br, bx + br, by + br, 180f, 180f, true, fillPaint)

        fillPaint.color = Color.rgb(61, 220, 132)
        val eyeR = (br * 0.14f).coerceAtLeast(dp(0.9f))
        canvas.drawCircle(bx - br * 0.38f, by - br * 0.34f, eyeR, fillPaint)
        canvas.drawCircle(bx + br * 0.38f, by - br * 0.34f, eyeR, fillPaint)

        textPaint.color = Color.rgb(11, 16, 14)
        val tx = stampRect.left + padX + bugSize + iconGap
        val ty = stampRect.centerY() - (textPaint.descent() + textPaint.ascent()) * 0.5f
        canvas.drawText("ANDROID", tx, ty, textPaint)

        textPaint.letterSpacing = 0f
        canvas.restore()
    }

    private fun drawOrb(canvas: Canvas, orb: ActionOrb) {
        val pressed = orb.pointerId != MotionEvent.INVALID_POINTER_ID
        val isFire = orb.kind == OrbKind.FIRE

        canvas.save()
        if (pressed) {
            canvas.scale(0.94f, 0.94f, orb.cx, orb.cy)
        }

        // Soft drop shadow
        fillPaint.shader = null
        fillPaint.color = Color.argb(120, 0, 0, 0)
        canvas.drawCircle(orb.cx, orb.cy + dp(2.5f), orb.r, fillPaint)

        // Tactile radial gunmetal-to-accent surface
        val innerColor = when {
            isFire && pressed -> Color.argb(235, 255, 132, 0)
            isFire -> Color.argb(205, 198, 42, 32)
            pressed -> Color.argb(225, 255, 214, 0)
            else -> Color.argb(190, 34, 42, 54)
        }
        val outerColor = when {
            isFire && pressed -> Color.argb(235, 215, 38, 22)
            isFire -> Color.argb(195, 112, 20, 18)
            pressed -> Color.argb(215, 210, 152, 0)
            else -> Color.argb(175, 17, 22, 30)
        }
        fillPaint.shader = RadialGradient(
            orb.cx - orb.r * 0.25f, orb.cy - orb.r * 0.3f, orb.r * 1.25f,
            innerColor, outerColor, Shader.TileMode.CLAMP
        )
        canvas.drawCircle(orb.cx, orb.cy, orb.r, fillPaint)
        fillPaint.shader = null

        // Outer metallic rim
        strokePaint.strokeWidth = dp(if (isFire) 2.0f else 1.5f)
        strokePaint.color = when {
            pressed -> Color.argb(245, 255, 238, 128)
            isFire -> Color.argb(220, 255, 170, 90)
            else -> Color.argb(150, 230, 240, 255)
        }
        canvas.drawCircle(orb.cx, orb.cy, orb.r - dp(0.75f), strokePaint)

        // Live radial power charge ring around FIRE while charging a shot!
        if (isFire && pressed) {
            val elapsed = (SystemClock.uptimeMillis() - orb.pressStartMs).coerceAtLeast(0L)
            val frac = (elapsed / CHARGE_FULL_MS).coerceIn(0.05f, 1.0f)
            val ringR = orb.r + dp(3.5f)
            arcRect.set(orb.cx - ringR, orb.cy - ringR, orb.cx + ringR, orb.cy + ringR)
            strokePaint.strokeWidth = dp(3.5f)
            strokePaint.color = Color.argb(245, 255, (235 - 145 * frac).toInt().coerceIn(60, 235), 24)
            canvas.drawArc(arcRect, -90f, 360f * frac, false, strokePaint)
        }

        // Crisp vector icon inside each orb
        val fg = if (pressed && !isFire) Color.rgb(17, 21, 26) else Color.argb(245, 248, 250, 252)
        iconPaint.color = fg
        iconPaint.strokeWidth = dp(2.1f)

        when (orb.kind) {
            OrbKind.FIRE -> drawFireIcon(canvas, orb.cx, orb.cy, orb.r * 0.44f, fg)
            OrbKind.WEAPONS -> drawWeaponsCrateIcon(canvas, orb.cx, orb.cy, orb.r * 0.44f, fg, pressed)
            OrbKind.JUMP -> drawJumpIcon(canvas, orb.cx, orb.cy, orb.r * 0.44f)
            OrbKind.BACKFLIP -> drawBackflipIcon(canvas, orb.cx, orb.cy, orb.r * 0.44f)
        }

        canvas.restore()
    }

    private fun drawFireIcon(canvas: Canvas, cx: Float, cy: Float, s: Float, fg: Int) {
        // Unmistakable Bazooka Rocket / Blast icon + crisp "FIRE" label (never confused with Aim!)
        val ry = cy - s * 0.28f
        canvas.save()
        canvas.rotate(-35f, cx, ry)

        // Rocket fuselage
        iconPath.reset()
        iconPath.moveTo(cx + s * 0.72f, ry)
        iconPath.quadTo(cx + s * 0.25f, ry - s * 0.34f, cx - s * 0.36f, ry - s * 0.26f)
        iconPath.lineTo(cx - s * 0.36f, ry + s * 0.26f)
        iconPath.quadTo(cx + s * 0.25f, ry + s * 0.34f, cx + s * 0.72f, ry)
        iconPath.close()
        fillPaint.shader = null
        fillPaint.color = fg
        canvas.drawPath(iconPath, fillPaint)

        // Tail fins
        iconPath.reset()
        iconPath.moveTo(cx - s * 0.20f, ry - s * 0.24f)
        iconPath.lineTo(cx - s * 0.52f, ry - s * 0.46f)
        iconPath.lineTo(cx - s * 0.42f, ry - s * 0.14f)
        iconPath.close()
        canvas.drawPath(iconPath, fillPaint)

        iconPath.reset()
        iconPath.moveTo(cx - s * 0.20f, ry + s * 0.24f)
        iconPath.lineTo(cx - s * 0.52f, ry + s * 0.46f)
        iconPath.lineTo(cx - s * 0.42f, ry + s * 0.14f)
        iconPath.close()
        canvas.drawPath(iconPath, fillPaint)

        // Yellow-orange thrust flame
        fillPaint.color = Color.rgb(255, 224, 64)
        iconPath.reset()
        iconPath.moveTo(cx - s * 0.40f, ry - s * 0.16f)
        iconPath.lineTo(cx - s * 0.78f, ry)
        iconPath.lineTo(cx - s * 0.40f, ry + s * 0.16f)
        iconPath.close()
        canvas.drawPath(iconPath, fillPaint)
        canvas.restore()

        // Crisp "FIRE" micro-label below rocket
        textPaint.textSize = (s * 0.56f).coerceIn(dp(8.5f), dp(11.5f))
        textPaint.letterSpacing = 0.08f
        textPaint.textAlign = Paint.Align.CENTER
        textPaint.color = Color.argb(245, 255, 244, 210)
        canvas.drawText("FIRE", cx, cy + s * 0.88f, textPaint)
        textPaint.letterSpacing = 0f
        textPaint.textAlign = Paint.Align.LEFT
    }

    private fun drawWeaponsCrateIcon(canvas: Canvas, cx: Float, cy: Float, s: Float, fg: Int, pressed: Boolean) {
        // Stylized military ammo/weapon crate with diagonal cross-brace
        val half = s * 0.78f
        arcRect.set(cx - half, cy - half, cx + half, cy + half)
        canvas.drawRoundRect(arcRect, dp(3f), dp(3f), iconPaint)
        iconPaint.strokeWidth = dp(1.7f)
        canvas.drawLine(cx - half, cy - half * 0.32f, cx + half, cy - half * 0.32f, iconPaint)
        canvas.drawLine(cx - half * 0.45f, cy + half * 0.52f, cx + half * 0.45f, cy - half * 0.08f, iconPaint)
        fillPaint.color = if (pressed) Color.rgb(17, 21, 26) else Color.rgb(255, 214, 0)
        canvas.drawCircle(cx, cy - half * 0.66f, dp(1.8f), fillPaint)
    }

    private fun drawJumpIcon(canvas: Canvas, cx: Float, cy: Float, s: Float) {
        // Forward-upward jump arc + crisp arrowhead
        iconPath.reset()
        iconPath.moveTo(cx - s * 0.68f, cy + s * 0.52f)
        iconPath.quadTo(cx - s * 0.15f, cy - s * 0.78f, cx + s * 0.56f, cy - s * 0.25f)
        canvas.drawPath(iconPath, iconPaint)

        // Arrowhead at top-right of arc
        iconPath.reset()
        iconPath.moveTo(cx + s * 0.14f, cy - s * 0.52f)
        iconPath.lineTo(cx + s * 0.62f, cy - s * 0.22f)
        iconPath.lineTo(cx + s * 0.24f, cy + s * 0.14f)
        canvas.drawPath(iconPath, iconPaint)
    }

    private fun drawBackflipIcon(canvas: Canvas, cx: Float, cy: Float, s: Float) {
        // Curved counter-clockwise backflip loop + arrowhead
        arcRect.set(cx - s * 0.64f, cy - s * 0.62f, cx + s * 0.64f, cy + s * 0.66f)
        canvas.drawArc(arcRect, -20f, -250f, false, iconPaint)

        val ax = cx - s * 0.62f
        val ay = cy - s * 0.06f
        iconPath.reset()
        iconPath.moveTo(ax - s * 0.28f, ay - s * 0.26f)
        iconPath.lineTo(ax, ay + s * 0.18f)
        iconPath.lineTo(ax + s * 0.34f, ay - s * 0.12f)
        canvas.drawPath(iconPath, iconPaint)
    }

    override fun onTouchEvent(event: MotionEvent): Boolean {
        if (!inMatch || !hudEnabled) return false
        val action = event.actionMasked
        val idx = event.actionIndex
        val pid = event.getPointerId(idx)

        if (weaponPanelOpen) {
            when (action) {
                MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                    val x = event.getX(idx)
                    val y = event.getY(idx)
                    if (closeWeaponPointerId == MotionEvent.INVALID_POINTER_ID &&
                        hypot(x - closeWeaponCx, y - closeWeaponCy) <= closeWeaponR * 1.25f
                    ) {
                        closeWeaponPointerId = pid
                        performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
                        invalidate()
                        return true
                    }
                    return false
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> {
                    if (closeWeaponPointerId == pid) {
                        closeWeaponPointerId = MotionEvent.INVALID_POINTER_ID
                        cb.onCloseWeaponPanel()
                        invalidate()
                        return true
                    }
                    return false
                }
                MotionEvent.ACTION_CANCEL -> {
                    closeWeaponPointerId = MotionEvent.INVALID_POINTER_ID
                    invalidate()
                    return true
                }
                MotionEvent.ACTION_MOVE -> return closeWeaponPointerId != MotionEvent.INVALID_POINTER_ID
            }
            return false
        }

        when (action) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                val x = event.getX(idx)
                val y = event.getY(idx)
                for (orb in orbs) {
                    if (orb.pointerId == MotionEvent.INVALID_POINTER_ID &&
                        hypot(x - orb.cx, y - orb.cy) <= orb.r * 1.18f
                    ) {
                        orb.pointerId = pid
                        orb.pressStartMs = SystemClock.uptimeMillis()
                        performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
                        if (orb.kind == OrbKind.WEAPONS) {
                            cb.onToggleWeaponPanel()
                        } else if (orb.isHold && orb.vk != 0) {
                            cb.onKeyState(orb.vk, true)
                        }
                        invalidate()
                        return true
                    }
                }
                return false
            }

            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> {
                for (orb in orbs) {
                    if (orb.pointerId == pid) {
                        orb.pointerId = MotionEvent.INVALID_POINTER_ID
                        if (orb.isHold && orb.vk != 0) {
                            cb.onKeyState(orb.vk, false)
                        }
                        invalidate()
                        return true
                    }
                }
                return false
            }

            MotionEvent.ACTION_CANCEL -> {
                releaseAllHeldKeys()
                invalidate()
                return true
            }

            MotionEvent.ACTION_MOVE -> {
                return orbs.any { it.pointerId != MotionEvent.INVALID_POINTER_ID }
            }
        }
        return false
    }

    fun releaseAllHeldKeys() {
        for (orb in orbs) {
            if (orb.pointerId != MotionEvent.INVALID_POINTER_ID) {
                orb.pointerId = MotionEvent.INVALID_POINTER_ID
                if (orb.isHold && orb.vk != 0) cb.onKeyState(orb.vk, false)
            }
        }
    }
}
