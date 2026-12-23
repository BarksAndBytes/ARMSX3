package com.armsx3

import java.io.File

/** What to tell Android about the last frame: the time it had, and the time it took. */
class FrameHint(val targetNs: Long, val actualNs: Long) {
    companion object {
        private const val FRAME_60 = 16_666_667L
        private const val FRAME_30 = 33_333_333L

        /**
         * [periodNs] is the time between the last two frames, [busyShare] how much of the time the
         * busiest PPU or RSX thread was running (0..1).
         *
         * PS3 games run at 60 or 30, so the target is the faster one the frame came close to, and
         * 30 for anything slower.
         */
        fun of(periodNs: Long, busyShare: Double): FrameHint {
            val target = if (periodNs < FRAME_30 * 3 / 4) FRAME_60 else FRAME_30

            // Late by more than the wobble of a paced game: the whole frame counts as work. Capped,
            // because a loading screen's long frames say nothing about clocks.
            if (periodNs > target * 11 / 10) return FrameHint(target, periodNs.coerceAtMost(target * 3))

            return FrameHint(target, (target * busyShare).toLong().coerceIn(target / 10, target))
        }
    }
}

/** Finds the emulator's busy threads from /proc, by the CPU time each used between two samples. */
class BusyThreads(private val root: File = File("/proc/self/task")) {
    /** PPU and SPU threads that ran for at least [BUSY] of the time between the last two samples. */
    var busy: Set<Int> = emptySet()
        private set

    /** Every PPU, SPU and RSX thread there is. */
    var alive: Set<Int> = emptySet()
        private set

    /** The busiest PPU or RSX thread. SPU threads are left out: they also run while they poll. */
    var busiestShare = 1.0
        private set

    private val names = HashMap<Int, String>()
    private var before = HashMap<Int, Long>()
    private var beforeNs = 0L

    fun sample(nowNs: Long) {
        val ran = HashMap<Int, Long>()
        val tids = root.list().orEmpty().mapNotNull { it.toIntOrNull() }
        names.keys.retainAll(tids.toSet())

        for (tid in tids) {
            // Read once per thread, except while it may still carry the name of the one that made it
            val name = names[tid]?.takeIf { before.containsKey(tid) || !isOurs(it) }
                ?: read("$tid/comm").trim().also { names[tid] = it }
            if (!isOurs(name)) continue
            ran[tid] = read("$tid/schedstat").substringBefore(' ').trim().toLongOrNull() ?: continue
        }

        val elapsed = nowNs - beforeNs

        if (beforeNs != 0L && elapsed > 0) {
            val shares = ran.mapNotNull { (tid, ns) ->
                before[tid]?.let { tid to (ns - it).coerceAtLeast(0) / elapsed.toDouble() }
            }
            busy = shares.filter { it.second >= BUSY && names[it.first] != RSX }.map { it.first }.toSet()
            busiestShare = shares.filter { names[it.first]?.startsWith("SPU[") == false }
                .maxOfOrNull { it.second }?.coerceAtMost(1.0) ?: 1.0
        }

        alive = ran.keys.toSet()
        before = ran
        beforeNs = nowNs
    }

    private fun isOurs(name: String) = name == RSX || name.startsWith("PPU[") || name.startsWith("SPU[")

    // A thread can end between being listed and being read
    private fun read(path: String): String = runCatching { File(root, path).readText() }.getOrDefault("")

    private companion object {
        const val RSX = "rsx::thread"
        const val BUSY = 0.15
    }
}
