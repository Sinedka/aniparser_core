#!/usr/bin/env bash
# Run from the repository root with a test-enabled Core build and out/server.
set -euo pipefail
umask 077
root=$(mktemp -d "$PWD/out/sync-test.XXXXXXXX")
url=http://127.0.0.1:18091
out/server serve --dir="$root/data" --http=127.0.0.1:18091 >"$root/server.log" 2>&1 &
pid=$!
trap 'kill -TERM "$pid" 2>/dev/null || true; wait "$pid" || true' EXIT
for i in {1..50}; do
  kill -0 "$pid"
  if curl -fs "$url/api/health" >/dev/null && test -f "$root/data/data.db"; then break; fi
  sleep .2
done
kill -0 "$pid"
curl -fs "$url/api/health" >/dev/null
export HOME="$root" XDG_RUNTIME_DIR="$root" XDG_DATA_HOME="$root/local" XDG_CONFIG_HOME="$root/config"
dbus-run-session -- bash -ec '
  printf "%s" "ephemeral-test" | gnome-keyring-daemon --unlock --components=secrets > /dev/null
  python3 tests/sync_ipc.py "$@"
  exec python3 tests/sync_restore.py --server out/server "$@"
' test "$@"
sleep 4
python3 tests/sync_security.py "$url"
