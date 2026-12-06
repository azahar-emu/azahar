// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

package org.citra.citra_emu.xr

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.os.Handler
import android.os.Looper
import android.view.Gravity
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.widget.Button
import android.widget.LinearLayout
import android.widget.TextView
import androidx.fragment.app.DialogFragment
import androidx.fragment.app.Fragment
import androidx.fragment.app.FragmentManager
import androidx.xr.runtime.Session
import androidx.xr.runtime.SessionCreateSuccess
import androidx.xr.runtime.math.FloatSize2d
import androidx.xr.runtime.math.FloatSize3d
import androidx.xr.runtime.math.IntSize2d
import androidx.xr.runtime.math.Pose
import androidx.xr.runtime.math.Quaternion
import androidx.xr.runtime.math.Vector3
import androidx.xr.scenecore.Entity
import androidx.xr.scenecore.ExperimentalSurfaceEntityPixelDimensionsApi
import androidx.xr.scenecore.MovableComponent
import androidx.xr.scenecore.PanelEntity
import androidx.xr.scenecore.ResizableComponent
import androidx.xr.scenecore.ResizeEvent
import androidx.xr.scenecore.SpatialCapability
import androidx.xr.scenecore.SurfaceEntity
import androidx.xr.scenecore.scene
import java.util.function.Consumer
import org.citra.citra_emu.NativeLibrary
import org.citra.citra_emu.R
import org.citra.citra_emu.activities.EmulationActivity
import org.citra.citra_emu.display.ScreenLayout
import org.citra.citra_emu.display.SecondaryDisplayLayout
import org.citra.citra_emu.display.StereoMode
import org.citra.citra_emu.display.StereoWhichDisplay
import org.citra.citra_emu.features.settings.model.BooleanSetting
import org.citra.citra_emu.features.settings.model.CitraSettings
import org.citra.citra_emu.features.settings.model.IntSetting
import org.citra.citra_emu.features.settings.utils.SettingsFile
import org.citra.citra_emu.utils.EmulationMenuSettings
import org.citra.citra_emu.utils.Log

/**
 * Manages native Android XR spatial presentation for Azahar:
 * - Full Space stereoscopic 3D top 3DS screen via Jetpack XR [SurfaceEntity] (Side-by-Side)
 * - Interactive 2D bottom 3DS touchscreen + quick XR control strip via [PanelEntity]
 * - Clean transitions between Full Space (spatial dual-panel) and Home Space (2D panel)
 */
class XrSpatialEmulationManager(private val activity: EmulationActivity) {

    private data class SavedDisplaySettings(
        val screenLayout: Int,
        val enableSecondaryDisplay: Boolean,
        val secondaryDisplayLayout: Int,
        val stereoMode: Int,
        val render3dWhichDisplay: Int
    )

    private var session: Session? = null
    private var xrRootEntity: Entity? = null
    private var topSurfaceEntity: SurfaceEntity? = null
    private var bottomPanelEntity: PanelEntity? = null
    private var bottomSurfaceView: SurfaceView? = null
    private var stereoToggleButton: Button? = null
    private var resolutionButton: Button? = null
    private var depthLabel: TextView? = null
    private var fpsLabel: TextView? = null
    private val fpsHandler = Handler(Looper.getMainLooper())
    private var fpsUpdater: Runnable? = null
    private var currentTopWidthM: Float = TOP_DEFAULT_SIZE_M.width

    private enum class SpaceTarget {
        NONE,
        FULL,
        HOME
    }

    private var savedSettings: SavedDisplaySettings? = null
    private var emulationStarted = false
    private var menuVisible = false
    private val activeDialogs = mutableSetOf<DialogFragment>()
    private var pendingSpaceTarget = SpaceTarget.NONE

    private val dialogLifecycleCallbacks = object : FragmentManager.FragmentLifecycleCallbacks() {
        override fun onFragmentStarted(fm: FragmentManager, f: Fragment) {
            if (f is DialogFragment) {
                activeDialogs.add(f)
                Log.info("[XrSpatial] Dialog started (${f.javaClass.simpleName}), count=${activeDialogs.size}")
                if (isSpatialModeActive) {
                    updateMainPanelVisibility()
                }
            }
        }

        override fun onFragmentStopped(fm: FragmentManager, f: Fragment) {
            if (f is DialogFragment && activeDialogs.remove(f)) {
                Log.info("[XrSpatial] Dialog stopped (${f.javaClass.simpleName}), count=${activeDialogs.size}")
                if (isSpatialModeActive) {
                    updateMainPanelVisibility()
                }
            }
        }

        override fun onFragmentDestroyed(fm: FragmentManager, f: Fragment) {
            if (f is DialogFragment && activeDialogs.remove(f)) {
                if (isSpatialModeActive) {
                    updateMainPanelVisibility()
                }
            }
        }
    }

    @Volatile
    var isSpatialModeActive: Boolean = false
        private set

    private val capabilitiesListener = Consumer<Set<SpatialCapability>> { _ ->
        activity.runOnUiThread {
            evaluateSpatialState()
        }
    }

    private val boundsChangedListener = Consumer<FloatSize3d> { bounds ->
        activity.runOnUiThread {
            Log.info("[XrSpatial] ActivitySpace bounds changed: ${bounds.width}x${bounds.height}x${bounds.depth}")
            evaluateSpatialState()
        }
    }

    private fun isFullSpaceReady(xrSession: Session): Boolean {
        val caps = xrSession.scene.spatialCapabilities
        val hasCaps = caps.contains(SpatialCapability.SPATIAL_3D_CONTENT) &&
            caps.contains(SpatialCapability.SPATIAL_UI)
        val bounds = xrSession.scene.activitySpace.bounds
        return hasCaps && bounds.width.isInfinite() && bounds.height.isInfinite()
    }

