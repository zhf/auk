"""Native file compatibility, commit boundaries, corruption and process death."""
from pathlib import Path
import base64
import fcntl
import os
import resource
import select
import signal
import struct
import subprocess
import sys
import tempfile
import zlib

from m3_test import parquet, render
from sql_contract import encode, reference, MIN, MAX

CLI, FAULT = (str(Path(arg).resolve(strict=True)) for arg in sys.argv[1:])
ROOT = 4096
HEADER = 48
ENTRY = 40
checks = 0


def verify(condition, context):
    global checks
    if not condition:
        raise AssertionError(context)
    checks += 1


def cli(*args, failure=None, warning=False, **kwargs):
    proc = subprocess.run([CLI, *map(str, args)], capture_output=True, timeout=20, **kwargs)
    if failure:
        verify(proc.returncode > 0 and not proc.stdout and failure in proc.stderr, proc)
    else:
        verify(proc.returncode == 0 and (warning or not proc.stderr), proc)
    return proc


def info(path, generation, rows, warning=False):
    proc = cli("info", path, warning=warning)
    fields = {k: int(v) for k, v in (token.split("=") for token in proc.stdout.decode().split())}
    verify((fields["generation"], fields["rows"]) == (generation, rows), proc)
    return fields


def verify_export(path, rows, warning=False):
    proc = cli("export", path, warning=warning)
    verify(proc.stdout == encode(rows).encode(), (path, proc.stdout[:256], rows[:4]))


