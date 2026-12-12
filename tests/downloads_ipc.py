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
from ipc_regression import launch, stop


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

    class SegmentHandler(SimpleHTTPRequestHandler):
        def do_GET(self):
            nonlocal peak, overlapped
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
                assert client.request("downloadVideos", **selection, episodes=[number])["ok"]
            serial_seconds = monotonic() - start
        assert not overlapped
        with fixture(binary, root, **streams) as client:
            for bad in ([], [1], [""], "1"):
                assert not client.request("downloadVideos", **selection, episodes=bad)["ok"]
            start = monotonic()
            reply = client.request("downloadVideos", **selection, episodes=["2", "1", "2"])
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
            assert not client.request("downloadVideos", **selection, episodes=["1", "99"])["ok"]
            assert target.is_file()  # The healthy in-flight sibling finished before the error reply.
            target.unlink()
            (root / "episode5.ts").rename(root / "backup.ts")
            assert not client.request("downloadVideos", **selection, episodes=["1"])["ok"]
            assert not target.exists() and not list(target.parent.glob(".download-tmp*"))
            (root / "backup.ts").rename(root / "episode5.ts")
            assert client.request("downloadVideos", **selection, episodes=["1"])["ok"]
            assert len(target.read_bytes()) == len(valid_media)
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
        assert client.request("downloadVideos", **selection, episodes=["1"])["files"] == [str(target)]
    record.write_text("invalid JSON")
    with fixture(binary, root) as client:
        reply = client.request("downloadVideos", **selection, episodes=["1"])
        assert not reply["ok"] and record.read_text() == "invalid JSON"
        assert target.is_file()
    print("PASS HLS to MP4, retry, persistent refresh, restart and offline playback path")


if __name__ == "__main__":
    main()
