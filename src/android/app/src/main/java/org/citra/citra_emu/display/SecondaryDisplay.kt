// Copyright 2025-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

package org.citra.citra_emu.display

import android.app.Presentation
import android.content.Context
import android.graphics.Color
import android.hardware.display.DisplayManager
import android.hardware.display.VirtualDisplay
import android.os.Build
import android.os.Bundle
import android.os.PowerManager
import android.view.ContextThemeWrapper
import android.view.Display
import android.view.Gravity
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.WindowManager
import android.widget.FrameLayout
import androidx.core.view.isVisible
import com.google.android.material.button.MaterialButton
import org.citra.citra_emu.NativeLibrary
import org.citra.citra_emu.R
import org.citra.citra_emu.features.settings.model.BooleanSetting
import org.citra.citra_emu.features.settings.model.CitraSettings
import org.citra.citra_emu.features.settings.model.IntSetting
import org.citra.citra_emu.utils.EmulationState
import org.citra.citra_emu.utils.Log

class SecondaryDisplay(val context: Context) : DisplayManager.DisplayListener {

    companion object {

        private var sharedVd: VirtualDisplay? = null

        // stores how many references we have to the sharedVD to avoid
        // tearing it down if another copy of SecondaryDisplayManager is talking to it
        private var refCount = 0

        @Synchronized
        fun getOrCreateVirtualDisplay(displayManager: DisplayManager): VirtualDisplay =
            sharedVd ?: displayManager.createVirtualDisplay(
                "HiddenDisplay",
                64,
                64,
                160,
                null,
                DisplayManager.VIRTUAL_DISPLAY_FLAG_PRESENTATION
            ).also {
                sharedVd = it
                refCount++
            }

        @Synchronized
        fun releaseSharedVirtualDisplay() {
            refCount = (refCount - 1).coerceAtLeast(0)
            if (refCount == 0) {
                sharedVd?.release()
                sharedVd = null
            }
        }
    }

    private var pres: SecondaryDisplayPresentation? = null
    private val displayManager = context.applicationContext.getSystemService(
        Context.DISPLAY_SERVICE
    ) as DisplayManager
    private val powerManager = context.applicationContext.getSystemService(
        Context.POWER_SERVICE
    ) as PowerManager
    private val handler = android.os.Handler(android.os.Looper.getMainLooper())

    private val pendingUpdateRunnable = Runnable { performUpdateDisplay() }

    val availableDisplays get() = getSecondaryDisplays()
    var preferredDisplayId = -1
    var currentDisplayId = -1
    internal val vd = getOrCreateVirtualDisplay(displayManager)

    private val rejectedDisplays = mutableSetOf<Int>()

    init {
        displayManager.registerDisplayListener(this, handler)
    }

