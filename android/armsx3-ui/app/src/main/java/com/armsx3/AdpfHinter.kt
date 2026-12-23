package com.armsx3

import android.content.Context
import android.os.Build
import android.os.PerformanceHintManager
import android.os.SystemClock
import androidx.annotation.RequiresApi
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import com.armsx3.core.ARMSX3

/**
 * Drives Android's PerformanceHintManager from the emulator's own frame timing.
 *
 * The session covers the threads that set the frame rate: the RSX thread and whichever PPU and SPU
 * threads are busy. With the RSX thread alone, a game held up by its PPU or SPU code looked idle to
 * Android, since the RSX thread was only waiting for it, and the cores stayed at mid clocks.
 *
 * What is reported follows from that ([FrameHint]): a game that misses 30 or 60 fps is reported
 * late, and one that holds it is reported by how busy its busiest PPU or RSX thread is, so a game
 * locked at 30 is not boosted for nothing.
 *
 * API 31+. Below that this is inert, which is correct -- the API does not exist.
 */
object AdpfHinter {
    private var job: Job? = null
    private var session: PerformanceHintManager.Session? = null
    private var sessionTids: Set<Int> = emptySet()
    private var sampler: BusyThreads? = null
    private var sampledAt = 0L
    private var lastFrames = 0L
    private var refusals = 0

    private const val TICK_MS = 100L
    private const val SAMPLE_MS = 2000L
    private const val MAX_REFUSALS = 5

    fun setEnabled(context: Context, enabled: Boolean) {
        if (!enabled || Build.VERSION.SDK_INT < Build.VERSION_CODES.S) {
            stop()
            return
        }

        if (job != null) return

        val manager = runCatching {
            context.getSystemService(PerformanceHintManager::class.java)
        }.getOrNull() ?: return

        refusals = 0
        job = CoroutineScope(Dispatchers.Default).launch {
            while (isActive) {
                runCatching { tick(manager) }
                delay(TICK_MS)
            }
        }
    }

    // Only ever has a session on Android 12+ (setEnabled returns before that).
    @RequiresApi(Build.VERSION_CODES.S)
    private fun closeSession() {
        runCatching { session?.close() }
        session = null
        sessionTids = emptySet()
    }

    fun stop() {
        job?.cancel()
        job = null
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) closeSession()
        sampler = null
        sampledAt = 0L
    }

    private fun log(message: String) {
        runCatching { ARMSX3.instance.logAndroid("CPU clock hint: $message") }
    }

    @RequiresApi(Build.VERSION_CODES.S)
    private fun tick(manager: PerformanceHintManager) {
        val periodNs = ARMSX3.instance.getFramePeriodNs()
        val rsxTid = ARMSX3.instance.getRsxThreadTid()
        val frames = ARMSX3.instance.getPresentedFrames()

        // 0 means the core has not measured a frame yet (or is too old to export this). Feeding
        // that to the OS would be worse than staying quiet. No new frame: paused, or loading.
        if (periodNs <= 0L || rsxTid == 0 || frames == lastFrames) return
        lastFrames = frames

        val now = SystemClock.elapsedRealtime()
        val threads = sampler ?: BusyThreads().also { sampler = it }

        if (now - sampledAt >= SAMPLE_MS) {
            sampledAt = now
            threads.sample(System.nanoTime())
            retarget(manager, threads, rsxTid, periodNs)
        }

        val hint = FrameHint.of(periodNs, threads.busiestShare)

        // Target first: the duration is judged against the current one.
        runCatching {
            session?.updateTargetWorkDuration(hint.targetNs)
            session?.reportActualWorkDuration(hint.actualNs)
        }
    }

    /** Rebuilds the session when a thread that matters is missing from it, or one of its has gone. */
    @RequiresApi(Build.VERSION_CODES.S)
    private fun retarget(manager: PerformanceHintManager, threads: BusyThreads, rsxTid: Int, periodNs: Long) {
        val wanted = threads.busy + rsxTid
        val alive = sessionTids.all { it == rsxTid || it in threads.alive }

        if (session != null && alive && sessionTids.containsAll(wanted)) return
        if (refusals >= MAX_REFUSALS) return

        // Threads that were busy before stay in while they live, so a game whose load moves between
        // its SPU threads does not rebuild the session every time.
        val tids = (wanted + sessionTids.filter { it in threads.alive }).toSet()
        closeSession()

        val created = runCatching {
            manager.createHintSession(tids.toIntArray(), FrameHint.of(periodNs, threads.busiestShare).targetNs)
        }

        session = created.getOrNull()

        if (session == null) {
            // Asked again at the next sample: a thread can end between being listed and being named
            if (++refusals == MAX_REFUSALS) log("not available on this phone (${created.exceptionOrNull() ?: "refused"})")
            return
        }

        refusals = 0
        sessionTids = tids
        log("covering ${tids.size} threads")
    }
}
