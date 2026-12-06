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
