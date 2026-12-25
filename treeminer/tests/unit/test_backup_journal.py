from contextlib import closing
from pathlib import Path
import sqlite3
import subprocess
import sys


SCRIPT = Path(__file__).resolve().parents[2] / 'scripts' / 'backup_journal.py'


def run_backup(source, directory, success=True):
    result = subprocess.run(
        [sys.executable, '-B', str(SCRIPT), str(source), str(directory), '--keep', '2'],
        capture_output=True, text=True, timeout=10,
    )
    assert (result.returncode == 0) == success, result.stderr


def test_backup_live_wal_and_rotation(tmp_path):
    source = tmp_path / 'live.db'
    dest = tmp_path / 'snapshots'
    with closing(sqlite3.connect(source)) as live:
        live.execute('PRAGMA journal_mode=WAL')
        live.execute('CREATE TABLE finds(id INTEGER PRIMARY KEY)')
        for n in range(1, 4):
            live.execute('INSERT INTO finds VALUES (?)', (n,))
            live.commit()
            live.execute('INSERT INTO finds VALUES (99)')
            run_backup(source, dest)
            live.rollback()
            files = sorted(dest.glob('*.sqlite'))
            assert len(files) == min(n, 2)
            assert files[-1].stat().st_mode & 0o777 == 0o600
            with closing(sqlite3.connect(files[-1].as_uri() + '?mode=ro', uri=True)) as restored:
                assert restored.execute('SELECT count(*),max(id) FROM finds').fetchone() == (n, n)
        live.execute('DROP TABLE finds')
        run_backup(source, dest, success=False)
        assert sorted(dest.iterdir()) == files


def test_backup_refuses_shared_directory(tmp_path):
    source = tmp_path / 'live.db'
    with closing(sqlite3.connect(source)) as live:
        live.execute('CREATE TABLE finds(id INTEGER PRIMARY KEY)')
    dest = tmp_path / 'shared'
    dest.mkdir()
    dest.chmod(0o755)
    run_backup(source, dest, success=False)
    assert not list(dest.iterdir())
