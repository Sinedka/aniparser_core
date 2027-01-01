"""Prepare a fresh data.db from a standalone backup, never replace a live DB."""
import argparse
from contextlib import closing
from pathlib import Path
import sqlite3

parser = argparse.ArgumentParser()
parser.add_argument("backup", type=Path)
parser.add_argument("new_directory", type=Path)
args = parser.parse_args()
args.new_directory.mkdir(mode=0o700, exist_ok=False)
target = args.new_directory / "data.db.partial"
with closing(sqlite3.connect(args.backup.resolve().as_uri() + "?mode=ro&immutable=1",
                             uri=True)) as src, closing(sqlite3.connect(target)) as dst:
    src.backup(dst)
    dst.execute("PRAGMA journal_mode=DELETE")
    dst.execute("SELECT rev FROM entries LIMIT 1")
    if dst.execute("PRAGMA integrity_check").fetchall() != [("ok",)]:
        raise RuntimeError("Invalid snapshot")
    # Older databases receive a fresh epoch in the migration on first start.
    if dst.execute("SELECT 1 FROM sqlite_master WHERE name='sync_generation'").fetchone():
        with dst:
            if dst.execute("UPDATE sync_generation SET epoch=lower(hex(randomblob(16))) "
                           "WHERE singleton=1").rowcount != 1:
                raise RuntimeError("Missing sync generation")
target.rename(args.new_directory / "data.db")
