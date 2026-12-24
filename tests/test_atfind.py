#!/usr/bin/env python3
"""Focused regression tests for atfind.

Runs only against temporary directories under /tmp; never scans $HOME.
Usage: ATFIND_BIN=./atfind python3 tests/test_atfind.py
"""
import json
import os
import random
import resource
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BIN = Path(os.environ.get("ATFIND_BIN", ROOT / "atfind")).resolve()
TMP = Path(tempfile.mkdtemp(prefix="atfind-test-", dir="/tmp"))
TREE = TMP / "tree"
IDX = TMP / "cache" / "index.bin"
FAILS = 0


def cleanup():
    # Restore permissions in case a test made a directory read-only.
    for p in TMP.rglob("*"):
        try:
            if p.is_dir():
                os.chmod(p, stat.S_IRWXU)
        except OSError:
            pass
    shutil.rmtree(TMP, ignore_errors=True)


def run(args, env=None, timeout=15, preexec=None):
    return subprocess.run(
        [str(BIN)] + [str(a) for a in args],
        capture_output=True,
        text=True,
        env=env,
        timeout=timeout,
        preexec_fn=preexec,
    )


def lines(text):
    return sorted(x for x in text.splitlines() if x)


def check(name, got, want):
    global FAILS
    if got == want:
        print(f"PASS {name}")
    else:
        FAILS += 1
        print(f"FAIL {name}\n  got:  {got!r}\n  want: {want!r}")


def base_env(home=None):
    env = dict(os.environ)
    for k in ("MANGO_ISOLATED", "XDG_CONFIG_HOME", "XDG_DATA_HOME",
              "XDG_STATE_HOME", "XDG_CACHE_HOME", "ATFIND_INDEX",
              "ATLAS_FIND_INDEX"):
        env.pop(k, None)
    env["HOME"] = str(home or TMP / "home")
    return env


def find_lines(*args):
    out = subprocess.run(["find", str(TREE)] + list(args) + ["-mindepth", "1"],
                         capture_output=True, text=True, check=True).stdout
    return lines(out)


def build_tree():
    (TREE / "sub" / "deep").mkdir(parents=True)
    (TREE / "other" / "dir.c").mkdir(parents=True)
    (TREE / ".hidden" / "sub").mkdir(parents=True)
    for rel in ["a.c", "B.C", "readme.md", "sub/x.c", "sub/y.h",
                "sub/deep/z.txt", "other/dir.c/inside.c",
                ".hidden/sub/secret.c", "sub/atfind.c"]:
        p = TREE / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text("x")
    os.symlink("a.c", TREE / "link.c")
    os.symlink("sub", TREE / "dirlink")
    os.mkfifo(TREE / "myfifo")


