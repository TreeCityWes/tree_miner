"""Create a private, consistent SQLite snapshot and verify a separate restored copy."""
import argparse
from contextlib import closing
from datetime import datetime, timezone
import os
from pathlib import Path
import shutil
import sqlite3
import tempfile


def backup(source, directory):
    source = Path(source).resolve(strict=True)
    directory = Path(directory).resolve()
    directory.mkdir(mode=0o700, parents=True, exist_ok=True)
    if directory.stat().st_mode & 0o077:
        raise PermissionError("Backup directory must be private (0700)")
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S%fZ")
    dest = directory / f"journal-{stamp}.sqlite"
    with tempfile.TemporaryDirectory(dir=directory) as tmp:
        snapshot = Path(tmp) / "snapshot"
        restore = Path(tmp) / "restore"
        with closing(sqlite3.connect(source.as_uri()+"?mode=ro", uri=True)) as src, \
             closing(sqlite3.connect(snapshot)) as out:
            src.backup(out, pages=128, sleep=0.1)
            out.execute("PRAGMA journal_mode=DELETE")
            expected = out.execute("SELECT count(*),max(id) FROM finds").fetchone()
        snapshot.chmod(0o600)
        shutil.copyfile(snapshot, restore)
        with closing(sqlite3.connect(restore.as_uri()+"?mode=ro", uri=True)) as check:
            if check.execute("PRAGMA integrity_check").fetchall() != [('ok',)]:
                raise RuntimeError("Restored journal failed integrity check")
            if check.execute("SELECT count(*),max(id) FROM finds").fetchone() != expected:
                raise RuntimeError("Restored journal count or highest ID mismatch")
        with snapshot.open("rb") as f:
            os.fsync(f.fileno())
        snapshot.replace(dest)
        fd = os.open(directory, os.O_RDONLY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)
    print(f"Verified restore: {dest} ({expected[0]} finds)")
    return dest


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source")
    parser.add_argument("directory", type=Path)
    parser.add_argument("--keep", type=int, default=0, help="Rotate this script's snapshots after success")
    args = parser.parse_args()
    os.umask(0o077)
    backup(args.source, args.directory)
    if args.keep > 0:
        snapshots = sorted(args.directory.glob("journal-????????T????????????Z.sqlite"))
        for old in snapshots[:-args.keep]:
            old.unlink()
