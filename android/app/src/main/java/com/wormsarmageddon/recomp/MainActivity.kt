package com.wormsarmageddon.recomp

import android.app.Activity
import android.app.AlertDialog
import android.content.Context
import android.content.res.AssetManager
import android.graphics.Color
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.view.Gravity
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.View
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.view.inputmethod.InputMethodManager
import android.widget.FrameLayout
import android.window.OnBackInvokedCallback
import android.window.OnBackInvokedDispatcher
import com.swordfish.radialgamepad.library.RadialGamePad
import com.swordfish.radialgamepad.library.config.PrimaryDialConfig
import com.swordfish.radialgamepad.library.config.RadialGamePadConfig
import com.swordfish.radialgamepad.library.config.RadialGamePadTheme
import com.swordfish.radialgamepad.library.event.Event
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.launch
import java.io.File
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.roundToInt

class MainActivity : Activity(), SurfaceHolder.Callback {

    companion object {
        private var nativeLoaded = false
        private var nativeLoadError: String? = null

        init {
            try {
                System.loadLibrary("wormsarmageddon")
                nativeLoaded = true
            } catch (t: Throwable) {
                nativeLoadError = t.toString()
            }
        }

        private const val PREFS = "wa_recomp_prefs"
        private const val KEY_RES_W = "res_w"
        private const val KEY_RES_H = "res_h"
        private const val KEY_ASPECT_FILL = "aspect_fill"
        private const val KEY_MUTED = "muted"
        private const val KEY_HUD_ENABLED = "hud_enabled"

        private const val BTN_LEFT = 0
        private const val BTN_RIGHT = 1

        private const val STATE_IN_MATCH = 1
        private const val STATE_IME_VISIBLE = 2
        private const val STATE_QUIT = 4
        private const val STATE_ON_MAIN_MENU = 8
    }

    private external fun nativeStartGame(
        assetManager: AssetManager,
        saveDir: String,
        surface: Surface,
        surfW: Int,
        surfH: Int,
        resW: Int,
        resH: Int,
        aspectFill: Boolean,
        linearFilter: Boolean,
        muted: Boolean
    ): Long
    private external fun nativeSurfaceCreated(sid: Long, surface: Surface, w: Int, h: Int)
    private external fun nativeSurfaceChanged(sid: Long, w: Int, h: Int)
    private external fun nativeSurfaceDestroyed(sid: Long)
    private external fun nativeSetPaused(sid: Long, paused: Boolean)
    private external fun nativeSetDisplayOptions(sid: Long, aspectFill: Boolean, linearFilter: Boolean, muted: Boolean)
    private external fun nativeSetResolution(sid: Long, w: Int, h: Int)
    private external fun nativeGetFramebufferSize(sid: Long): Int
    private external fun nativeMapTouch(sid: Long, sx: Float, sy: Float): Int
    private external fun nativeSendMouseMove(sid: Long, gx: Int, gy: Int)
    private external fun nativeSendMouseButton(sid: Long, btn: Int, down: Boolean, gx: Int, gy: Int)
    private external fun nativeSendMouseDblClk(sid: Long, btn: Int, gx: Int, gy: Int)
    private external fun nativeSendKey(sid: Long, vk: Int, down: Boolean)
    private external fun nativeSendChar(sid: Long, ch: Int)
    private external fun nativeGetUiState(sid: Long): Int
    private external fun nativeGetLogoRect(sid: Long, outRect: FloatArray): Boolean
    private external fun nativeGetViewportRect(sid: Long, outRect: FloatArray): Boolean
    private external fun nativeIsPointInEditField(sid: Long, gx: Int, gy: Int): Boolean
    private external fun nativeGetLastError(sid: Long): String?
    private external fun nativeRequestQuit(sid: Long)
    private external fun nativeShutdown()

