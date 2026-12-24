package app.organicmaps.settings

import android.os.Handler
import android.os.Looper
import app.organicmaps.sdk.sound.TtsPlayer

object NavSimulator {

    // Sequence of (delay_ms, announcement text) for a simulated ~5-minute route.
    private val SCRIPT = listOf(
        0L        to "In one mile, turn right onto Main Street.",
        20_000L   to "In a half mile, turn right onto Main Street.",
        35_000L   to "In a quarter mile, turn right onto Main Street.",
        50_000L   to "Turn right onto Main Street.",
        55_000L   to "Then, in one mile, turn left onto Oak Avenue.",
        75_000L   to "In a half mile, turn left onto Oak Avenue.",
        90_000L   to "In a quarter mile, turn left onto Oak Avenue.",
        105_000L  to "Turn left onto Oak Avenue.",
        110_000L  to "In one and a half miles, take the exit toward Interstate 40 West.",
        145_000L  to "In a half mile, take the exit toward Interstate 40 West.",
        160_000L  to "In a quarter mile, take the exit toward Interstate 40 West.",
        175_000L  to "Exit toward Interstate 40 West.",
        180_000L  to "In one mile, keep right toward downtown.",
        200_000L  to "In a half mile, keep right toward downtown.",
        215_000L  to "In a quarter mile, keep right toward downtown.",
        230_000L  to "Keep right toward downtown.",
        265_000L  to "In a quarter mile, you will arrive at your destination.",
        280_000L  to "You have arrived."
    )

    private val handler = Handler(Looper.getMainLooper())
    private val pending = mutableListOf<Runnable>()

    var isRunning = false
        private set

    var onStateChanged: Runnable? = null

    fun start() {
        if (isRunning) return
        isRunning = true
        onStateChanged?.run()

        for ((delayMs, text) in SCRIPT) {
            val r = Runnable { TtsPlayer.INSTANCE.speak(text) }
            pending.add(r)
            handler.postDelayed(r, delayMs)
        }

        val done = Runnable {
            isRunning = false
            pending.clear()
            onStateChanged?.run()
        }
        pending.add(done)
        handler.postDelayed(done, SCRIPT.last().first + 3_000L)
    }

    fun stop() {
        for (r in pending) handler.removeCallbacks(r)
        pending.clear()
        TtsPlayer.INSTANCE.stop()
        isRunning = false
        onStateChanged?.run()
    }
}