    private fun evaluateSpatialState() {
        val xrSession = session ?: return
        if (activity.isFinishing || activity.isDestroyed) return
        val fullSpaceReady = isFullSpaceReady(xrSession)
        Log.info(
            "[XrSpatial] evaluateSpatialState: fullSpaceReady=$fullSpaceReady, " +
                "active=$isSpatialModeActive, pending=$pendingSpaceTarget, " +
                "pref=${EmulationMenuSettings.xrSpatialMode}"
        )
        if (fullSpaceReady) {
            if (pendingSpaceTarget == SpaceTarget.HOME) {
                // Waiting for requestHomeSpace() transition to settle.
                return
            }
            pendingSpaceTarget = SpaceTarget.NONE
            EmulationMenuSettings.xrSpatialMode = true
            if (!isSpatialModeActive) {
                activateSpatialEntities()
            }
        } else {
            if (pendingSpaceTarget == SpaceTarget.FULL) {
                // Waiting for requestFullSpace() transition to settle.
                return
            }
            pendingSpaceTarget = SpaceTarget.NONE
            EmulationMenuSettings.xrSpatialMode = false
            if (isSpatialModeActive) {
                deactivateSpatialEntities(restoreSettings = true)
            }
        }
    }

    fun initialize() {
        if (!XrDeviceUtil.hasSpatialApi(activity)) return
        // If a previous session was killed/crashed while XR settings were active in config.ini,
        // restore the user's 2D settings immediately before starting emulation.
        recoverStaleDisplaySettings()
        applyInitialXrQualityDefaults()
        activity.supportFragmentManager.registerFragmentLifecycleCallbacks(
            dialogLifecycleCallbacks,
            true
        )
        try {
            when (val result = Session.create(activity)) {
                is SessionCreateSuccess -> {
                    val xrSession = result.session
                    session = xrSession
                    xrSession.scene.addSpatialCapabilitiesChangedListener(capabilitiesListener)
                    xrSession.scene.activitySpace.addBoundsChangedListener(boundsChangedListener)
                    xrSession.scene.setSpaceChangedListener { event ->
                        activity.runOnUiThread {
                            xrRootEntity?.setPose(event.recommendedPose)
                            xrRootEntity?.setScale(event.recommendedScale)
                        }
                    }
                    Log.info("[XrSpatial] Jetpack XR Session initialized")
                    activity.onXrSpatialStateChanged(isSpatialModeActive)
                    if (EmulationMenuSettings.xrSpatialMode) {
                        requestSpatialMode()
                    } else if (isFullSpaceReady(xrSession)) {
                        exitSpatialMode()
                    }
                }

                else -> {
                    Log.warning("[XrSpatial] Failed to create XR Session: $result")
                }
            }
        } catch (t: Throwable) {
            Log.warning("[XrSpatial] Jetpack XR unavailable: ${t.message}")
            session = null
        }
    }

    fun isAvailable(): Boolean = session != null

    fun requestSpatialMode() {
        val xrSession = session ?: return
        EmulationMenuSettings.xrSpatialMode = true
        pendingSpaceTarget = SpaceTarget.FULL
        try {
            if (isFullSpaceReady(xrSession)) {
                pendingSpaceTarget = SpaceTarget.NONE
                if (!isSpatialModeActive) {
                    activateSpatialEntities()
                }
            } else {
                xrSession.scene.requestFullSpace()
            }
        } catch (t: Throwable) {
            pendingSpaceTarget = SpaceTarget.NONE
            Log.error("[XrSpatial] Failed to enter Full Space: ${t.message}")
        }
    }

    fun exitSpatialMode() {
        EmulationMenuSettings.xrSpatialMode = false
        pendingSpaceTarget = SpaceTarget.HOME
        deactivateSpatialEntities(restoreSettings = true)
        try {
            val xrSession = session
            if (xrSession != null && isFullSpaceReady(xrSession)) {
                xrSession.scene.requestHomeSpace()
            } else {
                pendingSpaceTarget = SpaceTarget.NONE
            }
        } catch (t: Throwable) {
            pendingSpaceTarget = SpaceTarget.NONE
            Log.warning("[XrSpatial] Failed to request Home Space: ${t.message}")
        }
    }

    fun toggleSpatialMode() {
        if (isSpatialModeActive) {
            exitSpatialMode()
        } else {
            requestSpatialMode()
        }
    }

    fun onEmulationStarted() {
        emulationStarted = true
        if (isSpatialModeActive) {
            updateMainPanelVisibility()
            NativeLibrary.updateFramebuffer(false)
        }
    }

    fun onMenuVisibilityChanged(visible: Boolean) {
        menuVisible = visible
        if (isSpatialModeActive) {
            updateMainPanelVisibility()
        }
    }

    fun getPrimarySurface(): Surface? =
        if (isSpatialModeActive) topSurfaceEntity?.getSurface() else null

    fun onDestroy() {
        runCatching {
            activity.supportFragmentManager.unregisterFragmentLifecycleCallbacks(
                dialogLifecycleCallbacks
            )
        }
        activeDialogs.clear()
        try {
            session?.scene?.removeSpatialCapabilitiesChangedListener(capabilitiesListener)
            session?.scene?.activitySpace?.removeBoundsChangedListener(boundsChangedListener)
            session?.scene?.clearSpaceChangedListener()
        } catch (_: Throwable) {
        }
        deactivateSpatialEntities(restoreSettings = true)
        session = null
    }

