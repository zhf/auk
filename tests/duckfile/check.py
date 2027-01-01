"""Offline DuckDB checkpoints, corruption checks, C client and lock lifetime."""
import base64
import fcntl
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zlib

cli, runtime, client = [Path(p).resolve() for p in sys.argv[1:]]
fixtures = json.loads(Path(__file__).with_name('checkpoints.json').read_text())
sql = "SELECT SUM(amount) FROM events WHERE event_id>=3 AND event_id<7"


def run(*args, error=None):
    result = subprocess.run(args, capture_output=True, text=True, timeout=30)
    if error is None:
        assert result.returncode == 0, (args, result.stderr)
    else:
        assert result.returncode == 1 and not result.stdout and error in result.stderr, (args, result)
    return result.stdout


def seal(buf, offset, size):
    checksum = 5381
    for (v,) in struct.iter_unpack('<Q', buf[offset+8:offset+size]):
        checksum ^= (v * 0xbf58476d1ce4e5b9) & ((1 << 64) - 1)
    struct.pack_into('<Q', buf, offset, checksum)


def reject_changes(path, raw):
    bad = path.with_name('bad.duckdb')
    for n in [0, 100, 8192, len(raw)-1]:
        bad.write_bytes(raw[:n])
        run(cli, 'query', '--duckdb', bad, '--sql', sql, error='DuckDB')
    # Removing a whole live block must not look like a reclaimed free suffix.
    bad.write_bytes(raw[:-262144])
    run(cli, 'duckdb-info', bad, error='database corruption')
    for pos in (120, 4097, 8200, 12345, 12288 + 262144 + 40):
        invalid = bytearray(raw)
        invalid[pos] ^= 1
        bad.write_bytes(invalid)
        run(cli, 'query', '--duckdb', bad, '--sql', sql, error='checksum')
    # Valid block checksum but a forged offset in the first bitpacked column.
    invalid = bytearray(raw)
    struct.pack_into('<Q', invalid, 12288 + 262144 + 8, 0xffffffffffffffff)
    seal(invalid, 12288 + 262144, 262144)
    bad.write_bytes(invalid)
    run(cli, 'query', '--duckdb', bad, '--sql', sql, error='corruption')
    invalid = bytearray(raw)
    struct.pack_into('<Q', invalid, 12, 123456)
    seal(invalid, 0, 4096)
    bad.write_bytes(invalid)
    run(cli, 'query', '--duckdb', bad, '--sql', sql, error='storage version')
    invalid = bytearray(raw)
    struct.pack_into('<Q', invalid, 4096 + 16, 0xffffffff)
    seal(invalid, 4096, 4096)
    bad.write_bytes(invalid)
    run(cli, 'query', '--duckdb', bad, '--sql', sql, error='block pointer')
    bad.unlink()


with tempfile.TemporaryDirectory() as tmp:
    for version in ('64', '69'):
        path = Path(tmp) / ('input' + version + '.duckdb')
        raw = zlib.decompress(base64.b64decode(fixtures[version]))
        path.write_bytes(raw)
        info = run(cli, 'duckdb-info', path)
        assert 'events,cost,"DECIMAL(12,2)"' in info and 'stores,city,VARCHAR' in info
        plan = path.with_suffix('.plan')
        for mode in ([], ['--no-prune']):
            assert run(cli, 'query', '--duckdb', path, '--sql', sql, *mode) == '117\n'
            joined = "SELECT e.city, SUM(amount) FROM d.events e JOIN d.stores s ON e.city=s.city GROUP BY e.city"
            assert run(cli, 'query', '--attach', f'd={path}', '--sql', joined, *mode) == '東京,124\n'
            assert run(cli, 'query', '--sql', f"ATTACH '{path}' AS d (READ_ONLY); {joined}", *mode) == '東京,124\n'
        assert run(cli, 'query', '--duckdb', path, '--sql',
                   'SELECT event_id,city,day,cost FROM events WHERE event_id=3 OR event_id=5 ORDER BY event_id') == (
                       '3,東京,2026-01-03,3.00\n5,NULL,NULL,NULL\n')
        run(cli, 'compile', '--duckdb', path, '--sql', sql, '--output', plan)
        assert run(runtime, 'run', '--duckdb', path, '--plan', plan) == '117\n'
        plan.unlink()
        for suffix in ('.wal', '.wal.checkpoint', '.wal.recovery'):
            wal = Path(str(path) + suffix)
            wal.write_bytes(b'pending')
            run(cli, 'query', '--duckdb', path, '--sql', sql, error='WAL')
            assert wal.read_bytes() == b'pending'
            wal.unlink()
        with path.open('r+b') as f:
            fcntl.lockf(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
            run(cli, 'query', '--duckdb', path, '--sql', sql, error='writer')
            fcntl.lockf(f, fcntl.LOCK_UN)
            with subprocess.Popen([client, path], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as p:
                assert p.stdout.readline() == 'locked\n'
                try:
                    fcntl.lockf(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
                except (BlockingIOError, PermissionError):
                    pass
                else:
                    raise AssertionError("reader lock released early")
                out, _ = p.communicate('x', timeout=20)
                assert p.returncode == 0 and out.strip() == 'ok', out
            fcntl.lockf(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
        reject_changes(path, raw)
        assert path.read_bytes() == raw and list(Path(tmp).iterdir()) == [path]
        path.unlink()
print('DuckDB format 64 and 69 read-only CLI, plans, adapter, lock lifetime and corruption checks passed')
