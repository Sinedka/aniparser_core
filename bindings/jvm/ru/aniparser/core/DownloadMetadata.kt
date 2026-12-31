package ru.aniparser.core

import org.json.JSONArray
import org.json.JSONObject
import java.net.HttpURLConnection
import java.net.URL
import java.util.concurrent.Executors
import java.util.concurrent.Future

// Only poll() merges results into the journal. Network workers never mutate it.
internal class DownloadMetadata(private val request: (JSONObject) -> JSONObject) {
    private val pool = Executors.newFixedThreadPool(3)
    private val tasks = mutableMapOf<Pair<String, Int>, Future<JSONObject>>()

    fun poll(jobs: Map<java.io.File, JSONObject>, online: Boolean) {
        val wanted = mutableSetOf<Pair<String, Int>>()
        for ((file, job) in jobs) {
            val details = job.optJSONObject("details") ?: continue
            val files = job.getJSONArray("files")
            if ((0 until files.length()).none { files.isNull(it) &&
                    job.optJSONObject("cancelled")?.has(it.toString()) != true &&
                    job.optJSONObject("paused")?.has(it.toString()) != true }) continue
            // Older journals extrapolated a single HEAD response over the whole playlist.
            if (job.optInt("size_version") < 2) {
                var refresh = false
                for (i in 0 until files.length()) {
                    if (!files.isNull(i)) continue
                    val info = details.optJSONObject(i.toString()) ?: continue
                    if (info.remove("total_bytes") != null) refresh = true
                }
                if (refresh) job.remove("iframes")
                job.put("size_version", 2)
            }
            if (!job.has("iframes") && online) {
                // Jobs created before the metadata update only have episode numbers.
                val catalog = file.name to -1
                val task = tasks[catalog]
                if (task == null) {
                    val anime = job.getJSONObject("anime").getLong("anime_id")
                    tasks[catalog] = pool.submit<JSONObject> {
                        request(JSONObject().put("method", "subscribeAnime").put("anime_id", anime))
                    }
                }
                if (task == null || !task.isDone) {
                    wanted.add(catalog)
                    continue
                }
                tasks.remove(catalog)
                val anime = runCatching { task.get() }.getOrNull()?.optJSONObject("anime")
                job.put("iframes", framesFor(job, anime))
            }
            val frames = job.optJSONArray("iframes") ?: continue
            for (index in 0 until frames.length()) {
                val key = index.toString()
                val iframe = frames.optString(index)
                if (iframe.isBlank() || !files.isNull(index) ||
                    job.optJSONObject("cancelled")?.has(key) == true ||
                    job.optJSONObject("paused")?.has(key) == true ||
                    job.optJSONObject("episode_errors")?.has(key) == true) continue
                val id = file.name to index
                val task = tasks[id]
                if (task != null && task.isDone) {
                    tasks.remove(id)
                    val result = runCatching { task.get() }.getOrNull()
                    if (result != null) {
                        val info = details.optJSONObject(key) ?: JSONObject()
                        for (field in result.keys()) {
                            if (!info.has(field)) info.put(field, result.get(field))
                        }
                        details.put(key, info)
                    }
                    if (online || result != null) frames.put(index, "")
                } else if (online) {
                    wanted.add(id)
                    if (task == null) tasks[id] = pool.submit<JSONObject> { inspect(iframe) }
                }
            }
        }
        val iterator = tasks.iterator()
        while (iterator.hasNext()) {
            val entry = iterator.next()
            if (entry.key !in wanted) {
                entry.value.cancel(true)
                iterator.remove()
            }
        }
    }

    fun close() { pool.shutdownNow() }

    private fun framesFor(job: JSONObject, anime: JSONObject?): JSONArray {
        fun named(items: JSONArray?, name: String): JSONObject? {
            if (items == null) return null
            for (i in 0 until items.length()) {
                val item = items.optJSONObject(i) ?: continue
                if (item.optString("name") == name) return item
            }
            return null
        }
        val source = named(anime?.optJSONArray("players"), job.optString("player"))
        val voice = named(source?.optJSONArray("dubbers"), job.optString("dubber"))
        val items = voice?.optJSONArray("episodes") ?: return JSONArray()
        val frames = mutableMapOf<String, String>()
        for (i in 0 until items.length()) {
            val ep = items.optJSONObject(i) ?: continue
            frames[ep.optString("number")] = ep.optString("iframe_url")
        }
        val numbers = job.getJSONArray("episodes")
        return JSONArray((0 until numbers.length()).map { frames[numbers.optString(it)].orEmpty() })
    }