    @OptIn(ExperimentalSurfaceEntityPixelDimensionsApi::class)
    private fun activateSpatialEntities() {
        val xrSession = session ?: return
        if (isSpatialModeActive) return

        Log.info("[XrSpatial] Activating stereo 3D top screen + dual spatial bottom panel")
        isSpatialModeActive = true
        pendingSpaceTarget = SpaceTarget.NONE

        // 1. Save current settings and apply optimal XR dual-screen + stereo 3D configuration.
        applyXrDisplaySettings()

        // 2. Prevent SecondaryDisplay's 64x64 HiddenDisplay from hijacking the secondary surface.
        activity.secondaryDisplayManager.xrManagedSecondarySurface = true
        activity.secondaryDisplayManager.releasePresentation()

        // 3. Create a root anchor entity explicitly parented to activitySpace (in SceneCore 1.0.0,
        //    omitting parent on Entity.create defaults to null and leaves the node detached).
        val mainPanelPose = runCatching { xrSession.scene.mainPanelEntity.getPose() }
            .getOrDefault(Pose.Identity)
        val rootEntity = Entity.create(
            session = xrSession,
            name = "AzaharXrRoot",
            pose = mainPanelPose,
            parent = xrSession.scene.activitySpace
        )
        xrRootEntity = rootEntity
        runCatching { xrSession.scene.keyEntity = rootEntity }
        Log.info("[XrSpatial] Root entity created under activitySpace at mainPanelPose=$mainPanelPose")

        // 4. Create the Stereoscopic 3D Top Screen SurfaceEntity (5:3 aspect ratio = 400x240)
        //    with Pentagon hardware supersampling and resolution-matched pixel dimensions.
        val stereoEnabled = EmulationMenuSettings.xrStereoEnabled
        val topStereoMode = if (stereoEnabled) {
            SurfaceEntity.StereoMode.SIDE_BY_SIDE
        } else {
            SurfaceEntity.StereoMode.MONO
        }
        currentTopWidthM = TOP_DEFAULT_SIZE_M.width
        val topPixels = computeTopPixelDimensions(stereoEnabled, currentTopWidthM)

        val topEntity = try {
            SurfaceEntity.create(
                session = xrSession,
                pose = TOP_DEFAULT_POSE,
                shape = SurfaceEntity.Shape.Quad(TOP_DEFAULT_SIZE_M),
                stereoMode = topStereoMode,
                superSampling = SurfaceEntity.SuperSampling.PENTAGON,
                parent = rootEntity
            ).apply {
                setSurfacePixelDimensions(topPixels)
            }
        } catch (t: Throwable) {
            Log.error("[XrSpatial] Failed to create top SurfaceEntity: ${t.message}")
            isSpatialModeActive = false
            rootEntity.parent = null
            xrRootEntity = null
            restoreDisplaySettings()
            activity.secondaryDisplayManager.xrManagedSecondarySurface = false
            activity.secondaryDisplayManager.updateDisplay()
            return
        }
        topSurfaceEntity = topEntity
        Log.info(
            "[XrSpatial] Top SurfaceEntity created: size=${TOP_DEFAULT_SIZE_M.width}x${TOP_DEFAULT_SIZE_M.height}m, " +
                "pixels=${topPixels.width}x${topPixels.height}, stereo=$topStereoMode, pose=$TOP_DEFAULT_POSE"
        )

        attachTopEntityComponents(xrSession, topEntity)

        // 5. Create the Interactive Bottom 3DS Touchscreen + XR Controls PanelEntity (4:3 + bar).
        val bottomView = createBottomPanelView(activity)
        try {
            val bottomEntity = PanelEntity.create(
                session = xrSession,
                view = bottomView,
                pixelDimensions = IntSize2d(BOTTOM_WIDTH_PX, BOTTOM_TOTAL_HEIGHT_PX),
                name = "AzaharBottomScreen",
                pose = BOTTOM_DEFAULT_POSE,
                parent = rootEntity
            ).apply {
                size = BOTTOM_DEFAULT_SIZE_M
                cornerRadius = 0.02f
            }
            bottomPanelEntity = bottomEntity
            attachBottomEntityComponents(xrSession, bottomEntity)
            Log.info(
                "[XrSpatial] Bottom PanelEntity created: size=${BOTTOM_DEFAULT_SIZE_M.width}x${BOTTOM_DEFAULT_SIZE_M.height}m, " +
                    "pose=$BOTTOM_DEFAULT_POSE"
            )
        } catch (t: Throwable) {
            Log.error("[XrSpatial] Failed to create bottom PanelEntity: ${t.message}")
        }

        // 5. Hand off the primary rendering surface to the stereo SurfaceEntity.
        activity.onXrPrimarySurfaceChanged(topEntity.getSurface())
        NativeLibrary.updateFramebuffer(false)

        // 6. Position/hide the MainPanelEntity (re-shown on demand for the in-game menu).
        updateMainPanelVisibility()
        startFpsMonitor()
        activity.onXrSpatialStateChanged(true)
    }

    private fun deactivateSpatialEntities(restoreSettings: Boolean) {
        if (!isSpatialModeActive && topSurfaceEntity == null && bottomPanelEntity == null) {
            return
        }
        Log.info("[XrSpatial] Deactivating XR spatial entities")
        isSpatialModeActive = false
        stopFpsMonitor()

        val oldBottomEntity = bottomPanelEntity
        val oldTopEntity = topSurfaceEntity
        val oldRootEntity = xrRootEntity
        bottomPanelEntity = null
        topSurfaceEntity = null
        xrRootEntity = null
        bottomSurfaceView = null
        stereoToggleButton = null
        resolutionButton = null
        depthLabel = null
        fpsLabel = null

        // 1. Restore MainPanelEntity visibility and settings first so 2D Home Space is ready.
        try {
            session?.scene?.mainPanelEntity?.setEnabled(true)
        } catch (_: Throwable) {
        }

        if (restoreSettings) {
            restoreDisplaySettings()
        }

        // 2. Hand primary surface back to EmulationFragment's live 2D SurfaceView BEFORE detaching
        //    topSurfaceEntity so VulkanPresent can switch surfaces without hitting a dead window.
        if (!activity.isFinishing && !activity.isDestroyed) {
            activity.onXrPrimarySurfaceCleared()
        }

        // 3. Re-attach SecondaryDisplay (HiddenDisplay) so the secondary Vulkan window gets a
        //    fresh surface immediately, rather than waiting on a destroyed bottom PanelEntity.
        NativeLibrary.secondarySurfaceDestroyed()
        activity.secondaryDisplayManager.xrManagedSecondarySurface = false
        if (!activity.isFinishing && !activity.isDestroyed) {
            activity.secondaryDisplayManager.performUpdateDisplay()
            NativeLibrary.updateFramebuffer(NativeLibrary.isPortraitMode())
            activity.onXrSpatialStateChanged(false)
        }

        // 4. Detach XR entities from the scene graph (SceneCore 1.0.0 recommends parent = null
        //    instead of deprecated synchronous dispose()). Keep references alive briefly so any
        //    in-flight Vulkan swapchain frame finishes cleanly before GC reclaims the Surfaces.
        runCatching { oldBottomEntity?.parent = null }
        runCatching { oldTopEntity?.parent = null }
        runCatching { oldRootEntity?.parent = null }
        activity.window?.decorView?.postDelayed({
            // Explicitly keep references until the delayed runnable completes.
            oldBottomEntity.hashCode()
            oldTopEntity.hashCode()
            oldRootEntity.hashCode()
        }, 250L)
    }

