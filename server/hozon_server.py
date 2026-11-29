#!/usr/bin/env python3
"""Hozon server — the PC end of the Switch save sync.

It serves the save folders under /saves over a tiny HTTP API, so the Switch .nro
(which cannot run Syncthing) can read and write them. Whatever already syncs
those folders (Syncthing, rsync, ...) carries every change on to other devices.

API (every request needs header  X-Hozon-Token: <token>):
  GET    /v1/ping                    -> "hozon 1"
  GET    /v1/manifest/<root>         -> one line per file: sha256 \t size \t mtime \t path
  GET    /v1/file/<root>/<path>      -> file bytes
  PUT    /v1/file/<root>/<path>      body = bytes, header X-Hozon-Base: <sha256|none>
  DELETE /v1/file/<root>/<path>      header X-Hozon-Base: <sha256>

PUT and DELETE only go through if the file on disk still has the hash in
X-Hozon-Base, otherwise 409 + the current hash (someone else changed it since
the client looked). Whatever gets overwritten or deleted is copied first to
HOZON_HISTORY, which lives OUTSIDE the synced tree, so nothing is ever lost.
"""
import hashlib
import hmac
import os
import shutil
import sys
import threading
import time
import urllib.parse
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

TOKEN = os.environ.get("HOZON_TOKEN", "")
ROOTS = dict(
    kv.split("=", 1)
    for kv in os.environ.get(
        "HOZON_ROOTS",
        "eden=/saves/eden,retroarch-saves=/saves/retroarch-saves,retroarch-states=/saves/retroarch-states",
    ).split(",")
    if "=" in kv
)
HISTORY = os.environ.get("HOZON_HISTORY", "/history")
HISTORY_DAYS = int(os.environ.get("HOZON_HISTORY_DAYS", "30"))  # 0 = keep everything
TMP = os.environ.get("HOZON_TMP", "/saves/.hozon-tmp")  # same filesystem as the roots -> atomic rename
LISTEN = os.environ.get("HOZON_LISTEN", "0.0.0.0")
PORT = int(os.environ.get("HOZON_PORT", "8080"))
MAX_BODY = 1 << 30

WRITE_LOCK = threading.Lock()
_hash_cache = {}  # abspath -> (size, mtime_ns, sha)
_cache_lock = threading.Lock()


def ignored(name):
    """Syncthing's own bookkeeping and conflict copies never go to the Switch."""
    return (
        name in (".stfolder", ".stversions", ".stignore", ".stfolder.removed-")
        or name.startswith(".syncthing.")
        or name.startswith("~syncthing~")
        or ".sync-conflict-" in name
        or name.startswith(".hozon")
    )


def sha_file(path, st=None):
    st = st or os.stat(path)
    key = (st.st_size, st.st_mtime_ns)
    with _cache_lock:
        hit = _hash_cache.get(path)
    if hit and hit[:2] == key:
        return hit[2]
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    sha = h.hexdigest()
    with _cache_lock:
        _hash_cache[path] = (key[0], key[1], sha)
    return sha


def current_sha(path):
    try:
        st = os.stat(path)
    except FileNotFoundError:
        return "none"
    if not os.path.isfile(path):
        return "notafile"
    return sha_file(path, st)


def resolve(root, rel):
    """Map <root>/<rel> to a real path, refusing anything that escapes the root."""
    base = ROOTS.get(root)
    if base is None:
        return None
    rel = rel.strip("/")
    parts = rel.split("/")
    if not rel or any(p in ("", ".", "..") or ignored(p) or "\\" in p or "\t" in p or "\n" in p for p in parts):
        return None
    full = os.path.realpath(os.path.join(base, *parts))
    if not full.startswith(os.path.realpath(base) + os.sep):
        return None
    return full


_last_prune = 0.0


def prune_history():
    """Keep the history folder from growing forever (HOZON_HISTORY_DAYS, 0 = never)."""
    global _last_prune
    if HISTORY_DAYS <= 0:
        return
    now = time.time()
    if now - _last_prune < 3600:  # once an hour is plenty
        return
    _last_prune = now
    cutoff = now - HISTORY_DAYS * 86400
    for dirpath, _dirnames, filenames in os.walk(HISTORY):
        for name in filenames:
            full = os.path.join(dirpath, name)
            try:
                if os.path.getmtime(full) < cutoff:
                    os.unlink(full)
            except OSError:
                pass


def backup(root, rel, full):
    # A name without the nonce collides when the same file is written twice in
    # one second, and the second copy would replace the first in the history.
    stamp = time.strftime("%Y%m%d-%H%M%S", time.gmtime()) + "-" + uuid.uuid4().hex[:6]
    dest = os.path.join(HISTORY, root, rel + "." + stamp)
    os.makedirs(os.path.dirname(dest), exist_ok=True)
    shutil.copy2(full, dest)
    prune_history()


