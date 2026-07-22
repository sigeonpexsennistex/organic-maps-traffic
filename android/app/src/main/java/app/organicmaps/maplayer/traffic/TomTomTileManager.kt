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
 * New tiles (not seen in the last refresh) are fetched immediately with no cooldown,
 * matching the Google Maps behaviour of instant traffic on pan/zoom to a new area.
 * Re-fetching the same tiles (periodic refresh of an unchanged viewport) is throttled
 * to at most once per minute, since TomTom only publishes updated flow data that often.
 *
 *  - at most MAX_TILES_PER_REFRESH source tiles per refresh cycle
 *  - monthly cap enforced by [TomTomKeyManager] (incremented before each HTTP attempt)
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
    private var lastTileSet = emptySet<TileKey>()
    private var lastRefreshMs = 0L

    @Synchronized
    fun refreshTiles(tiles: List<Triple<Int, Int, Int>>, callback: TileCallback) {
        val now = System.currentTimeMillis()
        val requested = tiles.take(MAX_TILES_PER_REFRESH).map { (z, x, y) -> TileKey(z, x, y) }

        val newTiles = requested.filter { it !in lastTileSet }
        val existingTiles = requested.filter { it in lastTileSet }

        // Fetch tiles not seen before immediately — new viewport, pan, or zoom.
        for (tile in newTiles) {
            fetchTile(tile.z, tile.x, tile.y, callback)
        }

        // Re-fetch already-loaded tiles only if the refresh interval has elapsed.
        if (existingTiles.isNotEmpty() && now - lastRefreshMs >= MIN_REFRESH_INTERVAL_MS) {
            for (tile in existingTiles) {
                fetchTile(tile.z, tile.x, tile.y, callback)
            }
        }

        if (newTiles.isNotEmpty() || now - lastRefreshMs >= MIN_REFRESH_INTERVAL_MS) {
            lastRefreshMs = now
            lastTileSet = requested.toSet()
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
        private const val MAX_TILES_PER_REFRESH = 60
        private const val MIN_REFRESH_INTERVAL_MS = 60_000L
        private const val CONNECT_TIMEOUT_MS = 10_000
        private const val READ_TIMEOUT_MS = 15_000
    }
}
