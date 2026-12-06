# Copyright 2023 Citra Emulator Project
# Licensed under GPLv2 or any later version
# Refer to the license.txt file included.

# To get usable stack traces
-dontobfuscate

# Prevents crashing when using Wini
-keep class org.ini4j.spi.IniParser
-keep class org.ini4j.spi.IniBuilder
-keep class org.ini4j.spi.IniFormatter

# Suppress warnings for R8
-dontwarn org.bouncycastle.jsse.BCSSLParameters
-dontwarn org.bouncycastle.jsse.BCSSLSocket
-dontwarn org.bouncycastle.jsse.provider.BouncyCastleJsseProvider
-dontwarn org.conscrypt.Conscrypt$Version
-dontwarn org.conscrypt.Conscrypt
-dontwarn org.conscrypt.ConscryptHostnameVerifier
-dontwarn org.openjsse.javax.net.ssl.SSLParameters
-dontwarn org.openjsse.javax.net.ssl.SSLSocket
-dontwarn org.openjsse.net.ssl.OpenJSSE
-dontwarn java.beans.Introspector
-dontwarn java.beans.VetoableChangeListener
-dontwarn java.beans.VetoableChangeSupport

# Android XR system extension libraries are provided on XR devices at runtime.
# Keep Jetpack XR / SplitEngine / Impress classes and callbacks so R8 does not
# strip methods invoked dynamically by com.android.extensions.xr.jar.
-dontwarn android.extensions.xr.**
-dontwarn com.android.extensions.xr.**
-keep class androidx.xr.** { *; }
-keep interface androidx.xr.** { *; }
-keep class com.google.androidxr.** { *; }
-keep class com.google.ar.imp.** { *; }
-keep class com.google.imp.** { *; }
-keep class * implements com.android.extensions.xr.function.Consumer { *; }
-keep class * implements android.extensions.xr.function.Consumer { *; }

# Don't include VERBOSE log calls in release builds
-assumenosideeffects class android.util.Log {
    public static int v(...);
}
