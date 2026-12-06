// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

package org.citra.citra_emu.utils

import androidx.drawerlayout.widget.DrawerLayout
import androidx.preference.PreferenceManager
import org.citra.citra_emu.CitraApplication
import org.citra.citra_emu.overlay.ButtonSlidingMode
import org.citra.citra_emu.xr.XrDeviceUtil

object EmulationMenuSettings {
    private val preferences =
        PreferenceManager.getDefaultSharedPreferences(CitraApplication.appContext)

    var joystickRelCenter: Boolean
        get() = preferences.getBoolean("EmulationMenuSettings_JoystickRelCenter", true)
        set(value) {
            preferences.edit()
                .putBoolean("EmulationMenuSettings_JoystickRelCenter", value)
                .apply()
        }
    var dpadSlide: Boolean
        get() = preferences.getBoolean("EmulationMenuSettings_DpadSlideEnable", true)
        set(value) {
            preferences.edit()
                .putBoolean("EmulationMenuSettings_DpadSlideEnable", value)
                .apply()
        }
    var buttonSlide: Int
        get() = preferences.getInt(
            "EmulationMenuSettings_ButtonSlideMode",
            ButtonSlidingMode.Disabled.int
        )
        set(value) {
            preferences.edit()
                .putInt("EmulationMenuSettings_ButtonSlideMode", value)
                .apply()
        }

    var hapticFeedback: Boolean
        get() = preferences.getBoolean("EmulationMenuSettings_HapticFeedback", true)
        set(value) {
            preferences.edit()
                .putBoolean("EmulationMenuSettings_HapticFeedback", value)
                .apply()
        }
    var swapScreens: Boolean
        get() = preferences.getBoolean("EmulationMenuSettings_SwapScreens", false)
        set(value) {
            preferences.edit()
                .putBoolean("EmulationMenuSettings_SwapScreens", value)
                .apply()
        }
    var showOverlay: Boolean
        get() = preferences.getBoolean(
            "EmulationMenuSettings_ShowOverlay",
            !XrDeviceUtil.isAndroidXr(CitraApplication.appContext)
        )
        set(value) {
            preferences.edit()
                .putBoolean("EmulationMenuSettings_ShowOverlay", value)
                .apply()
        }
    var xrSpatialMode: Boolean
        get() = preferences.getBoolean(
            "EmulationMenuSettings_XrSpatialMode",
            XrDeviceUtil.hasSpatialApi(CitraApplication.appContext)
        )
        set(value) {
            preferences.edit()
                .putBoolean("EmulationMenuSettings_XrSpatialMode", value)
                .apply()
        }
    var xrStereoEnabled: Boolean
        get() = preferences.getBoolean("EmulationMenuSettings_XrStereoEnabled", true)
        set(value) {
            preferences.edit()
                .putBoolean("EmulationMenuSettings_XrStereoEnabled", value)
                .apply()
        }
    var xrQualityDefaultsApplied: Boolean
        get() = preferences.getBoolean("EmulationMenuSettings_XrQualityDefaultsApplied", false)
        set(value) {
            preferences.edit()
                .putBoolean("EmulationMenuSettings_XrQualityDefaultsApplied", value)
                .apply()
        }
    var xrLayoutPreset: Int
        get() = preferences.getInt("EmulationMenuSettings_XrLayoutPreset", 0)
        set(value) {
            preferences.edit()
                .putInt("EmulationMenuSettings_XrLayoutPreset", value)
                .apply()
        }
    var xrPassthroughMode: Int
        get() = preferences.getInt("EmulationMenuSettings_XrPassthroughMode", 0)
        set(value) {
            preferences.edit()
                .putInt("EmulationMenuSettings_XrPassthroughMode", value)
                .apply()
        }
    var xrHasCustomTopLayout: Boolean
        get() = preferences.getBoolean("EmulationMenuSettings_XrHasCustomTopLayout", false)
        set(value) {
            preferences.edit()
                .putBoolean("EmulationMenuSettings_XrHasCustomTopLayout", value)
                .apply()
        }
    var xrHasCustomBottomLayout: Boolean
        get() = preferences.getBoolean("EmulationMenuSettings_XrHasCustomBottomLayout", false)
        set(value) {
            preferences.edit()
                .putBoolean("EmulationMenuSettings_XrHasCustomBottomLayout", value)
                .apply()
        }

