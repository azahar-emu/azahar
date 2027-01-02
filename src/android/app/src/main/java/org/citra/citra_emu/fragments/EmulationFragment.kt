// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

package org.citra.citra_emu.fragments

import android.annotation.SuppressLint
import android.app.ActivityManager
import android.content.Context
import android.content.DialogInterface
import android.content.Intent
import android.content.IntentFilter
import android.content.SharedPreferences
import android.content.res.Configuration
import android.os.BatteryManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.ParcelFileDescriptor
import android.os.SystemClock
import android.text.Editable
import android.text.TextWatcher
import android.view.Gravity
import android.view.LayoutInflater
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.View
import android.view.ViewGroup
import android.widget.ImageView
import android.widget.PopupMenu
import android.widget.TextView
import android.widget.Toast
import androidx.activity.OnBackPressedCallback
import androidx.coordinatorlayout.widget.CoordinatorLayout
import androidx.core.content.res.ResourcesCompat
import androidx.core.view.ViewCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.get
import androidx.drawerlayout.widget.DrawerLayout
import androidx.drawerlayout.widget.DrawerLayout.DrawerListener
import androidx.fragment.app.Fragment
import androidx.fragment.app.activityViewModels
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.lifecycleScope
import androidx.lifecycle.repeatOnLifecycle
import androidx.navigation.findNavController
import androidx.navigation.fragment.navArgs
import androidx.preference.PreferenceManager
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import com.google.android.material.slider.Slider
import java.io.File
import kotlin.math.roundToInt
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.launch
import org.citra.citra_emu.CitraApplication
import org.citra.citra_emu.EmulationNavigationDirections
import org.citra.citra_emu.NativeLibrary
import org.citra.citra_emu.R
import org.citra.citra_emu.activities.EmulationActivity
import org.citra.citra_emu.databinding.DialogCheckboxBinding
import org.citra.citra_emu.databinding.DialogSliderBinding
import org.citra.citra_emu.databinding.FragmentEmulationBinding
import org.citra.citra_emu.display.PortraitScreenLayout
import org.citra.citra_emu.display.ScreenAdjustmentUtil
import org.citra.citra_emu.display.ScreenLayout
import org.citra.citra_emu.display.SecondaryDisplayLayout
import org.citra.citra_emu.features.settings.model.AbstractSetting
import org.citra.citra_emu.features.settings.model.BooleanSetting
import org.citra.citra_emu.features.settings.model.CitraSettings
import org.citra.citra_emu.features.settings.model.InputOverlaySetting
import org.citra.citra_emu.features.settings.model.IntSetting
import org.citra.citra_emu.features.settings.ui.SettingsActivity
import org.citra.citra_emu.features.settings.utils.SettingsFile
import org.citra.citra_emu.model.Game
import org.citra.citra_emu.utils.DirectoryInitialization
import org.citra.citra_emu.utils.DirectoryInitialization.DirectoryInitializationState
import org.citra.citra_emu.utils.EmulationLifecycleUtil
import org.citra.citra_emu.utils.EmulationMenuSettings
import org.citra.citra_emu.utils.GameHelper
import org.citra.citra_emu.utils.GameIconUtils
import org.citra.citra_emu.utils.Log
import org.citra.citra_emu.utils.TurboHelper
import org.citra.citra_emu.utils.ViewUtils
import org.citra.citra_emu.viewmodel.EmulationViewModel

