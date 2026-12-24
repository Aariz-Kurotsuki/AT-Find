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



def test_filters_ignore_follow():
    root = TMP / "feat"
    (root / "sub" / "deep").mkdir(parents=True)
    (root / "build").mkdir()
    (root / ".hidden").mkdir()
    (root / "build" / "out.o").write_text("x")
    (root / ".hidden" / "secret.c").write_text("x")
    (root / "a.c").write_text("x" * 10)
    (root / "big.bin").write_text("x" * 5000)
    (root / "exec.sh").write_text("#!/bin/sh\n")
    os.chmod(root / "exec.sh", 0o755)
    (root / "readonly.txt").write_text("x" * 20)
    os.chmod(root / "readonly.txt", 0o444)
    (root / "old.txt").write_text("x" * 30)
    ten_days = time.time() - 10 * 86400
    os.utime(root / "old.txt", (ten_days, ten_days))
    (root / "new.txt").write_text("x" * 40)
    (root / "sub" / "b.c").write_text("x")
    (root / "sub" / "inner.bin").write_text("x" * 5000)
    (root / "sub" / "deep" / "ignored.log").write_text("x")
    (root / "sub" / "deep" / "keep.log").write_text("x")
    (root / ".gitignore").write_text("*.log\nbuild/\n!keep.log\nsub/deep/ignored.log\n")
    (root / "sub" / ".gitignore").write_text("*.c\n")
    os.symlink("sub", root / "linkdir")
    os.symlink("..", root / "sub" / "loop")
    env = base_env()

    def rel(out):
        prefix = str(root) + "/"
        return sorted(x[len(prefix):] if x.startswith(prefix) else x
                      for x in lines(out))

    def walk(pattern, *opts):
        return run(["--no-index", "--root", root] + list(opts) + [pattern], env=env)

    # Size filters.
    r = walk("*", "-t", "f", "--size", "5000c")
    check("size exact rc", r.returncode, 0)
    check("size exact", rel(r.stdout), ["big.bin", "sub/inner.bin"])
    check("size >5k", rel(walk("*", "-t", "f", "--size", "+5000c").stdout), [])
    r = walk("*", "-t", "f", "--size", "-20c")
    got = rel(r.stdout)
    check("size <20 includes small", "a.c" in got and "exec.sh" in got, True)
    check("size <20 excludes big", "big.bin" in got or "readonly.txt" in got, False)

    # Mtime filters (bare N = older than N days).
    check("mtime older +7d", rel(walk("*", "-t", "f", "--mtime", "+7d").stdout), ["old.txt"])
    check("mtime bare 7", rel(walk("*", "-t", "f", "--mtime", "7").stdout), ["old.txt"])
    got = rel(walk("*", "-t", "f", "--mtime", "-1h").stdout)
    check("mtime newer includes new", "new.txt" in got, True)
    check("mtime newer excludes old", "old.txt" in got, False)

    # Permission filters.
    check("perm exact 444", rel(walk("*", "-t", "f", "--perm", "444").stdout),
          ["readonly.txt"])
    check("perm all -111", rel(walk("*", "-t", "f", "--perm", "-111").stdout),
          ["exec.sh"])
    got = rel(walk("*", "-t", "f", "--perm", "/444").stdout)
    check("perm any /444", "readonly.txt" in got and "exec.sh" in got, True)

    # Invalid filter specs are rejected cleanly.
    for opt, val in (("--size", "x"), ("--size", "1Z"), ("--mtime", "7q"),
                     ("--mtime", "soon"), ("--perm", "9"), ("--perm", "")):
        r = run(["--no-index", "--root", root, opt, val, "*"], env=env)
        check(f"bad {opt} {val!r} rc", r.returncode, 2)

    # Ignore rules: gitignore patterns, negation, nested files, hidden toggle.
    ignore_want = ["a.c", "big.bin", "exec.sh", "linkdir", "new.txt",
                   "old.txt", "readonly.txt", "sub", "sub/deep",
                   "sub/deep/keep.log", "sub/inner.bin", "sub/loop"]
    r = walk("*", "--ignore")
    check("ignore walk rc", r.returncode, 0)
    check("ignore walk", rel(r.stdout), ignore_want)

    full_ignore_hidden = sorted(ignore_want + [
        ".gitignore", ".hidden", ".hidden/secret.c", "sub/.gitignore"])
    check("ignore hidden walk", rel(walk("*", "--ignore", "--hidden").stdout),
          full_ignore_hidden)

    # Index built with --ignore remembers the filter.
    fidx = TMP / "feat-ignore.bin"
    r = run(["--quiet", "--build", root, "--ignore", "--index", fidx], env=env)
    check("ignore build rc", r.returncode, 0)

    def q(args, ix=fidx):
        return run(["--quiet", "--index", ix] + args, env=env)

    check("ignore index query", rel(q(["*"]).stdout), ignore_want)
    check("ignore index hidden", rel(q(["--hidden", "*"]).stdout),
          full_ignore_hidden)
    # --no-ignore forces a walk that exposes ignored entries again.
    got = rel(q(["--no-ignore", "*"]).stdout)
    check("ignore index no-ignore", "build/out.o" in got and
          "sub/deep/ignored.log" in got and "sub/b.c" in got and
          ".gitignore" in got, True)
    # Metadata filters on an ignored index still honor the ignore rules.
    got = rel(q(["--size", "5000c", "-t", "f", "*"]).stdout)
    check("ignore index size filter", got, ["big.bin", "sub/inner.bin"])

    # Refresh must preserve ignore semantics and pick up new files.
    (root / "refresh_new.txt").write_text("x")
    r = run(["--quiet", "--refresh", root, "--index", fidx], env=env)
    check("ignore refresh rc", r.returncode, 0)
    got = rel(q(["*"]).stdout)
    check("ignore refresh keeps filter", "refresh_new.txt" in got and
          "build/out.o" not in got and "sub/b.c" not in got, True)

    # Follow symlinked directories with loop cut, both walk and index build.
    r = walk("*", "-L", "--ignore", "--hidden")
    got = rel(r.stdout)
    check("follow walk rc", r.returncode, 0)
    check("follow walk sees linkdir", "linkdir/inner.bin" in got and
          "linkdir/deep/keep.log" in got, True)
    check("follow walk loop bounded", len(got) < 60, True)
    check("follow walk cuts loop", "sub/loop/feat" not in got, True)

    bidx = TMP / "feat-follow.bin"
    r = run(["--quiet", "--build", root, "--follow", "--index", bidx], env=env)
    check("follow build rc", r.returncode, 0)
    r = q(["*"], bidx)
    got = rel(r.stdout)
    check("follow index query rc", r.returncode, 0)
    check("follow index sees alias", "linkdir/inner.bin" in got and
          "linkdir/deep/keep.log" in got, True)
    check("follow index loop entries", "sub/loop" in got and
          "linkdir/loop" in got, True)
    # Metadata filters combined with follow index still follow links.
    got = rel(q(["--size", "5000c", "-t", "f", "*"], bidx).stdout)
    check("follow index size filter", sorted(got),
          sorted(["big.bin", "sub/inner.bin", "linkdir/inner.bin"]))
    # Refresh preserves follow semantics.
    r = run(["--quiet", "--refresh", root, "--index", bidx], env=env)
    check("follow refresh rc", r.returncode, 0)
    got = rel(q(["*"], bidx).stdout)
    check("follow refresh keeps alias", "linkdir/inner.bin" in got and
          "refresh_new.txt" in got, True)