def test_parity():
    r = run(["--quiet", "--build", TREE, "--index", IDX], env=base_env())
    check("build rc", r.returncode, 0)
    env = base_env()

    for d in (0, 1, 2, 3):
        want = find_lines("-maxdepth", str(d))
        check(f"maxdepth {d} index", lines(run(["--index", IDX, "-d", d, "*"], env=env).stdout), want)
        check(f"maxdepth {d} walk", lines(run(["--no-index", "--root", TREE, "-d", d, "*"], env=env).stdout), want)
        check(f"maxdepth {d} count",
              run(["--index", IDX, "-d", d, "--count", "*"], env=env).stdout.strip(), str(len(want)))

    want = find_lines("-maxdepth", "2", "-type", "f")
    check("type f maxdepth index", lines(run(["--index", IDX, "-d", "2", "-t", "f", "*"], env=env).stdout), want)
    check("type f maxdepth walk", lines(run(["--no-index", "--root", TREE, "-d", "2", "-t", "f", "*"], env=env).stdout), want)

    want = find_lines("-not", "-name", "*.c")
    check("exclude glob index", lines(run(["--index", IDX, "-s", "-E", "*.c", "*"], env=env).stdout), want)
    check("exclude glob walk", lines(run(["--no-index", "--root", TREE, "-s", "-E", "*.c", "*"], env=env).stdout), want)

    want = find_lines("-not", "-path", "*/sub/*")
    check("exclude path index", lines(run(["--index", IDX, "-E", "*/sub/*", "*"], env=env).stdout), want)
    check("exclude path count",
          run(["--index", IDX, "-E", "*/sub/*", "--count", "*"], env=env).stdout.strip(), str(len(want)))

    want = find_lines("-maxdepth", "2", "-type", "f", "-not", "-name", "*.c")
    check("combo maxdepth type exclude",
          lines(run(["--index", IDX, "-s", "-d", "2", "-t", "f", "-E", "*.c", "*"], env=env).stdout), want)
    check("exclude json limit",
          len(json.loads(run(["--index", IDX, "-E", "*/sub/*", "--json", "-l", "3", "*"], env=env).stdout)),
          min(3, len(want)) if False else 3)

    want_regex = subprocess.run(
        ["find", str(TREE), "-mindepth", "1", "(", "-iname", "*.c", "-o", "-iname", "*.h", ")"],
        capture_output=True, text=True, check=True).stdout
    check("regex smart-case",
          run(["--index", IDX, "-r", r"\.(c|h)$", "--count"], env=env).stdout.strip(),
          str(len(lines(want_regex))))
    want_upper = subprocess.run(
        ["find", str(TREE), "-mindepth", "1", "-name", "*.C"],
        capture_output=True, text=True, check=True).stdout
    check("regex -s uppercase",
          run(["--index", IDX, "-r", "-s", r"\.C$", "--count"], env=env).stdout.strip(),
          str(len(lines(want_upper))))

    check("exact count", run(["--index", IDX, "-e", "--count", "a.c"], env=env).stdout.strip(), "1")
    check("limit", len(lines(run(["--index", IDX, "-l", "2", "*.c"], env=env).stdout)), 2)
    nul = run(["--index", IDX, "-0", "a.c"], env=env).stdout
    check("null output", nul.count("\0"), 1)

    for label, args in [
        ("missing exclude", ["--index", IDX, "-E"]),
        ("bad maxdepth", ["--index", IDX, "-d", "-1", "*"]),
        ("bad maxdepth2", ["--index", IDX, "-d", "abc", "*"]),
        ("huge maxdepth", ["--index", IDX, "-d", "999999999999999999999", "*"]),
        ("json+null", ["--index", IDX, "--json", "-0", "*"]),
        ("exact+regex", ["--index", IDX, "-e", "-r", "*"]),
        ("exact+path", ["--index", IDX, "-e", "-p", "*"]),
        ("long pattern", ["--index", IDX, "x" * 4097]),
        ("too many excludes", ["--index", IDX] + ["-E", "x"] * 65 + ["*"]),
    ]:
        check(label + " rc", run(args, env=env).returncode, 2)

    # Default cache resolution (bounded temp HOME)
    home = TMP / "home-default"
    (home / ".cache-mango").mkdir(parents=True)
    e = base_env(home)
    def status_text(env):
        r = run(["--status"], env=env)
        return r.stdout + r.stderr
    check("default cache-mango path",
          str(home / ".cache-mango/atfind/index.bin") in status_text(e), True)
    shutil.rmtree(home / ".cache-mango")
    check("default cache fallback",
          str(home / ".cache/atfind/index.bin") in status_text(e), True)
    e["ATLAS_FIND_INDEX"] = str(TMP / "legacy.bin")
    check("legacy env fallback", str(TMP / "legacy.bin") in status_text(e), True)


def test_corrupt_index():
    data = IDX.read_bytes()
    env = base_env()
    cases = {
        "truncated": data[:20],
        "empty": b"",
        "magic": b"BADMAGIC" + data[8:],
        "version": data[:8] + (99).to_bytes(4, "little") + data[12:],
    }
    # Craft header field mutations without changing checksums (should reject/fallback).
    import struct
    # Packed AfHeader field offsets (header size is 176 bytes).
    offsets = {"entry_count": 40, "dir_count": 48, "name_count": 56,
               "block_count": 64, "name_data_size": 112}
    values = {"entry_count": 0xFFFFFFFFFFFFFFFF, "dir_count": 0xFFFFFFFF,
              "name_count": 0xFFFFFFFF, "block_count": 0xFFFFFFFF,
              "name_data_size": 0x100000000}
    for key in offsets:
        hdr = bytearray(data[:176])
        o = offsets[key]
        hdr[o:o + 8] = struct.pack("<Q", values[key])
        cases[key + "_huge"] = bytes(hdr) + data[176:]

    for label, blob in cases.items():
        p = TMP / f"corrupt-{label}.bin"
        p.write_bytes(blob)
        r = run(["--index", p, "--root", TREE, "*"], env=env, timeout=10)
        # Must either reject cleanly or fall back to the bounded walk; never signal.
        check(f"corrupt {label} no crash", r.returncode in (0, 1, 2), True)