class EmulationFragment :
    Fragment(),
    SurfaceHolder.Callback {
    private val preferences: SharedPreferences
        get() = PreferenceManager.getDefaultSharedPreferences(CitraApplication.appContext)

    private lateinit var emulationState: EmulationState
    private var perfStatsUpdater: Runnable? = null

    private val emulationActivity: EmulationActivity
        get() = (requireActivity() as EmulationActivity)

    private var _binding: FragmentEmulationBinding? = null
    private val binding get() = _binding!!

    private val args by navArgs<EmulationFragmentArgs>()

    private lateinit var game: Game
    private lateinit var screenAdjustmentUtil: ScreenAdjustmentUtil

    private val emulationViewModel: EmulationViewModel by activityViewModels()
    private val activeSettings get() = CitraSettings.activeSettings

    private val onPause = Runnable { togglePause() }
    private val onShutdown = Runnable { emulationState.stop() }

    // Only used if a game is passed through intent on google play variant
    private var gameFd: Int? = null
    private var perAppOverlay = false

    private val otherOverlaySettings = listOf<AbstractSetting<*>>(
        IntSetting.OVERLAY_BUTTON_SLIDING,
        BooleanSetting.OVERLAY_DPAD_SLIDING,
        BooleanSetting.OVERLAY_HAPTIC_FEEDBACK,
        BooleanSetting.OVERLAY_RELATIVE_STICK_CENTER,
        BooleanSetting.SHOW_CONTROLLER_OVERLAY
    )

    private var saveOnDrawerClose = false

    override fun onAttach(context: Context) {
        super.onAttach(context)
        if (context is EmulationActivity) {
            NativeLibrary.setEmulationActivity(context)
        } else {
            throw IllegalStateException("EmulationFragment must have EmulationActivity parent")
        }
    }

    /**
     * Initialize anything that doesn't depend on the layout / views in here.
     */
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        // The game should have already been resolved and parsed by the Game Activity and stored in
        // the companion object, but otherwise parse it again
        val resolvedGame =
            EmulationActivity.processGame
                ?: GameHelper.getGameFromIntent(requireActivity(), requireActivity().intent)
        if (resolvedGame == null) {
            abortLaunch()
            return
        }
        game = resolvedGame

        // A cached fd:// path points at a descriptor the activity already closed, so open a live one
        var launchPath = game.path
        if (launchPath.startsWith("fd://")) {
            val uri = GameHelper.getLaunchUri(requireActivity().intent)
            gameFd = uri?.let {
                requireContext().contentResolver.openFileDescriptor(it, "r")?.detachFd()
            }
            if (gameFd == null) {
                abortLaunch()
                return
            }
            launchPath = "fd://$gameFd"
        }

        val insertedCartridge = preferences.getString("insertedCartridge", "")
        NativeLibrary.setInsertedCartridge(insertedCartridge ?: "")

        Log.info("[EmulationFragment] Starting application " + launchPath)

        // So this fragment doesn't restart on configuration changes; i.e. rotation.
        retainInstance = true
        emulationState = EmulationState(launchPath)
        screenAdjustmentUtil =
            ScreenAdjustmentUtil(
                requireContext(),
                requireActivity().windowManager
            )
        EmulationLifecycleUtil.addPauseResumeHook(onPause)
        EmulationLifecycleUtil.addShutdownHook(onShutdown)
        // if any of the input overlay elements are per-app, we will treat *all* changes as per-app
        perAppOverlay = (InputOverlaySetting.entries + otherOverlaySettings).any {
            CitraSettings.activeSettings.hasOverride(it)
        }
        if (perAppOverlay) {
            ensurePerAppOrCopyToPerApp()
            SettingsFile.saveCustomFile(CitraSettings.activeSettings)
        }
    }

    private fun abortLaunch() {
        Toast.makeText(requireContext(), R.string.no_game_present, Toast.LENGTH_SHORT).show()
        requireActivity().finish()
    }

    override fun onCreateView(
        inflater: LayoutInflater,
        container: ViewGroup?,
        savedInstanceState: Bundle?
    ): View {
        _binding = FragmentEmulationBinding.inflate(inflater)
        binding.inGameMenu.menu.findItem(R.id.menu_secondary_screen_layout).isVisible =
            emulationActivity.secondaryDisplayManager.availableDisplays.isNotEmpty()
        binding.inGameMenu.menu.findItem(R.id.menu_landscape_screen_layout).isVisible =
            CitraApplication.appContext.resources.configuration.orientation !=
            Configuration.ORIENTATION_PORTRAIT
        binding.inGameMenu.menu.findItem(R.id.menu_portrait_screen_layout).isVisible =
            CitraApplication.appContext.resources.configuration.orientation ==
            Configuration.ORIENTATION_PORTRAIT
        return binding.root
    }

    // This is using the correct scope, lint is just acting up
    @SuppressLint("UnsafeRepeatOnLifecycleDetector")
    override fun onViewCreated(view: View, savedInstanceState: Bundle?) {
        super.onViewCreated(view, savedInstanceState)
        if (requireActivity().isFinishing) {
            return
        }
        binding.surfaceEmulation.holder.addCallback(this)
        binding.doneControlConfig.setOnClickListener {
            binding.doneControlConfig.visibility = View.GONE
            binding.surfaceInputOverlay.setIsInEditMode(false)
        }

        // Show/hide the "Stats" overlay
        updateShowPerformanceOverlay()

        val position = activeSettings.get(IntSetting.PERFORMANCE_OVERLAY_POSITION)
        updateStatsPosition(position)

        binding.drawerLayout.setDrawerLockMode(DrawerLayout.LOCK_MODE_LOCKED_CLOSED)
        binding.drawerLayout.addDrawerListener(object : DrawerListener {
            override fun onDrawerSlide(drawerView: View, slideOffset: Float) {
                binding.surfaceInputOverlay.dispatchTouchEvent(
                    MotionEvent.obtain(
                        SystemClock.uptimeMillis(),
                        SystemClock.uptimeMillis() + 100,
                        MotionEvent.ACTION_UP,
                        0f,
                        0f,
                        0
                    )
                )
            }

            override fun onDrawerOpened(drawerView: View) {
                binding.drawerLayout.setDrawerLockMode(DrawerLayout.LOCK_MODE_UNLOCKED)
                binding.surfaceInputOverlay.isClickable = false
                binding.surfaceInputOverlay.isFocusable = false
                binding.surfaceInputOverlay.isFocusableInTouchMode = false
            }

            override fun onDrawerClosed(drawerView: View) {
                binding.drawerLayout.setDrawerLockMode(EmulationMenuSettings.drawerLockMode)
                binding.surfaceInputOverlay.isClickable = true
                binding.surfaceInputOverlay.isFocusable = true
                binding.surfaceInputOverlay.isFocusableInTouchMode = true
                binding.surfaceInputOverlay.requestFocus()
                if (drawerView == binding.inGameMenu) {
                    binding.inGameMenu.menu.findItem(R.id.menu_secondary_screen_layout).isVisible =
                        emulationActivity.secondaryDisplayManager.availableDisplays.isNotEmpty()
                }
                if (saveOnDrawerClose) {
                    SettingsFile.saveGlobalFile(activeSettings)
                    SettingsFile.saveCustomFile(activeSettings)
                    saveOnDrawerClose = false
                }
            }

            override fun onDrawerStateChanged(newState: Int) {
                // No op
            }
        })
        binding.inGameMenu.menu.findItem(R.id.menu_lock_drawer).apply {
            val titleId =
                if (EmulationMenuSettings.drawerLockMode == DrawerLayout.LOCK_MODE_LOCKED_CLOSED) {
                    R.string.unlock_drawer
                } else {
                    R.string.lock_drawer
                }
            val iconId =
                if (EmulationMenuSettings.drawerLockMode == DrawerLayout.LOCK_MODE_UNLOCKED) {
                    R.drawable.ic_unlocked
                } else {
                    R.drawable.ic_lock
                }

            title = getString(titleId)
            icon = ResourcesCompat.getDrawable(
                resources,
                iconId,
                requireContext().theme
            )
        }

        binding.inGameMenu.getHeaderView(0).apply {
            val titleView = findViewById<TextView>(R.id.text_game_title)
            val iconView = findViewById<ImageView>(R.id.game_icon)

            titleView.text = game.title

            GameIconUtils.loadGameIcon(requireActivity(), game, iconView)
        }

        binding.inGameMenu.setNavigationItemSelectedListener {
            when (it.itemId) {
                R.id.menu_emulation_pause -> {
                    if (emulationState.isPaused) {
                        emulationState.unpause()
                        it.title = resources.getString(R.string.pause_emulation)
                        it.icon = ResourcesCompat.getDrawable(
                            resources,
                            R.drawable.ic_pause,
                            requireContext().theme
                        )
                    } else {
                        emulationState.pause()
                        it.title = resources.getString(R.string.resume_emulation)
                        it.icon = ResourcesCompat.getDrawable(
                            resources,
                            R.drawable.ic_play,
                            requireContext().theme
                        )
                    }
                    true
                }

                R.id.menu_emulation_savestates -> {
                    showSavestateMenu()
                    true
                }

                R.id.menu_overlay_options -> {
                    showOverlayMenu()
                    true
                }

                R.id.menu_amiibo -> {
                    showAmiiboMenu()
                    true
                }

                R.id.menu_landscape_screen_layout -> {
                    showLandscapeScreenLayoutMenu()
                    true
                }

                R.id.menu_portrait_screen_layout -> {
                    showPortraitScreenLayoutMenu()
                    true
                }

                R.id.menu_secondary_screen_layout -> {
                    showSecondaryScreenLayoutMenu()
                    true
                }

                R.id.menu_swap_screens -> {
                    screenAdjustmentUtil.swapScreen()
                    true
                }

                R.id.menu_rotate_upright -> {
                    screenAdjustmentUtil.toggleScreenUpright()
                    true
                }

                R.id.menu_lock_drawer -> {
                    when (EmulationMenuSettings.drawerLockMode) {
                        DrawerLayout.LOCK_MODE_UNLOCKED -> {
                            EmulationMenuSettings.drawerLockMode =
                                DrawerLayout.LOCK_MODE_LOCKED_CLOSED
                            saveOnDrawerClose = true
                            it.title = resources.getString(R.string.unlock_drawer)
                            it.icon = ResourcesCompat.getDrawable(
                                resources,
                                R.drawable.ic_lock,
                                requireContext().theme
                            )
                        }

                        DrawerLayout.LOCK_MODE_LOCKED_CLOSED -> {
                            EmulationMenuSettings.drawerLockMode = DrawerLayout.LOCK_MODE_UNLOCKED
                            saveOnDrawerClose = true
                            it.title = resources.getString(R.string.lock_drawer)
                            it.icon = ResourcesCompat.getDrawable(
                                resources,
                                R.drawable.ic_unlocked,
                                requireContext().theme
                            )
                        }
                    }
                    true
                }

                R.id.menu_cheats -> {
                    val action = EmulationNavigationDirections
                        .actionGlobalCheatsActivity(NativeLibrary.getRunningTitleId())
                    binding.root.findNavController().navigate(action)
                    true
                }

                R.id.menu_settings -> {
                    SettingsActivity.launch(
                        requireContext(),
                        SettingsFile.FILE_NAME_CONFIG,
                        null,
                        null
                    )

                    true
                }

                R.id.menu_application_settings -> {
                    val titleId = NativeLibrary.getRunningTitleId()

                    val gameId = String.format("%016X", titleId)
                    SettingsActivity.launch(
                        requireContext(),
                        SettingsFile.FILE_NAME_CONFIG,
                        gameId,
                        game.title
                    )

                    true
                }

                R.id.menu_multiplayer -> {
                    emulationActivity.displayMultiplayerDialog()
                    true
                }

                R.id.menu_exit -> {
                    emulationState.pause()
                    MaterialAlertDialogBuilder(requireContext())
                        .setTitle(R.string.emulation_close_game)
                        .setMessage(R.string.emulation_close_game_message)
                        .setPositiveButton(android.R.string.ok) { _: DialogInterface?, _: Int ->
                            EmulationLifecycleUtil.closeGame()
                        }
                        .setNegativeButton(android.R.string.cancel) { _: DialogInterface?, _: Int ->
                            emulationState.unpause()
                        }
                        .setOnCancelListener { emulationState.unpause() }
                        .show()
                    true
                }

                else -> true
            }
        }

        requireActivity().onBackPressedDispatcher.addCallback(
            viewLifecycleOwner,
            object : OnBackPressedCallback(true) {
                override fun handleOnBackPressed() {
                    if (!emulationViewModel.emulationStarted.value) {
                        return
                    }

                    if (binding.drawerLayout.isOpen) {
                        binding.drawerLayout.close()
                    } else {
                        binding.drawerLayout.open()
                    }
                }
            }
        )

        GameIconUtils.loadGameIcon(requireActivity(), game, binding.loadingImage)
        binding.loadingTitle.text = game.title

        viewLifecycleOwner.lifecycleScope.apply {
            launch {
                repeatOnLifecycle(Lifecycle.State.CREATED) {
                    emulationViewModel.shaderProgress.collectLatest {
                        if (it > 0 && it != emulationViewModel.totalShaders.value) {
                            binding.loadingProgressIndicator.isIndeterminate = false
                            binding.loadingProgressText.visibility = View.VISIBLE
                            binding.loadingProgressText.text = String.format(
                                "%d/%d",
                                emulationViewModel.shaderProgress.value,
                                emulationViewModel.totalShaders.value
                            )

                            if (it < binding.loadingProgressIndicator.max) {
                                binding.loadingProgressIndicator.progress = it
                            }
                        }

                        if (it == emulationViewModel.totalShaders.value) {
                            binding.loadingText.setText(R.string.loading)
                            binding.loadingProgressIndicator.isIndeterminate = true
                            binding.loadingProgressText.visibility = View.GONE
                        }
                    }
                }
            }
            launch {
                repeatOnLifecycle(Lifecycle.State.CREATED) {
                    emulationViewModel.totalShaders.collectLatest {
                        binding.loadingProgressIndicator.max = it
                    }
                }
            }
            launch {
                repeatOnLifecycle(Lifecycle.State.CREATED) {
                    emulationViewModel.shaderMessage.collectLatest {
                        if (it != "") {
                            binding.loadingText.text = it
                        }
                    }
                }
            }
            launch {
                repeatOnLifecycle(Lifecycle.State.CREATED) {
                    emulationViewModel.emulationStarted.collectLatest { started ->
                        if (started) {
                            ViewUtils.hideView(binding.loadingIndicator)
                            ViewUtils.showView(binding.surfaceInputOverlay)
                            binding.inGameMenu.menu.findItem(R.id.menu_emulation_savestates)
                                .setVisible(NativeLibrary.getSavestateInfo() != null)
                            binding.inGameMenu.menu.findItem(
                                R.id.menu_application_settings
                            ).isVisible =
                                NativeLibrary.getRunningTitleId() != 0L
                            binding.drawerLayout.setDrawerLockMode(
                                EmulationMenuSettings.drawerLockMode
                            )
                        }
                    }
                }
            }
        }

        setInsets()
    }

    fun isDrawerOpen(): Boolean = binding.drawerLayout.isOpen

    private fun togglePause() {
        if (emulationState.isPaused) {
            emulationState.unpause()
        } else {
            emulationState.pause()
        }
    }

    override fun onResume() {
        super.onResume()
        if (!::emulationState.isInitialized) return
        if (NativeLibrary.isRunning()) {
            emulationState.unpause()

            // If the overlay is enabled, we need to update the position if changed
            val position = activeSettings.get(IntSetting.PERFORMANCE_OVERLAY_POSITION)
            updateStatsPosition(position)

            binding.inGameMenu.menu.findItem(R.id.menu_emulation_pause)?.let { menuItem ->
                menuItem.title = resources.getString(R.string.pause_emulation)
                menuItem.icon = ResourcesCompat.getDrawable(
                    resources,
                    R.drawable.ic_pause,
                    requireContext().theme
                )
            }
            return
        }

        if (DirectoryInitialization.areCitraDirectoriesReady()) {
            emulationState.run(emulationActivity.isActivityRecreated)
        } else {
            setupCitraDirectoriesThenStartEmulation()
        }
    }

    override fun onPause() {
        if (NativeLibrary.isRunning()) {
            emulationState.pause()
        }
        if (saveOnDrawerClose) {
            SettingsFile.saveCustomFile(activeSettings)
            SettingsFile.saveGlobalFile(activeSettings)
            saveOnDrawerClose = false
        }
        super.onPause()
    }

    override fun onDestroyView() {
        perfStatsUpdater?.let { perfStatsUpdateHandler.removeCallbacks(it) }
        perfStatsUpdater = null
        super.onDestroyView()
    }

    override fun onDetach() {
        if (!isRemoving) {
            NativeLibrary.clearEmulationActivity()
        }
        super.onDetach()
    }

    override fun onDestroy() {
        if (::emulationState.isInitialized && requireActivity().isFinishing) {
            emulationState.stop()
        }
        EmulationLifecycleUtil.removeHook(onPause)
        EmulationLifecycleUtil.removeHook(onShutdown)
        if (gameFd != null) {
            ParcelFileDescriptor.adoptFd(gameFd!!).close()
            gameFd = null
        }
        super.onDestroy()
    }

    private fun setupCitraDirectoriesThenStartEmulation() {
        val directoryInitializationState = DirectoryInitialization.start()
        if (directoryInitializationState ===
            DirectoryInitializationState.CITRA_DIRECTORIES_INITIALIZED
        ) {
            emulationState.run(emulationActivity.isActivityRecreated)
        } else if (directoryInitializationState ===
            DirectoryInitializationState.EXTERNAL_STORAGE_PERMISSION_NEEDED
        ) {
            Toast.makeText(context, R.string.write_permission_needed, Toast.LENGTH_SHORT)
                .show()
        } else if (directoryInitializationState ===
            DirectoryInitializationState.CANT_FIND_EXTERNAL_STORAGE
        ) {
            Toast.makeText(
                context,
                R.string.external_storage_not_mounted,
                Toast.LENGTH_SHORT
            ).show()
        }
    }

    private fun showSavestateMenu() {
        val popupMenu = PopupMenu(
            requireContext(),
            binding.inGameMenu.findViewById(R.id.menu_emulation_savestates)
        )

        popupMenu.menuInflater.inflate(R.menu.menu_savestates, popupMenu.menu)

        popupMenu.setOnMenuItemClickListener {
            when (it.itemId) {
                R.id.menu_emulation_save_state -> {
                    showStateSubmenu(true)
                    true
                }

                R.id.menu_emulation_load_state -> {
                    showStateSubmenu(false)
                    true
                }

                else -> true
            }
        }

        popupMenu.show()
    }

    private fun showStateSubmenu(isSaving: Boolean) {
        val savestates = NativeLibrary.getSavestateInfo()

        val popupMenu = PopupMenu(
            requireContext(),
            binding.inGameMenu.findViewById(R.id.menu_emulation_savestates)
        )

        popupMenu.menu.apply {
            for (i in 0 until NativeLibrary.SAVESTATE_SLOT_COUNT) {
                val slot = i
                var enableClick = isSaving
                val text = if (slot == NativeLibrary.QUICKSAVE_SLOT) {
                    getString(R.string.emulation_quicksave_slot)
                } else {
                    getString(R.string.emulation_empty_state_slot, slot)
                }

                add(text).setEnabled(enableClick).setOnMenuItemClickListener {
                    if (isSaving) {
                        NativeLibrary.saveState(slot)
                        Toast.makeText(
                            context,
                            getString(R.string.saving),
                            Toast.LENGTH_SHORT
                        ).show()
                    } else {
                        NativeLibrary.loadState(slot)
                        binding.drawerLayout.close()
                        Toast.makeText(
                            context,
                            getString(R.string.loading),
                            Toast.LENGTH_SHORT
                        ).show()
                    }
                    true
                }
            }
        }

        savestates?.forEach {
            var text: String
            if (it.slot == NativeLibrary.QUICKSAVE_SLOT) {
                text = getString(R.string.emulation_occupied_quicksave_slot, it.time)
            } else {
                text = getString(R.string.emulation_occupied_state_slot, it.slot, it.time)
            }
            popupMenu.menu.getItem(it.slot).setTitle(text).setEnabled(true)
        }

        popupMenu.show()
    }

    private fun showLoadStateSubmenu() {
        val savestates = NativeLibrary.getSavestateInfo()

        val popupMenu = PopupMenu(
            requireContext(),
            binding.inGameMenu.findViewById(R.id.menu_emulation_savestates)
        )

        popupMenu.menu.apply {
            for (i in 0 until NativeLibrary.SAVESTATE_SLOT_COUNT) {
                val slot = i + 1
                val text = getString(R.string.emulation_empty_state_slot, slot)
                add(text).setEnabled(false).setOnMenuItemClickListener {
                    NativeLibrary.loadState(slot)
                    true
                }
            }
        }

        savestates?.forEach {
            val text = getString(R.string.emulation_occupied_state_slot, it.slot, it.time)
            popupMenu.menu[it.slot - 1].setTitle(text).setEnabled(true)
        }

        popupMenu.show()
    }

    private fun displaySavestateWarning() {
        if (preferences.getBoolean("savestateWarningShown", false)) {
            return
        }

        val dialogCheckboxBinding = DialogCheckboxBinding.inflate(layoutInflater)
        MaterialAlertDialogBuilder(requireContext())
            .setTitle(R.string.savestates)
            .setMessage(R.string.savestate_warning_message)
            .setView(dialogCheckboxBinding.root)
            .setPositiveButton(android.R.string.ok) { _: DialogInterface?, _: Int ->
                preferences.edit()
                    .putBoolean("savestateWarningShown", dialogCheckboxBinding.checkBox.isChecked)
                    .apply()
            }
            .show()
    }

    private fun showOverlayMenu() {
        val popupMenu = PopupMenu(
            requireContext(),
            binding.inGameMenu.findViewById(R.id.menu_overlay_options)
        )

        popupMenu.menuInflater.inflate(R.menu.menu_overlay_options, popupMenu.menu)

        popupMenu.menu.apply {
            findItem(R.id.menu_show_overlay).isChecked = EmulationMenuSettings.showOverlay
            findItem(R.id.menu_enable_per_app_controller_overlay).apply {
                isChecked = perAppOverlay
                isVisible = CitraSettings.activeSettings.isPerApp()
                isEnabled = CitraSettings.activeSettings.isPerApp()
            }
            findItem(R.id.menu_performance_overlay_show).isChecked =
                activeSettings.get(BooleanSetting.PERF_OVERLAY_ENABLE)
            findItem(R.id.menu_haptic_feedback).isChecked = EmulationMenuSettings.hapticFeedback
            findItem(R.id.menu_emulation_joystick_rel_center).isChecked =
                EmulationMenuSettings.joystickRelCenter
            findItem(R.id.menu_emulation_dpad_slide_enable).isChecked =
                EmulationMenuSettings.dpadSlide
        }

        popupMenu.setOnMenuItemClickListener {
            when (it.itemId) {
                R.id.menu_show_overlay -> {
                    EmulationMenuSettings.showOverlay = !EmulationMenuSettings.showOverlay
                    saveOnDrawerClose = true
                    binding.surfaceInputOverlay.refreshControls()
                    true
                }

                R.id.menu_performance_overlay_show -> {
                    activeSettings.setByCurrentState(
                        BooleanSetting.PERF_OVERLAY_ENABLE,
                        !activeSettings.get(BooleanSetting.PERF_OVERLAY_ENABLE)
                    )
                    saveOnDrawerClose = true
                    updateShowPerformanceOverlay()
                    true
                }

                R.id.menu_enable_per_app_controller_overlay -> {
                    if (!perAppOverlay) {
                        perAppOverlay = true
                        it.isChecked = true
                        ensurePerAppOrCopyToPerApp()
                        saveOnDrawerClose = true
                    } else {
                        MaterialAlertDialogBuilder(requireContext())
                            .setTitle(R.string.emulation_remove_per_app_overlay_dialog_title)
                            .setMessage(
                                R.string.emulation_remove_per_app_overlay_dialog_description
                            )
                            .setPositiveButton(
                                R.string.emulation_remove_per_app_overlay_revert_option
                            ) {
                                    _: DialogInterface?,
                                    _: Int
                                ->
                                perAppOverlay = false
                                it.isChecked = false
                                (InputOverlaySetting.entries + otherOverlaySettings).forEach {
                                    CitraSettings.activeSettings.clearOverride(it)
                                }
                                binding.surfaceInputOverlay.refreshControls()
                                saveOnDrawerClose = true
                            }
                            .setNeutralButton(
                                R.string.emulation_remove_per_app_overlay_preserve_option
                            ) {
                                    _: DialogInterface?,
                                    _: Int
                                ->
                                perAppOverlay = false
                                it.isChecked = false
                                copyPerAppOverridesToGlobal()
                                binding.surfaceInputOverlay.refreshControls()
                                saveOnDrawerClose = true
                            }
                            .setNegativeButton(android.R.string.cancel, null)
                            .show()
                    }
                    true
                }

                R.id.menu_haptic_feedback -> {
                    EmulationMenuSettings.hapticFeedback = !EmulationMenuSettings.hapticFeedback
                    saveOnDrawerClose = true
                    true
                }

                R.id.menu_emulation_edit_layout -> {
                    editControlsPlacement()
                    binding.drawerLayout.close()
                    true
                }

                R.id.menu_emulation_toggle_controls -> {
                    showToggleControlsDialog()
                    true
                }

                R.id.menu_emulation_adjust_scale_reset_all -> {
                    resetAllScales()
                    true
                }

                R.id.menu_emulation_adjust_scale -> {
                    showAdjustScaleDialog(null)
                    true
                }

                R.id.menu_emulation_adjust_scale_button_a -> {
                    showAdjustScaleDialog(InputOverlaySetting.OVERLAY_BUTTON_A)
                    true
                }

                R.id.menu_emulation_adjust_scale_button_b -> {
                    showAdjustScaleDialog(InputOverlaySetting.OVERLAY_BUTTON_B)
                    true
                }

                R.id.menu_emulation_adjust_scale_button_x -> {
                    showAdjustScaleDialog(InputOverlaySetting.OVERLAY_BUTTON_X)
                    true
                }

                R.id.menu_emulation_adjust_scale_button_y -> {
                    showAdjustScaleDialog(InputOverlaySetting.OVERLAY_BUTTON_Y)
                    true
                }

                R.id.menu_emulation_adjust_scale_button_l -> {
                    showAdjustScaleDialog(InputOverlaySetting.OVERLAY_BUTTON_L)
                    true
                }

                R.id.menu_emulation_adjust_scale_button_r -> {
                    showAdjustScaleDialog(InputOverlaySetting.OVERLAY_BUTTON_R)
                    true
                }

                R.id.menu_emulation_adjust_scale_button_zl -> {
                    showAdjustScaleDialog(InputOverlaySetting.OVERLAY_BUTTON_ZL)
                    true
                }

                R.id.menu_emulation_adjust_scale_button_zr -> {
                    showAdjustScaleDialog(InputOverlaySetting.OVERLAY_BUTTON_ZR)
                    true
                }

                R.id.menu_emulation_adjust_scale_button_start -> {
                    showAdjustScaleDialog(InputOverlaySetting.OVERLAY_BUTTON_START)
                    true
                }

                R.id.menu_emulation_adjust_scale_button_select -> {
                    showAdjustScaleDialog(InputOverlaySetting.OVERLAY_BUTTON_SELECT)
                    true
                }

                R.id.menu_emulation_adjust_scale_controller_dpad -> {
                    showAdjustScaleDialog(InputOverlaySetting.OVERLAY_DPAD)
                    true
                }

                R.id.menu_emulation_adjust_scale_controller_circlepad -> {
                    showAdjustScaleDialog(InputOverlaySetting.OVERLAY_CIRCLEPAD)
                    true
                }

                R.id.menu_emulation_adjust_scale_controller_c -> {
                    showAdjustScaleDialog(InputOverlaySetting.OVERLAY_STICK_C)
                    true
                }

                R.id.menu_emulation_adjust_scale_button_home -> {
                    showAdjustScaleDialog(InputOverlaySetting.OVERLAY_BUTTON_HOME)
                    true
                }

                R.id.menu_emulation_adjust_scale_button_swap -> {
                    showAdjustScaleDialog(InputOverlaySetting.OVERLAY_HOTKEY_SWAP)
                    true
                }

                R.id.menu_emulation_adjust_scale_button_turbo -> {
                    showAdjustScaleDialog(InputOverlaySetting.OVERLAY_HOTKEY_TURBO)
                    true
                }

                R.id.menu_emulation_adjust_scale_button_combo -> {
                    showAdjustScaleDialog(InputOverlaySetting.OVERLAY_HOTKEY_COMBO_BUTTON)
                    true
                }

                R.id.menu_emulation_adjust_opacity -> {
                    showAdjustOpacityDialog()
                    true
                }

                R.id.menu_emulation_joystick_rel_center -> {
                    EmulationMenuSettings.joystickRelCenter =
                        !EmulationMenuSettings.joystickRelCenter
                    saveOnDrawerClose = true
                    true
                }

                R.id.menu_emulation_button_sliding -> {
                    showButtonSlidingMenu()
                    true
                }

                R.id.menu_emulation_dpad_slide_enable -> {
                    EmulationMenuSettings.dpadSlide = !EmulationMenuSettings.dpadSlide
                    saveOnDrawerClose = true
                    true
                }

                R.id.menu_emulation_reset_overlay -> {
                    showResetOverlayDialog()
                    true
                }

                else -> true
            }
        }

        popupMenu.show()
    }

    private fun showAmiiboMenu() {
        val popupMenu = PopupMenu(
            requireContext(),
            binding.inGameMenu.findViewById(R.id.menu_amiibo)
        )

        popupMenu.menuInflater.inflate(R.menu.menu_amiibo_options, popupMenu.menu)

        popupMenu.setOnMenuItemClickListener {
            when (it.itemId) {
                R.id.menu_emulation_amiibo_load -> {
                    emulationActivity.openAmiiboFileLauncher.launch(false)
                    true
                }

                R.id.menu_emulation_amiibo_remove -> {
                    NativeLibrary.removeAmiibo()
                    true
                }

                else -> true
            }
        }

        popupMenu.show()
    }

    private fun showButtonSlidingMenu() {
        val buttonSlidingModes = mutableListOf<String>()
        buttonSlidingModes.add(getString(R.string.emulation_button_sliding_disabled))
        buttonSlidingModes.add(getString(R.string.emulation_button_sliding_enabled))
        buttonSlidingModes.add(getString(R.string.emulation_button_sliding_alternative))

        MaterialAlertDialogBuilder(requireContext())
            .setTitle(R.string.emulation_button_sliding)
            .setSingleChoiceItems(
                buttonSlidingModes.toTypedArray(),
                EmulationMenuSettings.buttonSlide
            ) { _: DialogInterface?, which: Int ->
                EmulationMenuSettings.buttonSlide = which
                saveOnDrawerClose = true
            }
            .setPositiveButton(android.R.string.ok, null)
            .show()
    }

    private fun showLandscapeScreenLayoutMenu() {
        val popupMenu = PopupMenu(
            requireContext(),
            binding.inGameMenu.findViewById(R.id.menu_landscape_screen_layout)
        )

        popupMenu.menuInflater.inflate(R.menu.menu_landscape_screen_layout, popupMenu.menu)

        val layoutOptionMenuItem = when (activeSettings.get(IntSetting.SCREEN_LAYOUT)) {
            ScreenLayout.ORIGINAL.int ->
                R.id.menu_screen_layout_original

            ScreenLayout.SINGLE_SCREEN.int ->
                R.id.menu_screen_layout_single

            ScreenLayout.SIDE_SCREEN.int ->
                R.id.menu_screen_layout_sidebyside

            ScreenLayout.HYBRID_SCREEN.int ->
                R.id.menu_screen_layout_hybrid

            ScreenLayout.CUSTOM_LAYOUT.int ->
                R.id.menu_screen_layout_custom

            else -> R.id.menu_screen_layout_largescreen
        }
        popupMenu.menu.findItem(layoutOptionMenuItem).setChecked(true)

        popupMenu.setOnMenuItemClickListener {
            when (it.itemId) {
                R.id.menu_screen_layout_largescreen -> {
                    screenAdjustmentUtil.changeScreenOrientation(ScreenLayout.LARGE_SCREEN.int)
                    true
                }

                R.id.menu_screen_layout_single -> {
                    screenAdjustmentUtil.changeScreenOrientation(ScreenLayout.SINGLE_SCREEN.int)
                    true
                }

                R.id.menu_screen_layout_sidebyside -> {
                    screenAdjustmentUtil.changeScreenOrientation(ScreenLayout.SIDE_SCREEN.int)
                    true
                }

                R.id.menu_screen_layout_hybrid -> {
                    screenAdjustmentUtil.changeScreenOrientation(ScreenLayout.HYBRID_SCREEN.int)
                    true
                }

                R.id.menu_screen_layout_original -> {
                    screenAdjustmentUtil.changeScreenOrientation(ScreenLayout.ORIGINAL.int)
                    true
                }

                R.id.menu_screen_layout_custom -> {
                    Toast.makeText(
                        requireContext(),
                        R.string.emulation_adjust_custom_layout,
                        Toast.LENGTH_LONG
                    ).show()
                    screenAdjustmentUtil.changeScreenOrientation(ScreenLayout.CUSTOM_LAYOUT.int)
                    true
                }

                else -> true
            }
        }

        popupMenu.show()
    }

    private fun showPortraitScreenLayoutMenu() {
        val popupMenu = PopupMenu(
            requireContext(),
            binding.inGameMenu.findViewById(R.id.menu_portrait_screen_layout)
        )

        popupMenu.menuInflater.inflate(R.menu.menu_portrait_screen_layout, popupMenu.menu)

        val layoutOptionMenuItem = when (activeSettings.get(IntSetting.PORTRAIT_SCREEN_LAYOUT)) {
            PortraitScreenLayout.TOP_FULL_WIDTH.int ->
                R.id.menu_portrait_layout_top_full

            PortraitScreenLayout.ORIGINAL.int ->
                R.id.menu_portrait_layout_original

            PortraitScreenLayout.CUSTOM_PORTRAIT_LAYOUT.int ->
                R.id.menu_portrait_layout_custom

            else ->
                R.id.menu_portrait_layout_top_full
        }

        popupMenu.menu.findItem(layoutOptionMenuItem).setChecked(true)

        popupMenu.setOnMenuItemClickListener {
            when (it.itemId) {
                R.id.menu_portrait_layout_top_full -> {
                    screenAdjustmentUtil.changePortraitOrientation(
                        PortraitScreenLayout.TOP_FULL_WIDTH.int
                    )
                    true
                }

                R.id.menu_portrait_layout_original -> {
                    screenAdjustmentUtil.changePortraitOrientation(
                        PortraitScreenLayout.ORIGINAL.int
                    )
                    true
                }

                R.id.menu_portrait_layout_custom -> {
                    Toast.makeText(
                        requireContext(),
                        R.string.emulation_adjust_custom_layout,
                        Toast.LENGTH_LONG
                    ).show()
                    screenAdjustmentUtil.changePortraitOrientation(
                        PortraitScreenLayout.CUSTOM_PORTRAIT_LAYOUT.int
                    )
                    true
                }

                else -> true
            }
        }

        popupMenu.show()
    }

    private fun showSecondaryScreenLayoutMenu() {
        val popupMenu = PopupMenu(
            requireContext(),
            binding.inGameMenu.findViewById(R.id.menu_secondary_screen_layout)
        )
        popupMenu.menuInflater.inflate(R.menu.menu_secondary_screen_layout, popupMenu.menu)

        val selectedLayout = activeSettings.get(IntSetting.SECONDARY_DISPLAY_LAYOUT)
        val chooserMenu = popupMenu.menu.findItem(R.id.menu_secondary_choose)
        val enableSecondaryCheckbox = popupMenu.menu.findItem(R.id.menu_enable_secondary_layout)
        chooserMenu?.subMenu?.removeGroup(R.id.menu_secondary_management_display_group)
        val displays =
            emulationActivity.secondaryDisplayManager.availableDisplays

        if (selectedLayout == SecondaryDisplayLayout.NONE.int ||
            !activeSettings.get(BooleanSetting.ENABLE_SECONDARY_DISPLAY)
        ) {
            activeSettings.setByCurrentState(BooleanSetting.ENABLE_SECONDARY_DISPLAY, false)
            saveOnDrawerClose = true
            enableSecondaryCheckbox.isChecked = false
            chooserMenu.isVisible = false
            popupMenu.menu.setGroupEnabled(R.id.menu_secondary_layout_group, false)
        } else {
            popupMenu.menu.setGroupEnabled(R.id.menu_secondary_layout_group, true)
            chooserMenu.isVisible = (displays.size > 1)
        }
        val layoutOptionMenuItem = when (selectedLayout) {
            SecondaryDisplayLayout.NONE.int ->
                R.id.menu_secondary_layout_opposite

            SecondaryDisplayLayout.REVERSE_PRIMARY.int ->
                R.id.menu_secondary_layout_opposite

            SecondaryDisplayLayout.TOP_SCREEN.int ->
                R.id.menu_secondary_layout_top

            SecondaryDisplayLayout.BOTTOM_SCREEN.int ->
                R.id.menu_secondary_layout_bottom

            SecondaryDisplayLayout.HYBRID.int ->
                R.id.menu_secondary_layout_hybrid

            SecondaryDisplayLayout.LARGE_SCREEN.int ->
                R.id.menu_secondary_layout_largescreen

            SecondaryDisplayLayout.ORIGINAL.int ->
                R.id.menu_secondary_layout_original

            else ->
                R.id.menu_secondary_layout_side_by_side
        }
        popupMenu.menu.findItem(layoutOptionMenuItem).isChecked = true
        // Add the available secondary displays to the display chooser list
        // Use the display ID as the menu ID - since generated menu IDs are all > 1,000,000 this
        // *should* result in unique ids
        if (displays.size > 1 && selectedLayout != SecondaryDisplayLayout.NONE.int) {
            val current = emulationActivity.secondaryDisplayManager.currentDisplayId
            chooserMenu.isVisible = true
            displays.forEachIndexed { index, display ->
                chooserMenu?.subMenu?.add(
                    R.id.menu_secondary_management_display_group,
                    display.displayId,
                    index,
                    "Display ${display.displayId} - ${display.name}"
                )?.apply {
                    isChecked = (display.displayId == current)
                }
            }
            chooserMenu.subMenu?.setGroupCheckable(
                R.id.menu_secondary_management_display_group,
                true,
                true
            )
        }

        popupMenu.setOnMenuItemClickListener {
            when (it.itemId) {
                R.id.menu_enable_secondary_layout -> {
                    if (!it.isChecked) {
                        screenAdjustmentUtil.enableSecondaryDisplay(selectedLayout)
                    } else {
                        screenAdjustmentUtil.disableSecondaryDisplay()
                    }
                    emulationActivity.secondaryDisplayManager.updateDisplay()
                    showSecondaryScreenLayoutMenu() // reopen menu to get new behaviors
                    true
                }

                R.id.menu_secondary_layout_opposite -> {
                    screenAdjustmentUtil.changeSecondaryOrientation(
                        SecondaryDisplayLayout.REVERSE_PRIMARY.int
                    )
                    true
                }

                R.id.menu_secondary_layout_top -> {
                    screenAdjustmentUtil.changeSecondaryOrientation(
                        SecondaryDisplayLayout.TOP_SCREEN.int
                    )
                    true
                }

                R.id.menu_secondary_layout_bottom -> {
                    screenAdjustmentUtil.changeSecondaryOrientation(
                        SecondaryDisplayLayout.BOTTOM_SCREEN.int
                    )
                    true
                }

                R.id.menu_secondary_layout_side_by_side -> {
                    screenAdjustmentUtil.changeSecondaryOrientation(
                        SecondaryDisplayLayout.SIDE_BY_SIDE.int
                    )
                    true
                }

                R.id.menu_secondary_layout_hybrid -> {
                    screenAdjustmentUtil.changeSecondaryOrientation(
                        SecondaryDisplayLayout.HYBRID.int
                    )
                    true
                }

                R.id.menu_secondary_layout_original -> {
                    screenAdjustmentUtil.changeSecondaryOrientation(
                        SecondaryDisplayLayout.ORIGINAL.int
                    )
                    true
                }

                R.id.menu_secondary_layout_largescreen -> {
                    screenAdjustmentUtil.changeSecondaryOrientation(
                        SecondaryDisplayLayout.LARGE_SCREEN.int
                    )
                    true
                }

                R.id.menu_secondary_choose -> {
                    true
                }

                else -> {
                    // display ID selection
                    // If we are clicking on a menu item that isn't one of the options above, it must
                    // be one of the dynamically generated menu items added to the secondary display
                    // choice list.
                    emulationActivity.secondaryDisplayManager.preferredDisplayId = it.itemId
                    emulationActivity.secondaryDisplayManager.updateDisplay()
                    true
                }
            }
        }
        popupMenu.show()
    }

    private fun editControlsPlacement() {
        if (binding.surfaceInputOverlay.isInEditMode) {
            binding.doneControlConfig.visibility = View.GONE
            binding.surfaceInputOverlay.setIsInEditMode(false)
        } else {
            binding.doneControlConfig.visibility = View.VISIBLE
            binding.surfaceInputOverlay.setIsInEditMode(true)
        }
    }

    private fun showToggleControlsDialog() {
        val entries = InputOverlaySetting.entries
        val buttonNames = entries.map { getString(it.nameId) }.toTypedArray()
        val enabledButtons = BooleanArray(entries.size) {
            (CitraSettings.activeSettings.get(entries[it]) ?: entries[it].defaultValue).visible
        }

        val dialog = MaterialAlertDialogBuilder(requireContext())
            .setTitle(R.string.emulation_toggle_controls)
            .setMultiChoiceItems(
                buttonNames,
                enabledButtons
            ) { _: DialogInterface?, indexSelected: Int, isChecked: Boolean ->
                val setting = entries[indexSelected]
                val current = CitraSettings.activeSettings.get(setting) ?: setting.defaultValue
                CitraSettings.activeSettings.setByCurrentState(
                    setting,
                    current.copy(visible = isChecked)
                )
                saveOnDrawerClose = true
                binding.surfaceInputOverlay.refreshControls()
            }
            .setPositiveButton(android.R.string.ok, null)
            .show()

        // Band-aid fix for strange dialog flickering issue
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            val displayMetrics = requireActivity().windowManager.currentWindowMetrics
            val displayHeight = displayMetrics.bounds.height()
            // The layout visually breaks if we try to set the height directly rather than like this.
            // Why? Fuck you, that's why!
            val newAttributes = dialog.window?.attributes
            newAttributes?.height = (displayHeight * 0.85f).toInt()
            dialog.window?.attributes = newAttributes
        }
    }

    private var scaleAllBaseline: Map<InputOverlaySetting, Int> = emptyMap()

    private fun captureScaleBaseline() {
        scaleAllBaseline = InputOverlaySetting.entries.associateWith {
            (CitraSettings.activeSettings.get(it) ?: it.defaultValue).size
        }
    }

    /**
     * Scales a control relative to it default value
     * Pass null to scale ALL controls, which will actually
     * be a *permanent resize* rather than a separately maintained scale factor
     */
    private fun showAdjustScaleDialog(setting: InputOverlaySetting?) {
        val sliderBinding = DialogSliderBinding.inflate(layoutInflater)
        var currentSliderValue = 100f
        if (setting != null) {
            val settingValue = CitraSettings.activeSettings.get(setting) ?: setting.defaultValue
            currentSliderValue = settingValue.size.toFloat() / setting.defaultValue.size * 100f
        } else {
            captureScaleBaseline()
        }

        sliderBinding.apply {
            val sliderMin = 50
            val sliderMax = 300
            slider.valueFrom = sliderMin.toFloat()
            slider.valueTo = sliderMax.toFloat()
            slider.value = currentSliderValue
                .coerceIn(slider.valueFrom..slider.valueTo)
            @SuppressLint("SetTextI18n")
            textValue.setText((slider.value).roundToInt().toString())
            textValue.addTextChangedListener(object : TextWatcher {
                override fun afterTextChanged(s: Editable) {
                    val value = s.toString().toFloatOrNull()?.roundToInt()
                    if (value == null || value < sliderMin || value > sliderMax) {
                        textInput.error = "Inappropriate Value"
                    } else {
                        textInput.error = null
                        slider.value = value.toFloat()
                    }
                }

                override fun beforeTextChanged(p0: CharSequence?, p1: Int, p2: Int, p3: Int) {}
                override fun onTextChanged(p0: CharSequence?, p1: Int, p2: Int, p3: Int) {}
            })
            slider.addOnChangeListener {
                    slider: Slider,
                    _: Float,
                    _: Boolean
                ->
                if (textValue.text.toString() !=
                    (slider.value).roundToInt().toString()
                ) {
                    textValue.setText((slider.value).roundToInt().toString())
                    textValue.setSelection(textValue.length())
                    setControlScale(slider.value.roundToInt(), setting)
                }
            }
            textInput.suffixText = "%"
        }
        val previousProgress = sliderBinding.slider.value.roundToInt()
        val targets = setting?.let { listOf(it) } ?: InputOverlaySetting.entries
        val originals = targets.associateWith {
            CitraSettings.activeSettings.get(it)
        }

        fun restoreOriginals() {
            originals.forEach { (key, value) ->
                CitraSettings.activeSettings.setByCurrentState(key, value)
            }
            binding.surfaceInputOverlay.refreshControls()
        }

        MaterialAlertDialogBuilder(requireContext())
            .setTitle(R.string.emulation_control_scale)
            .setView(sliderBinding.root)
            .setNegativeButton(android.R.string.cancel) { _: DialogInterface?, _: Int ->
                restoreOriginals()
                binding.surfaceInputOverlay.refreshControls()
            }
            .setPositiveButton(android.R.string.ok) { _: DialogInterface?, _: Int ->
                val scale = sliderBinding.slider.value.roundToInt()
                if (scale ==
                    previousProgress
                ) {
                    restoreOriginals()
                } else {
                    setControlScale(sliderBinding.slider.value.roundToInt(), setting)
                    binding.surfaceInputOverlay.refreshControls()
                }
            }
            .setNeutralButton(R.string.slider_default) { _: DialogInterface?, _: Int ->
                targets.forEach { t ->
                    val currentValue = CitraSettings.activeSettings.get(t) ?: t.defaultValue
                    CitraSettings.activeSettings.setByCurrentState(
                        t,
                        currentValue.copy(size = t.defaultValue.size)
                    )
                }
                binding.surfaceInputOverlay.refreshControls()
            }
            .show()
    }

    /** Pass null to set all controls scale
     * Scale is from 50 to 300
     * */
    private fun setControlScale(scale: Int, setting: InputOverlaySetting?) {
        val factor = scale.coerceIn(50, 300) / 100f
        val targets = setting?.let { listOf(it) } ?: InputOverlaySetting.entries
        targets.forEach {
            val currentValue = CitraSettings.activeSettings.get(it) ?: it.defaultValue
            val baseSize = if (setting == null) {
                scaleAllBaseline[it] ?: it.defaultValue.size
            } else {
                it.defaultValue.size
            }
            // don't let it get too big
            val newSize = (baseSize * factor).roundToInt().coerceIn(10, 1000)
            CitraSettings.activeSettings.setByCurrentState(
                it,
                currentValue.copy(size = newSize)
            )
            saveOnDrawerClose = true
        }
        binding.surfaceInputOverlay.refreshControls()
    }

    private fun resetScale(setting: InputOverlaySetting, refresh: Boolean = true) {
        val currentValue = CitraSettings.activeSettings.get(setting) ?: setting.defaultValue
        CitraSettings.activeSettings.setByCurrentState(
            setting,
            currentValue.copy(size = setting.defaultValue.size)
        )
        saveOnDrawerClose = true
        if (refresh) binding.surfaceInputOverlay.refreshControls()
    }

    private fun resetAllScales() {
        InputOverlaySetting.entries.forEach { resetScale(it, false) }
        binding.surfaceInputOverlay.refreshControls()
    }

    private fun showAdjustOpacityDialog() {
        val sliderBinding = DialogSliderBinding.inflate(layoutInflater)
        // for now, only adjust opacity for all controls, so just pull opacity from A button
        val currentOpacity =
            CitraSettings.activeSettings.get(InputOverlaySetting.OVERLAY_BUTTON_A)?.opacity ?: 50
        sliderBinding.apply {
            slider.valueFrom = 0f
            slider.valueTo = 100f
            slider.value = currentOpacity.toFloat()
            textValue.setText(slider.value.toInt().toString())

            textValue.addTextChangedListener(object : TextWatcher {
                override fun afterTextChanged(s: Editable) {
                    val value = s.toString().toIntOrNull()
                    if (value == null || value < slider.valueFrom || value > slider.valueTo) {
                        textInput.error = "Inappropriate Value"
                    } else {
                        textInput.error = null
                        slider.value = value.toFloat()
                    }
                }

                override fun beforeTextChanged(p0: CharSequence?, p1: Int, p2: Int, p3: Int) {}
                override fun onTextChanged(p0: CharSequence?, p1: Int, p2: Int, p3: Int) {}
            })

            slider.addOnChangeListener { _: Slider, value: Float, _: Boolean ->

                if (textValue.text.toString() != slider.value.toInt().toString()) {
                    textValue.setText(slider.value.toInt().toString())
                    textValue.setSelection(textValue.length())
                    setAllOpacity(slider.value.toInt())
                }
            }

            textInput.suffixText = "%"
        }
        val previousProgress = sliderBinding.slider.value.toInt()

        MaterialAlertDialogBuilder(requireContext())
            .setTitle(R.string.emulation_control_opacity)
            .setView(sliderBinding.root)
            .setNegativeButton(android.R.string.cancel) { _: DialogInterface?, _: Int ->
                setAllOpacity(previousProgress)
            }
            .setPositiveButton(android.R.string.ok) { _: DialogInterface?, _: Int ->
                setAllOpacity(sliderBinding.slider.value.toInt())
            }
            .setNeutralButton(R.string.slider_default) { _: DialogInterface?, _: Int ->
                setAllOpacity(50)
            }
            .show()
    }

    // TODO: create an interface to set a single control's opacity, for now this is unused
    // except as part of setControlsOpacity
    private fun setControlOpacity(
        setting: InputOverlaySetting,
        opacity: Int,
        refresh: Boolean = true
    ) {
        val currentValue = CitraSettings.activeSettings.get(setting) ?: setting.defaultValue
        CitraSettings.activeSettings.setByCurrentState(
            setting,
            currentValue.copy(opacity = opacity)
        )
        saveOnDrawerClose = true
        if (refresh) binding.surfaceInputOverlay.refreshControls()
    }

    private fun setAllOpacity(opacity: Int) {
        InputOverlaySetting.entries.forEach { setControlOpacity(it, opacity, false) }
        binding.surfaceInputOverlay.refreshControls()
    }

    private fun showResetOverlayDialog() {
        MaterialAlertDialogBuilder(requireContext())
            .setTitle(getString(R.string.emulation_touch_overlay_reset))
            .setPositiveButton(android.R.string.ok) { _: DialogInterface?, _: Int ->
                resetInputOverlay()
            }
            .setNegativeButton(android.R.string.cancel, null)
            .show()
    }

    private fun resetInputOverlay() {
        val settingsToClear = InputOverlaySetting.entries + otherOverlaySettings
        settingsToClear.forEach {
            if (perAppOverlay) {
                // manually set to default for this specific app
                setOverrideToDefault(it)
            } else {
                CitraSettings.activeSettings.clearGlobal(it)
            }
        }
        saveOnDrawerClose = true
        binding.surfaceInputOverlay.refreshControls()
    }

    private fun <T> setOverrideToDefault(setting: AbstractSetting<T>) {
        CitraSettings.activeSettings.setOverride(setting, setting.defaultValue)
    }

    /** Ensures all overlay settings are in the per-app settings */
    fun ensurePerAppOrCopyToPerApp() {
        if (!CitraSettings.activeSettings.isPerApp()) return
        val allOverlaySettings = InputOverlaySetting.entries + otherOverlaySettings
        allOverlaySettings.forEach {
            if (!CitraSettings.activeSettings.hasOverride(it)) {
                CitraSettings.activeSettings.copyGlobalToOverride(it)
            }
        }
    }

    fun copyPerAppOverridesToGlobal() {
        if (!CitraSettings.activeSettings.isPerApp()) return
        val allOverlaySettings = InputOverlaySetting.entries + otherOverlaySettings
        allOverlaySettings.forEach {
            if (CitraSettings.activeSettings.hasOverride(it)) {
                CitraSettings.activeSettings.copyOverrideToGlobal(it)
                CitraSettings.activeSettings.clearOverride(it)
            }
        }
    }

    fun updateShowPerformanceOverlay() {
        if (perfStatsUpdater != null) {
            perfStatsUpdateHandler.removeCallbacks(perfStatsUpdater!!)
        }

        if (activeSettings.get(BooleanSetting.PERF_OVERLAY_ENABLE)) {
            @Suppress("UnusedVariable")
            val systemFps = 0
            val fps = 1
            val speed = 2
            val frametime = 3
            val timeSvc = 4
            val timeIpc = 5
            val timeGpu = 6
            val timeSwap = 7
            val timeRem = 8
            perfStatsUpdater = Runnable {
                val sb = StringBuilder()
                val perfStats = NativeLibrary.getPerfStats()
                val dividerString = "\u00A0\u2502 "
                if (perfStats[fps] > 0) {
                    if (activeSettings.get(BooleanSetting.PERF_OVERLAY_SHOW_FPS)) {
                        sb.append(String.format("FPS:\u00A0%d", (perfStats[fps] + 0.5).toInt()))
                    }

                    if (activeSettings.get(BooleanSetting.PERF_OVERLAY_SHOW_FRAMETIME)) {
                        if (sb.isNotEmpty()) sb.append(dividerString)
                        sb.append(
                            String.format(
                                "Frame:\u00A0%.1fms (GPU: [CMD:\u00A0%.1fms SWP:\u00A0%.1fms] IPC:\u00A0%.1fms SVC:\u00A0%.1fms Rem:\u00A0%.1fms)",
                                (perfStats[frametime] * 1000.0f).toFloat(),
                                (perfStats[timeGpu] * 1000.0f).toFloat(),
                                (perfStats[timeSwap] * 1000.0f).toFloat(),
                                (perfStats[timeIpc] * 1000.0f).toFloat(),
                                (perfStats[timeSvc] * 1000.0f).toFloat(),
                                (perfStats[timeRem] * 1000.0f).toFloat()
                            )
                        )
                    }

                    if (activeSettings.get(BooleanSetting.PERF_OVERLAY_SHOW_SPEED)) {
                        if (sb.isNotEmpty()) sb.append(dividerString)
                        sb.append(
                            String.format(
                                "Speed:\u00A0%d%%",
                                (perfStats[speed] * 100.0 + 0.5).toInt()
                            )
                        )
                    }

                    if (activeSettings.get(BooleanSetting.PERF_OVERLAY_SHOW_APP_RAM_USAGE)) {
                        if (sb.isNotEmpty()) sb.append(dividerString)
                        val appRamUsage =
                            File("/proc/self/statm").readLines()[0].split(' ')[1].toLong() * 4096 /
                                1000000
                        sb.append("Process\u00A0RAM:\u00A0$appRamUsage\u00A0MB")
                    }

                    if (activeSettings.get(BooleanSetting.PERF_OVERLAY_SHOW_AVAILABLE_RAM)) {
                        if (sb.isNotEmpty()) sb.append(dividerString)
                        context?.let { ctx ->
                            val activityManager =
                                ctx.getSystemService(Context.ACTIVITY_SERVICE) as ActivityManager
                            val memInfo = ActivityManager.MemoryInfo()
                            activityManager.getMemoryInfo(memInfo)
                            val megabyteBytes = 1048576L
                            val availableRam = memInfo.availMem / megabyteBytes
                            sb.append("Available\u00A0RAM:\u00A0$availableRam\u00A0MB")
                        }
                    }

                    if (activeSettings.get(BooleanSetting.PERF_OVERLAY_SHOW_BATTERY_TEMP)) {
                        if (sb.isNotEmpty()) sb.append(dividerString)
                        val batteryTemp = getBatteryTemperature()
                        val tempF = celsiusToFahrenheit(batteryTemp)
                        sb.append(String.format("%.1f°C/%.1f°F", batteryTemp, tempF))
                    }

                    if (activeSettings.get(BooleanSetting.PERF_OVERLAY_BACKGROUND)) {
                        binding.performanceOverlayShowText.setBackgroundResource(
                            R.color.citra_transparent_black
                        )
                    } else {
                        binding.performanceOverlayShowText.setBackgroundResource(0)
                    }

                    binding.performanceOverlayShowText.text = sb.toString()
                }
                perfStatsUpdateHandler.postDelayed(perfStatsUpdater!!, 1000)
            }
            perfStatsUpdateHandler.post(perfStatsUpdater!!)
            binding.performanceOverlayShowText.visibility = View.VISIBLE
        } else {
            binding.performanceOverlayShowText.visibility = View.GONE
        }
    }

    private fun updateStatsPosition(position: Int) {
        val params =
            binding.performanceOverlayShowText.layoutParams as CoordinatorLayout.LayoutParams
        val padding = (20 * resources.displayMetrics.density).toInt() // 20dp
        params.setMargins(padding, 0, padding, 0)

        when (position) {
            0 -> {
                params.gravity = (Gravity.TOP or Gravity.START)
            }

            1 -> {
                params.gravity = (Gravity.TOP or Gravity.CENTER_HORIZONTAL)
            }

            2 -> {
                params.gravity = (Gravity.TOP or Gravity.END)
            }

            3 -> {
                params.gravity = (Gravity.BOTTOM or Gravity.START)
            }

            4 -> {
                params.gravity = (Gravity.BOTTOM or Gravity.CENTER_HORIZONTAL)
            }

            5 -> {
                params.gravity = (Gravity.BOTTOM or Gravity.END)
            }
        }

        binding.performanceOverlayShowText.layoutParams = params
    }

    private fun getBatteryTemperature(): Float {
        try {
            val batteryIntent =
                requireContext().registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED))
            // Temperature in tenths of a degree Celsius
            val temperature = batteryIntent?.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, 0) ?: 0
            // Convert to degrees Celsius
            return temperature / 10.0f
        } catch (e: Exception) {
            return 0.0f
        }
    }

    private fun celsiusToFahrenheit(celsius: Float): Float = (celsius * 9 / 5) + 32

    override fun surfaceCreated(holder: SurfaceHolder) {
        // We purposely don't do anything here.
        // All work is done in surfaceChanged, which we are guaranteed to get even for surface creation.
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        Log.debug("[EmulationFragment] Surface changed. Resolution: " + width + "x" + height)
        emulationState.newSurface(holder.surface)
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        emulationState.clearSurface()
    }

    private val applyCutoutInsets: (View, WindowInsetsCompat) -> WindowInsetsCompat = {
            v,
            windowInsets
        ->
        val cutout = windowInsets.displayCutout
        val mlp = v.layoutParams as ViewGroup.MarginLayoutParams?
        mlp?.setMargins(
            cutout?.safeInsetLeft ?: 0,
            cutout?.safeInsetTop ?: 0,
            cutout?.safeInsetRight ?: 0,
            cutout?.safeInsetBottom ?: 0
        )
        windowInsets
    }

    private fun setInsets() {
        if (!activeSettings.get(BooleanSetting.EXPAND_TO_CUTOUT_AREA)) {
            ViewCompat.setOnApplyWindowInsetsListener(binding.surfaceEmulation, applyCutoutInsets)

            ViewCompat.setOnApplyWindowInsetsListener(
                binding.surfaceInputOverlay,
                applyCutoutInsets
            )
            ViewCompat.setOnApplyWindowInsetsListener(
                binding.performanceOverlayShowText,
                applyCutoutInsets
            )
        }
        ViewCompat.setOnApplyWindowInsetsListener(binding.inGameMenu, applyCutoutInsets)
    }

    private class EmulationState(private val gamePath: String) {
        private var state: State
        private var surface: Surface? = null

        init {
            // Starting state is stopped.
            state = State.STOPPED
        }

        @get:Synchronized
        val isStopped: Boolean
            get() = state == State.STOPPED

        @get:Synchronized
        val isPaused: Boolean
            // Getters for the current state
            get() = state == State.PAUSED

        @get:Synchronized
        val isRunning: Boolean
            get() = state == State.RUNNING

        @Synchronized
        fun stop() {
            if (state == State.STOPPED || !NativeLibrary.isRunning()) {
                Log.warning("[EmulationFragment] Stop called while already stopped.")
            } else {
                Log.debug("[EmulationFragment] Stopping emulation.")
            }
            state = State.STOPPED
            NativeLibrary.stopEmulation()
            EmulationActivity.processGame = null
        }

        // State changing methods
        @Synchronized
        fun pause() {
            if (state != State.PAUSED) {
                state = State.PAUSED
                Log.debug("[EmulationFragment] Pausing emulation.")

                NativeLibrary.pauseEmulation()
                NativeLibrary.playTimeManagerStop()
            } else {
                Log.warning("[EmulationFragment] Pause called while already paused.")
            }
        }

        @Synchronized
        fun unpause() {
            if (state != State.RUNNING) {
                state = State.RUNNING
                Log.debug("[EmulationFragment] Unpausing emulation.")

                NativeLibrary.unPauseEmulation()
                NativeLibrary.playTimeManagerStart(NativeLibrary.playTimeManagerGetCurrentTitleId())
            } else {
                Log.warning("[EmulationFragment] Unpause called while already running.")
            }
        }

        @Synchronized
        fun run(isActivityRecreated: Boolean) {
            if (isActivityRecreated) {
                if (NativeLibrary.isRunning()) {
                    state = State.PAUSED
                }
            } else {
                Log.debug("[EmulationFragment] activity resumed or fresh start")
            }

            // If the surface is set, run now. Otherwise, wait for it to get set.
            if (surface != null) {
                runWithValidSurface()
            }
        }

        // Surface callbacks
        @Synchronized
        fun newSurface(surface: Surface?) {
            this.surface = surface
            if (this.surface != null) {
                runWithValidSurface()
            }
        }

        @Synchronized
        fun clearSurface() {
            if (surface == null) {
                Log.warning("[EmulationFragment] clearSurface called, but surface already null.")
            } else {
                surface = null
                Log.debug("[EmulationFragment] Surface destroyed.")
                when (state) {
                    State.RUNNING -> {
                        NativeLibrary.surfaceDestroyed()
                        state = State.PAUSED
                    }

                    State.PAUSED -> {
                        NativeLibrary.surfaceDestroyed()
                        Log.warning("[EmulationFragment] Surface cleared while emulation paused.")
                    }

                    else -> {
                        Log.warning("[EmulationFragment] Surface cleared while emulation stopped.")
                    }
                }
            }
        }

        private fun runWithValidSurface() {
            NativeLibrary.surfaceChanged(surface!!)
            when (state) {
                State.STOPPED -> {
                    TurboHelper.setTurboEnabled(false, false)
                    Thread({
                        Log.debug("[EmulationFragment] Starting emulation thread.")
                        NativeLibrary.run(gamePath)
                    }, "NativeEmulation").start()
                }

                State.PAUSED -> {
                    Log.debug(
                        "[EmulationFragment] Surface restored while paused. Waiting for resume.."
                    )
                    unpause()
                }

                else -> {
                    Log.debug("[EmulationFragment] Bug, run called while already running.")
                }
            }
            state = State.RUNNING
        }

        private enum class State {
            STOPPED,
            RUNNING,
            PAUSED
        }
    }

    companion object {
        private val perfStatsUpdateHandler = Handler(Looper.myLooper()!!)
    }
}