    private fun attachTopEntityComponents(xrSession: Session, entity: SurfaceEntity) {
        runCatching {
            val movable = MovableComponent.createSystemMovable(xrSession, false)
            entity.addComponent(movable)
        }.onFailure {
            Log.warning("[XrSpatial] MovableComponent not attached to top SurfaceEntity: ${it.message}")
        }

        runCatching {
            val resizable = ResizableComponent.create(
                xrSession,
                FloatSize3d(0.40f, 0.24f, 0.0f),
                FloatSize3d(2.40f, 1.44f, 0.0f)
            ) { event ->
                if (event.resizeState == ResizeEvent.ResizeState.ONGOING ||
                    event.resizeState == ResizeEvent.ResizeState.END
                ) {
                    val newWidth = event.newSize.width.coerceIn(0.40f, 2.40f)
                    val newHeight = newWidth / TOP_ASPECT_RATIO
                    currentTopWidthM = newWidth
                    entity.shape = SurfaceEntity.Shape.Quad(FloatSize2d(newWidth, newHeight))
                    if (event.resizeState == ResizeEvent.ResizeState.END) {
                        updateTopSurfaceResolution(entity)
                    }
                }
            }
            resizable.isFixedAspectRatioEnabled = true
            resizable.affordanceSize = FloatSize3d(TOP_DEFAULT_SIZE_M.width, TOP_DEFAULT_SIZE_M.height, 0.0f)
            entity.addComponent(resizable)
        }.onFailure {
            Log.warning("[XrSpatial] ResizableComponent not attached to top SurfaceEntity: ${it.message}")
        }
    }

    private fun attachBottomEntityComponents(xrSession: Session, entity: PanelEntity) {
        runCatching {
            val movable = MovableComponent.createSystemMovable(xrSession, false)
            entity.addComponent(movable)
        }.onFailure {
            Log.warning("[XrSpatial] MovableComponent not attached to bottom PanelEntity: ${it.message}")
        }

        runCatching {
            val resizable = ResizableComponent.create(
                xrSession,
                FloatSize3d(0.36f, 0.36f / BOTTOM_PANEL_ASPECT_RATIO, 0.0f),
                FloatSize3d(1.60f, 1.60f / BOTTOM_PANEL_ASPECT_RATIO, 0.0f)
            ) { event ->
                if (event.resizeState == ResizeEvent.ResizeState.ONGOING ||
                    event.resizeState == ResizeEvent.ResizeState.END
                ) {
                    val newWidth = event.newSize.width.coerceIn(0.36f, 1.60f)
                    val newHeight = newWidth / BOTTOM_PANEL_ASPECT_RATIO
                    entity.size = FloatSize2d(newWidth, newHeight)
                }
            }
            resizable.isFixedAspectRatioEnabled = true
            resizable.affordanceSize =
                FloatSize3d(BOTTOM_DEFAULT_SIZE_M.width, BOTTOM_DEFAULT_SIZE_M.height, 0.0f)
            entity.addComponent(resizable)
        }.onFailure {
            Log.warning("[XrSpatial] ResizableComponent not attached to bottom PanelEntity: ${it.message}")
        }
    }

    @SuppressLint("ClickableViewAccessibility")
    private fun createBottomPanelView(context: Context): View {
        val container = XrBottomScreenContainer(context, activity).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(Color.parseColor("#FF101218"))
            isFocusable = true
            isFocusableInTouchMode = true
        }

