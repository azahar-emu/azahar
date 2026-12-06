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
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast
import androidx.fragment.app.DialogFragment
import androidx.fragment.app.Fragment
import androidx.fragment.app.FragmentManager
import androidx.lifecycle.lifecycleScope
import androidx.xr.runtime.Session
import androidx.xr.runtime.SessionCreateSuccess
import androidx.xr.runtime.math.FloatSize2d
import androidx.xr.runtime.math.FloatSize3d
import androidx.xr.runtime.math.IntSize2d
import androidx.xr.runtime.math.Pose
import androidx.xr.runtime.math.Quaternion
import androidx.xr.runtime.math.Ray
import androidx.xr.runtime.math.Vector3
import androidx.xr.scenecore.Entity
import androidx.xr.scenecore.EntityMoveListener
import androidx.xr.scenecore.ExperimentalSurfaceEntityPixelDimensionsApi
import androidx.xr.scenecore.MovableComponent
import androidx.xr.scenecore.PanelEntity
import androidx.xr.scenecore.ResizableComponent
import androidx.xr.scenecore.ResizeEvent
import androidx.xr.scenecore.SpatialCapability
import androidx.xr.scenecore.SpatialEnvironment
import androidx.xr.scenecore.SurfaceEntity
import androidx.xr.scenecore.scene
import java.util.function.Consumer
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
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
    private var primaryControlBar: LinearLayout? = null
    private var toolsTray: LinearLayout? = null
    private var collapsedPill: Button? = null
    private var stereoToggleButton: Button? = null
    private var resolutionButton: Button? = null
    private var depthLabel: TextView? = null
    private var fpsLabel: TextView? = null
    private var layoutButton: Button? = null
    private var dimmerButton: Button? = null
    private val uiHandler = Handler(Looper.getMainLooper())
    private var fpsUpdater: Runnable? = null
    private var idleDimRunnable: Runnable? = null
    private var currentTopWidthM: Float = TOP_DEFAULT_SIZE_M.width
    private var currentBottomWidthM: Float = BOTTOM_DEFAULT_SIZE_M.width
    private var toolsTrayVisible = false
    private var stripCollapsed = false
    private var perGameProfileApplied = false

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
        activity.lifecycleScope.launch {
            try {
                when (
                    val result = Session.create(
                        context = activity,
                        coroutineContext = Dispatchers.Main,
                        lifecycleOwner = activity
                    )
                ) {
                    is SessionCreateSuccess -> {
                        if (activity.isFinishing || activity.isDestroyed) return@launch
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
        applyPerGameXrProfile()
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
        //    with Pentagon hardware supersampling, subtle cinema edge feathering, and
        //    restored custom pose/size (or active preset default).
        val stereoEnabled = EmulationMenuSettings.xrStereoEnabled
        val topStereoMode = if (stereoEnabled) {
            SurfaceEntity.StereoMode.SIDE_BY_SIDE
        } else {
            SurfaceEntity.StereoMode.MONO
        }
        val (initialTopPose, initialTopWidth) = resolveInitialTopLayout()
        currentTopWidthM = initialTopWidth
        val initialTopSize = FloatSize2d(initialTopWidth, initialTopWidth / TOP_ASPECT_RATIO)
        val topPixels = computeTopPixelDimensions(stereoEnabled, currentTopWidthM)

        val topEntity = try {
            SurfaceEntity.create(
                session = xrSession,
                pose = initialTopPose,
                shape = SurfaceEntity.Shape.Quad(initialTopSize),
                stereoMode = topStereoMode,
                superSampling = SurfaceEntity.SuperSampling.PENTAGON,
                parent = rootEntity
            ).apply {
                setSurfacePixelDimensions(topPixels)
                edgeFeatheringParams = SurfaceEntity.EdgeFeatheringParams.RectangleFeather(
                    EDGE_FEATHER_LR,
                    EDGE_FEATHER_TB
                )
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
            "[XrSpatial] Top SurfaceEntity created: size=${initialTopSize.width}x${initialTopSize.height}m, " +
                "pixels=${topPixels.width}x${topPixels.height}, stereo=$topStereoMode, pose=$initialTopPose"
        )

        attachTopEntityComponents(xrSession, topEntity, initialTopSize)

        // 5. Create the Interactive Bottom 3DS Touchscreen + XR Controls PanelEntity (4:3 + bar).
        val (initialBottomPose, initialBottomWidth) = resolveInitialBottomLayout()
        currentBottomWidthM = initialBottomWidth
        val initialBottomSize =
            FloatSize2d(initialBottomWidth, initialBottomWidth / BOTTOM_PANEL_ASPECT_RATIO)
        val bottomView = createBottomPanelView(activity)
        try {
            val bottomEntity = PanelEntity.create(
                session = xrSession,
                view = bottomView,
                pixelDimensions = IntSize2d(BOTTOM_WIDTH_PX, BOTTOM_TOTAL_HEIGHT_PX),
                name = "AzaharBottomScreen",
                pose = initialBottomPose,
                parent = rootEntity
            ).apply {
                size = initialBottomSize
                cornerRadius = 0.02f
            }
            bottomPanelEntity = bottomEntity
            attachBottomEntityComponents(xrSession, bottomEntity, initialBottomSize)
            Log.info(
                "[XrSpatial] Bottom PanelEntity created: size=${initialBottomSize.width}x${initialBottomSize.height}m, " +
                    "pose=$initialBottomPose"
            )
        } catch (t: Throwable) {
            Log.error("[XrSpatial] Failed to create bottom PanelEntity: ${t.message}")
        }

        // 6. Apply Theater passthrough dimming preference and hand off the primary surface.
        applyPassthroughMode(EmulationMenuSettings.xrPassthroughMode)
        activity.onXrPrimarySurfaceChanged(topEntity.getSurface())
        NativeLibrary.updateFramebuffer(false)

        // 7. Position/hide the MainPanelEntity and start live FPS + auto-dim monitoring.
        if (emulationStarted) {
            applyPerGameXrProfile()
        }
        updateMainPanelVisibility()
        startFpsMonitor()
        resetIdleDimTimer()
        activity.onXrSpatialStateChanged(true)
    }

    private fun deactivateSpatialEntities(restoreSettings: Boolean) {
        if (!isSpatialModeActive && topSurfaceEntity == null && bottomPanelEntity == null) {
            return
        }
        Log.info("[XrSpatial] Deactivating XR spatial entities")
        isSpatialModeActive = false
        stopFpsMonitor()
        cancelIdleDimTimer()
        toolsTrayVisible = false
        stripCollapsed = false

        val oldBottomEntity = bottomPanelEntity
        val oldTopEntity = topSurfaceEntity
        val oldRootEntity = xrRootEntity
        bottomPanelEntity = null
        topSurfaceEntity = null
        xrRootEntity = null
        bottomSurfaceView = null
        primaryControlBar = null
        toolsTray = null
        collapsedPill = null
        stereoToggleButton = null
        resolutionButton = null
        depthLabel = null
        fpsLabel = null
        layoutButton = null
        dimmerButton = null

        // Restore full passthrough opacity when leaving spatial mode.
        runCatching {
            session?.scene?.spatialEnvironment?.preferredPassthroughOpacity =
                SpatialEnvironment.NO_PASSTHROUGH_OPACITY_PREFERENCE
        }

        // 1. Restore MainPanelEntity visibility, default scale, and settings first so 2D Home Space is ready.
        try {
            session?.scene?.mainPanelEntity?.apply {
                setScale(1.0f)
                setEnabled(true)
            }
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

    private fun attachTopEntityComponents(
        xrSession: Session,
        entity: SurfaceEntity,
        initialSize: FloatSize2d
    ) {
        runCatching {
            val movable = MovableComponent.createSystemMovable(xrSession, false)
            movable.addMoveListener(object : EntityMoveListener {
                override fun onMoveEnd(
                    entity: Entity,
                    finalInputRay: Ray,
                    finalPose: Pose,
                    finalScale: Float,
                    updatedParent: Entity?
                ) {
                    persistTopLayout(finalPose, currentTopWidthM)
                }
            })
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
                        persistTopLayout(entity.getPose(), newWidth)
                    }
                }
            }
            resizable.isFixedAspectRatioEnabled = true
            resizable.affordanceSize = FloatSize3d(initialSize.width, initialSize.height, 0.0f)
            entity.addComponent(resizable)
        }.onFailure {
            Log.warning("[XrSpatial] ResizableComponent not attached to top SurfaceEntity: ${it.message}")
        }
    }

    private fun attachBottomEntityComponents(
        xrSession: Session,
        entity: PanelEntity,
        initialSize: FloatSize2d
    ) {
        runCatching {
            val movable = MovableComponent.createSystemMovable(xrSession, false)
            movable.addMoveListener(object : EntityMoveListener {
                override fun onMoveEnd(
                    entity: Entity,
                    finalInputRay: Ray,
                    finalPose: Pose,
                    finalScale: Float,
                    updatedParent: Entity?
                ) {
                    persistBottomLayout(finalPose, currentBottomWidthM)
                }
            })
            entity.addComponent(movable)
        }.onFailure {
            Log.warning("[XrSpatial] MovableComponent not attached to bottom PanelEntity: ${it.message}")
        }

        runCatching {
            val resizable = ResizableComponent.create(
                xrSession,
                FloatSize3d(0.26f, 0.26f / BOTTOM_PANEL_ASPECT_RATIO, 0.0f),
                FloatSize3d(1.60f, 1.60f / BOTTOM_PANEL_ASPECT_RATIO, 0.0f)
            ) { event ->
                if (event.resizeState == ResizeEvent.ResizeState.ONGOING ||
                    event.resizeState == ResizeEvent.ResizeState.END
                ) {
                    val newWidth = event.newSize.width.coerceIn(0.26f, 1.60f)
                    val newHeight = newWidth / BOTTOM_PANEL_ASPECT_RATIO
                    currentBottomWidthM = newWidth
                    entity.size = FloatSize2d(newWidth, newHeight)
                    if (event.resizeState == ResizeEvent.ResizeState.END) {
                        persistBottomLayout(entity.getPose(), newWidth)
                    }
                }
            }
            resizable.isFixedAspectRatioEnabled = true
            resizable.affordanceSize = FloatSize3d(initialSize.width, initialSize.height, 0.0f)
            entity.addComponent(resizable)
        }.onFailure {
            Log.warning("[XrSpatial] ResizableComponent not attached to bottom PanelEntity: ${it.message}")
        }
    }

    @SuppressLint("ClickableViewAccessibility")
    private fun createBottomPanelView(context: Context): View {
        val rootFrame = XrBottomScreenContainer(context, activity).apply {
            setBackgroundColor(Color.parseColor("#FF101218"))
            isFocusable = true
            isFocusableInTouchMode = true
        }

        val mainColumn = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT
            )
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

        // Sleek primary bottom control bar (auto-dims subtly when idle)
        val controlBar = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER
            setPadding(12, 8, 12, 8)
            setBackgroundColor(Color.parseColor("#FF181C26"))
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                BOTTOM_CONTROL_BAR_HEIGHT_PX
            )
            setOnHoverListener { _, _ ->
                wakeControlStrip()
                false
            }
        }
        primaryControlBar = controlBar

        val menuBtn = createControlButton(context, context.getString(R.string.xr_menu)) {
            wakeControlStrip()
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
            wakeControlStrip()
            toggleStereo3d()
        }
        stereoToggleButton = stereoBtn

        val resBtn = createControlButton(
            context,
            formatResolutionLabel(CitraSettings.activeSettings.get(IntSetting.RESOLUTION_FACTOR))
        ) {
            wakeControlStrip()
            cycleResolutionFactor()
        }
        resolutionButton = resBtn

        val depthMinusBtn = createControlButton(context, "-") {
            wakeControlStrip()
            adjustStereoDepth(-10)
        }

        val depthText = TextView(context).apply {
            text = context.getString(
                R.string.xr_depth_format,
                CitraSettings.activeSettings.get(IntSetting.STEREOSCOPIC_3D_DEPTH)
            )
            setTextColor(Color.WHITE)
            textSize = 15f
            isSingleLine = true
            gravity = Gravity.CENTER
            setPadding(10, 0, 10, 0)
        }
        depthLabel = depthText

        val depthPlusBtn = createControlButton(context, "+") {
            wakeControlStrip()
            adjustStereoDepth(10)
        }

        val toolsBtn = createControlButton(context, context.getString(R.string.xr_tools)) {
            wakeControlStrip()
            toggleToolsTray()
        }

        val exitBtn = createControlButton(context, context.getString(R.string.xr_2d_panel)) {
            // Defer outside the bottom panel's own click dispatch before detaching it.
            activity.window?.decorView?.post { exitSpatialMode() }
        }

        val fpsText = TextView(context).apply {
            text = context.getString(R.string.xr_fps_idle)
            setTextColor(Color.parseColor("#FFB0BAC9"))
            textSize = 13.5f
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
                setMargins(5, 0, 5, 0)
            }
        }
        fpsLabel = fpsText

        val hideBtn = createControlButton(context, context.getString(R.string.xr_collapse)) {
            setStripCollapsed(true)
        }

        controlBar.addView(menuBtn)
        controlBar.addView(stereoBtn)
        controlBar.addView(resBtn)
        controlBar.addView(depthMinusBtn)
        controlBar.addView(depthText)
        controlBar.addView(depthPlusBtn)
        controlBar.addView(toolsBtn)
        controlBar.addView(exitBtn)
        controlBar.addView(fpsText)
        controlBar.addView(hideBtn)

        mainColumn.addView(surfaceView)
        mainColumn.addView(controlBar)
        rootFrame.addView(mainColumn)

        // Expandable floating Tools tray (Quicksave, Quickload, Layout preset, Room Dimmer, Recenter)
        val tray = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER
            setPadding(16, 12, 16, 12)
            background = GradientDrawable().apply {
                setColor(Color.parseColor("#EB181C26"))
                cornerRadius = 28f
            }
            visibility = View.GONE
            layoutParams = FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM or Gravity.CENTER_HORIZONTAL
            ).apply {
                bottomMargin = BOTTOM_CONTROL_BAR_HEIGHT_PX + 12
            }
        }
        toolsTray = tray

        val quickSaveBtn = createControlButton(context, context.getString(R.string.xr_quicksave)) {
            wakeControlStrip()
            performQuickSave()
        }
        val quickLoadBtn = createControlButton(context, context.getString(R.string.xr_quickload)) {
            wakeControlStrip()
            performQuickLoad()
        }
        val layoutBtn = createControlButton(
            context,
            formatLayoutPresetLabel(EmulationMenuSettings.xrLayoutPreset)
        ) {
            wakeControlStrip()
            toggleLayoutPreset()
        }
        layoutButton = layoutBtn

        val dimBtn = createControlButton(
            context,
            formatPassthroughLabel(EmulationMenuSettings.xrPassthroughMode)
        ) {
            wakeControlStrip()
            cyclePassthroughMode()
        }
        dimmerButton = dimBtn

        val recenterBtn = createControlButton(context, context.getString(R.string.xr_recenter)) {
            wakeControlStrip()
            recenterPanels()
            setToolsTrayVisible(false)
        }

        tray.addView(quickSaveBtn)
        tray.addView(quickLoadBtn)
        tray.addView(layoutBtn)
        tray.addView(dimBtn)
        tray.addView(recenterBtn)
        rootFrame.addView(tray)

        // Minimal corner pill shown when the bottom control bar is collapsed
        val expandPill = createControlButton(context, context.getString(R.string.xr_expand)) {
            setStripCollapsed(false)
        }.apply {
            alpha = 0.72f
            visibility = View.GONE
            layoutParams = FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM or Gravity.END
            ).apply {
                setMargins(0, 0, 14, 14)
            }
        }
        collapsedPill = expandPill
        rootFrame.addView(expandPill)

        return rootFrame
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
        textSize = 14.5f
        minimumWidth = 0
        minWidth = 0
        minimumHeight = 0
        minHeight = 0
        setPadding(15, 10, 15, 10)
        background = GradientDrawable().apply {
            setColor(Color.parseColor("#FF2A3142"))
            cornerRadius = 22f
        }
        layoutParams = LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.WRAP_CONTENT,
            LinearLayout.LayoutParams.WRAP_CONTENT
        ).apply {
            setMargins(4, 0, 4, 0)
        }
        setOnClickListener { onClick() }
    }

    private fun toggleToolsTray() {
        setToolsTrayVisible(!toolsTrayVisible)
    }

    private fun setToolsTrayVisible(visible: Boolean) {
        toolsTrayVisible = visible
        toolsTray?.visibility = if (visible && !stripCollapsed) View.VISIBLE else View.GONE
    }

    private fun setStripCollapsed(collapsed: Boolean) {
        stripCollapsed = collapsed
        primaryControlBar?.visibility = if (collapsed) View.GONE else View.VISIBLE
        toolsTray?.visibility = if (!collapsed && toolsTrayVisible) View.VISIBLE else View.GONE
        collapsedPill?.visibility = if (collapsed) View.VISIBLE else View.GONE
        if (!collapsed) {
            wakeControlStrip()
        } else {
            cancelIdleDimTimer()
        }
    }

    private fun wakeControlStrip() {
        primaryControlBar?.animate()?.alpha(1.0f)?.setDuration(150L)?.start()
        resetIdleDimTimer()
    }

    private fun resetIdleDimTimer() {
        cancelIdleDimTimer()
        if (!isSpatialModeActive || stripCollapsed) return
        val r = Runnable {
            if (isSpatialModeActive && !stripCollapsed && !toolsTrayVisible) {
                primaryControlBar?.animate()?.alpha(IDLE_STRIP_ALPHA)?.setDuration(400L)?.start()
            }
        }
        idleDimRunnable = r
        uiHandler.postDelayed(r, IDLE_DIM_DELAY_MS)
    }

    private fun cancelIdleDimTimer() {
        idleDimRunnable?.let { uiHandler.removeCallbacks(it) }
        idleDimRunnable = null
    }

    private fun performQuickSave() {
        if (!NativeLibrary.isRunning()) return
        NativeLibrary.saveState(NativeLibrary.QUICKSAVE_SLOT)
        Toast.makeText(activity, activity.getString(R.string.saving), Toast.LENGTH_SHORT).show()
        setToolsTrayVisible(false)
    }

    private fun performQuickLoad() {
        if (!NativeLibrary.isRunning()) return
        val loaded = NativeLibrary.loadStateIfAvailable(NativeLibrary.QUICKSAVE_SLOT)
        val msg = if (loaded) {
            activity.getString(R.string.loading)
        } else {
            activity.getString(R.string.quickload_not_found)
        }
        Toast.makeText(activity, msg, Toast.LENGTH_SHORT).show()
        setToolsTrayVisible(false)
    }

    private fun formatLayoutPresetLabel(preset: Int): String =
        activity.getString(
            if (preset == LAYOUT_CINEMA) R.string.xr_layout_cinema else R.string.xr_layout_stacked
        )

    private fun toggleLayoutPreset() {
        val next = if (EmulationMenuSettings.xrLayoutPreset == LAYOUT_CINEMA) {
            LAYOUT_STACKED
        } else {
            LAYOUT_CINEMA
        }
        EmulationMenuSettings.xrLayoutPreset = next
        EmulationMenuSettings.clearXrCustomLayouts()
        layoutButton?.text = formatLayoutPresetLabel(next)
        applyLayoutPreset(next)
    }

    private fun applyLayoutPreset(preset: Int) {
        val topPose = if (preset == LAYOUT_CINEMA) TOP_CINEMA_POSE else TOP_DEFAULT_POSE
        val topSize = if (preset == LAYOUT_CINEMA) TOP_CINEMA_SIZE_M else TOP_DEFAULT_SIZE_M
        val bottomPose = if (preset == LAYOUT_CINEMA) BOTTOM_CINEMA_POSE else BOTTOM_DEFAULT_POSE
        val bottomSize = if (preset == LAYOUT_CINEMA) BOTTOM_CINEMA_SIZE_M else BOTTOM_DEFAULT_SIZE_M

        currentTopWidthM = topSize.width
        currentBottomWidthM = bottomSize.width

        topSurfaceEntity?.apply {
            setPose(topPose)
            shape = SurfaceEntity.Shape.Quad(topSize)
            updateTopSurfaceResolution(this)
        }
        bottomPanelEntity?.apply {
            setPose(bottomPose)
            size = bottomSize
        }
    }

    private fun formatPassthroughLabel(mode: Int): String = when (mode) {
        PASSTHROUGH_DIM -> activity.getString(R.string.xr_dim_medium)
        PASSTHROUGH_DARK -> activity.getString(R.string.xr_dim_dark)
        else -> activity.getString(R.string.xr_dim_full)
    }

    private fun cyclePassthroughMode() {
        val next = (EmulationMenuSettings.xrPassthroughMode + 1) % 3
        EmulationMenuSettings.xrPassthroughMode = next
        dimmerButton?.text = formatPassthroughLabel(next)
        applyPassthroughMode(next)
    }

    private fun applyPassthroughMode(mode: Int) {
        val opacity = when (mode) {
            PASSTHROUGH_DIM -> 0.35f
            PASSTHROUGH_DARK -> 0.0f
            else -> SpatialEnvironment.NO_PASSTHROUGH_OPACITY_PREFERENCE
        }
        runCatching {
            session?.scene?.spatialEnvironment?.preferredPassthroughOpacity = opacity
        }.onFailure {
            Log.warning("[XrSpatial] Failed to set passthrough opacity=$opacity: ${it.message}")
        }
    }

    private fun resolveInitialTopLayout(): Pair<Pose, Float> {
        if (EmulationMenuSettings.xrHasCustomTopLayout) {
            EmulationMenuSettings.loadXrPose(PREF_TOP_POSE)?.let { arr ->
                val pose = Pose(
                    Vector3(arr[0], arr[1], arr[2]),
                    Quaternion(arr[3], arr[4], arr[5], arr[6])
                )
                val width = arr[7].coerceIn(0.40f, 2.40f)
                return pose to width
            }
        }
        return if (EmulationMenuSettings.xrLayoutPreset == LAYOUT_CINEMA) {
            TOP_CINEMA_POSE to TOP_CINEMA_SIZE_M.width
        } else {
            TOP_DEFAULT_POSE to TOP_DEFAULT_SIZE_M.width
        }
    }

    private fun resolveInitialBottomLayout(): Pair<Pose, Float> {
        if (EmulationMenuSettings.xrHasCustomBottomLayout) {
            EmulationMenuSettings.loadXrPose(PREF_BOTTOM_POSE)?.let { arr ->
                val pose = Pose(
                    Vector3(arr[0], arr[1], arr[2]),
                    Quaternion(arr[3], arr[4], arr[5], arr[6])
                )
                val width = arr[7].coerceIn(0.26f, 1.60f)
                return pose to width
            }
        }
        return if (EmulationMenuSettings.xrLayoutPreset == LAYOUT_CINEMA) {
            BOTTOM_CINEMA_POSE to BOTTOM_CINEMA_SIZE_M.width
        } else {
            BOTTOM_DEFAULT_POSE to BOTTOM_DEFAULT_SIZE_M.width
        }
    }

    private fun persistTopLayout(pose: Pose, width: Float) {
        EmulationMenuSettings.saveXrPose(
            PREF_TOP_POSE,
            pose.translation.x,
            pose.translation.y,
            pose.translation.z,
            pose.rotation.x,
            pose.rotation.y,
            pose.rotation.z,
            pose.rotation.w,
            width
        )
        EmulationMenuSettings.xrHasCustomTopLayout = true
    }

    private fun persistBottomLayout(pose: Pose, width: Float) {
        EmulationMenuSettings.saveXrPose(
            PREF_BOTTOM_POSE,
            pose.translation.x,
            pose.translation.y,
            pose.translation.z,
            pose.rotation.x,
            pose.rotation.y,
            pose.rotation.z,
            pose.rotation.w,
            width
        )
        EmulationMenuSettings.xrHasCustomBottomLayout = true
    }

    private fun currentGameKey(): String? {
        val titleId = NativeLibrary.getRunningTitleId()
        return if (titleId != 0L) String.format("%016X", titleId) else null
    }

    private fun applyPerGameXrProfile() {
        if (perGameProfileApplied) return
        val gameKey = currentGameKey() ?: return
        perGameProfileApplied = true
        val settings = CitraSettings.activeSettings

        EmulationMenuSettings.getGameXrDepth(gameKey)?.let { savedDepth ->
            settings.setByCurrentState(IntSetting.STEREOSCOPIC_3D_DEPTH, savedDepth)
            NativeLibrary.setStereoDepth(savedDepth)
            depthLabel?.text = activity.getString(R.string.xr_depth_format, savedDepth)
        }
        EmulationMenuSettings.getGameXrResolution(gameKey)?.let { savedRes ->
            settings.setByCurrentState(IntSetting.RESOLUTION_FACTOR, savedRes)
            NativeLibrary.setResolutionFactor(savedRes)
            resolutionButton?.text = formatResolutionLabel(savedRes)
            topSurfaceEntity?.let { updateTopSurfaceResolution(it) }
        }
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
                        val text = activity.getString(R.string.xr_fps_format, fps, speed)
                        label.text = text
                        collapsedPill?.text = "${activity.getString(R.string.xr_expand)} • ${fps}fps"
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
                uiHandler.postDelayed(this, FPS_UPDATE_INTERVAL_MS)
            }
        }
        fpsUpdater = runnable
        uiHandler.post(runnable)
    }

    private fun stopFpsMonitor() {
        fpsUpdater?.let { uiHandler.removeCallbacks(it) }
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
        currentGameKey()?.let { EmulationMenuSettings.setGameXrResolution(it, next) }
        // Update native resolution factor directly without restarting Cubeb audio.
        NativeLibrary.setResolutionFactor(next)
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
        currentGameKey()?.let { EmulationMenuSettings.setGameXrDepth(it, updated) }
        // Update native 3D depth directly without restarting Cubeb audio.
        NativeLibrary.setStereoDepth(updated)
        depthLabel?.text = activity.getString(R.string.xr_depth_format, updated)
    }

    private fun recenterPanels() {
        EmulationMenuSettings.clearXrCustomLayouts()
        xrRootEntity?.apply {
            setPose(Pose.Identity)
            setScale(1.0f)
        }
        applyLayoutPreset(EmulationMenuSettings.xrLayoutPreset)
        if (menuVisible) {
            runCatching {
                session?.scene?.mainPanelEntity?.apply {
                    setPose(MENU_PANEL_POSE)
                    setScale(MENU_PANEL_SCALE)
                }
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
                    hasDialog -> {
                        mainPanel.setPose(DIALOG_PANEL_POSE)
                        mainPanel.setScale(DIALOG_PANEL_SCALE)
                    }

                    menuVisible -> {
                        mainPanel.setPose(MENU_PANEL_POSE)
                        mainPanel.setScale(MENU_PANEL_SCALE)
                    }

                    else -> {
                        mainPanel.setScale(1.0f)
                    }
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
    ) : FrameLayout(context) {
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

        // 3DS bottom screen native is 320x240 (4:3). 4x scale = 1280x960 + 144px control strip.
        private const val BOTTOM_WIDTH_PX = 1280
        private const val BOTTOM_SCREEN_HEIGHT_PX = 960
        private const val BOTTOM_CONTROL_BAR_HEIGHT_PX = 144
        private const val BOTTOM_TOTAL_HEIGHT_PX =
            BOTTOM_SCREEN_HEIGHT_PX + BOTTOM_CONTROL_BAR_HEIGHT_PX
        private const val BOTTOM_PANEL_ASPECT_RATIO =
            BOTTOM_WIDTH_PX.toFloat() / BOTTOM_TOTAL_HEIGHT_PX.toFloat()

        private const val DEFAULT_XR_STEREO_DEPTH = 50
        private const val FPS_UPDATE_INTERVAL_MS = 1000L
        private const val IDLE_DIM_DELAY_MS = 6000L
        private const val IDLE_STRIP_ALPHA = 0.68f
        private const val EDGE_FEATHER_LR = 0.01f
        private const val EDGE_FEATHER_TB = 0.01f

        private const val LAYOUT_STACKED = 0
        private const val LAYOUT_CINEMA = 1

        private const val PASSTHROUGH_FULL = 0
        private const val PASSTHROUGH_DIM = 1
        private const val PASSTHROUGH_DARK = 2

        private const val PREF_TOP_POSE = "XrTopPose"
        private const val PREF_BOTTOM_POSE = "XrBottomPose"

        // Stacked preset: both 3DS screens + control bar fit comfortably inside XR glasses vertical FOV.
        private val TOP_DEFAULT_SIZE_M = FloatSize2d(0.68f, 0.68f / TOP_ASPECT_RATIO)
        private val BOTTOM_DEFAULT_SIZE_M = FloatSize2d(0.36f, 0.36f / BOTTOM_PANEL_ASPECT_RATIO)
        private val TOP_DEFAULT_POSE = Pose(Vector3(0.0f, 0.17f, 0.0f))
        private val BOTTOM_DEFAULT_POSE = Pose(
            Vector3(0.0f, -0.21f, 0.06f),
            Quaternion.fromEulerAngles(-12.0f, 0.0f, 0.0f)
        )

        // Cinema preset: giant eye-level 3D screen (triggers 5x pixel buffer) + compact bottom-right touchscreen.
        private val TOP_CINEMA_SIZE_M = FloatSize2d(1.18f, 1.18f / TOP_ASPECT_RATIO)
        private val BOTTOM_CINEMA_SIZE_M = FloatSize2d(0.30f, 0.30f / BOTTOM_PANEL_ASPECT_RATIO)
        private val TOP_CINEMA_POSE = Pose(Vector3(0.0f, 0.12f, -0.10f))
        private val BOTTOM_CINEMA_POSE = Pose(
            Vector3(0.56f, -0.26f, 0.10f),
            Quaternion.fromEulerAngles(-10.0f, -18.0f, 0.0f)
        )

        // Bring the in-game Menu and 3DS Dialog panels closer (~1.2m) and scaled up so text is crisp and easy to read.
        private const val MENU_PANEL_SCALE = 1.25f
        private const val DIALOG_PANEL_SCALE = 1.15f
        private val MENU_PANEL_POSE = Pose(
            Vector3(-0.10f, 0.02f, 0.38f),
            Quaternion.fromEulerAngles(0.0f, 6.0f, 0.0f)
        )
        private val DIALOG_PANEL_POSE = Pose(Vector3(0.0f, 0.0f, 0.32f))
    }
}
