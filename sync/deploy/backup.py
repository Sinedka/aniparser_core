"""Consistent snapshots of PocketBase's main database, including WAL commits."""
from contextlib import closing
from datetime import datetime, timezone
from pathlib import Path
import os
import pwd
import sqlite3

root = Path('/var/backups/aniparser-sync')
name = datetime.now(timezone.utc).strftime('data-%Y%m%dT%H%M%S%fZ')
tmp = root / (name + '.partial')
# After an idle checkpoint SQLite may need to recreate -shm and -wal.
# Open the read transaction as the service user so these stay accessible.
uid = os.geteuid()
os.seteuid(pwd.getpwnam('aniparser-sync').pw_uid)
with closing(sqlite3.connect('file:/var/lib/aniparser-sync/data.db?mode=ro', uri=True)) as src:
    src.execute('BEGIN')
    src.execute('SELECT rev FROM entries LIMIT 1').fetchone()
    os.seteuid(uid)
    with closing(sqlite3.connect(tmp)) as dst:
        src.backup(dst, pages=128)
        dst.execute("PRAGMA journal_mode=DELETE")
        if dst.execute('PRAGMA integrity_check').fetchall() != [('ok',)]:
            raise RuntimeError('Invalid backup')
        dst.execute('SELECT rev FROM entries LIMIT 1')
tmp.rename(tmp.with_suffix('.db'))
for old in sorted(root.glob('data-????????T????????????Z.db'))[:-14]:
    old.unlink()
# The owner panel only needs the timestamp of a completed, verified snapshot.
os.setuid(pwd.getpwnam('aniparser-sync').pw_uid)
Path('/var/lib/aniparser-sync/backup.ok').touch()
