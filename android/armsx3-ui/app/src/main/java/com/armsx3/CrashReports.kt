package com.armsx3

import android.app.ActivityManager
import android.app.ApplicationExitInfo
import android.content.Context
import android.os.Build
import androidx.annotation.RequiresApi
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/**
 * Keeps Android's own report of each native crash in ARMSX3-crashes.txt, next to the logs.
 *
 * When native code crashes, the session log just stops: the last lines are lost with the process.
 * Android records the crashing thread and its call stack anyway and lets the app read it at the
 * next start, for as long as it still holds it, so crashes from before this existed may turn up.
 */
object CrashReports {
    private const val MAX_FILE = 2L shl 20

    /** Saves what is new and returns a line for the log, or null when there is nothing new. */
    @RequiresApi(Build.VERSION_CODES.S)
    fun collect(context: Context, folder: File): String? {
        val manager = context.getSystemService(ActivityManager::class.java) ?: return null
        val file = File(folder, "ARMSX3-crashes.txt")
        val known = if (file.isFile) file.readText() else ""
        val time = SimpleDateFormat("yyyy-MM-dd HH:mm:ss", Locale.US)

        val fresh = manager.getHistoricalProcessExitReasons(context.packageName, 0, 16)
            .filter { it.reason == ApplicationExitInfo.REASON_CRASH_NATIVE && "[id ${it.timestamp}]" !in known }
            .sortedBy { it.timestamp }

        if (fresh.isEmpty()) return null

        var traced = 0
        val text = buildString {
            for (info in fresh) {
                append("==== crash at ${time.format(Date(info.timestamp))}, ${info.processName} [id ${info.timestamp}] ====\n")
                val report = runCatching {
                    info.traceInputStream?.use { Tombstone.describe(it.readBytes()) }
                }
                report.getOrNull()?.let { traced++ }
                append(
                    report.fold(
                        { it ?: "Android no longer has the report for this one.\n" },
                        { "The report could not be read: $it\n" },
                    )
                )
                append('\n')
            }
        }

        if (known.length > MAX_FILE) file.writeText(text) else file.appendText(text)
        return "${fresh.size} native crash(es) added to ${file.name}, $traced with a call stack"
    }
}
