package com.wormsarmageddon.recomp

import android.app.Activity
import android.app.AlertDialog
import android.content.Context
import android.content.res.AssetManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.view.Gravity
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.View
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.view.inputmethod.InputMethodManager
import android.widget.Button
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.Switch
import android.widget.TextView
import android.window.OnBackInvokedCallback
import android.window.OnBackInvokedDispatcher
import java.io.File
import kotlin.math.hypot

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
        private const val KEY_LINEAR_FILTER = "linear_filter"
        private const val KEY_MUTED = "muted"
        private const val KEY_HUD_ENABLED = "hud_enabled"
        private const val KEY_HUD_ALPHA = "hud_alpha"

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
    private external fun nativeGetLastError(sid: Long): String?
    private external fun nativeRequestQuit(sid: Long)
    private external fun nativeShutdown()

    private lateinit var rootFrame: FrameLayout
    private lateinit var surfaceView: GameSurfaceView
    private lateinit var touchHud: TouchHudView
    private lateinit var saveDir: File
    private val uiHandler = Handler(Looper.getMainLooper())

    private var sessionId = 0L
    private var gameStarted = false
    private var inMatch = false
    private var onMainMenu = false
    private var imeActive = false
    private val logoRectBuf = FloatArray(4)
    private var camPanMode = false
    private var backCallback: OnBackInvokedCallback? = null
    private var settingsDialog: AlertDialog? = null
    private var exitDialog: AlertDialog? = null

    // Touch gesture tracking on the battlefield/menu surface
    private var activePointerId = MotionEvent.INVALID_POINTER_ID
    private var twoFingerGesture = false
    private var twoFingerDownMs = 0L
    private var twoFingerStartX = 0f
    private var twoFingerStartY = 0f
    private var panStartX = 0f
    private var panStartY = 0f
    private var lastTapMs = 0L
    private var lastTapX = 0f
    private var lastTapY = 0f

    // Persisted user preferences (quality preserved by default!)
    private var resW = 800
    private var resH = 600
    private var aspectFill = false
    private var linearFilter = false // Crisp original pixels by default
    private var muted = false
    private var hudEnabled = true
    private var hudAlpha = 0.72f

    private val pollRunnable = object : Runnable {
        override fun run() {
            if (nativeLoaded && gameStarted && sessionId != 0L) {
                val mask = nativeGetUiState(sessionId)
                if ((mask and STATE_QUIT) != 0) {
                    val err = nativeGetLastError(sessionId)
                    gameStarted = false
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
                    if (!nowInMatch) {
                        camPanMode = false
                        touchHud.camPanMode = false
                    }
                }
                val nowOnMainMenu = !nowInMatch && ((mask and STATE_ON_MAIN_MENU) != 0)
                if (nowOnMainMenu != onMainMenu) {
                    onMainMenu = nowOnMainMenu
                    touchHud.onMainMenu = nowOnMainMenu
                }
                if (nowOnMainMenu && nativeGetLogoRect(sessionId, logoRectBuf)) {
                    touchHud.updateLogoRect(logoRectBuf[0], logoRectBuf[1], logoRectBuf[2], logoRectBuf[3])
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
            onBackspace = { tapKey(TouchHudView.VK_BACK) },
            onEnter = {
                tapKey(TouchHudView.VK_RETURN)
                hideSoftKeyboard()
            }
        )
        surfaceView.holder.addCallback(this)
        surfaceView.setOnTouchListener { _, event -> handleSurfaceTouch(event) }

        touchHud = TouchHudView(
            this,
            object : TouchHudView.Callbacks {
                override fun onKeyState(vk: Int, down: Boolean) {
                    if (sessionId != 0L) nativeSendKey(sessionId, vk, down)
                }
                override fun onTapKey(vk: Int) {
                    tapKey(vk)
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
                override fun onToggleCamMode(panMode: Boolean) {
                    camPanMode = panMode
                }
                override fun onOpenSettings() {
                    openSettingsDialog()
                }
            }
        ).apply {
            hudEnabled = this@MainActivity.hudEnabled
            hudAlpha = this@MainActivity.hudAlpha
        }

        val match = FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT,
            FrameLayout.LayoutParams.MATCH_PARENT
        )
        rootFrame.addView(surfaceView, match)
        rootFrame.addView(touchHud, match)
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
                if (inMatch && camPanMode) {
                    panStartX = sx
                    panStartY = sy
                    return true
                }
                val (gx, gy) = mapPoint(sx, sy)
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
                    if (inMatch && camPanMode) {
                        sendRelativeCameraPan(event.getX(idx) - panStartX, event.getY(idx) - panStartY)
                    } else {
                        val (gx, gy) = mapPoint(event.getX(idx), event.getY(idx))
                        nativeSendMouseMove(sessionId, gx, gy)
                    }
                }
                return true
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                val idx = event.findPointerIndex(activePointerId)
                if (inMatch && camPanMode) {
                    recenterCameraCursor()
                } else if (idx >= 0) {
                    val (gx, gy) = mapPoint(event.getX(idx), event.getY(idx))
                    nativeSendMouseButton(sessionId, BTN_LEFT, false, gx, gy)
                }
                activePointerId = MotionEvent.INVALID_POINTER_ID
                return true
            }
        }
        return false
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean {
        val vk = androidKeyToVk(keyCode)
        if (vk != 0 && sessionId != 0L) {
            nativeSendKey(sessionId, vk, true)
            val ch = event.unicodeChar
            if (ch in 32..126) nativeSendChar(sessionId, ch)
            return true
        }
        return super.onKeyDown(keyCode, event)
    }

    override fun onKeyUp(keyCode: Int, event: KeyEvent): Boolean {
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

    private fun handleBackAction() {
        if (settingsDialog?.isShowing == true) {
            settingsDialog?.dismiss()
            return
        }
        if (inMatch) {
            tapKey(TouchHudView.VK_ESCAPE)
            return
        }
        if (exitDialog?.isShowing == true) return
        exitDialog = AlertDialog.Builder(this)
            .setTitle("Worms Armageddon")
            .setMessage("Send Back (Escape) to menu or exit the game?")
            .setPositiveButton("Back (Esc)") { _, _ ->
                tapKey(TouchHudView.VK_ESCAPE)
                applyImmersiveFullscreen()
            }
            .setNegativeButton("Exit Game") { _, _ ->
                if (sessionId != 0L) nativeRequestQuit(sessionId)
                finish()
            }
            .setNeutralButton("Cancel") { _, _ -> applyImmersiveFullscreen() }
            .show()
    }

    private fun openSettingsDialog() {
        if (settingsDialog?.isShowing == true) return
        val pad = (16 * resources.displayMetrics.density).toInt()
        val box = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(pad, pad, pad, pad)
        }

        fun addSection(title: String) {
            box.addView(TextView(this).apply {
                text = title
                textSize = 13f
                setPadding(0, pad / 2, 0, pad / 4)
            })
        }

        fun addSwitch(label: String, checked: Boolean, onChange: (Boolean) -> Unit) {
            val sw = Switch(this).apply {
                text = label
                isChecked = checked
                setPadding(0, pad / 3, 0, pad / 3)
                setOnCheckedChangeListener { _, isChecked -> onChange(isChecked) }
            }
            box.addView(sw)
        }

        addSection("Match Resolution (takes effect on next match)")
        val resRow = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        val presets = listOf(
            Triple("800x600", 800, 600),
            Triple("1024x576", 1024, 576),
            Triple("1280x720", 1280, 720)
        )
        for ((lbl, w, h) in presets) {
            resRow.addView(Button(this).apply {
                text = if (resW == w && resH == h) "* $lbl" else lbl
                layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f)
                setOnClickListener {
                    resW = w; resH = h
                    savePrefs()
                    if (sessionId != 0L) nativeSetResolution(sessionId, w, h)
                    settingsDialog?.dismiss()
                    openSettingsDialog()
                }
            })
        }
        box.addView(resRow)

        addSection("Display & Audio Quality")
        addSwitch("Smooth Scaling (off = crisp original pixels)", linearFilter) {
            linearFilter = it; savePrefs(); pushDisplayOpts()
        }
        addSwitch("Stretch to Fill Screen (off = exact aspect ratio)", aspectFill) {
            aspectFill = it; savePrefs(); pushDisplayOpts()
        }
        addSwitch("Mute Audio", muted) {
            muted = it; savePrefs(); pushDisplayOpts()
        }

        addSection("Touch Controls")
        addSwitch("Show In-Match Touch HUD", hudEnabled) {
            hudEnabled = it; touchHud.hudEnabled = it; savePrefs()
        }
        val opRow = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        for ((lbl, alpha) in listOf("45%" to 0.45f, "72%" to 0.72f, "90%" to 0.90f)) {
            val active = kotlin.math.abs(hudAlpha - alpha) < 0.05f
            opRow.addView(Button(this).apply {
                text = if (active) "* $lbl" else lbl
                layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f)
                setOnClickListener {
                    hudAlpha = alpha; touchHud.hudAlpha = alpha; savePrefs()
                    settingsDialog?.dismiss()
                    openSettingsDialog()
                }
            })
        }
        box.addView(opRow)

        box.addView(Button(this).apply {
            text = "Toggle Soft Keyboard"
            setOnClickListener {
                settingsDialog?.dismiss()
                showSoftKeyboard()
            }
        })

        val scroll = ScrollView(this).apply { addView(box) }
        settingsDialog = AlertDialog.Builder(this, android.R.style.Theme_Material_Dialog_Alert)
            .setTitle("Worms Armageddon Settings")
            .setView(scroll)
            .setPositiveButton("Done") { _, _ -> applyImmersiveFullscreen() }
            .setNegativeButton("Exit Game") { _, _ ->
                if (sessionId != 0L) nativeRequestQuit(sessionId)
                finish()
            }
            .setOnDismissListener { applyImmersiveFullscreen() }
            .show()
    }

    private fun pushDisplayOpts() {
        if (sessionId != 0L) nativeSetDisplayOptions(sessionId, aspectFill, linearFilter, muted)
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
        linearFilter = p.getBoolean(KEY_LINEAR_FILTER, false)
        muted = p.getBoolean(KEY_MUTED, false)
        hudEnabled = p.getBoolean(KEY_HUD_ENABLED, true)
        hudAlpha = p.getFloat(KEY_HUD_ALPHA, 0.72f)
    }

    private fun savePrefs() {
        getSharedPreferences(PREFS, MODE_PRIVATE).edit()
            .putInt(KEY_RES_W, resW)
            .putInt(KEY_RES_H, resH)
            .putBoolean(KEY_ASPECT_FILL, aspectFill)
            .putBoolean(KEY_LINEAR_FILTER, linearFilter)
            .putBoolean(KEY_MUTED, muted)
            .putBoolean(KEY_HUD_ENABLED, hudEnabled)
            .putFloat(KEY_HUD_ALPHA, hudAlpha)
            .apply()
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

    override fun surfaceCreated(holder: SurfaceHolder) {
        if (!nativeLoaded) return
        val rect = holder.surfaceFrame
        val w = rect.width().coerceAtLeast(1)
        val h = rect.height().coerceAtLeast(1)
        if (!gameStarted) {
            sessionId = nativeStartGame(
                assets, saveDir.absolutePath, holder.surface, w, h,
                resW, resH, aspectFill, linearFilter, muted
            )
            gameStarted = sessionId != 0L
            uiHandler.postDelayed(pollRunnable, 100L)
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
        }
    }

    override fun onPause() {
        super.onPause()
        touchHud.releaseAllHeldKeys()
        if (nativeLoaded && gameStarted && sessionId != 0L) {
            nativeSetPaused(sessionId, true)
        }
    }

    override fun onDestroy() {
        uiHandler.removeCallbacks(pollRunnable)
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
