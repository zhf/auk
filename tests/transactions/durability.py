"""Crash and I/O boundaries for AUKDB v1. Only the fault driver can inject failures."""

from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile

exe = Path(sys.argv[1]).resolve(strict=True)
calls = 0


def run(op, *args, kill=False):
    global calls
    p = subprocess.run([exe, op, path, *map(str, args)], capture_output=True, text=True, timeout=30)
    if p.returncode != (-signal.SIGKILL if kill else 0):
        raise AssertionError((p.args, p.returncode, p.stderr))
    calls += 1
    return p.stdout.strip()


def reset():
    if path.exists():
        shutil.rmtree(path)
    shutil.copytree(seed, path)


with tempfile.TemporaryDirectory() as name:
    root = Path(name)
    path, seed = root / "data.aukdb", root / "seed.aukdb"
    run("init")
    assert run("verify") == "0"
    shutil.copytree(path, seed)
    with subprocess.Popen([exe, "hold", path], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as p:
        try:
            assert p.stdout.readline() == b"ready\n"
            run("bad")
        finally:
            p.communicate(input=b"x", timeout=10)
    assert p.returncode == 0
    stages = {
        "catalog_short_write": 6,
        "segment_sync": 2,
        "segment_rename": 2,
        "segments_sync": 1,
        "manifest_sync": 1,
        "manifest_rename": 1,
        "publication_sync": 1,
        "published": 1,
    }
    for stage, count in stages.items():
        for n in range(1, count + 1):
            for kill in (True, False):
                if stage == "published" and not kill:
                    continue
                reset()
                run("kill" if kill else "fail", stage, n, kill=kill)
                want = "1" if stage in ("published", "publication_sync") else "0"
                assert run("verify") == want, (stage, n)
                assert not (path / ".pending").exists()
                if want == "0":
                    run("transfer")
                assert run("verify") == "1"
    reset()
    run("acknowledged", kill=True)
    assert run("verify") == "1"
    reset()
    run("transfer")
    assert len(list(path.glob("*.aukseg"))) == 2
    run("append")
    run("messages")
    reset()
    # Two committed slots with the same logical tables after CHECKPOINT.
    manifest = max(
        path.glob("catalog.*"), key=lambda f: int.from_bytes(f.read_bytes()[16:24], "little")
    )
    saved = manifest.read_bytes()
    for n in (0, 1, 7, 8, 15, len(saved) - 1):
        manifest.write_bytes(saved[:n])
        run("bad")
        assert run("inspect") == "0"
    manifest.write_bytes(saved)
    assert run("verify") == "0"
    data = max(path.glob("*.aukseg"), key=lambda f: f.stat().st_size)
    raw = data.read_bytes()
    for i in (0, 8, 30, 65536, len(raw) - 1):
        damaged = bytearray(raw)
        damaged[i] ^= 1
        data.write_bytes(damaged)
        run("bad")
    data.write_bytes(raw)
    assert run("verify") == "0"
print(f"AUKDB recovery passed {calls} process checks")