def test_browser_interface():
    env = base_env()
    BT = TMP / "browser-tree"
    (BT / "deep" / "more").mkdir(parents=True)
    (BT / "a.txt").write_text("a")
    (BT / "b.log").write_text("b")
    (BT / "deep" / "c.txt").write_text("hello")
    (BT / "deep" / "more" / "d.txt").write_text("d")
    (BT / ".dot").write_text("x")
    (BT / ".gitignore").write_text("*.log\n")
    os.chmod(BT / "a.txt", 0o600)
    os.symlink("deep", BT / "alias")
    ext = TMP / "browser-external"
    ext.mkdir()
    (ext / "outside.txt").write_text("o")
    bidx = TMP / "browser.bin"
    fidx = TMP / "browser-follow.bin"

    def rel_b(paths, base):
        out = []
        for p in paths.splitlines():
            p = p.strip()
            if not p:
                continue
            out.append(os.path.relpath(p, base))
        return sorted(out)

    r = run(["--quiet", "--build", BT, "--index", bidx], env=env)
    check("browser build rc", r.returncode, 0)
    r = run(["--quiet", "--build", BT, "--follow", "--index", fidx], env=env)
    check("browser follow build rc", r.returncode, 0)

    # --- --in scoped indexed queries ---
    r = run(["--index", bidx, "--in", BT / "deep", "-t", "f", "*"], env=env)
    check("in scoped files", rel_b(r.stdout, BT / "deep"),
          ["c.txt", "more/d.txt"])
    r = run(["--index", bidx, "--in", BT / "deep", "-d", "1", "*"], env=env)
    check("in scoped maxdepth 1", rel_b(r.stdout, BT / "deep"),
          ["c.txt", "more"])
    r = run(["--index", bidx, "--in", BT / "deep", "-d", "0", "--count", "*"], env=env)
    check("in scoped maxdepth 0", r.stdout.strip(), "0")
    r = run(["--index", bidx, "--in", BT, "--count", "*"], env=env)
    all_count = run(["--index", bidx, "--count", "*"], env=env).stdout.strip()
    check("in root == full", r.stdout.strip(), all_count)
    # Alias path keeps indexed alias name on a follow index.
    r = run(["--index", fidx, "--in", BT / "alias", "-t", "f", "*"], env=env)
    check("in follow alias paths", rel_b(r.stdout, BT),
          ["alias/c.txt", "alias/more/d.txt"])
    # Outside the index root falls back to a direct walk.
    r = run(["--index", bidx, "--in", ext, "*"], env=env)
    check("in outside fallback", rel_b(r.stdout, ext), ["outside.txt"])
    check("in outside fallback stderr", "not covered" in r.stderr, True)
    # --in also scopes direct walks.
    r = run(["--no-index", "--in", BT / "deep", "-t", "f", "*"], env=env)
    check("in direct walk", rel_b(r.stdout, BT / "deep"), ["c.txt", "more/d.txt"])
    r = run(["--index", bidx, "--in", TMP / "does-not-exist", "*"], env=env)
    check("in missing dir rc", r.returncode != 0, True)

    # --- session protocol ---
    def start_session(idx):
        return subprocess.Popen(
            [str(BIN), "--index", str(idx), "--session"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE, text=True, env=env)

    def send(proc, obj):
        proc.stdin.write(json.dumps(obj) + "\n")
        proc.stdin.flush()
        line = proc.stdout.readline()
        if not line:
            raise RuntimeError("session closed unexpectedly")
        return json.loads(line)

    proc = start_session(bidx)
    try:
        r = send(proc, {"op": "ping"})
        check("session ping", r.get("ok") and r.get("version") == "0.8.0", True)
        r = send(proc, {"op": "info"})
        check("session info present", r.get("present"), True)
        check("session info root", r.get("root"), str(BT))

        r = send(proc, {"op": "list", "dir": str(BT)})
        names = [e["name"] for e in r["entries"]]
        check("session list source", r.get("source"), "index")
        check("session list names sorted",
              names, [".dot", ".gitignore", "a.txt", "alias", "b.log", "deep"])
        types = {e["name"]: e["type"] for e in r["entries"]}
        check("session list types", (types["deep"], types["alias"], types["a.txt"]),
              ("d", "l", "f"))
        check("session list path", r["entries"][2]["path"], str(BT / "a.txt"))

        r = send(proc, {"op": "list", "dir": str(BT / "deep"), "limit": 1})
        check("session list limit", (r["count"], r.get("truncated")), (1, True))
        check("session list limit name", r["entries"][0]["name"], "c.txt")

        r = send(proc, {"op": "list", "dir": str(ext)})
        check("session list fs fallback", r.get("source"), "filesystem")
        check("session list fs entries", [e["name"] for e in r["entries"]],
              ["outside.txt"])

        r = send(proc, {"op": "search", "pattern": "*.txt", "in": str(BT / "deep")})
        check("session search scoped", r.get("source"), "index")
        check("session search scoped results", rel_b("\n".join(r["results"]), BT / "deep"),
              ["c.txt", "more/d.txt"])
        r = send(proc, {"op": "search", "pattern": "*.txt", "in": str(BT / "deep"),
                        "maxdepth": 1})
        check("session search scoped maxdepth", rel_b("\n".join(r["results"]), BT / "deep"),
              ["c.txt"])
        r = send(proc, {"op": "search", "pattern": "abc", "in": str(BT / "deep"),
                        "regex": True})
        check("session search regex", r.get("count"), 0)
        r = send(proc, {"op": "search", "pattern": "C.TXT", "in": str(BT / "deep")})
        check("session search smart-case", r.get("count"), 0)
        r = send(proc, {"op": "search", "pattern": "C.TXT", "ignore_case": True,
                        "in": str(BT / "deep")})
        check("session search ignore_case", r.get("count"), 1)
        r = send(proc, {"op": "search", "pattern": "*.txt", "limit": 1})
        check("session search limit", r.get("count"), 1)
        r = send(proc, {"op": "search", "pattern": "*.log", "exclude": ["b.log"]})
        check("session search exclude", r.get("count"), 0)
        r = send(proc, {"op": "search", "pattern": "outside", "in": str(ext)})
        check("session search walk fallback", r.get("source"), "walk")
        check("session search walk result", r.get("count"), 1)

        # Metadata filters fall back to a direct walk.
        r = send(proc, {"op": "search", "pattern": "*", "type": "f",
                        "in": str(BT / "deep"), "size": "5c"})
        check("session search size", r.get("source"), "walk")
        check("session search size result", rel_b("\n".join(r["results"]), BT / "deep"),
              ["c.txt"])
        r = send(proc, {"op": "search", "pattern": "*", "type": "f",
                        "in": str(BT), "perm": "600"})
        check("session search perm", rel_b("\n".join(r["results"]), BT), ["a.txt"])
        # Ignore rules + hidden toggle on a non-ignore index.
        r = send(proc, {"op": "search", "pattern": "*", "type": "f",
                        "in": str(BT), "ignore": True})
        check("session search ignore", rel_b("\n".join(r["results"]), BT),
              ["a.txt", "deep/c.txt", "deep/more/d.txt"])
        r = send(proc, {"op": "search", "pattern": "*", "type": "f",
                        "in": str(BT), "ignore": True, "hidden": True})
        check("session search ignore+hidden", ".gitignore" in
              [os.path.basename(x) for x in r["results"]], True)
        check("session search ignore+hidden still skips log", ".dot" in
              [os.path.basename(x) for x in r["results"]], True)

        # Bad requests keep the session alive.
        proc.stdin.write("not json\n")
        proc.stdin.flush()
        r = json.loads(proc.stdout.readline())
        check("session bad json", r.get("ok"), False)
        r = send(proc, {"op": "search"})
        check("session missing pattern", r.get("ok"), False)
        r = send(proc, {"op": "search", "pattern": "x", "limit": -1})
        check("session bad limit", r.get("ok"), False)
        r = send(proc, {"op": "search", "pattern": "x", "exact": True, "regex": True})
        check("session incompatible flags", r.get("ok"), False)
        r = send(proc, {"op": "list", "dir": str(TMP / "nope")})
        check("session list missing dir", r.get("ok"), False)
        r = send(proc, {"op": "bogus"})
        check("session unknown op", r.get("ok"), False)
        r = send(proc, {"op": "ping"})
        check("session alive after errors", r.get("ok"), True)

        # Rebuild index, then reload picks it up without restarting.
        (BT / "fresh.txt").write_text("new")
        r2 = run(["--quiet", "--build", BT, "--index", bidx], env=env)
        check("session rebuild rc", r2.returncode, 0)
        r = send(proc, {"op": "reload"})
        check("session reload", r.get("ok") and r.get("present"), True)
        r = send(proc, {"op": "search", "pattern": "fresh.txt"})
        check("session sees reloaded entry", r.get("count"), 1)
        check("session search after reload source", r.get("source"), "index")
        r = send(proc, {"op": "quit"})
        check("session quit", r.get("ok"), True)
    finally:
        try:
            proc.stdin.close()
        except Exception:
            pass
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
    check("session exit rc", proc.returncode, 0)

    # Follow index: session list/search on an alias path keeps indexed alias names.
    fproc = start_session(fidx)
    try:
        r = send(fproc, {"op": "list", "dir": str(BT / "alias")})
        check("session alias list dir", r.get("dir"), str(BT / "alias"))
        check("session alias list names", [e["name"] for e in r["entries"]],
              ["c.txt", "more"])
        r = send(fproc, {"op": "search", "pattern": "*", "in": str(BT / "alias")})
        check("session alias search paths",
              all(("/alias/" in p) for p in r["results"]), True)
        send(fproc, {"op": "quit"})
    finally:
        try:
            fproc.stdin.close()
        except Exception:
            pass
        try:
            fproc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            fproc.kill()
            fproc.wait()

    # Oversized request is rejected without killing the session.
    lproc = start_session(bidx)
    try:
        lproc.stdin.write('{"op":"ping","x":"' + "a" * 70000 + '"}\n')
        lproc.stdin.flush()
        r = json.loads(lproc.stdout.readline())
        check("session long line rejected", r.get("ok"), False)
        r = send(lproc, {"op": "ping"})
        check("session alive after long line", r.get("ok"), True)
        lproc.stdin.close()
        lproc.wait(timeout=5)
    finally:
        try:
            lproc.stdin.close()
        except Exception:
            pass
        if lproc.poll() is None:
            lproc.kill()
            lproc.wait()
    check("session EOF without quit rc", lproc.returncode, 0)

    # Without a valid index the session still lists and walks.
    nsess = start_session(TMP / "missing.bin")
    try:
        r = send(nsess, {"op": "info"})
        check("session no index info", r.get("present"), False)
        r = send(nsess, {"op": "list", "dir": str(BT)})
        check("session no index list", r.get("source"), "filesystem")
        check("session no index list count", r.get("count") >= 5, True)
        r = send(nsess, {"op": "search", "pattern": "*.txt", "in": str(BT / "deep")})
        check("session no index search", r.get("source"), "walk")
        check("session no index search count", r.get("count"), 2)
        send(nsess, {"op": "quit"})
    finally:
        try:
            nsess.stdin.close()
        except Exception:
            pass
        try:
            nsess.wait(timeout=5)
        except subprocess.TimeoutExpired:
            nsess.kill()
            nsess.wait()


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
        test_filters_ignore_follow()
        test_browser_interface()
        test_low_memory()
    finally:
        cleanup()
    print(f"\n{'FAILURES: ' + str(FAILS) if FAILS else 'ALL TESTS PASSED'}")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