    fun saveXrPose(prefix: String, x: Float, y: Float, z: Float, qx: Float, qy: Float, qz: Float, qw: Float, width: Float) {
        preferences.edit()
            .putFloat("${prefix}_x", x)
            .putFloat("${prefix}_y", y)
            .putFloat("${prefix}_z", z)
            .putFloat("${prefix}_qx", qx)
            .putFloat("${prefix}_qy", qy)
            .putFloat("${prefix}_qz", qz)
            .putFloat("${prefix}_qw", qw)
            .putFloat("${prefix}_w", width)
            .apply()
    }

    fun loadXrPose(prefix: String): FloatArray? {
        if (!preferences.contains("${prefix}_w")) return null
        return floatArrayOf(
            preferences.getFloat("${prefix}_x", 0f),
            preferences.getFloat("${prefix}_y", 0f),
            preferences.getFloat("${prefix}_z", 0f),
            preferences.getFloat("${prefix}_qx", 0f),
            preferences.getFloat("${prefix}_qy", 0f),
            preferences.getFloat("${prefix}_qz", 0f),
            preferences.getFloat("${prefix}_qw", 1f),
            preferences.getFloat("${prefix}_w", 0.68f)
        )
    }

    fun clearXrCustomLayouts() {
        xrHasCustomTopLayout = false
        xrHasCustomBottomLayout = false
    }

    fun getGameXrDepth(gameKey: String): Int? =
        if (preferences.contains("XrGameDepth_$gameKey")) {
            preferences.getInt("XrGameDepth_$gameKey", 50)
        } else {
            null
        }

    fun setGameXrDepth(gameKey: String, depth: Int) {
        preferences.edit().putInt("XrGameDepth_$gameKey", depth).apply()
    }

    fun getGameXrResolution(gameKey: String): Int? =
        if (preferences.contains("XrGameRes_$gameKey")) {
            preferences.getInt("XrGameRes_$gameKey", 4)
        } else {
            null
        }

    fun setGameXrResolution(gameKey: String, factor: Int) {
        preferences.edit().putInt("XrGameRes_$gameKey", factor).apply()
    }
    var xrHasSavedDisplaySettings: Boolean
        get() = preferences.getBoolean("EmulationMenuSettings_XrHasSavedDisplaySettings", false)
        set(value) {
            preferences.edit()
                .putBoolean("EmulationMenuSettings_XrHasSavedDisplaySettings", value)
                .apply()
        }
    var xrSavedScreenLayout: Int
        get() = preferences.getInt("EmulationMenuSettings_XrSavedScreenLayout", 0)
        set(value) {
            preferences.edit()
                .putInt("EmulationMenuSettings_XrSavedScreenLayout", value)
                .apply()
        }
    var xrSavedEnableSecondaryDisplay: Boolean
        get() = preferences.getBoolean("EmulationMenuSettings_XrSavedEnableSecondaryDisplay", false)
        set(value) {
            preferences.edit()
                .putBoolean("EmulationMenuSettings_XrSavedEnableSecondaryDisplay", value)
                .apply()
        }
    var xrSavedSecondaryDisplayLayout: Int
        get() = preferences.getInt("EmulationMenuSettings_XrSavedSecondaryDisplayLayout", 2)
        set(value) {
            preferences.edit()
                .putInt("EmulationMenuSettings_XrSavedSecondaryDisplayLayout", value)
                .apply()
        }
    var xrSavedStereoMode: Int
        get() = preferences.getInt("EmulationMenuSettings_XrSavedStereoMode", 0)
        set(value) {
            preferences.edit()
                .putInt("EmulationMenuSettings_XrSavedStereoMode", value)
                .apply()
        }
    var xrSavedRender3dWhichDisplay: Int
        get() = preferences.getInt("EmulationMenuSettings_XrSavedRender3dWhichDisplay", 0)
        set(value) {
            preferences.edit()
                .putInt("EmulationMenuSettings_XrSavedRender3dWhichDisplay", value)
                .apply()
        }
    var drawerLockMode: Int
        get() = preferences.getInt(
            "EmulationMenuSettings_DrawerLockMode",
            DrawerLayout.LOCK_MODE_LOCKED_CLOSED
        )
        set(value) {
            preferences.edit()
                .putInt("EmulationMenuSettings_DrawerLockMode", value)
                .apply()
        }
}
