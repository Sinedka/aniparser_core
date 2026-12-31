"""End-to-end download and restart checks using loopback HLS and Unix IPC."""

import argparse
from contextlib import contextmanager
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import subprocess
import sys
import tempfile
from threading import Event, Lock, Thread
from time import monotonic, sleep

sys.dont_write_bytecode = True
from ipc_regression import Client, launch, stop


@contextmanager
def fixture(binary, root, **env):
    with (root / "server.log").open("a") as log:
        process, client = launch(binary, root / "ipc.sock", root / "data",
                                 log, True, env)
        try:
            client.socket.settimeout(45)
            yield client
        finally:
            client.close()
            stop(process)


def wait_job(client, job_id):
    deadline = monotonic() + 40
    while monotonic() < deadline:
        reply = client.request("getDownloadStatus", job_id=job_id)
        assert reply["ok"], reply
        if reply["state"] in ("failed", "completed"):
            assert reply["remaining"] == 0
            return reply
        sleep(0.03)
    raise AssertionError(f"Download job {job_id} did not finish")


def download(client, **request):
    reply = client.request("downloadVideos", **request)
    if not reply["ok"]:
        return reply
    result = wait_job(client, reply["job_id"])
    return {**result, "ok": result["state"] == "completed"}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--build", default="out/Debug")
    binary = Path(parser.parse_args().build).resolve() / "tests/aniparser_checks"
    root = Path(tempfile.mkdtemp(prefix="downloads-", dir="out")).resolve()
    playlist = root / "episode.m3u8"
    subprocess.run(["ffmpeg", "-loglevel", "error", "-f", "lavfi", "-i",
                    "testsrc2=size=128x72:rate=8:duration=12", "-c:v", "libx264",
                    "-g", "8", "-sc_threshold", "0", "-hls_time", "1",
                    "-hls_list_size", "0", "-f", "hls", str(playlist)], check=True)
    # Both URL paths serve the same bytes. Track their requests separately.
    active = {"one": 0, "two": 0}
    segment_starts = {"one": 0, "two": 0}
    overlapped = False
    peak = 0
    lock = Lock()
    eight_requests = Event()

    slots_full, release = Event(), Event()
    served = []
    retry_hits = {}
    hls_manifest_attempts = 0
    active_episodes = max_episodes = 0

    class SegmentHandler(SimpleHTTPRequestHandler):
        def do_GET(self):
            nonlocal peak, overlapped, active_episodes, max_episodes
            nonlocal hls_manifest_attempts
            if self.path == "/hls-retry/episode.m3u8":
                with lock:
                    hls_manifest_attempts += 1
                if hls_manifest_attempts == 1:
                    return self.send_error(503)
            if self.path.startswith("/hls-retry/"):
                self.path = self.path.replace("/hls-retry/", "/one/", 1)
            if self.path.startswith("/retry/"):
                episode = self.path.split("/")[2]
                with lock:
                    count = retry_hits.get(episode, 0) + 1
                    retry_hits[episode] = count
                if episode == "3" or (episode == "2" and count < 4):
                    return self.send_error(503)
                if episode == "4":
                    return self.send_error(404)
                self.path = "/not-video.mp4" if episode == "5" else "/probe.mp4"
                return super().do_GET()
            if self.path.startswith("/slots/"):
                with lock:
                    active_episodes += 1
                    max_episodes = max(max_episodes, active_episodes)
                    served.append(self.path.split("/")[2])
                    if active_episodes == 8:
                        slots_full.set()
                try:
                    release.wait(timeout=15)
                    self.path = "/probe.mp4"
                    return super().do_GET()
                finally:
                    with lock:
                        active_episodes -= 1
            _, stream, resource = self.path.split("/", 2)
            self.path = "/" + resource
            if not self.path.endswith(".ts"):
                return super().do_GET()
            with lock:
                active[stream] += 1
                peak = max(peak, active[stream])
                overlapped |= all(active.values())
                if resource == "episode0.ts":
                    segment_starts[stream] += 1
                if active[stream] == 8:
                    eight_requests.set()
            try:
                if not eight_requests.wait(timeout=5):
                    eight_requests.set()  # Finish promptly if concurrency regresses.
                sleep(0.15)  # Same simulated network latency in both measurements.
                if self.path.endswith("episode0.ts"):
                    sleep(0.1)
                super().do_GET()
            finally:
                with lock:
                    active[stream] -= 1

    class HttpServer(ThreadingHTTPServer):
        request_queue_size = 32

    http = HttpServer(("127.0.0.1", 0),
                               partial(SegmentHandler, directory=root))
    base = f"http://127.0.0.1:{http.server_port}"
    streams = dict(ANIPARSER_FIXTURE_VIDEO_URL=f"{base}/one/{playlist.name}",
                   ANIPARSER_FIXTURE_SECOND_VIDEO_URL=f"{base}/two/{playlist.name}")
    thread = Thread(target=http.serve_forever)
    thread.start()
    selection = dict(anime_id=1, player="Kodik", dubber="Fixture dub")
    try:
        serial_root = root / "serial"
        serial_root.mkdir()
        with fixture(binary, serial_root, **streams) as client:
            start = monotonic()
            for number in ("2", "1"):
                assert download(client, **selection, episodes=[number])["ok"]
            serial_seconds = monotonic() - start
        assert not overlapped
        with fixture(binary, root, **streams) as client:
            for bad in ([], [1], [""], "1"):
                assert not download(client, **selection, episodes=bad)["ok"]
            start = monotonic()
            reply = download(client, **selection, episodes=["2", "1", "2"])
            parallel_seconds = monotonic() - start
            assert overlapped and segment_starts == {"one": 2, "two": 2}, segment_starts
            print(f"Two uncached episodes: serial {serial_seconds:.3f}s, "
                  f"parallel {parallel_seconds:.3f}s, {serial_seconds/parallel_seconds:.2f}x")
            target = root / "data/downloads/Fixture 1/Kodik/Fixture dub/Fixture 1-Kodik-Fixture dub-1.mp4"
            second = target.with_name("Fixture 1-Kodik-Fixture dub-2.mp4")
            assert reply["ok"] and reply["files"] == [str(second), str(target), str(second)], reply
            assert second.is_file()
            metadata = json.loads(subprocess.check_output([
                "ffprobe", "-v", "error", "-show_format", "-show_streams", "-of", "json", target]))
            assert "mp4" in metadata["format"]["format_name"]
            assert metadata["streams"][0]["height"] == 72
            assert peak == 8, f"peak concurrent segment requests: {peak}"
            def frame_hash(path):
                return subprocess.check_output(["ffmpeg", "-v", "error", "-i", path,
                                                "-map", "0:v:0", "-f", "hash", "-"])
            assert frame_hash(target) == frame_hash(playlist)
            valid_media = target.read_bytes()
            # An unavailable middle fragment must fail the episode and clean scratch files.
            target.unlink()
            failed = download(client, **selection, episodes=["1", "99"])
            assert not failed["ok"] and failed["files"] == [str(target), None], failed
            assert target.is_file()  # The healthy in-flight sibling finished before the error reply.
            target.unlink()
            (root / "episode5.ts").rename(root / "backup.ts")
            assert not download(client, **selection, episodes=["1"])["ok"]
            assert not target.exists() and not list(target.parent.glob(".download-tmp*"))
            (root / "backup.ts").rename(root / "episode5.ts")
            assert download(client, **selection, episodes=["1"])["ok"]
            assert len(target.read_bytes()) == len(valid_media)
        queue_root = root / "queue"
        queue_root.mkdir()
        subprocess.run(["ffmpeg", "-v", "error", "-i", playlist, "-c", "copy",
                        "-movflags", "+faststart", root / "probe.mp4"], check=True)
        with fixture(binary, queue_root, **streams,
                     ANIPARSER_FIXTURE_QUEUE_URL=f"{base}/slots") as client:
            for bad_id in (0, -1, 1.5, "1", 999999):
                assert not client.request("getDownloadStatus", job_id=bad_id)["ok"]
                assert not client.request("interruptDownload", job_id=bad_id)["ok"]
            peer = Client(queue_root / "ipc.sock")
            try:
                first = peer.request("downloadVideos", **selection,
                                     episodes=["1", "2", "3", "4", "1"])["job_id"]
            finally:
                peer.close()
            second = client.request("downloadVideos", **selection,
                                    episodes=["5", "6", "7", "8"])["job_id"]
            assert slots_full.wait(timeout=8)
            third = client.request("downloadVideos", **selection, episodes=["9", "10"])["job_id"]
            duplicate = client.request("downloadVideos", **selection, episodes=["1"])["job_id"]
            try:
                detached = client.request("downloadVideos", **selection, episodes=["1"])["job_id"]
                assert client.request("interruptDownload", job_id=detached)["ok"]
                assert wait_job(client, detached)["state"] == "failed"
                assert client.request("getDownloadStatus", job_id=first)["state"] == "running"
                assert client.request("getDownloadStatus", job_id=third)["state"] == "queued"
                assert client.request("getDownloadStatus", job_id=duplicate)["state"] == "running"
            finally:
                release.set()
            for job in (first, second, third, duplicate):
                assert wait_job(client, job)["state"] == "completed"
            files = wait_job(client, first)["files"]
            assert files[0] == files[4] == wait_job(client, duplicate)["files"][0]
            assert max_episodes == 8 and sorted(map(int, served)) == list(range(1, 11)), served
            status = wait_job(client, duplicate)
            assert status["episode_progress"][0]["state"] == "completed"
            saved = client.request("listDownloads")["files"]
            assert len(saved) == 10 and files[0] in {row["path"] for row in saved}
            assert not client.request("setDownloadWatched", anime_id=1,
                                      paths=[files[0], str(playlist)], watched=True)["ok"]
            assert not any(row["watched"] for row in client.request("listDownloads")["files"])
            assert client.request("setDownloadWatched", anime_id=1,
                                  paths=[files[0], files[1]], watched=True)["ok"]
            assert {row["path"] for row in client.request("listDownloads")["files"]
                    if row["watched"]} == {files[0], files[1]}
            assert not client.request("removeDownload", anime_id=1, path=str(playlist))["ok"]
            assert playlist.is_file()
            assert client.request("removeDownload", anime_id=1, path=files[0])["ok"]
            assert not Path(files[0]).exists()
            assert len(client.request("listDownloads")["files"]) == 9
        with fixture(binary, queue_root) as client:
            saved = client.request("listDownloads")["files"]
            assert [row["path"] for row in saved if row["watched"]] == [files[1]]
        hls_retry_root = root / "hls-retry-data"
        hls_retry_root.mkdir()
        with fixture(binary, hls_retry_root,
                     ANIPARSER_FIXTURE_VIDEO_URL=f"{base}/hls-retry/{playlist.name}") as client:
            assert download(client, **selection, episodes=["1"])["ok"]
            assert hls_manifest_attempts >= 2
        retry_root = root / "retries"
        retry_root.mkdir()
        (root / "not-video.mp4").write_bytes(b"invalid video")
        with fixture(binary, retry_root, **streams,
                     ANIPARSER_FIXTURE_QUEUE_URL=f"{base}/retry") as client:
            job = client.request("downloadVideos", **selection,
                                 episodes=["1", "2", "2", "3", "4", "5"])["job_id"]
            shared = client.request("downloadVideos", **selection, episodes=["2"])["job_id"]
            result = wait_job(client, job)
            assert result["state"] == "failed", result
            one, two, duplicate, exhausted, missing, invalid = result["files"]
            assert Path(one).is_file() and Path(two).is_file()
            assert two == duplicate and exhausted is None and missing is None and invalid is None
            recovered = wait_job(client, shared)
            assert recovered["state"] == "completed" and recovered["files"] == [two]
            assert retry_hits == {"1": 1, "2": 4, "3": 4, "4": 1, "5": 1}, retry_hits
    finally:
        http.shutdown()
        thread.join()
        http.server_close()

    record = root / "data/offline-anime-1.json"
    old = json.loads(record.read_text())
    assert sorted(key[2] for key in old["episodes"]) == ["1", "2"]
    old["anime"]["title"] = "Old fixture"
    record.write_text(json.dumps(old))
    with fixture(binary, root) as client:
        reply = client.request("subscribeAnime", anime_id=1)
        assert reply["anime"]["title"] == "Old fixture"
        assert client.event(reply["id"], "anime.updated")["anime"]["title"] == "Fixture 1"
    with fixture(binary, root, ANIPARSER_FIXTURE_ANIME_ERROR="1") as client:
        reply = client.request("subscribeAnime", anime_id=1)
        assert reply["anime"]["title"] == "Fixture 1"
        event = client.event(reply["id"], "anime.updated")
        assert not event["ok"] and event["anime"]["players"] and event["status"] == 503
        assert download(client, **selection, episodes=["1"])["files"] == [str(target)]
    record.write_text("invalid JSON")
    with fixture(binary, root) as client:
        reply = download(client, **selection, episodes=["1"])
        assert not reply["ok"] and record.read_text() == "invalid JSON"
        assert target.is_file()
    print("PASS HLS to MP4, retry, persistent refresh, restart and offline playback path")


if __name__ == "__main__":
    main()
