// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

package org.citra.citra_emu.utils

import android.os.ParcelFileDescriptor
import android.view.Surface
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import org.citra.citra_emu.NativeLibrary
import org.citra.citra_emu.model.Game

object EmulationState {
    private var state: State = State.STOPPED
    private var gamePath: String? = null
    private val titleId get() = game?.titleId ?: 0L

    private var fd: Int? = null

    private var pendingFd: Int? = null

    @Volatile var game: Game? = null
        private set
    private var surface: Surface? = null
    private var secondarySurface: Surface? = null

    // we want to ensure we are only managing one emulation thread at a time
    private var emulationThread: Thread? = null

    private val _readyToEmulate = MutableStateFlow(false)

    /** Keeps track of when
     * we are ready to show the app, meaninng shader cache load is finished
     */
    val readyToEmulate = _readyToEmulate.asStateFlow()

    // use a stateflow instead of a boolean so can listen for changes
    // used by emulationfragment to show the pause button
    private val _userPausedStateFlow = MutableStateFlow(false)
    val userPausedStateFlow = _userPausedStateFlow.asStateFlow()

    private var systemPaused = false
    private var nativePaused = false
    private var launchRequested = false

    @get:Synchronized
    val isStopped: Boolean
        get() = state == State.STOPPED

    @get:Synchronized
    val isActive: Boolean
        get() = !isStopped

    @get:Synchronized
    val isPaused: Boolean
        // Getters for the current state
        get() = isUserPaused || systemPaused

    @get:Synchronized
    val isUserPaused: Boolean
        get() = _userPausedStateFlow.value

    @get:Synchronized
    val isSystemPaused: Boolean
        get() = systemPaused

    @get:Synchronized
    val isRunning: Boolean
        get() = state == State.RUNNING

    @Synchronized
    fun isSameGameRunning(newGame: Game): Boolean {
        if (state != State.RUNNING && state != State.LAUNCHING) return false
        if (newGame.titleId != 0L && NativeLibrary.getRunningTitleId() == newGame.titleId) {
            return true
        }
        // this will handle homebrew
        return newGame.titleId == 0L && game?.path == newGame.path
    }

    /** Prepare EmulationState to launch a particular application */
    @Synchronized
    fun prepareForLaunch(newGame: Game, path: String, newFd: Int?) {
        if (state == State.RUNNING || state == State.LAUNCHING) {
            if (newGame.titleId == 0L || NativeLibrary.getRunningTitleId() != newGame.titleId) {
                stop()
            } else {
                return
            }
        }
        surface = null
        gamePath = path
        game = newGame
        pendingFd = newFd
        launchRequested = true
        _userPausedStateFlow.value = false
        systemPaused = false
    }

    /** Stop the currently running emulation */
    @Synchronized
    fun stop() {
        Log.debug("[EmulationState] Stopping emulation")
        _readyToEmulate.value = false
        game = null
        // cancel any deferred starts
        launchRequested = false
        if (state == State.LAUNCHING || state == State.RUNNING) state = State.STOPPING
        if (surface != null) {
            surface = null
            NativeLibrary.surfaceDestroyed()
        }
        // don't clear secondary surface here - it belongs to the Presentation
        // in SecondaryDisplay.kt

        if (state != State.STOPPED) {
            NativeLibrary.stopEmulation()
            NativeLibrary.playTimeManagerStop()
        } else {
            // just in case stop somehow gets called while STOPPED, clear the file descriptor
            closeFd()
        }
    }

    /** run the currently loaded application */
    @Synchronized
    fun run() {
        // If the surface is set, run now. Otherwise, wait for it to get set.
        if (surface != null) {
            runWithValidSurface()
        }
    }

    @Synchronized
    fun newSurface(surface: Surface?) {
        Log.debug("[EmulationState] Updating with new serface")
        this.surface = surface
        if (this.surface != null) {
            runWithValidSurface()
        }
    }

    @Synchronized
    fun clearSurface(destroyed: Surface) {
        if (surface == null) {
            Log.warning("[EmulationState] clearSurface called, but surface already null.")
        } else if (surface != destroyed) {
            Log.debug("[EmulationState] clearSurface called on a stale surface")
        } else {
            surface = null
            Log.debug("[EmulationState] Surface destroyed.")
            when (state) {
                State.RUNNING -> {
                    syncNativePause()
                }

                State.LAUNCHING, State.STOPPING -> {
                    Log.warning(
                        "[EmulationState] Surface cleared while emulation launching or stopping"
                    )
                }

                else -> {
                    Log.warning("[EmulationState] Surface cleared while emulation stopped.")
                }
            }
            // NOTE: If in Launching state, this will block the UI thread for a couple of seconds
            // while the app loads. I don't think it needs fixing since it's not very long
            // and the trigger is rare
            NativeLibrary.surfaceDestroyed()
        }
    }

