// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

package org.citra.citra_emu.xr

import android.content.Context

object XrDeviceUtil {
    private const val FEATURE_XR_API_SPATIAL = "android.software.xr.api.spatial"
    private const val FEATURE_XR_API_OPENXR = "android.software.xr.api.openxr"

    fun hasSpatialApi(context: Context): Boolean =
        context.packageManager.hasSystemFeature(FEATURE_XR_API_SPATIAL)

    fun isAndroidXr(context: Context): Boolean =
        hasSpatialApi(context) || context.packageManager.hasSystemFeature(FEATURE_XR_API_OPENXR)
}
