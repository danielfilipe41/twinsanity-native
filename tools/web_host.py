#!/usr/bin/env python3
"""Serves a web build (`PLATFORM=web`, `build/web`) so a player can host their own disc image beside it and just play.

The page (web/shell.html) probes for disc.iso/disc.bin next to itself and starts the game with the image it finds. This
server answers that probe and serves the image with Range requests, which is what lets the page read the disc as the
game asks for its bytes instead of copying a multi-gigabyte image into the browser first. `--iso` points at an image
anywhere on disk (the player's documents folder, say) and exposes it as disc.iso without copying it.

    python tools/web_host.py                                  # build/web, with disc.iso/disc.bin beside the page
    python tools/web_host.py --iso ~/Documents/game.iso       # that image, at any path
    python tools/web_host.py --root build/web --port 8080 --bind 0.0.0.0
    python tools/web_host.py --precompress                    # also write game.js.br/.gz etc. beside the page

Any static host does as well, as long as it answers Range requests and sends game.wasm as application/wasm: nginx and
Apache do, `python -m http.server` does for Ranges but sends .wasm as application/octet-stream, which the browser
refuses to compile as a module (this server sends the right types).
"""
import argparse
import gzip
import mimetypes
import sys
import threading
from concurrent.futures import ThreadPoolExecutor
import urllib.parse
import zlib
from collections import OrderedDict
from email.utils import formatdate, parsedate_to_datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
DEFAULT_ROOT = ROOT / "build" / "web"

# The types a browser will only use when it is told: a wasm module needs application/wasm, and a script's type decides
# whether it runs as a module or not
TYPES = {
    ".html": "text/html; charset=utf-8",
    ".js": "text/javascript; charset=utf-8",
    ".mjs": "text/javascript; charset=utf-8",
    ".wasm": "application/wasm",
    ".css": "text/css; charset=utf-8",
    ".json": "application/json",
    ".png": "image/png",
    ".iso": "application/octet-stream",
    ".bin": "application/octet-stream",
    ".data": "application/octet-stream",
}
# The page and the module it loads are rebuilt often: a cached copy would run last build's game against this build's wasm
UNCACHED = {".html", ".js", ".mjs", ".wasm"}
# Text that compresses well: a name.br or name.gz beside one of these is sent in its place when the client takes it
COMPRESSIBLE = {".html", ".js", ".mjs", ".wasm", ".css", ".json"}
# (Content-Encoding, sibling suffix), in the order preferred
CODINGS = (("br", ".br"), ("gzip", ".gz"))

# The chunk endpoint: GET /disc.chunks/<index>?size=<bytes>&v=<image identity> answers bytes [index*size, (index+1)*size) of
# the image, gzipped when the client takes it. A phone on the player's Wi-Fi is limited by bytes, and the level archives
# (.BD) compress about 2.4x at 256 KB granularity. Only gzip/deflate are offered by browsers over plain HTTP (br and zstd
# need HTTPS), so it is gzip; the browser inflates it before the page sees the bytes
CHUNK_PATH = "/disc.chunks/"
# Level 2: on 256 KB chunks with something to compress it keeps 96% of level 6's ratio (2.38x against 2.47x) for two thirds
# of the time (1.66 ms against 2.47 ms a chunk). The time is a cold chunk's wait at the page, which reads synchronously
CHUNK_LEVEL = 2
# The chunks after a requested one, compressed in the background: a load reads the image mostly in order, so the page's
# next request finds its chunk already packed and pays no compression. Only the host's time is spent ahead -- nothing is
# sent that the page did not ask for
CHUNK_AHEAD = 4
CHUNK_MIN_SIZE = 4096
CHUNK_MAX_SIZE = 8 << 20
# A chunk that gzip leaves at 95% or more of its size is sent plain: the client's inflate would cost more than it saves
CHUNK_INCOMPRESSIBLE = 0.95
CHUNK_CACHE_BYTES = 128 << 20