    private lateinit var rootFrame: FrameLayout
    private lateinit var surfaceView: GameSurfaceView
    private lateinit var touchHud: TouchHudView
    private lateinit var leftStickPad: RadialGamePad
    private lateinit var quickMenu: WaQuickMenuOverlay
    private lateinit var saveDir: File
    private val uiHandler = Handler(Looper.getMainLooper())
    private val uiScope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)

    private var sessionId = 0L
    private var gameStarted = false
    private var inMatch = false
    private var onMainMenu = false
    private var imeActive = false
    private var pollingActive = false
    private val logoRectBuf = FloatArray(4)
    private val vpRectBuf = FloatArray(4)
    private var backCallback: OnBackInvokedCallback? = null
    private var exitDialog: AlertDialog? = null

    // Virtual stick / hardware gamepad edge-triggered directional state
    private var stickLeft = false
    private var stickRight = false
    private var stickUp = false
    private var stickDown = false

    // Touch gesture tracking on the battlefield/menu surface
    private var activePointerId = MotionEvent.INVALID_POINTER_ID
    private var twoFingerGesture = false
    private var twoFingerDownMs = 0L
    private var twoFingerStartX = 0f
    private var twoFingerStartY = 0f
    private var lastTapMs = 0L
    private var lastTapX = 0f
    private var lastTapY = 0f

    // Persisted user preferences (crisp original pixels preserved!)
    private var resW = 800
    private var resH = 600
    private var aspectFill = false
    private var muted = false
    private var hudEnabled = true
    private var currentFuse = 3

    private fun dp(v: Int): Int = (v * resources.displayMetrics.density).roundToInt()

    private val pollRunnable = object : Runnable {
        override fun run() {
            if (!pollingActive) return
            if (nativeLoaded && gameStarted && sessionId != 0L) {
                val mask = nativeGetUiState(sessionId)
                if ((mask and STATE_QUIT) != 0) {
                    val err = nativeGetLastError(sessionId)
                    gameStarted = false
                    pollingActive = false
                    if (!err.isNullOrBlank()) {
                        AlertDialog.Builder(this@MainActivity)
                            .setTitle("Worms Armageddon Error")
                            .setMessage(err)
                            .setPositiveButton("Close") { _, _ -> finish() }
                            .setCancelable(false)
                            .show()
                    } else {
                        finish()
                    }
                    return
                }
                val nowInMatch = (mask and STATE_IN_MATCH) != 0
                if (nowInMatch != inMatch) {
                    inMatch = nowInMatch
                    touchHud.inMatch = nowInMatch
                    updateMatchControlsVisibility()
                    syncQuickMenuState()
                }
                val nowOnMainMenu = !nowInMatch && ((mask and STATE_ON_MAIN_MENU) != 0)
                if (nowOnMainMenu != onMainMenu) {
                    onMainMenu = nowOnMainMenu
                    touchHud.onMainMenu = nowOnMainMenu
                }
                if (nowOnMainMenu) {
                    if (nativeGetViewportRect(sessionId, vpRectBuf)) {
                        touchHud.updateViewportRect(vpRectBuf[0], vpRectBuf[1], vpRectBuf[2], vpRectBuf[3])
                    }
                    if (nativeGetLogoRect(sessionId, logoRectBuf)) {
                        touchHud.updateLogoRect(logoRectBuf[0], logoRectBuf[1], logoRectBuf[2], logoRectBuf[3])
                    }
                }
                val wantIme = (mask and STATE_IME_VISIBLE) != 0
                if (wantIme != imeActive) {
                    imeActive = wantIme
                    if (wantIme) showSoftKeyboard() else hideSoftKeyboard()
                }
            }
            uiHandler.postDelayed(this, 100L)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        saveDir = File(filesDir, "wa_save").apply { mkdirs() }
        loadPrefs()

        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            window.attributes = window.attributes.apply {
                layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
            }
        }

        rootFrame = FrameLayout(this)

        // 1. Native GLES2 game surface + automatic Android IME connection
        surfaceView = GameSurfaceView(
            this,
            onCommitText = { text ->
                for (ch in text) {
                    if (ch == '\n' || ch == '\r') {
                        tapKey(TouchHudView.VK_RETURN)
                    } else if (ch.code in 32..126) {
                        if (sessionId != 0L) nativeSendChar(sessionId, ch.code)
                    }
                }
            },
            onBackspace = {
                if (sessionId != 0L) {
                    tapKey(TouchHudView.VK_BACK)
                    nativeSendChar(sessionId, 8)
                }
            },
            onEnter = {
                tapKey(TouchHudView.VK_RETURN)
                hideSoftKeyboard()
            }
        )
        surfaceView.holder.addCallback(this)
        surfaceView.setOnTouchListener { _, event -> handleSurfaceTouch(event) }

        // 2. Right-hand 4 sleek icon orbs + Main Menu embedded credits & ANDROID logo stamp
        touchHud = TouchHudView(
            this,
            object : TouchHudView.Callbacks {
                override fun onKeyState(vk: Int, down: Boolean) {
                    if (sessionId != 0L) nativeSendKey(sessionId, vk, down)
                }
                override fun onToggleWeaponPanel() {
                    if (sessionId == 0L) return
                    val packed = nativeGetFramebufferSize(sessionId)
                    val cx = ((packed ushr 16) and 0xFFFF) / 2
                    val cy = (packed and 0xFFFF) / 2
                    nativeSendMouseButton(sessionId, BTN_RIGHT, true, cx, cy)
                    uiHandler.postDelayed({
                        if (sessionId != 0L) nativeSendMouseButton(sessionId, BTN_RIGHT, false, cx, cy)
                    }, 45L)
                }
            }
        ).apply {
            hudEnabled = this@MainActivity.hudEnabled
        }

        // 3. Bottom-Left: Open-source RadialGamePad 2.0.0 virtual analog stick themed for Worms Armageddon
        val stickTheme = RadialGamePadTheme(
            normalColor = Color.argb(175, 28, 36, 48),
            pressedColor = Color.argb(235, 255, 214, 0),
            textColor = Color.WHITE
        )
        val leftStickCfg = RadialGamePadConfig(
            sockets = 4,
            primaryDial = PrimaryDialConfig.Stick(id = 1),
            secondaryDials = emptyList(),
            theme = stickTheme
        )
        leftStickPad = RadialGamePad(leftStickCfg, 16f, this).apply {
            alpha = 0.86f
            visibility = View.GONE
        }
        uiScope.launch {
            leftStickPad.events().collect { ev ->
                if (ev is Event.Direction) {
                    applyDirectionalAxes(ev.xAxis, ev.yAxis)
                }
            }
        }

        // 4. Right-edge auto-fading Quick Menu (Diner Dash FloatingMenuOverlay pattern)
        quickMenu = WaQuickMenuOverlay(
            this,
            object : WaQuickMenuOverlay.Callbacks {
                override fun onSelectResolution(w: Int, h: Int) {
                    resW = w; resH = h
                    savePrefs()
                    if (sessionId != 0L) nativeSetResolution(sessionId, w, h)
                }
                override fun onToggleAspectFill(aspectFill: Boolean) {
                    this@MainActivity.aspectFill = aspectFill
                    savePrefs()
                    pushDisplayOpts()
                }
                override fun onToggleMuted(muted: Boolean) {
                    this@MainActivity.muted = muted
                    savePrefs()
                    pushDisplayOpts()
                }
                override fun onToggleTouchControls(enabled: Boolean) {
                    hudEnabled = enabled
                    touchHud.hudEnabled = enabled
                    updateMatchControlsVisibility()
                    savePrefs()
                }
                override fun onPauseMatch() {
                    tapKey(TouchHudView.VK_ESCAPE)
                }
                override fun onSwitchWorm() {
                    tapKey(TouchHudView.VK_TAB)
                }
                override fun onSelectFuse(seconds: Int) {
                    currentFuse = seconds.coerceIn(1, 5)
                    tapKey('0'.code + currentFuse)
                }
                override fun onRequestExit() {
                    showExitConfirmation()
                }
                override fun onMenuDismissed() {
                    applyImmersiveFullscreen()
                }
            }
        )
        syncQuickMenuState()

        val match = FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT,
            FrameLayout.LayoutParams.MATCH_PARENT
        )
        rootFrame.addView(surfaceView, match)
        rootFrame.addView(touchHud, match)
        rootFrame.addView(
            leftStickPad,
            FrameLayout.LayoutParams(dp(168), dp(168), Gravity.BOTTOM or Gravity.START).apply {
                marginStart = dp(18)
                bottomMargin = dp(16)
            }
        )
        rootFrame.addView(quickMenu, match)
        setContentView(rootFrame)
        applyImmersiveFullscreen()

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            backCallback = OnBackInvokedCallback { handleBackAction() }
            onBackInvokedDispatcher.registerOnBackInvokedCallback(
                OnBackInvokedDispatcher.PRIORITY_DEFAULT,
                backCallback!!
            )
        }

        if (!nativeLoaded) {
            AlertDialog.Builder(this)
                .setTitle("Native Load Error")
                .setMessage(nativeLoadError ?: "Failed to load libwormsarmageddon.so")
                .setPositiveButton("Close") { _, _ -> finish() }
                .show()
        }
    }

    private fun updateMatchControlsVisibility() {
        val show = inMatch && hudEnabled
        leftStickPad.visibility = if (show) View.VISIBLE else View.GONE
        if (!show) releaseAllStickKeys()
    }

    private fun syncQuickMenuState() {
        quickMenu.updateState(
            WaQuickMenuOverlay.State(
                inMatch = inMatch,
                resW = resW,
                resH = resH,
                aspectFill = aspectFill,
                muted = muted,
                touchControls = hudEnabled,
                fuseSeconds = currentFuse
            )
        )
    }

    /**
     * Converts smooth [-1..1] stick axes into crisp Worms Armageddon arrow keys:
     * - 0.24 deadzone prevents drift
     * - Clean single-axis walk OR crosshair aim on moderate tilt
     * - True diagonal (both horizontal + vertical) when both axes exceed 0.48 (Jetpack / Ninja Rope)
     */
    private fun applyDirectionalAxes(x: Float, y: Float) {
        if (!inMatch || sessionId == 0L) {
            releaseAllStickKeys()
            return
        }
        val dz = 0.24f
        val diagThreshold = 0.48f
        val ax = abs(x)
        val ay = abs(y)

        val wantL: Boolean
        val wantR: Boolean
        val wantU: Boolean
        val wantD: Boolean

        if (ax < dz && ay < dz) {
            wantL = false; wantR = false; wantU = false; wantD = false
        } else if (ax >= diagThreshold && ay >= diagThreshold) {
            wantL = x < 0f; wantR = x > 0f
            wantU = y < 0f; wantD = y > 0f
        } else if (ax >= ay) {
            wantL = x <= -dz; wantR = x >= dz
            wantU = false; wantD = false
        } else {
            wantL = false; wantR = false
            wantU = y <= -dz; wantD = y >= dz
        }

        if (wantL != stickLeft) { stickLeft = wantL; nativeSendKey(sessionId, TouchHudView.VK_LEFT, wantL) }
        if (wantR != stickRight) { stickRight = wantR; nativeSendKey(sessionId, TouchHudView.VK_RIGHT, wantR) }
        if (wantU != stickUp) { stickUp = wantU; nativeSendKey(sessionId, TouchHudView.VK_UP, wantU) }
        if (wantD != stickDown) { stickDown = wantD; nativeSendKey(sessionId, TouchHudView.VK_DOWN, wantD) }
    }

    private fun releaseAllStickKeys() {
        if (sessionId == 0L) {
            stickLeft = false; stickRight = false; stickUp = false; stickDown = false
            return
        }
        if (stickLeft) { stickLeft = false; nativeSendKey(sessionId, TouchHudView.VK_LEFT, false) }
        if (stickRight) { stickRight = false; nativeSendKey(sessionId, TouchHudView.VK_RIGHT, false) }
        if (stickUp) { stickUp = false; nativeSendKey(sessionId, TouchHudView.VK_UP, false) }
        if (stickDown) { stickDown = false; nativeSendKey(sessionId, TouchHudView.VK_DOWN, false) }
    }

    private fun tapKey(vk: Int) {
        if (sessionId == 0L) return
        nativeSendKey(sessionId, vk, true)
        uiHandler.postDelayed({
            if (sessionId != 0L) nativeSendKey(sessionId, vk, false)
        }, 40L)
    }

    private fun mapPoint(sx: Float, sy: Float): Pair<Int, Int> {
        val packed = nativeMapTouch(sessionId, sx, sy)
        val gx = (packed ushr 16) and 0xFFFF
        val gy = packed and 0xFFFF
        return gx to gy
    }

    private fun sendRelativeCameraPan(dx: Float, dy: Float) {
        val packed = nativeGetFramebufferSize(sessionId)
        val fw = ((packed ushr 16) and 0xFFFF).coerceAtLeast(640)
        val fh = (packed and 0xFFFF).coerceAtLeast(480)
        val deadzone = 18f * resources.displayMetrics.density
        val gx = when {
            dx > deadzone -> fw - 4
            dx < -deadzone -> 4
            else -> fw / 2
        }
        val gy = when {
            dy > deadzone -> fh - 4
            dy < -deadzone -> 4
            else -> fh / 2
        }
        nativeSendMouseMove(sessionId, gx, gy)
    }

    private fun recenterCameraCursor() {
        val packed = nativeGetFramebufferSize(sessionId)
        val fw = ((packed ushr 16) and 0xFFFF).coerceAtLeast(640)
        val fh = (packed and 0xFFFF).coerceAtLeast(480)
        nativeSendMouseMove(sessionId, fw / 2, fh / 2)
    }

    private fun handleSurfaceTouch(event: MotionEvent): Boolean {
        if (!nativeLoaded || !gameStarted || sessionId == 0L) return false
        quickMenu.notifyUserActivity()
        val action = event.actionMasked

        // Two-finger gestures: quick 2-finger tap = right-click (weapon panel / context);
        // 2-finger drag = smooth relative edge camera pan (re-centers on release)!
        if (event.pointerCount >= 2) {
            if (!twoFingerGesture) {
                twoFingerGesture = true
                if (activePointerId != MotionEvent.INVALID_POINTER_ID) {
                    val (gx, gy) = mapPoint(event.getX(0), event.getY(0))
                    nativeSendMouseButton(sessionId, BTN_LEFT, false, gx, gy)
                    activePointerId = MotionEvent.INVALID_POINTER_ID
                }
                twoFingerDownMs = SystemClock.uptimeMillis()
                twoFingerStartX = (event.getX(0) + event.getX(1)) * 0.5f
                twoFingerStartY = (event.getY(0) + event.getY(1)) * 0.5f
            } else if (action == MotionEvent.ACTION_MOVE) {
                val mx = (event.getX(0) + event.getX(1)) * 0.5f
                val my = (event.getY(0) + event.getY(1)) * 0.5f
                if (inMatch) {
                    sendRelativeCameraPan(mx - twoFingerStartX, my - twoFingerStartY)
                } else {
                    val (gx, gy) = mapPoint(mx, my)
                    nativeSendMouseMove(sessionId, gx, gy)
                }
            } else if (action == MotionEvent.ACTION_POINTER_UP && event.pointerCount == 2) {
                val mx = (event.getX(0) + event.getX(1)) * 0.5f
                val my = (event.getY(0) + event.getY(1)) * 0.5f
                val dt = SystemClock.uptimeMillis() - twoFingerDownMs
                val dist = hypot(mx - twoFingerStartX, my - twoFingerStartY)
                if (dt < 260L && dist < 36f * resources.displayMetrics.density) {
                    val (gx, gy) = mapPoint(mx, my)
                    nativeSendMouseButton(sessionId, BTN_RIGHT, true, gx, gy)
                    uiHandler.postDelayed({
                        if (sessionId != 0L) nativeSendMouseButton(sessionId, BTN_RIGHT, false, gx, gy)
                    }, 45L)
                } else if (inMatch) {
                    recenterCameraCursor()
                }
            }
            return true
        }

        if (twoFingerGesture) {
            if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
                twoFingerGesture = false
                if (inMatch) recenterCameraCursor()
            }
            return true
        }

        when (action) {
            MotionEvent.ACTION_DOWN -> {
                val pid = event.getPointerId(0)
                activePointerId = pid
                val sx = event.x
                val sy = event.y
                val (gx, gy) = mapPoint(sx, sy)

                // Instant Diner Dash-style auto-IME: tapping any Win32 EDIT field opens the
                // keyboard immediately (including re-tapping an already-focused field!), and
                // tapping outside dismisses it automatically.
                if (!inMatch) {
                    val onEdit = nativeIsPointInEditField(sessionId, gx, gy)
                    if (onEdit) {
                        imeActive = true
                        showSoftKeyboard()
                    } else if (imeActive) {
                        imeActive = false
                        hideSoftKeyboard()
                    }
                }

                nativeSendMouseMove(sessionId, gx, gy)
                val now = SystemClock.uptimeMillis()
                val dblDist = hypot(sx - lastTapX, sy - lastTapY)
                val isDoubleTap = !inMatch && (now - lastTapMs) < 300L && dblDist < 32f * resources.displayMetrics.density
                lastTapMs = now
                lastTapX = sx
                lastTapY = sy
                if (isDoubleTap) {
                    nativeSendMouseDblClk(sessionId, BTN_LEFT, gx, gy)
                } else {
                    nativeSendMouseButton(sessionId, BTN_LEFT, true, gx, gy)
                }
                return true
            }
            MotionEvent.ACTION_MOVE -> {
                val idx = event.findPointerIndex(activePointerId)
                if (idx >= 0) {
                    val (gx, gy) = mapPoint(event.getX(idx), event.getY(idx))
                    nativeSendMouseMove(sessionId, gx, gy)
                }
                return true
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                val idx = event.findPointerIndex(activePointerId)
                if (idx >= 0) {
                    val (gx, gy) = mapPoint(event.getX(idx), event.getY(idx))
                    nativeSendMouseButton(sessionId, BTN_LEFT, false, gx, gy)
                }
                activePointerId = MotionEvent.INVALID_POINTER_ID
                return true
            }
        }
        return false
    }

    override fun onGenericMotionEvent(event: MotionEvent): Boolean {
        if ((event.source and InputDevice.SOURCE_JOYSTICK) != 0 &&
            event.action == MotionEvent.ACTION_MOVE
        ) {
            val lx = event.getAxisValue(MotionEvent.AXIS_X)
            val ly = event.getAxisValue(MotionEvent.AXIS_Y)
            val hx = event.getAxisValue(MotionEvent.AXIS_HAT_X)
            val hy = event.getAxisValue(MotionEvent.AXIS_HAT_Y)
            val x = if (abs(hx) > abs(lx)) hx else lx
            val y = if (abs(hy) > abs(ly)) hy else ly
            applyDirectionalAxes(x, y)
            return true
        }
        return super.onGenericMotionEvent(event)
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean {
        if (keyCode == KeyEvent.KEYCODE_BACK) {
            handleBackAction()
            return true
        }
        val vk = androidKeyToVk(keyCode)
        if (vk != 0 && sessionId != 0L) {
            nativeSendKey(sessionId, vk, true)
            if (keyCode == KeyEvent.KEYCODE_DEL) {
                nativeSendChar(sessionId, 8)
            } else {
                val ch = event.unicodeChar
                if (ch in 32..126) nativeSendChar(sessionId, ch)
            }
            return true
        }
        return super.onKeyDown(keyCode, event)
    }

    override fun onKeyUp(keyCode: Int, event: KeyEvent): Boolean {
        if (keyCode == KeyEvent.KEYCODE_BACK) return true
        val vk = androidKeyToVk(keyCode)
        if (vk != 0 && sessionId != 0L) {
            nativeSendKey(sessionId, vk, false)
            return true
        }
        return super.onKeyUp(keyCode, event)
    }

    private fun androidKeyToVk(kc: Int): Int = when (kc) {
        KeyEvent.KEYCODE_DPAD_LEFT -> TouchHudView.VK_LEFT
        KeyEvent.KEYCODE_DPAD_RIGHT -> TouchHudView.VK_RIGHT
        KeyEvent.KEYCODE_DPAD_UP -> TouchHudView.VK_UP
        KeyEvent.KEYCODE_DPAD_DOWN -> TouchHudView.VK_DOWN
        KeyEvent.KEYCODE_SPACE, KeyEvent.KEYCODE_BUTTON_A -> TouchHudView.VK_SPACE
        KeyEvent.KEYCODE_ENTER, KeyEvent.KEYCODE_NUMPAD_ENTER, KeyEvent.KEYCODE_BUTTON_B -> TouchHudView.VK_RETURN
        KeyEvent.KEYCODE_DEL, KeyEvent.KEYCODE_BUTTON_X -> TouchHudView.VK_BACK
        KeyEvent.KEYCODE_TAB, KeyEvent.KEYCODE_BUTTON_Y -> TouchHudView.VK_TAB
        KeyEvent.KEYCODE_ESCAPE, KeyEvent.KEYCODE_BUTTON_START -> TouchHudView.VK_ESCAPE
        in KeyEvent.KEYCODE_0..KeyEvent.KEYCODE_9 -> '0'.code + (kc - KeyEvent.KEYCODE_0)
        in KeyEvent.KEYCODE_A..KeyEvent.KEYCODE_Z -> 'A'.code + (kc - KeyEvent.KEYCODE_A)
        in KeyEvent.KEYCODE_F1..KeyEvent.KEYCODE_F12 -> 0x70 + (kc - KeyEvent.KEYCODE_F1)
        else -> 0
    }

    @Suppress("DEPRECATION")
    override fun onBackPressed() {
        handleBackAction()
    }

    /**
     * Full Android Back hierarchy matching Diner Dash:
     * 1) Close Quick Menu if expanded
     * 2) Dismiss soft keyboard if visible
     * 3) In-match -> send Esc (opens WA Pause / Surrender / Quit Match dialog)
     * 4) Submenu -> send Esc (cleanly returns toward Main Menu)
     * 5) Main Menu -> clean "Exit Worms Armageddon?" confirmation dialog
     */
    private fun handleBackAction() {
        if (quickMenu.isExpanded) {
            quickMenu.close()
            return
        }
        if (imeActive) {
            imeActive = false
            hideSoftKeyboard()
            return
        }
        if (inMatch || !onMainMenu) {
            tapKey(TouchHudView.VK_ESCAPE)
            return
        }
        showExitConfirmation()
    }

    private fun showExitConfirmation() {
        if (exitDialog?.isShowing == true) return
        exitDialog = AlertDialog.Builder(this, android.R.style.Theme_Material_Dialog_Alert)
            .setTitle("Exit Worms Armageddon?")
            .setMessage("Your teams, settings, and progress are saved automatically.")
            .setPositiveButton("Exit") { _, _ ->
                if (sessionId != 0L) nativeRequestQuit(sessionId)
                finish()
            }
            .setNegativeButton("Cancel") { _, _ -> applyImmersiveFullscreen() }
            .setOnDismissListener { applyImmersiveFullscreen() }
            .show()
    }

    private fun pushDisplayOpts() {
        if (sessionId != 0L) nativeSetDisplayOptions(sessionId, aspectFill, false, muted)
    }

    private fun showSoftKeyboard() {
        surfaceView.requestFocus()
        val imm = getSystemService(Context.INPUT_METHOD_SERVICE) as InputMethodManager
        imm.showSoftInput(surfaceView, InputMethodManager.SHOW_IMPLICIT)
    }

    private fun hideSoftKeyboard() {
        val imm = getSystemService(Context.INPUT_METHOD_SERVICE) as InputMethodManager
        imm.hideSoftInputFromWindow(surfaceView.windowToken, 0)
        applyImmersiveFullscreen()
    }

    private fun loadPrefs() {
        val p = getSharedPreferences(PREFS, MODE_PRIVATE)
        resW = p.getInt(KEY_RES_W, 800)
        resH = p.getInt(KEY_RES_H, 600)
        aspectFill = p.getBoolean(KEY_ASPECT_FILL, false)
        muted = p.getBoolean(KEY_MUTED, false)
        hudEnabled = p.getBoolean(KEY_HUD_ENABLED, true)
    }

    private fun savePrefs() {
        getSharedPreferences(PREFS, MODE_PRIVATE).edit()
            .putInt(KEY_RES_W, resW)
            .putInt(KEY_RES_H, resH)
            .putBoolean(KEY_ASPECT_FILL, aspectFill)
            .putBoolean(KEY_MUTED, muted)
            .putBoolean(KEY_HUD_ENABLED, hudEnabled)
            .apply()
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) applyImmersiveFullscreen()
    }

    @Suppress("DEPRECATION")
    private fun applyImmersiveFullscreen() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            window.setDecorFitsSystemWindows(false)
            window.insetsController?.let { c ->
                c.hide(WindowInsets.Type.statusBars() or WindowInsets.Type.navigationBars())
                c.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            }
        } else {
            window.decorView.systemUiVisibility = (
                View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY or
                    View.SYSTEM_UI_FLAG_FULLSCREEN or
                    View.SYSTEM_UI_FLAG_HIDE_NAVIGATION or
                    View.SYSTEM_UI_FLAG_LAYOUT_STABLE or
                    View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN or
                    View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                )
        }
    }

    private fun startPolling() {
        if (!pollingActive) {
            pollingActive = true
            uiHandler.postDelayed(pollRunnable, 100L)
        }
    }

    private fun stopPolling() {
        pollingActive = false
        uiHandler.removeCallbacks(pollRunnable)
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        if (!nativeLoaded) return
        val rect = holder.surfaceFrame
        val w = rect.width().coerceAtLeast(1)
        val h = rect.height().coerceAtLeast(1)
        if (!gameStarted) {
            sessionId = nativeStartGame(
                assets, saveDir.absolutePath, holder.surface, w, h,
                resW, resH, aspectFill, false, muted
            )
            gameStarted = sessionId != 0L
            if (gameStarted) startPolling()
        } else if (sessionId != 0L) {
            nativeSurfaceCreated(sessionId, holder.surface, w, h)
        }
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        if (nativeLoaded && gameStarted && sessionId != 0L) {
            nativeSurfaceChanged(sessionId, width, height)
        }
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        if (nativeLoaded && gameStarted && sessionId != 0L) {
            nativeSurfaceDestroyed(sessionId)
        }
    }

    override fun onResume() {
        super.onResume()
        applyImmersiveFullscreen()
        if (nativeLoaded && gameStarted && sessionId != 0L) {
            nativeSetPaused(sessionId, false)
            startPolling()
        }
    }

    override fun onPause() {
        super.onPause()
        stopPolling()
        touchHud.releaseAllHeldKeys()
        releaseAllStickKeys()
        if (imeActive) {
            imeActive = false
            hideSoftKeyboard()
        }
        if (nativeLoaded && gameStarted && sessionId != 0L) {
            nativeSetPaused(sessionId, true)
        }
    }

    override fun onDestroy() {
        stopPolling()
        uiScope.cancel()
        exitDialog?.dismiss()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU && backCallback != null) {
            onBackInvokedDispatcher.unregisterOnBackInvokedCallback(backCallback!!)
        }
        if (isFinishing && nativeLoaded) {
            if (sessionId != 0L) nativeRequestQuit(sessionId)
            nativeShutdown()
            sessionId = 0L
            gameStarted = false
        }
        super.onDestroy()
    }
}
