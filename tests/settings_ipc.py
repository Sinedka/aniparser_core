"""Offline app-settings IPC checks against the standalone server."""
import argparse
from pathlib import Path
import tempfile

from ipc_regression import Client, launch, stop


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("server", type=Path)
    executable = parser.parse_args().server.resolve()
    with tempfile.TemporaryDirectory(prefix="ani-settings-") as tmp:
        root = Path(tmp)
        storage = root / "data"
        endpoint = root / "ipc.sock"
        with (root / "server.log").open("w") as log:
            process, observer = launch(executable, endpoint, storage, log, False)
            try:
                writer = Client(endpoint)
                try:
                    initial = observer.request("subscribeAppSettings")
                    defaults = {"autoNext": True, "opening": "automatic",
                                "seekSeconds": 10, "bufferSeconds": 50,
                                "speed": 1.0, "quality": None}
                    assert initial["settings"]["player"] == defaults
                    assert not initial["stored"]
                    mutation = writer.request("updateAppSettings", if_unset=True,
                                              settings={"player": {"opening": "manual"}})
                    assert mutation["ok"] and mutation["stored"]
                    event = observer.event(initial["id"], "settings.updated")
                    assert event["revision"] == mutation["revision"] == 1
                    assert event["settings"]["player"] == {**defaults, "opening": "manual"}
                    repeated = writer.request("updateAppSettings", if_unset=True,
                                              settings={"player": {"opening": "disabled"}})
                    assert repeated["revision"] == 1
                    for invalid in (True, 55, 121, "90", 2**64 - 1):
                        error = writer.request("updateAppSettings",
                                               settings={"player": {"bufferSeconds": invalid}})
                        assert not error["ok"]
                    assert observer.request("unsubscribeAppSettings",
                                            target_id=initial["id"])["unsubscribed"]
                    assert writer.request("updateAppSettings",
                                          settings={"player": {"bufferSeconds": 90,
                                                               "speed": 1.25, "quality": "720p"}})["ok"]
                    assert observer.request("hello")["protocol"] == 4
                    assert observer.events == []
                    observer.request("subscribeAppSettings")
                finally:
                    writer.close()
            finally:
                observer.close()
                stop(process)

            process, client = launch(executable, endpoint, storage, log, False)
            try:
                player = client.request("getAppSettings")["settings"]["player"]
                assert player == {**defaults, "opening": "manual", "bufferSeconds": 90,
                                  "speed": 1.25, "quality": "720p"}
            finally:
                client.close()
                stop(process)

            storage = root / "corrupt"
            storage.mkdir()
            settings_file = storage / "settings.json"
            settings_file.write_text("invalid json", encoding="utf-8")
            process, client = launch(executable, endpoint, storage, log, False)
            try:
                failure = client.request("updateAppSettings",
                                         settings={"player": {"seekSeconds": 30}})
                assert not failure["ok"] and settings_file.read_text() == "invalid json"
            finally:
                client.close()
                stop(process)
    print("PASS app settings snapshot, subscription, updates, validation and restart")


if __name__ == "__main__":
    main()
