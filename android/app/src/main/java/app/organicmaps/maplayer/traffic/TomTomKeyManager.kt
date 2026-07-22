package app.organicmaps.maplayer.traffic

import android.content.Context
import android.content.SharedPreferences
import app.organicmaps.BuildConfig

/**
 * Manages dual TomTom API keys with per-key daily request counters.
 *
 * Keys are tried in order. The first key whose UTC-day counter is below the cap is used and
 * its counter is incremented atomically. If both keys are exhausted for the day, acquireKey()
 * returns null and the caller must skip the request.
 *
 * Counters are namespaced by UTC day (days since Unix epoch) so they reset automatically
 * at midnight UTC without any cleanup job.
 */
class TomTomKeyManager(context: Context) {

    private val prefs: SharedPreferences =
        context.applicationContext.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)

    private val keys: List<String> = listOf(
        BuildConfig.TOMTOM_TRAFFIC_API_KEY_1,
        BuildConfig.TOMTOM_TRAFFIC_API_KEY_2
    ).filter { it.isNotEmpty() }

    /**
     * Returns an API key to use for the next request and increments its daily counter,
     * or null if all keys are exhausted for today.
     *
     * Thread-safe. The counter is incremented before the HTTP attempt is made, so failed
     * or cancelled requests still count against the daily cap — matching TomTom's billing.
     */
    @Synchronized
    fun acquireKey(): String? {
        val today = utcDay()
        for ((index, key) in keys.withIndex()) {
            val countKey = "count_${index}_$today"
            val count = prefs.getInt(countKey, 0)
            if (count < MAX_DAILY_REQUESTS_PER_KEY) {
                prefs.edit().putInt(countKey, count + 1).apply()
                return key
            }
        }
        return null
    }

    /** Returns the remaining requests available across all keys for today. */
    @Synchronized
    fun remainingToday(): Int {
        val today = utcDay()
        var remaining = 0
        for (index in keys.indices) {
            val count = prefs.getInt("count_${index}_$today", 0)
            remaining += maxOf(0, MAX_DAILY_REQUESTS_PER_KEY - count)
        }
        return remaining
    }

    private fun utcDay(): Int = (System.currentTimeMillis() / MS_PER_DAY).toInt()

    companion object {
        private const val PREFS_NAME = "tomtom_key_manager"
        private const val MAX_DAILY_REQUESTS_PER_KEY = 43_200
        private const val MS_PER_DAY = 86_400_000L
    }
}
