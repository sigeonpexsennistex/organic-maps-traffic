package app.organicmaps.maplayer.traffic

import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.launch
import java.net.HttpURLConnection
import java.net.URL

/**
 * Fetches TomTom traffic flow raster tiles and delivers them to a [TileCallback].
 *
 * Enforces the request discipline from docs/TOMTOM_TRAFFIC.md:
 *  - at most MAX_TILES_PER_REFRESH source tiles per refresh cycle
 *  - at most one refresh per minute
 *  - daily cap enforced by [TomTomKeyManager] (incremented before each HTTP attempt)
 *  - in-flight requests are deduplicated per tile coordinate
 *  - tiles are no-store; no disk or HTTP cache is used
 */
class TomTomTileManager(context: Context) {

    interface TileCallback {
        fun onTileReady(z: Int, x: Int, y: Int, bitmap: Bitmap)
        fun onTileFailed(z: Int, x: Int, y: Int)
        fun onQuotaExhausted()
    }

    private val keyManager = TomTomKeyManager(context)
    private val scope = CoroutineScope(Dispatchers.IO + SupervisorJob())

    private val inFlight = mutableMapOf<TileKey, Job>()
    private var lastRefreshMs = 0L

    @Synchronized
    fun refreshTiles(tiles: List<Triple<Int, Int, Int>>, callback: TileCallback) {
        val now = System.currentTimeMillis()
        if (now - lastRefreshMs < MIN_REFRESH_INTERVAL_MS) return
        lastRefreshMs = now

        val batch = tiles.take(MAX_TILES_PER_REFRESH)
        for ((z, x, y) in batch) {
            fetchTile(z, x, y, callback)
        }
    }

    @Synchronized
    fun cancelTile(z: Int, x: Int, y: Int) {
        inFlight.remove(TileKey(z, x, y))?.cancel()
    }

    @Synchronized
    fun cancelAll() {
        inFlight.values.forEach { it.cancel() }
        inFlight.clear()
    }

    private fun fetchTile(z: Int, x: Int, y: Int, callback: TileCallback) {
        val key = TileKey(z, x, y)
        if (inFlight.containsKey(key)) return

        val apiKey = keyManager.acquireKey()
        if (apiKey == null) {
            callback.onQuotaExhausted()
            return
        }

        val job = scope.launch {
            val url = tileUrl(z, x, y, apiKey)
            var connection: HttpURLConnection? = null
            try {
                connection = (URL(url).openConnection() as HttpURLConnection).apply {
                    connectTimeout = CONNECT_TIMEOUT_MS
                    readTimeout = READ_TIMEOUT_MS
                    useCaches = false
                    setRequestProperty("Cache-Control", "no-store")
                }
                if (connection.responseCode == HttpURLConnection.HTTP_OK) {
                    val bitmap = BitmapFactory.decodeStream(connection.inputStream)
                    if (bitmap != null) callback.onTileReady(z, x, y, bitmap)
                    else callback.onTileFailed(z, x, y)
                } else {
                    callback.onTileFailed(z, x, y)
                }
            } catch (_: Exception) {
                callback.onTileFailed(z, x, y)
            } finally {
                connection?.disconnect()
                synchronized(this@TomTomTileManager) { inFlight.remove(key) }
            }
        }

        inFlight[key] = job
    }

    private fun tileUrl(z: Int, x: Int, y: Int, apiKey: String): String =
        "https://api.tomtom.com/traffic/map/4/tile/flow/relative/$z/$x/$y.png?key=$apiKey"

    private data class TileKey(val z: Int, val x: Int, val y: Int)

    companion object {
        private const val MAX_TILES_PER_REFRESH = 30
        private const val MIN_REFRESH_INTERVAL_MS = 60_000L
        private const val CONNECT_TIMEOUT_MS = 10_000
        private const val READ_TIMEOUT_MS = 15_000
    }
}