        val surfaceView = SurfaceView(context).apply {
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                0,
                1f
            )
            holder.setFixedSize(BOTTOM_WIDTH_PX, BOTTOM_SCREEN_HEIGHT_PX)
        }
        bottomSurfaceView = surfaceView

        surfaceView.holder.addCallback(object : SurfaceHolder.Callback {
            override fun surfaceCreated(holder: SurfaceHolder) {
                Log.debug("[XrSpatial] Bottom SurfaceView created")
            }

            override fun surfaceChanged(
                holder: SurfaceHolder,
                format: Int,
                width: Int,
                height: Int
            ) {
                if (!isSpatialModeActive) return
                Log.info("[XrSpatial] Bottom SurfaceView changed: ${width}x$height")
                val surface = holder.surface
                if (surface != null && surface.isValid) {
                    NativeLibrary.secondarySurfaceChanged(surface)
                    NativeLibrary.updateFramebuffer(false)
                }
            }

            override fun surfaceDestroyed(holder: SurfaceHolder) {
                if (isSpatialModeActive) {
                    NativeLibrary.secondarySurfaceDestroyed()
                }
            }
        })

        var touchscreenPointerId = -1
        surfaceView.setOnTouchListener { view, event ->
            if (event.actionMasked == MotionEvent.ACTION_DOWN) {
                view.requestUnbufferedDispatch(event)
            }

            val frame = surfaceView.holder.surfaceFrame
            val scaleX = if (view.width > 0 && frame.width() > 0) {
                frame.width().toFloat() / view.width
            } else {
                1f
            }
            val scaleY = if (view.height > 0 && frame.height() > 0) {
                frame.height().toFloat() / view.height
            } else {
                1f
            }

            val pointerIndex = event.actionIndex
            val pointerId = event.getPointerId(pointerIndex)
            when (event.actionMasked) {
                MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                    if (touchscreenPointerId == -1) {
                        touchscreenPointerId = pointerId
                        NativeLibrary.onSecondaryTouchEvent(
                            event.getX(pointerIndex) * scaleX,
                            event.getY(pointerIndex) * scaleY,
                            true
                        )
                    }
                }

                MotionEvent.ACTION_MOVE -> {
                    val index = event.findPointerIndex(touchscreenPointerId)
                    if (index != -1) {
                        NativeLibrary.onSecondaryTouchMoved(
                            event.getX(index) * scaleX,
                            event.getY(index) * scaleY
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

        // Sleek bottom control bar for XR-specific actions (menu, stereo 3D toggle, depth, recenter, 2D)
        val controlBar = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER
            setPadding(16, 10, 16, 10)
            setBackgroundColor(Color.parseColor("#FF181C26"))
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                BOTTOM_CONTROL_BAR_HEIGHT_PX
            )
        }

        val menuBtn = createControlButton(context, context.getString(R.string.xr_menu)) {
            toggleInGameMenuPanel()
        }

        val stereoBtn = createControlButton(
            context,
            if (EmulationMenuSettings.xrStereoEnabled) {
                context.getString(R.string.xr_stereo_on)
            } else {
                context.getString(R.string.xr_stereo_off)
            }
        ) {
            toggleStereo3d()
        }
        stereoToggleButton = stereoBtn

        val resBtn = createControlButton(
            context,
            formatResolutionLabel(CitraSettings.activeSettings.get(IntSetting.RESOLUTION_FACTOR))
        ) {
            cycleResolutionFactor()
        }
        resolutionButton = resBtn

        val depthMinusBtn = createControlButton(context, "-") {
            adjustStereoDepth(-10)
        }

        val depthText = TextView(context).apply {
            text = context.getString(
                R.string.xr_depth_format,
                CitraSettings.activeSettings.get(IntSetting.STEREOSCOPIC_3D_DEPTH)
            )
            setTextColor(Color.WHITE)
            textSize = 15f
            gravity = Gravity.CENTER
            setPadding(14, 0, 14, 0)
        }
        depthLabel = depthText

        val depthPlusBtn = createControlButton(context, "+") {
            adjustStereoDepth(10)
        }

        val recenterBtn = createControlButton(context, context.getString(R.string.xr_recenter)) {
            recenterPanels()
        }

        val exitBtn = createControlButton(context, context.getString(R.string.xr_2d_panel)) {
            // Defer outside the bottom panel's own click dispatch before detaching it.
            activity.window?.decorView?.post { exitSpatialMode() }
        }

        val fpsText = TextView(context).apply {
            text = context.getString(R.string.xr_fps_idle)
            setTextColor(Color.parseColor("#FFB0BAC9"))
            textSize = 12f
            typeface = Typeface.MONOSPACE
            isSingleLine = true
            gravity = Gravity.CENTER
            setPadding(12, 8, 12, 8)
            background = GradientDrawable().apply {
                setColor(Color.parseColor("#FF10131C"))
                cornerRadius = 20f
            }
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply {
                setMargins(6, 0, 6, 0)
            }
        }
        fpsLabel = fpsText

        controlBar.addView(menuBtn)
        controlBar.addView(stereoBtn)
        controlBar.addView(resBtn)
        controlBar.addView(depthMinusBtn)
        controlBar.addView(depthText)
        controlBar.addView(depthPlusBtn)
        controlBar.addView(recenterBtn)
        controlBar.addView(exitBtn)
        controlBar.addView(fpsText)

        container.addView(surfaceView)
        container.addView(controlBar)
        return container
    }

    private fun createControlButton(
        context: Context,
        label: String,
        onClick: () -> Unit
    ): Button = Button(context).apply {
        text = label
        isAllCaps = false
        isSingleLine = true
        setTextColor(Color.WHITE)
        textSize = 12.5f
        minimumWidth = 0
        minWidth = 0
        minimumHeight = 0
        minHeight = 0
        setPadding(16, 10, 16, 10)
        background = GradientDrawable().apply {
            setColor(Color.parseColor("#FF2A3142"))
            cornerRadius = 24f
        }
        layoutParams = LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.WRAP_CONTENT,
            LinearLayout.LayoutParams.WRAP_CONTENT
        ).apply {
            setMargins(5, 0, 5, 0)
        }
        setOnClickListener { onClick() }
    }

    private fun startFpsMonitor() {
        stopFpsMonitor()
        val runnable = object : Runnable {
            override fun run() {
                if (!isSpatialModeActive || activity.isFinishing || activity.isDestroyed) {
                    return
                }
                val label = fpsLabel
                if (label != null && NativeLibrary.isRunning()) {
                    val stats = NativeLibrary.getPerfStats()
                    val fps = if (stats.size > 1) (stats[1] + 0.5).toInt() else 0
                    val speed = if (stats.size > 2) (stats[2] * 100.0 + 0.5).toInt() else 0
                    if (fps > 0) {
                        label.text = activity.getString(R.string.xr_fps_format, fps, speed)
                        val color = when {
                            speed >= 95 -> "#FF8BE9A0"
                            speed >= 75 -> "#FFFFD166"
                            else -> "#FFFF7B7B"
                        }
                        label.setTextColor(Color.parseColor(color))
                    } else {
                        label.text = activity.getString(R.string.xr_fps_idle)
                        label.setTextColor(Color.parseColor("#FFB0BAC9"))
                    }
                }
                fpsHandler.postDelayed(this, FPS_UPDATE_INTERVAL_MS)
            }
        }
        fpsUpdater = runnable
        fpsHandler.post(runnable)
    }

    private fun stopFpsMonitor() {
        fpsUpdater?.let { fpsHandler.removeCallbacks(it) }
        fpsUpdater = null
    }

    private fun toggleInGameMenuPanel() {
        val nextVisible = !menuVisible
        menuVisible = nextVisible
        updateMainPanelVisibility()
        if (nextVisible) {
            activity.openInGameDrawer()
        } else {
            activity.closeInGameDrawer()
        }
    }

    @OptIn(ExperimentalSurfaceEntityPixelDimensionsApi::class)
    private fun toggleStereo3d() {
        val topEntity = topSurfaceEntity ?: return
        val newEnabled = !EmulationMenuSettings.xrStereoEnabled
        EmulationMenuSettings.xrStereoEnabled = newEnabled

        topEntity.stereoMode = if (newEnabled) {
            SurfaceEntity.StereoMode.SIDE_BY_SIDE
        } else {
            SurfaceEntity.StereoMode.MONO
        }
        topEntity.setSurfacePixelDimensions(
            computeTopPixelDimensions(newEnabled, currentTopWidthM)
        )

        val settings = CitraSettings.activeSettings
        settings.setByCurrentState(
            IntSetting.STEREOSCOPIC_3D_MODE,
            StereoMode.SIDE_BY_SIDE_FULL.int
        )
        settings.setByCurrentState(
            IntSetting.RENDER_3D_WHICH_DISPLAY,
            if (newEnabled) StereoWhichDisplay.PRIMARY_ONLY.int else StereoWhichDisplay.NONE.int
        )
        SettingsFile.saveSetting(IntSetting.STEREOSCOPIC_3D_MODE, settings)
        SettingsFile.saveSetting(IntSetting.RENDER_3D_WHICH_DISPLAY, settings)
        NativeLibrary.reloadSettings()
        NativeLibrary.surfaceChanged(topEntity.getSurface())
        NativeLibrary.updateFramebuffer(false)

        stereoToggleButton?.text = if (newEnabled) {
            activity.getString(R.string.xr_stereo_on)
        } else {
            activity.getString(R.string.xr_stereo_off)
        }
    }

    private fun formatResolutionLabel(factor: Int): String {
        val displayFactor = if (factor <= 0) DEFAULT_XR_RESOLUTION_FACTOR else factor
        return activity.getString(R.string.xr_res_format, displayFactor)
    }

    private fun computeTopPixelDimensions(stereoEnabled: Boolean, widthMeters: Float): IntSize2d {
        val configured = CitraSettings.activeSettings.get(IntSetting.RESOLUTION_FACTOR)
        val baseScale = if (configured <= 0) DEFAULT_XR_RESOLUTION_FACTOR else configured
        // When enlarged beyond ~1.1m wide, allow up to 5x (2000x1200 per eye) for razor-sharp
        // presentation on high-density XR displays; otherwise match the internal render scale
        // (floored at 3x so UI/upscaled textures stay crisp).
        val resizeBonus = if (widthMeters >= LARGE_PANEL_WIDTH_THRESHOLD_M) 1 else 0
        val scale = (baseScale + resizeBonus).coerceIn(MIN_TOP_SURFACE_SCALE, MAX_TOP_SURFACE_SCALE)
        val perEyeWidth = NATIVE_TOP_WIDTH_PX * scale
        val height = NATIVE_TOP_HEIGHT_PX * scale
        val width = if (stereoEnabled) perEyeWidth * 2 else perEyeWidth
        return IntSize2d(width, height)
    }

    @OptIn(ExperimentalSurfaceEntityPixelDimensionsApi::class)
    private fun updateTopSurfaceResolution(entity: SurfaceEntity) {
        val newPixels = computeTopPixelDimensions(EmulationMenuSettings.xrStereoEnabled, currentTopWidthM)
        entity.setSurfacePixelDimensions(newPixels)
        NativeLibrary.surfaceChanged(entity.getSurface())
        NativeLibrary.updateFramebuffer(false)
        Log.info(
            "[XrSpatial] Updated top SurfaceEntity pixels to ${newPixels.width}x${newPixels.height} " +
                "(width=${currentTopWidthM}m)"
        )
    }

    @OptIn(ExperimentalSurfaceEntityPixelDimensionsApi::class)
    private fun cycleResolutionFactor() {
        val settings = CitraSettings.activeSettings
        val current = settings.get(IntSetting.RESOLUTION_FACTOR)
        val next = when (current) {
            2 -> 3
            3 -> 4
            4 -> 5
            else -> 2
        }
        settings.setByCurrentState(IntSetting.RESOLUTION_FACTOR, next)
        SettingsFile.saveSetting(IntSetting.RESOLUTION_FACTOR, settings)
        NativeLibrary.reloadSettings()
        resolutionButton?.text = formatResolutionLabel(next)
        topSurfaceEntity?.let { updateTopSurfaceResolution(it) }
    }

    private fun applyInitialXrQualityDefaults() {
        if (EmulationMenuSettings.xrQualityDefaultsApplied) return
        val settings = CitraSettings.activeSettings
        var changed = false

        if (settings.get(IntSetting.RESOLUTION_FACTOR) == 1) {
            settings.setByCurrentState(IntSetting.RESOLUTION_FACTOR, DEFAULT_XR_RESOLUTION_FACTOR)
            SettingsFile.saveSetting(IntSetting.RESOLUTION_FACTOR, settings)
            changed = true
        }
        if (!settings.get(BooleanSetting.ENABLE_AUDIO_STRETCHING)) {
            settings.setByCurrentState(BooleanSetting.ENABLE_AUDIO_STRETCHING, true)
            SettingsFile.saveSetting(BooleanSetting.ENABLE_AUDIO_STRETCHING, settings)
            changed = true
        }

        EmulationMenuSettings.xrQualityDefaultsApplied = true
        if (changed) {
            Log.info(
                "[XrSpatial] Applied XR high-res defaults: res=${DEFAULT_XR_RESOLUTION_FACTOR}x, " +
                    "audioStretching=true"
            )
            NativeLibrary.reloadSettings()
        }
    }

    private fun adjustStereoDepth(delta: Int) {
        val settings = CitraSettings.activeSettings
        val current = settings.get(IntSetting.STEREOSCOPIC_3D_DEPTH)
        val updated = (current + delta).coerceIn(0, 100)
        settings.setByCurrentState(IntSetting.STEREOSCOPIC_3D_DEPTH, updated)
        SettingsFile.saveSetting(IntSetting.STEREOSCOPIC_3D_DEPTH, settings)
        NativeLibrary.reloadSettings()
        depthLabel?.text = activity.getString(R.string.xr_depth_format, updated)
    }

    private fun recenterPanels() {
        xrRootEntity?.apply {
            setPose(Pose.Identity)
            setScale(1.0f)
        }
        currentTopWidthM = TOP_DEFAULT_SIZE_M.width
        topSurfaceEntity?.apply {
            setPose(TOP_DEFAULT_POSE)
            shape = SurfaceEntity.Shape.Quad(TOP_DEFAULT_SIZE_M)
            updateTopSurfaceResolution(this)
        }
        bottomPanelEntity?.apply {
            setPose(BOTTOM_DEFAULT_POSE)
            size = BOTTOM_DEFAULT_SIZE_M
        }
        if (menuVisible) {
            runCatching {
                session?.scene?.mainPanelEntity?.setPose(MENU_PANEL_POSE)
            }
        }
    }

    private fun updateMainPanelVisibility() {
        val mainPanel = session?.scene?.mainPanelEntity ?: return
        val hasDialog = activeDialogs.isNotEmpty()
        val shouldShowMainPanel = !emulationStarted || menuVisible || hasDialog
        runCatching {
            mainPanel.setEnabled(shouldShowMainPanel)
            if (shouldShowMainPanel) {
                when {
                    hasDialog -> mainPanel.setPose(DIALOG_PANEL_POSE)
                    menuVisible -> mainPanel.setPose(MENU_PANEL_POSE)
                }
            }
        }
    }

    private fun recoverStaleDisplaySettings() {
        val settings = CitraSettings.activeSettings
        if (EmulationMenuSettings.xrHasSavedDisplaySettings) {
            Log.info("[XrSpatial] Recovering 2D display settings from previous XR session")
            savedSettings = SavedDisplaySettings(
                screenLayout = EmulationMenuSettings.xrSavedScreenLayout,
                enableSecondaryDisplay = EmulationMenuSettings.xrSavedEnableSecondaryDisplay,
                secondaryDisplayLayout = EmulationMenuSettings.xrSavedSecondaryDisplayLayout,
                stereoMode = EmulationMenuSettings.xrSavedStereoMode,
                render3dWhichDisplay = EmulationMenuSettings.xrSavedRender3dWhichDisplay
            )
            restoreDisplaySettings()
            return
        }
        // Guard against an older build that left XR-only SBS settings in config.ini without a backup.
        if (settings.get(IntSetting.SCREEN_LAYOUT) == ScreenLayout.SINGLE_SCREEN.int &&
            settings.get(IntSetting.STEREOSCOPIC_3D_MODE) == StereoMode.SIDE_BY_SIDE_FULL.int &&
            settings.get(IntSetting.RENDER_3D_WHICH_DISPLAY) == StereoWhichDisplay.PRIMARY_ONLY.int
        ) {
            Log.info("[XrSpatial] Cleaning up leftover XR stereo settings in config.ini")
            settings.setByCurrentState(IntSetting.SCREEN_LAYOUT, ScreenLayout.LARGE_SCREEN.int)
            settings.setByCurrentState(BooleanSetting.ENABLE_SECONDARY_DISPLAY, false)
            settings.setByCurrentState(IntSetting.STEREOSCOPIC_3D_MODE, StereoMode.OFF.int)
            settings.setByCurrentState(
                IntSetting.RENDER_3D_WHICH_DISPLAY,
                StereoWhichDisplay.NONE.int
            )
            SettingsFile.saveSetting(IntSetting.SCREEN_LAYOUT, settings)
            SettingsFile.saveSetting(BooleanSetting.ENABLE_SECONDARY_DISPLAY, settings)
            SettingsFile.saveSetting(IntSetting.STEREOSCOPIC_3D_MODE, settings)
            SettingsFile.saveSetting(IntSetting.RENDER_3D_WHICH_DISPLAY, settings)
            NativeLibrary.reloadSettings()
        }
    }

    private fun applyXrDisplaySettings() {
        val settings = CitraSettings.activeSettings
        if (savedSettings == null) {
            val backup = if (EmulationMenuSettings.xrHasSavedDisplaySettings) {
                SavedDisplaySettings(
                    screenLayout = EmulationMenuSettings.xrSavedScreenLayout,
                    enableSecondaryDisplay = EmulationMenuSettings.xrSavedEnableSecondaryDisplay,
                    secondaryDisplayLayout = EmulationMenuSettings.xrSavedSecondaryDisplayLayout,
                    stereoMode = EmulationMenuSettings.xrSavedStereoMode,
                    render3dWhichDisplay = EmulationMenuSettings.xrSavedRender3dWhichDisplay
                )
            } else {
                SavedDisplaySettings(
                    screenLayout = settings.get(IntSetting.SCREEN_LAYOUT),
                    enableSecondaryDisplay = settings.get(BooleanSetting.ENABLE_SECONDARY_DISPLAY),
                    secondaryDisplayLayout = settings.get(IntSetting.SECONDARY_DISPLAY_LAYOUT),
                    stereoMode = settings.get(IntSetting.STEREOSCOPIC_3D_MODE),
                    render3dWhichDisplay = settings.get(IntSetting.RENDER_3D_WHICH_DISPLAY)
                ).also {
                    EmulationMenuSettings.xrSavedScreenLayout = it.screenLayout
                    EmulationMenuSettings.xrSavedEnableSecondaryDisplay = it.enableSecondaryDisplay
                    EmulationMenuSettings.xrSavedSecondaryDisplayLayout = it.secondaryDisplayLayout
                    EmulationMenuSettings.xrSavedStereoMode = it.stereoMode
                    EmulationMenuSettings.xrSavedRender3dWhichDisplay = it.render3dWhichDisplay
                    EmulationMenuSettings.xrHasSavedDisplaySettings = true
                }
            }
            savedSettings = backup
        }

        val stereoEnabled = EmulationMenuSettings.xrStereoEnabled
        settings.setByCurrentState(IntSetting.SCREEN_LAYOUT, ScreenLayout.SINGLE_SCREEN.int)
        settings.setByCurrentState(BooleanSetting.ENABLE_SECONDARY_DISPLAY, true)
        settings.setByCurrentState(
            IntSetting.SECONDARY_DISPLAY_LAYOUT,
            SecondaryDisplayLayout.BOTTOM_SCREEN.int
        )
        settings.setByCurrentState(
            IntSetting.STEREOSCOPIC_3D_MODE,
            StereoMode.SIDE_BY_SIDE_FULL.int
        )
        settings.setByCurrentState(
            IntSetting.RENDER_3D_WHICH_DISPLAY,
            if (stereoEnabled) StereoWhichDisplay.PRIMARY_ONLY.int else StereoWhichDisplay.NONE.int
        )

        // Ensure stereoscopic 3D has a comfortable visible depth by default when entering XR 3D.
        if (stereoEnabled && settings.get(IntSetting.STEREOSCOPIC_3D_DEPTH) == 0) {
            settings.setByCurrentState(IntSetting.STEREOSCOPIC_3D_DEPTH, DEFAULT_XR_STEREO_DEPTH)
            SettingsFile.saveSetting(IntSetting.STEREOSCOPIC_3D_DEPTH, settings)
        }

        SettingsFile.saveSetting(IntSetting.SCREEN_LAYOUT, settings)
        SettingsFile.saveSetting(BooleanSetting.ENABLE_SECONDARY_DISPLAY, settings)
        SettingsFile.saveSetting(IntSetting.SECONDARY_DISPLAY_LAYOUT, settings)
        SettingsFile.saveSetting(IntSetting.STEREOSCOPIC_3D_MODE, settings)
        SettingsFile.saveSetting(IntSetting.RENDER_3D_WHICH_DISPLAY, settings)
        NativeLibrary.reloadSettings()
    }

    private fun restoreDisplaySettings() {
        val prev = savedSettings ?: return
        savedSettings = null
        EmulationMenuSettings.xrHasSavedDisplaySettings = false
        val settings = CitraSettings.activeSettings
        settings.setByCurrentState(IntSetting.SCREEN_LAYOUT, prev.screenLayout)
        settings.setByCurrentState(
            BooleanSetting.ENABLE_SECONDARY_DISPLAY,
            prev.enableSecondaryDisplay
        )
        settings.setByCurrentState(IntSetting.SECONDARY_DISPLAY_LAYOUT, prev.secondaryDisplayLayout)
        settings.setByCurrentState(IntSetting.STEREOSCOPIC_3D_MODE, prev.stereoMode)
        settings.setByCurrentState(IntSetting.RENDER_3D_WHICH_DISPLAY, prev.render3dWhichDisplay)

        SettingsFile.saveSetting(IntSetting.SCREEN_LAYOUT, settings)
        SettingsFile.saveSetting(BooleanSetting.ENABLE_SECONDARY_DISPLAY, settings)
        SettingsFile.saveSetting(IntSetting.SECONDARY_DISPLAY_LAYOUT, settings)
        SettingsFile.saveSetting(IntSetting.STEREOSCOPIC_3D_MODE, settings)
        SettingsFile.saveSetting(IntSetting.RENDER_3D_WHICH_DISPLAY, settings)
        NativeLibrary.reloadSettings()
    }

    /**
     * Forwards gamepad key and joystick events from the Bottom Screen spatial PanelEntity
     * straight to [EmulationActivity] so controllers keep working regardless of panel focus.
     */
    private class XrBottomScreenContainer(
        context: Context,
        private val activity: EmulationActivity
    ) : LinearLayout(context) {
        override fun dispatchKeyEvent(event: KeyEvent): Boolean {
            if (activity.dispatchKeyEvent(event)) {
                return true
            }
            return super.dispatchKeyEvent(event)
        }

        override fun dispatchGenericMotionEvent(event: MotionEvent): Boolean {
            if (activity.dispatchGenericMotionEvent(event)) {
                return true
            }
            return super.dispatchGenericMotionEvent(event)
        }
    }

    companion object {
        // 3DS top screen native is 400x240 (5:3). Scale dynamically up to 5x (2000x1200 per eye).
        private const val NATIVE_TOP_WIDTH_PX = 400
        private const val NATIVE_TOP_HEIGHT_PX = 240
        private const val MIN_TOP_SURFACE_SCALE = 3
        private const val MAX_TOP_SURFACE_SCALE = 5
        private const val DEFAULT_XR_RESOLUTION_FACTOR = 4
        private const val LARGE_PANEL_WIDTH_THRESHOLD_M = 1.10f
        private const val TOP_ASPECT_RATIO = 400f / 240f

        // 3DS bottom screen native is 320x240 (4:3). 4x scale = 1280x960 + 128px control strip.
        private const val BOTTOM_WIDTH_PX = 1280
        private const val BOTTOM_SCREEN_HEIGHT_PX = 960
        private const val BOTTOM_CONTROL_BAR_HEIGHT_PX = 128
        private const val BOTTOM_TOTAL_HEIGHT_PX =
            BOTTOM_SCREEN_HEIGHT_PX + BOTTOM_CONTROL_BAR_HEIGHT_PX
        private const val BOTTOM_PANEL_ASPECT_RATIO =
            BOTTOM_WIDTH_PX.toFloat() / BOTTOM_TOTAL_HEIGHT_PX.toFloat()

        private const val DEFAULT_XR_STEREO_DEPTH = 50
        private const val FPS_UPDATE_INTERVAL_MS = 1000L

        // Sized to fit both 3DS screens + control bar comfortably inside XR glasses vertical FOV
        // (~35 deg at ~1.6m = ~1.0m vertical span) while remaining freely resizable up to 2.4m.
        private val TOP_DEFAULT_SIZE_M = FloatSize2d(0.68f, 0.68f / TOP_ASPECT_RATIO)
        private val BOTTOM_DEFAULT_SIZE_M = FloatSize2d(0.36f, 0.36f / BOTTOM_PANEL_ASPECT_RATIO)

        // ActivitySpace origin is already placed in front of the user (~1.5-1.65m away).
        // Position both screens relative to the MainPanel viewing plane (z ~ 0).
        private val TOP_DEFAULT_POSE = Pose(Vector3(0.0f, 0.17f, 0.0f))
        private val BOTTOM_DEFAULT_POSE = Pose(
            Vector3(0.0f, -0.21f, 0.06f),
            Quaternion.fromEulerAngles(-12.0f, 0.0f, 0.0f)
        )
        private val MENU_PANEL_POSE = Pose(
            Vector3(-0.56f, 0.02f, 0.05f),
            Quaternion.fromEulerAngles(0.0f, 15.0f, 0.0f)
        )
        private val DIALOG_PANEL_POSE = Pose(Vector3(0.0f, 0.0f, 0.14f))
    }
}