def stopped(path, phase, operation):
    p = subprocess.Popen([FAULT, "stop", phase, operation, str(path)],
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        ready, _, _ = select.select([p.stdout], [], [], 15)
        verify(ready and p.stdout.readline() == b"ready\n", (phase, p.poll()))
        if operation.startswith("append"):
            cli("info", path, failure=b"locked")
    finally:
        p.kill()
        p.communicate(timeout=10)
    verify(p.returncode == -signal.SIGKILL, (phase, p.returncode))


def header(data, slot):
    start = slot * ROOT
    h = data[start:start+ROOT]
    verify(h[:8] == b"TEALROOT" and zlib.crc32(h[:-4]) == struct.unpack_from("<I", h, ROOT-4)[0],
           ("root", slot))
    version, schema, gen, pos, size, crc = struct.unpack_from("<IIQQQI", h, 8)
    verify((version, schema) == (1, 1) and (gen - 1) % 2 == slot, ("version", gen))
    manifest = data[pos:pos+size]
    verify(zlib.crc32(manifest) == crc and manifest[:8] == b"TEALMAN1", ("manifest", pos))
    verify(struct.unpack_from("<Q", manifest, 16)[0] == gen, gen)
    return pos, size


def root_crc(data, slot=0):
    start = slot * ROOT
    end = start + ROOT - 4
    struct.pack_into("<I", data, end, zlib.crc32(data[start:end]))


def manifest_crc(data, pos, size):
    struct.pack_into("<I", data, 40, zlib.crc32(data[pos:pos+size]))
    root_crc(data)


def decode(data, slot):
    pos, size = header(data, slot)
    rows, block, segments = struct.unpack_from("<QQQ", data, pos+24)
    verify(size == HEADER + segments*ENTRY and block > 0, "dimensions")
    result = []
    for segment in range(segments):
        entry = pos + HEADER + segment * ENTRY
        offset, n, lo, hi, valid, crc = struct.unpack_from("<QQqqII", data, entry)
        bits = (n + 7) // 8
        width = n*8 + bits
        payload = data[offset:offset+2*width]
        verify(zlib.crc32(payload) == crc and 0 < n <= block, "segment")
        arrays = []
        for start in [0, width]:
            values = struct.unpack_from(f"<{n}q", payload, start+bits)
            arrays.append([v if payload[start+i//8] & (1 << (i%8)) else None
                           for i, v in enumerate(values)])
        keys = [v for v in arrays[0] if v is not None]
        verify((valid, lo, hi) == (int(bool(keys)), min(keys, default=0), max(keys, default=0)), "stats")
        result.extend(zip(*arrays))
    verify(len(result) == rows, "manifest row count")
    return result


def previous_format(tmp):
    # Frozen output of the M4 CLI: create from events.csv, append lookup.csv.
    # Keep both commits, the NULL slots and the original on-disk CRCs.
    original = zlib.decompress(base64.b64decode(
        b"eNoLcXX0CfL3D2FkYGCAYRBoUoDQEVB+2MrUuQyjYBSMglEwCkbBKBgFo2AUjIJRMApGwSgYckAt"
        b"c7tuCFr/nwkqF6MIoRug/PoD8/RGQ2wUjIJRMApGwSgYBaNgFIyCUTAKRsEoGHqg55vZ7/+wCX9Y"
        b"x58ZSrNAaVYozQal2aE0B5R+bwRl8EDpFCj98z8EwGyTgNIVaAaBRiB8Hf0M0VcgwCxgcIBQMHEG"
        b"BVR5dPUgfg3DxN/1hHzGhkZzoAXP/hQ0H51Ao3WgNkxgRNX4hRG7z2AOEUDzGROJPrtFhDqeD1XX"
        b"AC8WLH0="
    ))
    db = tmp / "m4.teal"
    db.write_bytes(original)
    expected = [(1, 50), (2, 12), (3, 100), (4, -7), (5, None), (6, 24), (7, 120), (8, 7),
                (1, 100), (2, 100), (3, 200), (4, 200), (6, 300), (6, 400), (8, None), (None, 500)]
    verify_export(db, expected)
    verify(not info(db, 2, 16)["recovered"], "M4 file must load cleanly")
    source, rebuilt = tmp / "legacy.csv", tmp / "rebuilt.teal"
    source.write_text(encode(expected[:8]))
    cli("create", rebuilt, "--input", source)
    source.write_text(encode(expected[8:]))
    cli("append", rebuilt, "--input", source)
    verify(rebuilt.read_bytes() == original, "format 1 byte compatibility")
    cli("append", db, "--input", source)
    verify_export(db, expected + expected[8:])
    verify(decode(db.read_bytes(), 0) == expected + expected[8:], "upgrade append")


def basic(tmp):
    db = tmp / "native space.teal"
    source = tmp / "batch.csv"
    pq = tmp / "more.parquet"
    compact = tmp / "compact.teal"
    cli("create", db)
    verify_export(db, [])
    info(db, 1, 0)
    cli("create", db, failure=b"already exists")
    cli("append", db, failure=b"Usage")
    cli("info", tmp / "absent", failure=b"cannot open")
    data = [(MIN, 6), (1, -7), (None, 40), (2, None), (3, 1), (MAX, MIN)]
    more = [(1, 50), (3, 9), (None, None)]
    source.write_text(encode(data))
    pq.write_bytes(parquet(more, snappy=True))
    cli("append", db, "--input", source)
    first = db.read_bytes()
    source.write_bytes(b"event_id,amount\n2,4\n1,bad")
    cli("append", db, "--input", source, failure=b"row 3")
    verify(db.read_bytes() == first, "invalid import altered database")
    cli("append", db, "--input", pq)
    second = db.read_bytes()
    verify(second[ROOT:len(first)] == first[ROOT:], "modified committed segment or active slot")
    verify(decode(second, 1) == data and decode(second, 0) == data + more, "independent decode")
    verify_export(db, data + more)
    info(db, 3, 9)
    for path in [db, compact]:
        if path == compact:
            cli("compact", db, "--output", compact)
            verify(db.read_bytes() == second and compact.stat().st_size < len(second), "compaction")
            verify(info(compact, 1, 9)["segments"] == 1, "compact segment")
            verify_export(compact, data + more)
            cli("compact", db, "--output", compact, failure=b"already exists")
        for flags in [[], ["--no-prune"]]:
            for lo, hi in [(MIN, MAX), (1, 4), (4, 1)]:
                sql = "SELECT CAST(SUM(amount) AS BIGINT) FROM events WHERE event_id >= ? AND event_id < ?"
                proc = cli("query", "--input", path, "--sql", sql, "--bind", lo, "--bind", hi, *flags)
                verify(proc.stdout == (reference(data+more, lo, hi)[0]+"\n").encode(), proc)
            sql = "SELECT COUNT(*) FROM events e JOIN lookup l ON e.event_id = l.event_id"
            proc = cli("query", "--input", path, "--lookup", path, "--sql", sql, *flags)
            expected = sum(x == y for x, _ in data+more for y, _ in data+more if x is not None)
            verify(proc.stdout == f"{expected}\n".encode(), proc)
    with db.open("rb") as f:
        fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
        cli("info", db, failure=b"locked")
        cli("append", db, "--input", pq, failure=b"locked")
    many = [(i, -i if i % 17 else None) for i in range(16389)]
    source.write_text(encode(many))
    cli("append", db, "--input", source)
    verify(info(db, 4, len(many)+9)["segments"] == 4, "multiple blocks")
    verify(decode(db.read_bytes(), 1) == data+more+many, "appended values")
    verify_export(db, data+more+many)
    # Cross logical blocks on both sides and probe duplicate keys from a
    # previous generation. Check output order as well as NULL extension.
    all_rows = data + more + many
    for flag in ([], ["--no-prune"]):
        join = ("SELECT e.event_id,e.amount,l.amount FROM events e LEFT JOIN lookup l "
                "ON e.event_id=l.event_id WHERE e.event_id>=16370 AND e.event_id<16400")
        result = cli("query", "--input", db, "--lookup", db, "--sql", join, *flag)
        expected = [(k, v, x) for k, v in all_rows if k is not None and 16370 <= k < 16400
                    for j, x in all_rows if k == j]
        verify(result.stdout == render(expected), "multi-block right-side lookup")
        top = ("SELECT event_id,amount FROM events WHERE event_id>=16370 AND event_id<16400 "
               "ORDER BY amount DESC, event_id LIMIT 9")
        result = cli("query", "--input", db, "--sql", top, *flag)
        ordered = sorted(((k, v) for k, v, _ in expected), key=lambda r: (r[1] is None, -(r[1] or 0), r[0]))
        verify(result.stdout == render(ordered[:9]), "multi-block top-K")
    cli("append", compact, "--input", db)
    verify_export(compact, data + more + all_rows)
    return first, second, data, more


def damage(tmp, first, second, rows):
    db = tmp / "damaged.teal"
    pos, size = header(second, 0)
    db.write_bytes(second)
    subprocess.run([FAULT, "fail", "segment_read", "append", db], check=True, timeout=15)
    verify(db.read_bytes() == second, "read error must not roll back or publish")
    old_pos, _ = header(second, 1)
    broken = bytearray(second)
    broken[old_pos] ^= 1
    db.write_bytes(broken)
    verify(info(db, 3, len(rows)+3, warning=True)["recovered"], "inactive manifest damage")
    for field in ("generation", "block_rows", "prefix"):
        broken = bytearray(second)
        if field == "generation":
            for base in (0, pos):
                struct.pack_into("<Q", broken, base+16, 7)
        elif field == "block_rows":
            struct.pack_into("<Q", broken, pos+32, 32768)
        else:
            # Drop the old segments without breaking the new CRCs or bounds.
            broken[pos+HEADER:pos+HEADER+ENTRY] = second[pos+HEADER+ENTRY:pos+size]
            struct.pack_into("<Q", broken, pos+24, 3)
            struct.pack_into("<Q", broken, pos+40, 1)
            struct.pack_into("<Q", broken, 32, HEADER+ENTRY)
        manifest_crc(broken, pos, HEADER+ENTRY if field == "prefix" else size)
        db.write_bytes(broken)
        cli("info", db, failure=b"conflicting committed histories")
        cli("append", db, "--input", tmp / "more.parquet", failure=b"corruption")
        verify(db.read_bytes() == broken, ("conflict", field))
    # Check every possible truncation within the newest segment and manifest.
    for end in range(len(first), len(second)):
        db.write_bytes(second[:end])
        status = info(db, 2, len(rows), warning=True)
        verify(status["recovered"] and status["tail_bytes"] == end-len(first), ("cut", end))
    for offset in (0, 17, 40, ROOT-1, len(first), pos, pos+HEADER+3, len(second)-1):
        broken = bytearray(second)
        broken[offset] ^= 32
        db.write_bytes(broken)
        verify(info(db, 2, len(rows), warning=True)["recovered"], offset)
        verify_export(db, rows, warning=True)

    # Even matching CRCs cannot make invalid ranges, lengths or statistics valid.
    for offset, value in [(24, 2**64-1), (32, 0), (40, 123), (HEADER, 0),
                          (HEADER+ENTRY, len(first)-200), (HEADER+8, 0),
                          (HEADER+16, 111), (HEADER+32, 2)]:
        broken = bytearray(second)
        struct.pack_into("<Q", broken, pos + offset, value)
        manifest_crc(broken, pos, size)
        db.write_bytes(broken)
        verify(info(db, 2, len(rows), warning=True)["recovered"], ("metadata", offset))
    for offset in (8, 12, pos+8, pos+12):
        broken = bytearray(second)
        struct.pack_into("<I", broken, offset, 99)
        manifest_crc(broken, pos, size)
        db.write_bytes(broken)
        cli("info", db, failure=b"incompatible")
        cli("append", db, "--input", tmp / "more.parquet", failure=b"incompatible")
        verify(db.read_bytes() == broken, "overwrote unsupported version")
    broken = bytearray(second)
    broken[0] ^= 1
    broken[ROOT] ^= 1
    db.write_bytes(broken)
    cli("info", db, failure=b"corruption")
    shared = bytearray(second)
    shared[struct.unpack_from("<Q", second, pos+HEADER)[0]] ^= 1
    db.write_bytes(shared)
    cli("info", db, failure=b"corruption")
    db.write_bytes(second[:8192])
    cli("info", db, failure=b"corruption")
    # Ignore trailing junk, then append without rewriting the old data region.
    trailing = first + b"orphaned bytes"
    db.write_bytes(trailing)
    verify(info(db, 2, len(rows), warning=True)["tail_bytes"] == 14, "tail")
    cli("append", db, "--input", tmp / "more.parquet", warning=True)
    verify(db.read_bytes()[ROOT:len(trailing)] == trailing[ROOT:], "reused tail bytes")
    verify(info(db, 3, len(rows)+3)["tail_bytes"] == 0, "next commit")


def interruption(tmp, first, rows):
    db = tmp / "interrupted.teal"
    addition = [(2, 50), (3, -8), (4, 3)]
    phases = ["before_segment", "partial_segment", "before_manifest", "partial_manifest",
              "data_sync", "before_root", "partial_root", "root_sync", "before_publish"]
    for phase in phases + ["acknowledged"]:
        db.write_bytes(first)
        stopped(db, phase, "append")
        committed = phase in ("root_sync", "before_publish", "acknowledged")
        verify_export(db, rows + addition if committed else rows, warning=True)
        info(db, 3 if committed else 2, len(rows) + 3*committed, warning=True)
    for phase in phases:
        db.write_bytes(first)
        result = subprocess.check_output([FAULT, "fail", phase, "append", db], timeout=15)
        expected = b"commit outcome unknown" if phase in ("partial_root", "root_sync", "before_publish") else b"I/O error"
        verify(expected in result, phase)
        verify_export(db, rows + addition if phase in ("root_sync", "before_publish") else rows, warning=True)
        cli("append", db, "--input", tmp / "more.parquet", warning=True)
        verify(info(db, 4 if phase in ("root_sync", "before_publish") else 3,
                    len(rows)+(6 if phase in ("root_sync", "before_publish") else 3))["tail_bytes"] == 0,
               ("continued after failure", phase))
    for phase in ("partial_segment", "data_sync", "partial_root", "root_sync",
                  "before_link", "directory_sync", "acknowledged"):
        path = tmp / f"create-{phase}.teal"
        stopped(path, phase, "create")
        if phase in ("directory_sync", "acknowledged"):
            verify_export(path, addition)
        else:
            verify(not path.exists(), ("early create", phase))
    for phase in ("partial_root", "root_sync", "before_link", "directory_sync"):
        path = tmp / f"failure-{phase}.teal"
        result = subprocess.check_output([FAULT, "fail", phase, "create", path], timeout=15)
        if phase == "directory_sync":
            verify(b"commit outcome unknown" in result, phase)
            verify_export(path, addition)
        else:
            verify(not path.exists() and b"I/O error" in result, phase)

    # Force a real short pwrite followed by EFBIG without filling the volume.
    db.write_bytes(first)

    def file_limit():
        signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
        resource.setrlimit(resource.RLIMIT_FSIZE, (len(first)+8, len(first)+8))

    cli("append", db, "--input", tmp / "more.parquet", preexec_fn=file_limit, failure=b"I/O error")
    verify_export(db, rows, warning=True)


def typed_interruption(tmp):
    db = tmp / "words.teal"
    batch = tmp / "words.csv"
    original = "event_id,amount\n1,café\n".encode()
    batch.write_bytes(original)
    cli("create", db, "--input", batch, "--amount-type", "text")
    baseline = db.read_bytes()
    for point in ("partial_segment", "partial_manifest", "data_sync", "before_root",
                  "partial_root", "root_sync", "before_publish", "acknowledged"):
        db.write_bytes(baseline)
        stopped(db, point, "append-text")
        expected = original
        if point in ("root_sync", "before_publish", "acknowledged"):
            expected += '2,東京\n3,\n4,""\n'.encode()
        verify(cli("export", db, warning=True).stdout == expected, ("typed crash", point))


def main():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        previous_format(tmp)
        first, second, rows, _ = basic(tmp)
        damage(tmp, first, second, rows)
        interruption(tmp, first, rows)
        typed_interruption(tmp)
    print(f"Passed {checks} native storage checks including 25 kill-and-reopen cases.")


if __name__ == "__main__":
    main()