    @Synchronized
    fun newSecondarySurface(s: Surface) {
        secondarySurface = s
        NativeLibrary.secondarySurfaceChanged(s)
        Log.debug("[EmulationState] Updating with new secondary surface")
    }

    @Synchronized
    fun clearSecondarySurface(destroyed: Surface) {
        if (secondarySurface !== destroyed) return // stale callback
        Log.debug("[EmulationState] Destroying secondary surface")
        secondarySurface = null
        NativeLibrary.secondarySurfaceDestroyed()
    }

    @Synchronized
    fun onNativeStarted() {
        if (state == State.STOPPING) {
            NativeLibrary.stopEmulation()
            return
        }
        state = State.RUNNING
        syncNativePause()
    }

    @Synchronized
    fun onLoadComplete() {
        if (state != State.RUNNING) return
        _readyToEmulate.value = true
        if (titleId != 0L && !nativePaused) NativeLibrary.playTimeManagerStart(titleId)
    }

    @Synchronized
    private fun runWithValidSurface() {
        when (state) {
            State.STOPPED -> if (launchRequested) startThread()

            // launch while still stopping, don't start a new one
            State.STOPPING -> {
                Log.debug(
                    "[EmulationState] Started a new app while another is still stopping. Deferring launch."
                )
            }

            State.LAUNCHING, State.RUNNING -> {
                val surf = surface ?: return
                NativeLibrary.surfaceChanged(surf)
                if (state == State.RUNNING) syncNativePause()
            }
        }
    }

    @Synchronized
    private fun startThread() {
        val path = gamePath ?: return
        val surf = surface ?: return
        launchRequested = false
        fd = pendingFd
        Log.debug("[EmulationState] Starting a new thread at path $gamePath")
        NativeLibrary.surfaceChanged(surf)
        state = State.LAUNCHING
        TurboHelper.setTurboEnabled(false, false)
        val t = Thread({
            try {
                NativeLibrary.run(path)
            } finally {
                threadExited(Thread.currentThread())
            }
        }, "NativeEmulation")
        emulationThread = t
        t.start()
    }

    @Synchronized
    private fun threadExited(exitingThread: Thread) {
        if (exitingThread != emulationThread) {
            Log.warning("[EmulationState] A thread ended that was not the current tracked thread")
            return
        }
        Log.debug("[EmulationState] The emulation thread has ended")
        _readyToEmulate.value = false
        emulationThread = null
        _userPausedStateFlow.value = false
        systemPaused = false
        nativePaused = false
        // should generally already be stopped by the stop() command, but just in case
        NativeLibrary.playTimeManagerStop()
        state = State.STOPPED
        // if waiting for this to finishes before starting another thread, start it
        if (launchRequested) {
            startThread()
        } else {
            closeFd()
            gamePath = null
            game = null
        }
    }

    @Synchronized
    private fun closeFd() {
        if (fd != null) {
            ParcelFileDescriptor.adoptFd(fd!!).close()
            fd = null
        }
    }

    // Pause management methods
    @Synchronized
    fun userPause() {
        _userPausedStateFlow.value = true
        syncNativePause()
    }

    @Synchronized
    fun userResume() {
        _userPausedStateFlow.value = false
        syncNativePause()
    }

    @Synchronized
    fun systemPause() {
        systemPaused = true
        syncNativePause()
    }

    @Synchronized
    fun systemResume() {
        systemPaused = false
        syncNativePause()
    }

    @Synchronized
    private fun syncNativePause() {
        if (state != State.RUNNING) return
        if (isPaused || surface == null) nativePause() else nativeResume()
    }

    @Synchronized
    private fun nativePause() {
        if (nativePaused) return
        Log.debug("[EmulationState] Pausing emulation.")
        NativeLibrary.pauseEmulation()
        if (titleId != 0L) NativeLibrary.playTimeManagerStop()
        nativePaused = true
    }

    @Synchronized
    private fun nativeResume() {
        if (!nativePaused) return
        Log.debug("[EmulationState] Unpausing emulation.")
        NativeLibrary.unPauseEmulation()
        if (titleId != 0L) NativeLibrary.playTimeManagerStart(titleId)
        nativePaused = false
    }

    private enum class State {
        STOPPED,
        STOPPING,
        LAUNCHING,
        RUNNING
    }
}
