package org.citra.citra_emu.utils

import android.view.Surface
import org.citra.citra_emu.NativeLibrary
import org.citra.citra_emu.activities.EmulationActivity

object EmulationState {
    private var state: State = State.STOPPED
    private var gamePath: String? = null
    private var surface: Surface? = null

    private var userPaused = false
    private var systemPaused = false

    private var secondarySurface: Surface? = null

    @get:Synchronized
    val isStopped: Boolean
        get() = state == State.STOPPED

    @get:Synchronized
    val isPaused: Boolean
        // Getters for the current state
        get() = userPaused || systemPaused

    @get:Synchronized
    val isUserPaused: Boolean
        get() = userPaused

    @get:Synchronized
    val isSystemPaused: Boolean
        get() = systemPaused

    @get:Synchronized
    val isRunning: Boolean
        get() = state == State.RUNNING

    @Synchronized
    fun prepareForGame(path: String, titleId: Long) {
        when (state) {
            State.STOPPING -> {
                stop()
            }

            State.RUNNING, State.LAUNCHING -> {
                if (titleId == 0L || NativeLibrary.getRunningTitleId() != titleId) {
                    stop()
                }
            }

            State.STOPPED -> {}
        }
        gamePath = path
    }

    @Synchronized
    fun stop() {
        if (state == State.STOPPED || !NativeLibrary.isRunning()) {
            Log.warning("[EmulationState] Stop called while already stopped.")
        } else {
            Log.debug("[EmulationState] Stopping emulation.")
        }
        state = State.STOPPED
        if (surface != null) {
            surface = null
            NativeLibrary.surfaceDestroyed()
        }
        // don't clear secondary surface here - it belongs to the Presentation
        // in SecondaryDisplay.kt

        NativeLibrary.stopEmulation()
        userPaused = false
        systemPaused = false
        EmulationActivity.processGame = null
    }

// State changing methods
    @Synchronized
    fun userPause() {
        userPaused = true
        syncNativePause()
    }

    @Synchronized
    fun userResume() {
        userPaused = false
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
        Log.debug("[EmulationState] Pausing emulation.")
        NativeLibrary.pauseEmulation()
        NativeLibrary.playTimeManagerStop()
    }

    @Synchronized
    private fun nativeResume() {
        Log.debug("[EmulationState] Unpausing emulation.")
        NativeLibrary.unPauseEmulation()
        NativeLibrary.playTimeManagerStart(NativeLibrary.playTimeManagerGetCurrentTitleId())
    }

    @Synchronized
    fun run(isActivityRecreated: Boolean) {
        if (isActivityRecreated) {
            if (NativeLibrary.isRunning()) {
                systemPause()
            }
        } else {
            Log.debug("[EmulationState] activity resumed or fresh start")
        }

        // If the surface is set, run now. Otherwise, wait for it to get set.
        if (surface != null) {
            runWithValidSurface()
        }
    }

    @Synchronized
    fun newSurface(surface: Surface?) {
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
                    NativeLibrary.surfaceDestroyed()
                    systemPause()
                }

                State.LAUNCHING, State.STOPPING -> {
                    NativeLibrary.surfaceDestroyed()
                    Log.warning(
                        "[EmulationState] Surface cleared while emulation launching or stopping"
                    )
                }

                else -> {
                    Log.warning("[EmulationState] Surface cleared while emulation stopped.")
                }
            }
        }
    }

    @Synchronized
    fun newSecondarySurface(s: Surface) {
        secondarySurface = s
        NativeLibrary.secondarySurfaceChanged(s)
    }

    @Synchronized
    fun clearSecondarySurface(destroyed: Surface) {
        if (secondarySurface !== destroyed) return // stale callback
        secondarySurface = null
        NativeLibrary.secondarySurfaceDestroyed()
    }

    fun onNativeStarted() {
        if (state == State.STOPPING) {
            stop()
            return
        }
        state = State.RUNNING
        systemResume()
        syncNativePause()
    }

    private fun runWithValidSurface() {
        NativeLibrary.surfaceChanged(surface!!)
        when (state) {
            State.STOPPED -> {
                val path = gamePath ?: return
                state = State.LAUNCHING
                TurboHelper.setTurboEnabled(false, false)
                Thread({
                    try {
                        Log.debug("[EmulationState] Starting emulation thread.")
                        NativeLibrary.run(path)
                        systemPaused = false
                    } finally {
                        synchronized(EmulationState) {
                            // if the thread ends on its own, reset state
                            state = State.STOPPED
                        }
                    }
                }, "NativeEmulation").start()
            }

            State.RUNNING -> {
                syncNativePause()
                Log.debug("[EmulationState] run called while already running, resuming")
            }

            else -> {
                Log.debug(
                    "[EmulationState] Run called while already launching or stopping, ignoring."
                )
            }
        }
    }

    private enum class State {
        STOPPED,
        STOPPING,
        LAUNCHING,
        RUNNING
    }
}