def test_sidecar():
    env = base_env()
    r = run(["--index", IDX, "--refresh", TREE], env=env)
    check("refresh create sidecar", r.returncode, 0)
    meta = Path(str(IDX) + ".meta")
    check("sidecar exists", meta.exists(), True)
    good = meta.read_bytes()

    mutations = {
        "truncated": good[:10],
        "magic": b"BADMAGIC" + good[8:],
        "version": good[:8] + (9).to_bytes(4, "little") + good[12:],
        "flip_payload": good[:-1] + bytes([good[-1] ^ 0xFF]),
        "flip_header": good[:20] + bytes([good[20] ^ 0x01]) + good[21:],
        "garbage": b"\x00" * len(good),
    }
    for label, blob in mutations.items():
        meta.write_bytes(blob)
        r = run(["--index", IDX, "--refresh", TREE], env=env)
        check(f"sidecar {label} rebuild rc", r.returncode, 0)
        s = run(["--index", IDX, "--status", "--json"], env=env)
        check(f"sidecar {label} valid index", json.loads(s.stdout)["present"], True)
        # restore good sidecar
        meta.write_bytes(good)


def test_concurrent_refresh():
    env = base_env()
    stop = threading.Event()
    errors = []
    files = TREE / "churn"
    files.mkdir(exist_ok=True)

    def churn():
        i = 0
        try:
            while not stop.is_set():
                p = files / f"f{i % 25}.tmp"
                if i % 2:
                    p.write_text("x")
                else:
                    try:
                        p.unlink()
                    except FileNotFoundError:
                        pass
                i += 1
        except Exception as e:
            errors.append(e)

    t = threading.Thread(target=churn, daemon=True)
    t.start()
    try:
        for _ in range(6):
            r = run(["--index", IDX, "--refresh", TREE], env=env, timeout=15)
            check("concurrent refresh rc", r.returncode, 0)
    finally:
        stop.set()
        t.join(timeout=5)
    check("churn thread ok", errors, [])
    # Final refresh to settle, and verify index still queries.
    r = run(["--index", IDX, "--refresh", TREE], env=env)
    check("post-churn refresh rc", r.returncode, 0)
    check("post-churn query rc", run(["--index", IDX, "--count", "*"], env=env).returncode, 0)


def test_atomic_failure():
    env = base_env()
    cache = IDX.parent
    before = IDX.read_bytes()
    # Add a file and make cache dir unwritable; refresh must fail without touching old index.
    (TREE / "newfile.txt").write_text("x")
    os.chmod(cache, 0o500)
    try:
        r = run(["--index", IDX, "--refresh", TREE], env=env)
        if os.geteuid() == 0:
            print("SKIP atomic read-only test as root")
        else:
            check("read-only refresh fails", r.returncode != 0, True)
            check("old index preserved", IDX.read_bytes(), before)
            check("old index still queries",
                  run(["--index", IDX, "--count", "*"], env=env).returncode, 0)
    finally:
        os.chmod(cache, 0o700)
    r = run(["--index", IDX, "--refresh", TREE], env=env)
    check("recovered refresh rc", r.returncode, 0)
    check("new file visible", run(["--index", IDX, "--count", "newfile.txt"], env=env).stdout.strip(), "1")


def binary_has_sanitizer():
    try:
        out = subprocess.run(["ldd", str(BIN)], capture_output=True, text=True).stdout
    except OSError:
        return False
    return "libasan" in out or "libubsan" in out


def test_low_memory():
    env = base_env()
    if binary_has_sanitizer():
        print("SKIP low-memory RLIMIT_AS test (sanitizer runtime needs huge address space)")
        return

    def limit(nbytes):
        def f():
            resource.setrlimit(resource.RLIMIT_AS, (nbytes, nbytes))
        return f

    # Run a few tight address-space limits; accept clean success or clean failure,
    # never a signal/crash, and the existing index must remain valid.
    for mb in (8, 16, 32, 64):
        r = run(["--index", IDX, "--build", TREE], env=env, timeout=15,
                preexec=limit(mb * 1024 * 1024))
        if r.returncode < 0:
            check(f"low-memory {mb}MB no signal", r.returncode, "non-negative")
        else:
            check(f"low-memory {mb}MB bounded rc", r.returncode in (0, 1, 127), True)
    # With the index likely intact from earlier tests or cleanly failed, query must not crash.
    r = run(["--index", IDX, "--count", "*"], env=env)
    check("post-low-memory query no signal", r.returncode >= 0, True)


def main():
    if not BIN.exists():
        print(f"missing binary: {BIN}", file=sys.stderr)
        return 2
    try:
        build_tree()
        test_parity()
        test_corrupt_index()
        test_sidecar()
        test_concurrent_refresh()
        test_atomic_failure()
        test_low_memory()
    finally:
        cleanup()
    print(f"\n{'FAILURES: ' + str(FAILS) if FAILS else 'ALL TESTS PASSED'}")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