class ChunkCache:
    """Compressed chunks, least recently used dropped past a byte budget. Thread-safe: the server is threaded. A chunk
    that did not compress is remembered as None (a tiny entry), so it is not compressed again."""

    def __init__(self, budget: int):
        self.budget = budget
        self.used = 0
        self.entries = OrderedDict()
        self.lock = threading.Lock()

    def Get(self, key):
        """(found, value): value is the gzip body, or None for a chunk that is sent plain."""
        with self.lock:
            if key not in self.entries:
                return False, None
            self.entries.move_to_end(key)
            return True, self.entries[key]

    def Put(self, key, value) -> None:
        with self.lock:
            if key in self.entries:
                return
            self.entries[key] = value
            self.used += len(value) if value else 64
            while self.used > self.budget and len(self.entries) > 1:
                _, old = self.entries.popitem(last=False)
                self.used -= len(old) if old else 64


def GzipChunk(raw: bytes) -> bytes:
    compressor = zlib.compressobj(CHUNK_LEVEL, zlib.DEFLATED, 31)
    return compressor.compress(raw) + compressor.flush()


def PackChunk(image: Path, start: int, length: int):
    """(raw bytes, gzip body or None when the chunk is sent plain)."""
    with open(image, "rb") as file:
        file.seek(start)
        raw = file.read(length)
    packed = GzipChunk(raw)
    return raw, (packed if len(packed) < length * CHUNK_INCOMPRESSIBLE else None)


# The background packer (CHUNK_AHEAD): zlib lets go of the GIL while it compresses, so two workers run beside the request
# threads. A chunk already cached or already being packed is not queued again
CHUNK_PACKER = ThreadPoolExecutor(max_workers=2, thread_name_prefix="chunk-pack")
# The chunks being packed, each with the event its packer sets when done: a request for one of them waits on it rather than
# compressing the same bytes a second time
CHUNK_PACKING = {}
CHUNK_PACKING_LOCK = threading.Lock()


def AwaitPacking(cache, key):
    """(found, value) once a background pack of key has landed, or (False, None) when none is running."""
    with CHUNK_PACKING_LOCK:
        done = CHUNK_PACKING.get(key)
    if done is None or not done.wait(2.0):
        return False, None
    return cache.Get(key)


def PackAhead(cache, image: Path, identity: str, index: int, chunk_size: int, image_size: int) -> None:
    for ahead in range(index + 1, index + 1 + CHUNK_AHEAD):
        start = ahead * chunk_size
        if start >= image_size:
            return
        key = (identity, ahead, chunk_size)
        with CHUNK_PACKING_LOCK:
            if key in CHUNK_PACKING or cache.Get(key)[0]:
                continue
            CHUNK_PACKING[key] = threading.Event()

        def Pack(key=key, start=start, length=min(chunk_size, image_size - start)):
            try:
                cache.Put(key, PackChunk(image, start, length)[1])
            finally:
                with CHUNK_PACKING_LOCK:
                    CHUNK_PACKING.pop(key).set()

        CHUNK_PACKER.submit(Pack)


