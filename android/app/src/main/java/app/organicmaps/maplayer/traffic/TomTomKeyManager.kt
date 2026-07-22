package app.organicmaps.maplayer.traffic

import android.content.Context
import android.content.SharedPreferences
import app.organicmaps.BuildConfig

/**
 * Manages TomTom API keys with per-key monthly request counters.
 *
 * Keys are tried in order. The first key whose UTC-month counter is below the cap is used and
 * its counter is incremented atomically. If all keys are exhausted for the month, acquireKey()
 * returns null and the caller must skip the request.
 *
 * Counters are namespaced by UTC month (YYYYMM) so they reset automatically at the start of
 * each calendar month without any cleanup job.
 *
 * The cap per key is 190,000 — leaving a 10,000-request safety buffer below TomTom's 200,000
 * free-tier monthly allowance for Traffic Flow & Incidents Raster Tiles (as of mid-2026).
 */
class TomTomKeyManager(context: Context) {

    private val prefs: SharedPreferences =
        context.applicationContext.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)

    private val keys: List<String> = listOf(
        BuildConfig.TOMTOM_TRAFFIC_API_KEY_1,
        BuildConfig.TOMTOM_TRAFFIC_API_KEY_2,
        BuildConfig.TOMTOM_TRAFFIC_API_KEY_3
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
        val month = utcMonth()
        for ((index, key) in keys.withIndex()) {
            val countKey = "count_${index}_$month"
            val count = prefs.getInt(countKey, 0)
            if (count < MAX_MONTHLY_REQUESTS_PER_KEY) {
                prefs.edit().putInt(countKey, count + 1).apply()
                return key
            }
        }
        return null
    }

    /** Returns the remaining requests available across all keys for this month. */
    @Synchronized
    fun remainingThisMonth(): Int {
        val month = utcMonth()
        var remaining = 0
        for (index in keys.indices) {
            val count = prefs.getInt("count_${index}_$month", 0)
            remaining += maxOf(0, MAX_MONTHLY_REQUESTS_PER_KEY - count)
        }
        return remaining
    }

    private fun utcMonth(): String {
        val cal = java.util.Calendar.getInstance(java.util.TimeZone.getTimeZone("UTC"))
        return "%d%02d".format(cal.get(java.util.Calendar.YEAR), cal.get(java.util.Calendar.MONTH) + 1)
    }

    companion object {
        private const val PREFS_NAME = "tomtom_key_manager"
        private const val MAX_MONTHLY_REQUESTS_PER_KEY = 190_000
    }
}