    private fun getSecondaryDisplays(): List<Display> {
        val dm = context.getSystemService(Context.DISPLAY_SERVICE) as DisplayManager
        val currentDisplayId = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            context.display.displayId
        } else {
            @Suppress("DEPRECATION")
            (context.getSystemService(Context.WINDOW_SERVICE) as WindowManager)
                .defaultDisplay.displayId
        }
        val displays = dm.displays
        return displays.filter {
            // These flags SEEM to be the basis for what allows a presentation
            // to work. Anything that has these flags should accept a presentation
            // and anything that doesn't should NOT... I think.
            val isPresentable = (it.flags and Display.FLAG_PRESENTATION) != 0 &&
                (it.flags and Display.FLAG_PRIVATE == 0)

            isPresentable &&
                it.displayId != currentDisplayId &&
                it.name != "HiddenDisplay" &&
                it.state == Display.STATE_ON &&
                it.displayId !in rejectedDisplays &&
                it.isValid
        }
    }

    fun updateDisplay() {
        handler.removeCallbacks(pendingUpdateRunnable)
        // Waith 200 ms in case a real display comes back online, often happens after sleep
        handler.postDelayed(pendingUpdateRunnable, 200L)
    }
    fun performUpdateDisplay() {
        // return early if the parent context is dead or dying
        if (context is android.app.Activity && (context.isFinishing || context.isDestroyed)) {
            return
        }

        if (!powerManager.isInteractive) return

        // intentional cache a local copy to avoid frequent calls to getSecondaryDisplays()
        val secondaryDisplays = getSecondaryDisplays()
        val displayToUse = if (secondaryDisplays.isEmpty() ||
            // Theoretically, the NONE option is no longer selectable, but
            // I am leaving this in for backwards compatibility
            CitraSettings.activeSettings.get(IntSetting.SECONDARY_DISPLAY_LAYOUT) ==
            SecondaryDisplayLayout.NONE.int ||
            !CitraSettings.activeSettings.get(BooleanSetting.ENABLE_SECONDARY_DISPLAY)
        ) {
            currentDisplayId = -1
            vd.display
        } else if (preferredDisplayId >= 0 &&
            secondaryDisplays.any { it.displayId == preferredDisplayId }
        ) {
            currentDisplayId = preferredDisplayId
            secondaryDisplays.first { it.displayId == preferredDisplayId }
        } else {
            val dm = context.getSystemService(Context.DISPLAY_SERVICE) as DisplayManager
            val default = dm.displays.first { it.displayId == Display.DEFAULT_DISPLAY }
            // prioritize displays that have a different name from the default display, as
            // some devices such as the Odin 2 create a permanent virtual display with the same
            // name as the default display that should be skipped in most cases
            currentDisplayId = secondaryDisplays.firstOrNull {
                it.name != default.name && !it.name.contains("Built", true)
            }?.displayId
                ?: secondaryDisplays[0].displayId
            secondaryDisplays.first { it.displayId == currentDisplayId }
        }

        // if our presentation is already on the right display, ignore
        if (pres?.display == displayToUse) return

        // otherwise, make a new presentation
        releasePresentation()

        try {
            pres = SecondaryDisplayPresentation(context, displayToUse!!, this)
            pres?.show()
        }
        // catch BadTokenException and InvalidDisplayException,
        // the display became invalid asynchronously, so we can assign to null
        // until onDisplayAdded/Removed/Changed is called and logic retriggered
        catch (e: WindowManager.BadTokenException) {
            Log.warning("Secondary display bad token: ${e.message}")
            pres = null
        } catch (e: WindowManager.InvalidDisplayException) {
            Log.warning("Secondary display rejected: ${e.message}")
            pres = null
            // in case a rejected display is making it through the filter, add it to a list of bad
            // displays and try again
            if (displayToUse != vd.display) {
                rejectedDisplays.add(displayToUse.displayId)
                updateDisplay()
            }
        }
    }

    fun releasePresentation() {
        handler.removeCallbacks(pendingUpdateRunnable)
        try {
            pres?.dismiss()
        } catch (_: Exception) { }
        pres = null
    }

    fun releaseVD() {
        handler.removeCallbacks(pendingUpdateRunnable)
        displayManager.unregisterDisplayListener(this)
        releasePresentation()

        val isActivityFinishing = (context as? android.app.Activity)?.isFinishing == true
        if (isActivityFinishing) {
            releaseSharedVirtualDisplay()
        }
    }

    override fun onDisplayAdded(displayId: Int) {
        updateDisplay()
    }

    override fun onDisplayRemoved(displayId: Int) {
        rejectedDisplays.remove(displayId)
        updateDisplay()
    }
    override fun onDisplayChanged(displayId: Int) {
        rejectedDisplays.remove(displayId)
        updateDisplay()
    }

    fun setPaused(paused: Boolean) {
        pres?.setPaused(paused)
    }
}
class SecondaryDisplayPresentation(
    context: Context,
    display: Display,
    val parent: SecondaryDisplay
) : Presentation(context, display) {
    private lateinit var surfaceView: SurfaceView
    private lateinit var rootView: FrameLayout
    private lateinit var dimView: View
    private lateinit var resumeButton: MaterialButton
    private var touchscreenPointerId = -1

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        var flags = WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE or
            WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL
        if (display != parent.vd.display) {
            flags = flags or
                WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON
        }
        window?.setFlags(flags, flags)

        rootView = FrameLayout(context)
        // Initialize SurfaceView
        surfaceView = SurfaceView(context)
        surfaceView.holder.addCallback(object : SurfaceHolder.Callback {
            override fun surfaceCreated(holder: SurfaceHolder) {
                Log.debug("SecondaryDisplay Surface created")
            }

            override fun surfaceChanged(
                holder: SurfaceHolder,
                format: Int,
                width: Int,
                height: Int
            ) {
                Log.debug("SecondaryDisplay Surface changed: ${width}x$height")
                EmulationState.newSecondarySurface(holder.surface)
            }

            override fun surfaceDestroyed(holder: SurfaceHolder) {
                Log.debug("SecondaryDisplay Surface destroyed")
                EmulationState.clearSecondarySurface(holder.surface)
            }
        })

        rootView.addView(
            surfaceView,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT
            )
        )
        dimView = View(context)
        dimView.setBackgroundColor(Color.argb(192, 0, 0, 0))
        dimView.isVisible = EmulationState.isUserPaused

        rootView.addView(
            dimView,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT
            )
        )

        resumeButton = MaterialButton(
            ContextThemeWrapper(context, R.style.Theme_Citra_Main),
            null,
            com.google.android.material.R.attr.materialButtonStyle
        ).apply {
            setText(R.string.resume_emulation)
            textSize = 24f
            isVisible = EmulationState.isUserPaused
            setOnClickListener { EmulationState.userResume() }
        }

        rootView.addView(
            resumeButton,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.CENTER
            )
        )

        this.surfaceView.setOnTouchListener { view, event ->
            // Deliver the touch events as they arrive instead of batching them to the next
            // frame.
            if (event.actionMasked == MotionEvent.ACTION_DOWN) {
                view.requestUnbufferedDispatch(event)
            }

            val pointerIndex = event.actionIndex
            val pointerId = event.getPointerId(pointerIndex)
            when (event.actionMasked) {
                MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                    if (touchscreenPointerId == -1) {
                        touchscreenPointerId = pointerId
                        NativeLibrary.onSecondaryTouchEvent(
                            event.getX(pointerIndex),
                            event.getY(pointerIndex),
                            true
                        )
                    }
                }

                MotionEvent.ACTION_MOVE -> {
                    val index = event.findPointerIndex(touchscreenPointerId)
                    if (index != -1) {
                        NativeLibrary.onSecondaryTouchMoved(
                            event.getX(index),
                            event.getY(index)
                        )
                    }
                }

                MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP, MotionEvent.ACTION_CANCEL -> {
                    if (pointerId == touchscreenPointerId) {
                        NativeLibrary.onSecondaryTouchEvent(0f, 0f, false)
                        touchscreenPointerId = -1
                    }
                }
            }
            true
        }

        setContentView(rootView) // Set SurfaceView as content
    }

    fun setPaused(paused: Boolean) {
        dimView.isVisible = paused
        resumeButton.isVisible = paused
    }

    // Publicly accessible method to get the SurfaceHolder
    fun getSurfaceHolder(): SurfaceHolder = surfaceView.holder
}