class Handler(BaseHTTPRequestHandler):
    # HTTP/1.1, so a connection is reused: the page asks for the disc a 2 MB chunk at a time, and under HTTP/1.0 every one
    # of those paid a fresh connection's handshake (the transport bench read 4.5 ms/MB of it). Keep-alive is also what any
    # real host of this page does, so a local run matches one
    protocol_version = "HTTP/1.1"
    # TCP_NODELAY: a response goes out as its headers and then its body, and with Nagle on the body's segment waits for the
    # ACK of the headers', which the client delays up to 40 ms. A disc read is a synchronous request per chunk, so those
    # 40 ms were whole stalls of the game's frame (measured: 41-47 ms spikes in back-to-back chunk requests, gone with this)
    disable_nagle_algorithm = True

    def end_headers(self):
        # Cross-origin isolation on every answer, so the page can run its threaded build (game-mt.js) here without the service
        # worker (web/coi-sw.js) that a host sending no headers of its own needs
        self.send_header("Cross-Origin-Opener-Policy", "same-origin")
        self.send_header("Cross-Origin-Embedder-Policy", "require-corp")
        self.send_header("Cross-Origin-Resource-Policy", "same-origin")
        super().end_headers()
    root = DEFAULT_ROOT
    image = None
    chunk_cache = ChunkCache(CHUNK_CACHE_BYTES)

    def Identity(self) -> str:
        """What names this image's bytes: the page puts it in every chunk URL, so a chunk may be cached forever."""
        stat = self.image.stat()
        return f"{stat.st_mtime_ns:x}-{stat.st_size:x}"

    def RespondChunk(self, body: bool) -> bool:
        """Answers /disc.chunks/<index>?size=N&v=ID. Returns False when the path is not a chunk request."""
        split = urllib.parse.urlsplit(self.path)
        if not split.path.startswith(CHUNK_PATH):
            return False
        query = urllib.parse.parse_qs(split.query)
        try:
            index = int(split.path[len(CHUNK_PATH):])
            chunk_size = int(query["size"][0])
        except (ValueError, KeyError, IndexError):
            self.send_error(400)
            return True
        if self.image is None or index < 0 or not CHUNK_MIN_SIZE <= chunk_size <= CHUNK_MAX_SIZE:
            self.send_error(404 if self.image is None else 400)
            return True
        identity = self.Identity()
        if query.get("v", [identity])[0] != identity:
            # The image changed under a page that is still open: its URL names bytes that are gone
            self.send_error(404)
            return True
        image_size = self.image.stat().st_size
        start = index * chunk_size
        if start >= image_size:
            self.send_error(416)
            return True
        length = min(chunk_size, image_size - start)
        gzip_ok = self.Accepts("gzip")
        key = (identity, index, chunk_size)
        etag = f'"{identity}-{index}-{chunk_size}{"-gz" if gzip_ok else ""}"'
        if self.headers.get("If-None-Match") == etag:
            self.send_response(304)
            self.send_header("ETag", etag)
            self.send_header("Cache-Control", "max-age=31536000, immutable")
            self.send_header("Vary", "Accept-Encoding")
            self.end_headers()
            return True
        raw = None
        payload = None
        if gzip_ok:
            found, payload = self.chunk_cache.Get(key)
            if not found:
                found, payload = AwaitPacking(self.chunk_cache, key)
            if not found:
                raw, payload = PackChunk(self.image, start, length)
                self.chunk_cache.Put(key, payload)
            PackAhead(self.chunk_cache, self.image, identity, index, chunk_size, image_size)
        if payload is None:
            if raw is None:
                with open(self.image, "rb") as file:
                    file.seek(start)
                    raw = file.read(length)
            payload = raw
            coding = None
        else:
            coding = "gzip"
        self.send_response(200)
        self.send_header("Content-Type", "application/octet-stream")
        if coding:
            self.send_header("Content-Encoding", coding)
        self.send_header("Content-Length", str(len(payload)))
        # The encoded size, for the page's log: Content-Length of an encoded response is not reliably exposed to it
        self.send_header("X-Chunk-Encoded-Length", str(len(payload)))
        self.send_header("ETag", etag)
        self.send_header("Vary", "Accept-Encoding")
        self.send_header("Cache-Control", "max-age=31536000, immutable")
        self.end_headers()
        if body:
            try:
                self.wfile.write(payload)
            except (BrokenPipeError, ConnectionResetError):
                pass
        return True

    def ContentType(self, path: Path) -> str:
        return TYPES.get(path.suffix.lower()) or mimetypes.guess_type(path.name)[0] or "application/octet-stream"

    def Resolve(self):
        """The file a request names, or None. disc.iso/disc.bin are the image --iso named, wherever it lives."""
        path = urllib.parse.unquote(urllib.parse.urlsplit(self.path).path)
        if self.image is not None and path in ("/disc.iso", "/disc.bin"):
            return self.image
        resolved = (self.root / path.lstrip("/")).resolve()
        if self.root not in resolved.parents and resolved != self.root:
            return None
        if resolved.is_dir():
            index = resolved / "index.html"
            resolved = index if index.is_file() else resolved / "game.html"
        return resolved if resolved.is_file() else None

    def Accepts(self, coding: str) -> bool:
        """Whether Accept-Encoding offers the coding; q=0 refuses it."""
        for item in (self.headers.get("Accept-Encoding") or "").split(","):
            name, _, params = item.partition(";")
            if name.strip().lower() == coding:
                return params.replace(" ", "").lower() not in ("q=0", "q=0.0", "q=0.00", "q=0.000")
        return False

    def Served(self, path: Path):
        """The file to read for path, and its Content-Encoding (None for the plain file). A precompressed sibling is used
        only when the client takes its coding and it is at least as new as path. A Range request always gets the plain
        bytes, since a range is of the file as stored."""
        if self.headers.get("Range") or path.suffix.lower() not in COMPRESSIBLE:
            return path, None
        for coding, suffix in CODINGS:
            sibling = path.with_name(path.name + suffix)
            if self.Accepts(coding) and sibling.is_file() and sibling.stat().st_mtime_ns >= path.stat().st_mtime_ns:
                return sibling, coding
        return path, None

    def NotModified(self, etag: str, mtime_ns: int) -> bool:
        """Whether a conditional request gets 304: If-None-Match decides when sent, else If-Modified-Since."""
        inm = self.headers.get("If-None-Match")
        if inm is not None:
            tags = [tag.strip() for tag in inm.split(",")]
            return "*" in tags or any(tag.removeprefix("W/") == etag for tag in tags)
        ims = self.headers.get("If-Modified-Since")
        if ims:
            try:
                since = parsedate_to_datetime(ims).timestamp()
            except (TypeError, ValueError):
                return False
            # Last-Modified has whole seconds, so compare at that precision
            return mtime_ns // 1_000_000_000 <= since
        return False

    def Headers(self, status: int, path: Path, size: int, start: int, end: int, etag: str, mtime_ns: int, coding):
        """Headers for path (its type is path's, even when the bytes are a precompressed sibling's)."""
        self.send_response(status)
        self.send_header("Content-Type", self.ContentType(path))
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("ETag", etag)
        self.send_header("Last-Modified", formatdate(mtime_ns / 1_000_000_000, usegmt=True))
        if path.suffix.lower() in COMPRESSIBLE:
            self.send_header("Vary", "Accept-Encoding")
        if coding:
            self.send_header("Content-Encoding", coding)
        if status == 206:
            self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
            self.send_header("Content-Length", str(end - start + 1))
        elif status == 200:
            self.send_header("Content-Length", str(size))
        if self.image is not None and path == self.image:
            # The page reads this to learn that /disc.chunks/ answers for this image, and what to key its URLs by
            self.send_header("X-Disc-Chunks", self.Identity())
        if path.suffix.lower() in UNCACHED:
            self.send_header("Cache-Control", "no-cache")
        # ?nostore=1 asks for a response the browser may not keep: the page's transport bench compares a request whose
        # response can be written to the HTTP cache against one that cannot, which is a header only the server can send
        if urllib.parse.parse_qs(urllib.parse.urlsplit(self.path).query).get("nostore"):
            self.send_header("Cache-Control", "no-store")
        self.end_headers()

    def Range(self, size: int):
        """The byte range asked for: (start, end), or None when there is no usable Range header, or (None, None) when it
        cannot be answered (a range past the file's end)."""
        header = self.headers.get("Range")
        if not header or not header.startswith("bytes=") or size == 0:
            return None
        first, _, last = header[len("bytes="):].split(",")[0].strip().partition("-")
        try:
            if first == "":
                length = int(last)
                if length <= 0:
                    return None
                start, end = max(0, size - length), size - 1
            else:
                start = int(first)
                end = int(last) if last else size - 1
        except ValueError:
            return None
        end = min(end, size - 1)
        if start > end or start >= size:
            return (None, None)
        return (start, end)

    def Respond(self, body: bool):
        if self.RespondChunk(body):
            return
        path = self.Resolve()
        if path is None:
            self.send_error(404)
            return
        served, coding = self.Served(path)
        stat = served.stat()
        size, mtime_ns = stat.st_size, stat.st_mtime_ns
        # A precompressed copy is a different representation, so its tag says which coding it is
        etag = f'"{size:x}-{mtime_ns:x}{"-" + coding if coding else ""}"'
        if self.NotModified(etag, mtime_ns):
            self.Headers(304, path, size, 0, size - 1, etag, mtime_ns, coding)
            return
        # HEAD ignores Range, as it always has
        asked = self.Range(size) if body else None
        if asked == (None, None):
            self.send_response(416)
            self.send_header("Content-Range", f"bytes */{size}")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        start, end = asked if asked else (0, size - 1)
        status = 206 if asked else 200
        self.Headers(status, path, size, start, end, etag, mtime_ns, coding)
        if not body:
            return
        remaining = end - start + 1
        try:
            with open(served, "rb") as file:
                file.seek(start)
                while remaining > 0:
                    chunk = file.read(min(1 << 20, remaining))
                    if not chunk:
                        break
                    self.wfile.write(chunk)
                    remaining -= len(chunk)
        except (BrokenPipeError, ConnectionResetError):
            # The page navigated away or the game stopped reading: nothing left to send
            pass

    def do_HEAD(self):
        self.Respond(False)

    def do_GET(self):
        self.Respond(True)

    def do_POST(self):
        # A run's log, sent by the page's own button: a phone's log panel cannot be copied out by hand mid-run, and the frame
        # numbers a slow picture is judged by are in it. The body is what the page had in the log, written beside the build
        if urllib.parse.urlparse(self.path).path != "/report":
            self.send_error(404)
            return
        length = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(length) if length > 0 else b""
        target = Path(self.server.report_path)
        with open(target, "w", encoding="utf-8", errors="replace") as file:
            file.write(body.decode("utf-8", "replace"))
        sys.stderr.write(f"report: {len(body)} bytes from {self.client_address[0]} -> {target}\n")
        self.send_response(204)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def log_message(self, format, *args):
        sys.stderr.write("%s %s\n" % (self.log_date_time_string(), format % args))


