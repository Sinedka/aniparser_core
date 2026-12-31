#!/usr/bin/env bash
# Run from the repository root with a test-enabled Core and a disposable vault.
set -euo pipefail
umask 077
root=$(mktemp -d "$PWD/out/friends-test.XXXXXXXX")
export ANI_FRIENDS_URL=http://127.0.0.1:18095
"${ANI_SERVER:-out/server}" serve --dir="$root/data" --http=127.0.0.1:18095 >"$root/server.log" 2>&1 &
pid=$!
trap 'kill -TERM "$pid" 2>/dev/null || true; wait "$pid" || true' EXIT
for i in {1..50}; do
  kill -0 "$pid"
  if test -f "$root/data/data.db" && curl -fs "$ANI_FRIENDS_URL/api/health" >/dev/null; then break; fi
  sleep .2
done
kill -0 "$pid"
test -f "$root/data/data.db"
curl -fs "$ANI_FRIENDS_URL/api/health" >/dev/null
export HOME="$root" XDG_RUNTIME_DIR="$root" XDG_DATA_HOME="$root/local" XDG_CONFIG_HOME="$root/config"
dbus-run-session -- bash -ec '
  printf "%s" "ephemeral-test" | gnome-keyring-daemon --unlock --components=secrets > /dev/null
  exec python3 tests/friends_ipc.py
'
