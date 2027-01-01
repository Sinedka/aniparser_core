package ru.aniparser.core

import org.json.JSONArray
import org.json.JSONObject
import org.json.JSONException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.io.File
import java.io.FileOutputStream

// Only this worker writes a running journal. The client imports finished files.
internal class DownloadWorker(
    root: File,
    private val requestWithTimeout: (JSONObject, Int) -> JSONObject,
    private val log: (String, Exception) -> Unit,
) {
    private val directory = File(root, "download-queue")
    private fun request(message: JSONObject, timeout: Int = 5000) = requestWithTimeout(message, timeout)

    // A native ID belongs to one episode and one server process. Never
    // reuse an ID read from disk after the service has restarted.
    private val active = mutableMapOf<String, MutableMap<Int, Long>>()
    private val stopping = mutableSetOf<Long>()
    private val lastProgress = mutableMapOf<Long, JSONObject>()
    private val library = File(root, "downloads")
    private val metadata = DownloadMetadata { message -> request(message, 30000) }

    fun close() = metadata.close()

    private val failures = mutableMapOf<String, Int>()

    data class Summary(var total: Int = 0, var done: Int = 0, var waiting: Boolean = true, var pending: Boolean = false)

    private fun markInterrupted(file: File) {
        try {
            File(directory, file.name + ".interrupted").createNewFile()
        } catch (e: Exception) {
            log("Cannot record service interruption", e)
        }
    }

    fun interruptPending() {
        for (file in directory.listFiles().orEmpty()) {
            if (file.extension != "json") continue
            try {
                val state = JSONObject(file.readText()).optString("state")
                if (state !in terminal && state != "paused") markInterrupted(file)
            } catch (e: Exception) {
                log("Cannot inspect download after interruption", e)
            }
        }
    }

    fun poll(coreReady: Boolean, connected: Boolean): Summary {
        val summary = Summary()
        val online = coreReady && connected
        // The journal name starts with its enqueue timestamp. Keep split
        // batches in playback order after a service restart.
        val entries = directory.listFiles().orEmpty().filter { it.extension == "json" }
        val jobs = linkedMapOf<File, JSONObject>()
        val before = mutableMapOf<File, String>()
        val commands = mutableMapOf<File, File>()
        val now = System.currentTimeMillis()
        for (file in entries.sortedBy { it.name }) {
            try {
                val job = JSONObject(file.readText())
                val command = File(directory, file.name + ".command")
                val removed = removedPlayer.matches(job.optString("player").trim())
                if (!command.exists() && !removed && (job.optString("state") in terminal ||
                        job.optString("state") == "paused" ||
                        File(directory, file.name + ".interrupted").exists() && file.name !in active)) continue
                if (removed && !command.exists() && job.optString("state") in setOf("completed", "cancelled")) continue
                before[file] = job.toString()
                if (command.isFile) {
                    val parsed = readQueueCommand(command, job.getJSONArray("files").length())
                    if (parsed == null) {
                        log("Invalid download command quarantined", JSONException("Invalid command"))
                        // Never abandon a running native transfer. A stopped job can
                        // be resumed or cancelled once the corrupt command is gone.
                        if (file.name !in active) {
                            markInterrupted(file)
                            continue
                        }
                    } else {
                        applyCommand(job, parsed)
                        commands[file] = command
                    }
                }
                jobs[file] = job
                if (removed) applyCommand(job, JSONObject().put("action", "cancel"))
                if (!coreReady) {
                    job.put("state", "failed").put("error", "Не удалось запустить ядро загрузок")
                    continue
                }
                update(file.name, job, online, now)
                failures.remove(file.name)
                job.remove("reconnecting")
            } catch (e: Exception) {
                log("Download status unavailable", e)
                val job = jobs[file]
                if (job == null) {
                    markInterrupted(file)
                } else if (failures.merge(file.name, 1, Int::plus)!! >= 3) {
                    // A socket timeout says nothing about whether a transfer stopped.
                    // Keep the native IDs and their slots until the server answers.
                    job.put("reconnecting", true)
                    job.put("state", if (active[file.name].isNullOrEmpty()) "queued" else "running")
                }
            }
        }

        // All commands and completions must be visible before assigning free
        // slots. A promoted episode never preempts the one currently playing.
        if (coreReady && online) dispatch(jobs, now)
        metadata.poll(jobs.filterKeys { it.name !in failures }, online)
        updatePriorities(jobs)
        for ((file, job) in jobs) {
            try {
                if (coreReady && file.name !in failures) summarize(job, online, now)
                if (before[file] != job.toString()) {
                    val next = File(directory, file.name + ".next")
                    FileOutputStream(next).use {
                        it.write(job.toString().toByteArray())
                        it.fd.sync()
                    }
                    java.nio.file.Files.move(next.toPath(), file.toPath(), java.nio.file.StandardCopyOption.ATOMIC_MOVE, java.nio.file.StandardCopyOption.REPLACE_EXISTING)
                }
                commands[file]?.let { command ->
                    File(directory, file.name + ".interrupted").delete()
                    command.delete()
                }
                if (job.getString("state") in terminal || job.optString("state") == "paused") continue
                summary.total += job.getJSONArray("episodes").length() - job.map("cancelled").length()
                summary.done += job.getJSONArray("files").let { files ->
                    (0 until files.length()).count { !files.isNull(it) }
                }
                if (job.getString("state") != "waiting") summary.waiting = false
                summary.pending = true
            } catch (e: Exception) {
                log("Cannot update download journal", e)
                markInterrupted(file)
                if (active.containsKey(file.name)) {
                    summary.pending = true
                    summary.waiting = false
                }
            }
        }
        return summary
    }

    private val terminal = setOf("completed", "failed", "cancelled")
    private val removedPlayer = Regex("(anilibria|aksor)([ ._-]*player)?", RegexOption.IGNORE_CASE)

    private fun JSONObject.map(key: String) = optJSONObject(key) ?: JSONObject().also { put(key, it) }

    private fun applyCommand(job: JSONObject, command: JSONObject) {
        val updated = Policy.decide("queue", JSONObject().put("action", "command")
            .put("job", job).put("command", command))
        for (key in job.keys().asSequence().toList()) job.remove(key)
        for (key in updated.keys()) job.put(key, updated.get(key))
    }

    private fun update(name: String, job: JSONObject, online: Boolean, now: Long) {
        val files = job.getJSONArray("files")
        val metrics = job.map("details")
        val running = active.getOrPut(name) { mutableMapOf() }
        val ids = job.map("live_ids")
        if (running.isEmpty()) {
            for (key in ids.keys().asSequence().toList()) ids.remove(key)
            for (i in 0 until files.length()) {
                if (!files.isNull(i) && !File(files.getString(i)).isFile) files.put(i, JSONObject.NULL)
            }
        }
        for ((index, id) in running.toMap()) {
            val key = index.toString()
            val stop = job.map("paused").has(key) || job.map("cancelled").has(key)
            if (stop && id !in stopping) {
                request(JSONObject().put("method", "interruptDownload").put("job_id", id))
                stopping.add(id)
            }
            val status = request(JSONObject().put("method", "getDownloadStatus").put("job_id", id))
            val progress = status.optJSONArray("episode_progress")?.optJSONObject(0)
            if (progress != null) {
                if (progress.has("fraction") || progress.has("bytes") || progress.has("position")) {
                    lastProgress[id] = progress
                }
                val info = metrics.optJSONObject(key) ?: JSONObject()
                for (field in listOf("quality", "scratch")) {
                    if (progress.has(field)) info.put(field, progress.get(field))
                }
                if (!info.has("total_bytes") && progress.has("total_bytes"))
                    info.put("total_bytes", progress.get("total_bytes"))
                if (info.length() > 0) metrics.put(key, info)
            }
            val state = status.optString("state")
            if (state == "running" || state == "queued") continue
            if (stop && progress != null && !progress.has("scratch")) {
                // A detached listener must not remove another transfer's files.
                metrics.optJSONObject(key)?.remove("scratch")
            }
            val sample = lastProgress.remove(id)
            if (sample != null && state != "completed" && !job.map("cancelled").has(key)) {
                val info = metrics.map(key)
                for (field in listOf("fraction", "bytes", "position", "duration")) {
                    if (sample.has(field)) info.put(field, sample.get(field))
                }
            }
            running.remove(index)
            ids.remove(key)
            job.optJSONObject("priority")?.remove(key)
            val interrupted = stopping.remove(id)
            val file = status.optJSONArray("files")?.optString(0, "").orEmpty()
            if (state == "completed" && file.isNotEmpty() && file != "null") {
                files.put(index, file)
                job.map("paused").remove(key)
                job.map("cancelled").remove(key)
                metrics.optJSONObject(key)?.remove("scratch")
            } else if (!stop && !interrupted) {
                failure(job, key, status, online, now)
            }
        }
        if (running.isEmpty()) active.remove(name)
        // Old journals used a single ID for an entire batch.
        job.remove("job_id")
        job.remove("indices")
        for (key in job.map("cancelled").keys()) {
            if (ids.has(key)) continue
            val info = metrics.optJSONObject(key) ?: continue
            val scratch = info.optString("scratch")
            if (scratch.isEmpty()) continue
            val dir = File(scratch).canonicalFile
            val root = library.canonicalFile
            if (dir.toPath().startsWith(root.toPath()) &&
                dir.name.startsWith(".download-part-" + job.getJSONObject("anime").getLong("anime_id") + "-")) {
                if (dir.deleteRecursively()) info.remove("scratch")
            }
        }
    }

    private fun failure(job: JSONObject, key: String, status: JSONObject, online: Boolean, now: Long) {
        val attempts = job.map("attempts_by_episode")
        val decision = Policy.decide("queue", JSONObject().put("action", "failure")
            .put("count", attempts.optInt(key)).put("online", online).put("now", now)
            .put("retryable", status.optBoolean("retryable")))
        if (decision.has("retry")) {
            attempts.put(key, decision.getInt("count"))
            job.map("retry_times").put(key, decision.getLong("retry"))
        }
        if (!decision.optBoolean("failed")) return
        val diagnostic = JSONObject().put("state", "failed")
            .put("status", status.optInt("status"))
            .put("error", status.optString("error", "Загрузка прервана"))
        job.map("episode_errors").put(key, diagnostic)
    }

    // Exclude metadata, URLs and logs from scheduling requests.
    private fun state(job: JSONObject) = JSONObject(job, arrayOf(
        "sequential", "files", "live_ids", "paused", "cancelled", "episode_errors",
        "priority", "retry_times", "lead", "offline_since"
    ))

    private fun updatePriorities(jobs: Map<File, JSONObject>) {
        for ((file, job) in jobs) {
            val running = active[file.name]
            if (running.isNullOrEmpty()) {
                job.remove("lead")
                continue
            }
            val ordered = job.optBoolean("sequential")
            val lead = Policy.decide("queue", JSONObject().put("action", "lead")
                .put("job", state(job)).put("running", JSONArray(running.keys.toList())))
                .getInt("lead").takeIf { it >= 0 }
            if (ordered && lead != null) job.put("lead", lead) else job.remove("lead")
            if (lead != null) job.map("priority").remove(lead.toString())
            for (index in running.keys) {
                val info = job.optJSONObject("details")?.optJSONObject(index.toString()) ?: continue
                val path = info.optString("scratch")
                if (path.isEmpty()) continue
                try {
                    val dir = File(path).canonicalFile
                    if (!dir.toPath().startsWith(library.canonicalFile.toPath()) ||
                        !dir.name.startsWith(".download-part-") || !dir.isDirectory) continue
                    val marker = File(dir, ".prefetch")
                    if (ordered && index != lead) marker.createNewFile() else marker.delete()
                } catch (_: java.io.IOException) {
                    // The core may have published and removed this directory already.
                }
            }
        }
    }

    private fun dispatch(jobs: Map<File, JSONObject>, now: Long) {
        val entries = jobs.entries.toList()
        val inputs = JSONArray()
        for ((file, job) in entries) {
            inputs.put(state(job).put("running", active[file.name]?.size ?: 0)
                .put("unavailable", file.name in failures))
        }
        val plan = Policy.decide("queue", JSONObject().put("action", "plan")
            .put("jobs", inputs).put("now", now).put("active", active.values.sumOf { it.size }))
        var slots = plan.getInt("slots")
        var orderedSlots = plan.getInt("ordered")
        val groups = plan.getJSONArray("groups")
        for (groupIndex in 0 until groups.length()) {
            val group = groups.getJSONObject(groupIndex)
            val (file, job) = entries[group.getInt("index")]
            val ordered = job.optBoolean("sequential")
            if (ordered && orderedSlots <= 0) continue
            val episodes = job.getJSONArray("episodes")
            val ranked = job.map("priority")
            val indices = group.getJSONArray("indices")
            for (position in 0 until indices.length()) {
                if (slots <= 0) return
                val i = indices.getInt(position)
                val key = i.toString()
                try {
                    val reply = request(JSONObject().put("method", "downloadVideos")
                        .put("anime_id", job.getJSONObject("anime").getLong("anime_id"))
                        .put("player", job.getString("player")).put("dubber", job.getString("dubber"))
                        // The service owns the ordered window. The core's serial
                        // pool would otherwise block both prefetch transfers.
                        .put("sequential", false)
                        .put("episodes", JSONArray().put(episodes.getString(i))))
                    if (!reply.getBoolean("ok")) {
                        failure(job, key, reply, true, now)
                        if (ordered) break
                        continue
                    }
                    val id = reply.getLong("job_id")
                    active.getOrPut(file.name) { mutableMapOf() }[i] = id
                    job.map("live_ids").put(key, id)
                    if (!ordered) ranked.remove(key)
                    slots--
                    if (ordered && --orderedSlots == 0) break
                } catch (e: Exception) {
                    log("Cannot enqueue episode", e)
                    failure(job, key, JSONObject().put("retryable", true), true, now)
                    break
                }
            }
        }
    }

    private fun summarize(job: JSONObject, online: Boolean, now: Long) {
        val result = Policy.decide("queue", JSONObject().put("action", "summary")
            .put("job", state(job)).put("online", online).put("now", now))
        job.remove("offline_since")
        for (key in result.keys()) job.put(key, result.get(key))
    }
}

// I/O errors are retryable. Only move a command known to have invalid JSON or
// invalid selectors. Preserve it for diagnostics without blocking the next one.
internal fun readQueueCommand(command: File, episodeCount: Int): JSONObject? {
    val raw = command.readText()
    val parsed = try { JSONObject(raw) } catch (_: JSONException) { null }
    fun validIndex(value: Any?) = value is Int && value in 0 until episodeCount
    if (parsed != null) {
        val action = parsed.opt("action")
        val indices = parsed.optJSONArray("indices")
        val selectors = when {
            parsed.has("indices") -> !parsed.has("index") && indices != null && indices.length() > 0 &&
                (0 until indices.length()).all { validIndex(indices.opt(it)) }
            parsed.has("index") -> validIndex(parsed.opt("index"))
            else -> true
        }
        val order = parsed.opt("order")
        if (selectors && action in setOf("pause", "resume", "cancel", "next") &&
            (action != "next" || order is Long || order is Int)) return parsed
    }
    Files.move(command.toPath(), File(command.path + ".invalid").toPath(),
        StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING)
    return null
}