    private fun inspect(iframe: String): JSONObject {
        val stream = request(JSONObject().put("method", "getVideoOptions").put("iframe", iframe))
            .optJSONArray("qualities")?.optJSONObject(0) ?: return JSONObject()
        val info = JSONObject().put("quality", stream.optString("quality"))
        // Failure to obtain a size must never prevent playback or download.
        runCatching {
            val url = URL(stream.getString("url"))
            if (url.path.endsWith(".m3u8", ignoreCase = true)) {
                playlist(url, info, 0)
            } else {
                val size = length(url)
                if (size > 0) info.put("total_bytes", size).put("size_exact", true)
            }
        }
        return info
    }

    private fun <T> read(url: URL, method: String, probe: Boolean = false, block: (HttpURLConnection) -> T): T {
        require(url.protocol == "https" || url.protocol == "http")
        val connection = url.openConnection() as HttpURLConnection
        try {
            connection.requestMethod = method
            connection.connectTimeout = 5000
            connection.readTimeout = 5000
            connection.setRequestProperty("Accept-Encoding", "identity")
            if (probe) connection.setRequestProperty("Range", "bytes=0-0")
            require(connection.responseCode in 200..299)
            return block(connection)
        } finally {
            connection.disconnect()
        }
    }

    private fun length(url: URL) = read(url, "HEAD") { it.contentLengthLong }

    private fun playlist(url: URL, info: JSONObject, bandwidth: Long) {
        val (base, lines) = read(url, "GET") { connection ->
            val text = connection.inputStream.bufferedReader().use { reader ->
                val buffer = CharArray(8192)
                val data = StringBuilder()
                while (data.length < 1024 * 1024) {
                    val count = reader.read(buffer)
                    if (count < 0) break
                    data.append(buffer, 0, count)
                }
                require(data.length < 1024 * 1024)
                data.toString()
            }
            connection.url to text.lineSequence().map { it.trim() }.filter { it.isNotEmpty() }.toList()
        }
        require(lines.firstOrNull() == "#EXTM3U")
        var variant = 0L
        var best = 0L
        var child: String? = null
        var duration = 0.0
        var segments = 0
        var ranges = 0
        var bytes = 0L
        val parts = mutableListOf<Pair<String, Double>>()
        var seconds = 0.0
        for (line in lines) {
            when {
                line.startsWith("#EXT-X-STREAM-INF:") ->
                    variant = Regex("""[:,]BANDWIDTH=(\d+)""").find(line)?.groupValues?.get(1)?.toLongOrNull() ?: 0
                line.startsWith("#EXTINF:") -> {
                    seconds = line.substringAfter(':').substringBefore(',').toDouble()
                    require(seconds.isFinite() && seconds >= 0)
                    duration += seconds
                }
                line.startsWith("#EXT-X-BYTERANGE:") -> {
                    val length = line.substringAfter(':').substringBefore('@').toLong()
                    require(length > 0)
                    bytes = Math.addExact(bytes, length)
                    ranges++
                }
                !line.startsWith("#") -> {
                    if (variant > best) {
                        best = variant
                        child = line
                    }
                    variant = 0
                    segments++
                    if (seconds > 0) parts.add(line to seconds)
                    seconds = 0.0
                }
            }
        }
        if (child != null && bandwidth == 0L) return playlist(URL(base, child), info, best)
        if (!duration.isFinite() || duration <= 0 || segments == 0) return
        info.put("duration", duration)
        if (ranges == segments) {
            info.put("total_bytes", bytes).put("size_exact", true)
            return
        }
        // Never treat the whole resource behind a byte range as one fragment.
        if (ranges != 0 || parts.size != segments) return
        val rate = if (bandwidth > 0 && bandwidth <= MAX_ESTIMATED_BITRATE) {
            bandwidth / 8.0
        } else {
            // Use the median byte rate, not a single potentially atypical segment.
            val samples = listOf(segments / 4, segments / 2, segments * 3 / 4).distinct()
            val rates = samples.mapNotNull { i ->
                val (path, seconds) = parts[i]
                runCatching {
                    val size = read(URL(base, path), "GET", probe = true) { response ->
                        when (response.responseCode) {
                            206 -> response.getHeaderField("Content-Range")
                                ?.let { CONTENT_RANGE.matchEntire(it)?.groupValues?.get(1)?.toLongOrNull() }
                            200 -> response.contentLengthLong
                            else -> null
                        }
                    } ?: return@runCatching null
                    (size / seconds).takeIf { it > 0 && it * 8 <= MAX_ESTIMATED_BITRATE }
                }.getOrNull()
            }.sorted()
            if (rates.size < minOf(2, segments)) return
            (rates[(rates.size - 1) / 2] + rates[rates.size / 2]) / 2
        }
        val total = (duration * rate).toLong()
        if (total > 0) info.put("total_bytes", total)
    }

    private companion object {
        // Only applies to guesses, never to exact lengths or downloaded files.
        const val MAX_ESTIMATED_BITRATE = 100_000_000L
        val CONTENT_RANGE = Regex("bytes 0-0/([0-9]+)", RegexOption.IGNORE_CASE)
    }
}