def FindImage(root: Path, asked):
    """The disc image the page will find: the one asked for, or the one already sitting beside the page."""
    if asked is not None:
        image = Path(asked).expanduser().resolve()
        if not image.is_file():
            raise SystemExit(f"--iso {asked}: no file there")
        return image
    for name in ("disc.iso", "disc.bin"):
        candidate = root / name
        if candidate.is_file():
            return candidate.resolve()
    return None


def Precompress(root: Path) -> None:
    """Writes name.gz (stdlib gzip) and name.br (when the brotli module is installed) beside each compressible file under
    root. A sibling already at least as new as its source is kept as it is."""
    try:
        import brotli
    except ImportError:
        brotli = None
        print("precompress: brotli module not installed, writing .gz only (pip install brotli for .br)")
    for source in sorted(root.rglob("*")):
        if not source.is_file() or source.suffix.lower() not in COMPRESSIBLE:
            continue
        data = source.read_bytes()
        for coding, suffix in CODINGS:
            target = source.with_name(source.name + suffix)
            if target.is_file() and target.stat().st_mtime_ns >= source.stat().st_mtime_ns:
                continue
            if coding == "br":
                if brotli is None:
                    continue
                out = brotli.compress(data, quality=11)
            else:
                out = gzip.compress(data, compresslevel=9)
            target.write_bytes(out)
            print(f"precompress: {target} ({len(data)} -> {len(out)} bytes)")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--root", default=str(DEFAULT_ROOT), help=f"the web build to serve (default {DEFAULT_ROOT})")
    parser.add_argument("--iso", default=None, help="the disc image to play, exposed as disc.iso (default: disc.iso/disc.bin beside the page)")
    parser.add_argument("--port", type=int, default=8080, help="port to listen on (default 8080)")
    parser.add_argument("--bind", default="127.0.0.1", help="address to bind, 0.0.0.0 to let others play (default 127.0.0.1)")
    parser.add_argument("--precompress", action="store_true", help="write name.br and name.gz beside the .html/.js/.wasm/.css/.json files under --root, skipping the ones already up to date, and serve them to clients that take them")
    args = parser.parse_args()

    root = Path(args.root).expanduser().resolve()
    if not (root / "game.html").is_file():
        raise SystemExit(f"{root} has no game.html: build the page with `DATA=runtime PLATFORM=web python3 configure.py`"
                         " and `ninja game` in this tree")
    if args.precompress:
        Precompress(root)
    handler = type("BoundHandler", (Handler,), {"root": root, "image": FindImage(root, args.iso)})

    server = ThreadingHTTPServer((args.bind, args.port), handler)
    # Where a run's log lands when the page's button sends it (Handler.do_POST)
    server.report_path = root / "report.txt"
    shown = "localhost" if args.bind in ("127.0.0.1", "0.0.0.0") else args.bind
    print(f"serving {root}")
    if handler.image is not None:
        print(f"disc: {handler.image} ({handler.image.stat().st_size // 1048576} MB), read with Range requests as the game asks, or as gzipped chunks from {CHUNK_PATH}")
    else:
        print("disc: none yet -- put disc.iso/disc.bin beside the page, or pass --iso, to skip the picker")
    print(f"play at http://{shown}:{args.port}/game.html")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("")
    return 0


if __name__ == "__main__":
    sys.exit(main())