class Handler(BaseHTTPRequestHandler):
    server_version = "hozon/1"

    def log_message(self, fmt, *args):
        sys.stderr.write("%s %s\n" % (self.address_string(), fmt % args))

    def reply(self, code, body=b"", ctype="text/plain; charset=utf-8", extra=None):
        if isinstance(body, str):
            body = body.encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def route(self):
        if not TOKEN or not hmac.compare_digest(self.headers.get("X-Hozon-Token", ""), TOKEN):
            self.reply(401, "bad token\n")
            return None
        path = urllib.parse.urlsplit(self.path).path
        parts = [urllib.parse.unquote(p) for p in path.split("/") if p]
        return parts

    # ---- GET ---------------------------------------------------------------
    def do_GET(self):
        parts = self.route()
        if parts is None:
            return
        if parts == ["v1", "ping"]:
            return self.reply(200, "hozon 1\n")
        if len(parts) == 3 and parts[:2] == ["v1", "manifest"]:
            return self.manifest(parts[2])
        if len(parts) >= 4 and parts[:2] == ["v1", "file"]:
            full = resolve(parts[2], "/".join(parts[3:]))
            if not full or not os.path.isfile(full):
                return self.reply(404, "no such file\n")
            size = os.path.getsize(full)
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(size))
            self.end_headers()
            with open(full, "rb") as f:
                shutil.copyfileobj(f, self.wfile, 1 << 20)
            return
        self.reply(404, "unknown endpoint\n")

    def manifest(self, root):
        base = ROOTS.get(root)
        if base is None or not os.path.isdir(base):
            return self.reply(404, "unknown root\n")
        lines = []
        for dirpath, dirnames, filenames in os.walk(base):
            dirnames[:] = sorted(d for d in dirnames if not ignored(d))
            for name in sorted(filenames):
                if ignored(name) or "\t" in name or "\n" in name:
                    continue
                full = os.path.join(dirpath, name)
                try:
                    st = os.stat(full)
                    sha = sha_file(full, st)
                except OSError:
                    continue
                rel = os.path.relpath(full, base).replace(os.sep, "/")
                lines.append("%s\t%d\t%d\t%s\n" % (sha, st.st_size, int(st.st_mtime), rel))
        self.reply(200, "".join(lines))

    # ---- PUT ---------------------------------------------------------------
    def do_PUT(self):
        parts = self.route()
        if parts is None:
            return
        if len(parts) < 4 or parts[:2] != ["v1", "file"]:
            return self.reply(404, "unknown endpoint\n")
        root, rel = parts[2], "/".join(parts[3:])
        full = resolve(root, rel)
        if not full:
            return self.reply(400, "bad path\n")
        try:
            length = int(self.headers.get("Content-Length", "-1"))
        except ValueError:
            length = -1
        if length < 0 or length > MAX_BODY:
            return self.reply(411, "need Content-Length\n")
        base_sha = self.headers.get("X-Hozon-Base", "")
        want_sha = self.headers.get("X-Hozon-Sha256", "")

        os.makedirs(TMP, exist_ok=True)
        tmp = os.path.join(TMP, "%d-%d.part" % (os.getpid(), threading.get_ident()))
        h = hashlib.sha256()
        left = length
        with open(tmp, "wb") as f:
            while left:
                chunk = self.rfile.read(min(left, 1 << 20))
                if not chunk:
                    break
                h.update(chunk)
                f.write(chunk)
                left -= len(chunk)
            f.flush()
            os.fsync(f.fileno())
        if left:
            os.unlink(tmp)
            return self.reply(400, "short body\n")
        got = h.hexdigest()
        if want_sha and want_sha != got:
            os.unlink(tmp)
            return self.reply(422, "body hash mismatch\n")

        with WRITE_LOCK:
            cur = current_sha(full)
            if cur != base_sha:
                os.unlink(tmp)
                return self.reply(409, cur + "\n")
            if cur != "none":
                backup(root, rel, full)
            os.makedirs(os.path.dirname(full), exist_ok=True)
            mtime = self.headers.get("X-Hozon-Mtime")
            if mtime and mtime.isdigit() and int(mtime) > 0:
                os.utime(tmp, (int(mtime), int(mtime)))
            os.replace(tmp, full)
        self.reply(200, got + "\n")

    # ---- DELETE ------------------------------------------------------------
    def do_DELETE(self):
        parts = self.route()
        if parts is None:
            return
        if len(parts) < 4 or parts[:2] != ["v1", "file"]:
            return self.reply(404, "unknown endpoint\n")
        root, rel = parts[2], "/".join(parts[3:])
        full = resolve(root, rel)
        if not full:
            return self.reply(400, "bad path\n")
        base_sha = self.headers.get("X-Hozon-Base", "")
        with WRITE_LOCK:
            cur = current_sha(full)
            if cur == "none":
                return self.reply(200, "none\n")
            if cur != base_sha:
                return self.reply(409, cur + "\n")
            backup(root, rel, full)
            os.unlink(full)
            # tidy empty sub-directories, but never the title folder itself
            d = os.path.dirname(full)
            top = os.path.realpath(ROOTS[root])
            while os.path.dirname(d) != top and d != top:
                try:
                    os.rmdir(d)
                except OSError:
                    break
                d = os.path.dirname(d)
        self.reply(200, "deleted\n")


def main():
    if not TOKEN:
        sys.exit("HOZON_TOKEN is not set")
    for name, path in ROOTS.items():
        print("root %-18s %s%s" % (name, path, "" if os.path.isdir(path) else "  (MISSING)"), flush=True)
    srv = ThreadingHTTPServer((LISTEN, PORT), Handler)
    print("hozon listening on %s:%d" % (LISTEN, PORT), flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
