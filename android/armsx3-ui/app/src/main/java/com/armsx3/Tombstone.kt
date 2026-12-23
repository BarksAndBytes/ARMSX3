package com.armsx3

/**
 * Turns the crash report Android keeps for a native crash into text.
 *
 * ApplicationExitInfo hands it over as a protobuf (system/core/debuggerd/proto/tombstone.proto).
 * Only the few fields that say where a crash happened are read, by number, so no protobuf library
 * is needed; anything unknown is skipped, which is how the format is meant to grow.
 */
object Tombstone {
    private class Reader(private val data: ByteArray, private var pos: Int, private val end: Int) {
        constructor(data: ByteArray) : this(data, 0, data.size)

        var number = 0L // the value of a varint or fixed field
            private set
        private var from = 0
        private var to = 0
        private var hasBytes = false

        /** The next field's number, or 0 at the end. */
        fun next(): Int {
            if (pos >= end) return 0
            val tag = varint()
            hasBytes = false
            when ((tag and 7).toInt()) {
                0 -> number = varint()
                1 -> number = fixed(8)
                5 -> number = fixed(4)
                2 -> {
                    val size = varint()
                    require(size >= 0 && size <= end - pos) { "truncated" }
                    from = pos
                    to = pos + size.toInt()
                    pos = to
                    hasBytes = true
                }
                else -> error("unknown wire type")
            }
            return (tag ushr 3).toInt()
        }

        fun text(): String = if (hasBytes) String(data, from, to - from, Charsets.UTF_8) else ""

        fun message(): Reader = if (hasBytes) Reader(data, from, to) else Reader(data, 0, 0)

        private fun varint(): Long {
            var out = 0L
            var shift = 0
            while (shift < 64) {
                require(pos < end) { "truncated" }
                val b = data[pos++].toLong()
                out = out or ((b and 0x7f) shl shift)
                if (b and 0x80 == 0L) return out
                shift += 7
            }
            error("bad varint")
        }

        private fun fixed(size: Int): Long {
            require(size <= end - pos) { "truncated" }
            var out = 0L
            for (i in 0 until size) out = out or ((data[pos + i].toLong() and 0xff) shl (8 * i))
            pos += size
            return out
        }
    }

    private class CrashThread {
        var id = 0L
        var name = ""
        val registers = StringBuilder()
        val frames = ArrayList<String>()
    }

    private fun hex(value: Long) = "0x" + java.lang.Long.toHexString(value)

    private fun readFrame(r: Reader): String {
        var relPc = 0L
        var pc = 0L
        var function = ""
        var offset = 0L
        var file = ""
        var buildId = ""
        while (true) {
            when (r.next()) {
                0 -> break
                1 -> relPc = r.number
                2 -> pc = r.number
                4 -> function = r.text()
                5 -> offset = r.number
                6 -> file = r.text()
                8 -> buildId = r.text()
            }
        }
        return buildString {
            append("pc ${hex(relPc)}  ${file.ifEmpty { "<code made at run time, at ${hex(pc)}>" }}")
            if (function.isNotEmpty()) append(" ($function+$offset)")
            if (buildId.isNotEmpty()) append(" [$buildId]")
        }
    }

    private fun readThread(r: Reader): CrashThread {
        val out = CrashThread()
        var registers = 0
        while (true) {
            when (r.next()) {
                0 -> break
                1 -> out.id = r.number
                2 -> out.name = r.text()
                3 -> {
                    val reg = r.message()
                    var name = ""
                    var value = 0L
                    while (true) {
                        when (reg.next()) {
                            0 -> break
                            1 -> name = reg.text()
                            2 -> value = reg.number
                        }
                    }
                    out.registers.append(if (registers++ % 4 == 0) "\n    " else "  ").append("$name=${hex(value)}")
                }
                4 -> out.frames.add(readFrame(r.message()))
            }
        }
        return out
    }

    /** Throws when [data] is not such a report. [otherThreads] caps the short stacks of the rest. */
    fun describe(data: ByteArray, otherThreads: Int = 40): String {
        val r = Reader(data)
        var crashed = 0L
        var signal = "no signal recorded"
        var abort = ""
        val causes = ArrayList<String>()
        val threads = ArrayList<CrashThread>()

        while (true) {
            when (r.next()) {
                0 -> break
                6 -> crashed = r.number
                10 -> {
                    val s = r.message()
                    var name = ""
                    var code = ""
                    var hasAddress = false
                    var address = 0L
                    while (true) {
                        when (s.next()) {
                            0 -> break
                            2 -> name = s.text()
                            4 -> code = s.text()
                            8 -> hasAddress = s.number != 0L
                            9 -> address = s.number
                        }
                    }
                    signal = "$name ($code)" + if (hasAddress) ", fault address ${hex(address)}" else ""
                }
                14 -> abort = r.text()
                15 -> {
                    val c = r.message()
                    while (true) {
                        val field = c.next()
                        if (field == 0) break
                        if (field == 1) causes.add(c.text())
                    }
                }
                16 -> { // map<uint32, Thread>
                    val entry = r.message()
                    while (true) {
                        val field = entry.next()
                        if (field == 0) break
                        if (field == 2) threads.add(readThread(entry.message()))
                    }
                }
            }
        }

        require(threads.isNotEmpty()) { "no threads in it" }

        return buildString {
            append("signal: $signal\n")
            if (abort.isNotEmpty()) append("abort message: $abort\n")
            causes.forEach { append("likely cause: $it\n") }

            threads.firstOrNull { it.id == crashed }?.let { t ->
                append("crashed thread: ${t.name} (${t.id})\n")
                t.frames.forEachIndexed { i, frame -> append("  #$i $frame\n") }
                append("  registers:${t.registers}\n")
            }

            append("other threads:\n")
            // The game's own threads first: they are the ones a crash is usually about
            threads.filter { it.id != crashed }
                .sortedBy { t -> if (Regex("^(PPU|SPU|rsx|RSX)").containsMatchIn(t.name)) 0 else 1 }
                .take(otherThreads)
                .forEach { t ->
                    append("  ${t.name} (${t.id})\n")
                    t.frames.take(6).forEachIndexed { i, frame -> append("    #$i $frame\n") }
                }
        }
    }
}
