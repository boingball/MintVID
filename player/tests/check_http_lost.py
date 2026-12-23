#!/usr/bin/env python3
"""Connections lost part way, as over poor WiFi: a download goes on where it
stopped, a reply without a length is asked for again, and what cannot be saved
says how far it got and why. Also what an MP4 that cannot be opened says."""
import http.server
import os
import re
import subprocess
import sys
import tempfile
import threading

BODY = bytes((i * 7 + (i >> 8)) & 255 for i in range(600000))


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    asked = []

    def log_message(self, *args):
        pass

    def do_HEAD(self):
        self.reply(False)

    def do_GET(self):
        self.reply(True)

    def reply(self, body):
        name = self.path[1:]
        first = re.match(r"bytes=(\d+)-", self.headers.get("Range", ""))
        first = int(first.group(1)) if first else 0
        if body:
            self.asked.append(first)
        self.close_connection = True
        data = self.server.files.get(name, BODY)
        if name.startswith("chunked"):
            self.send_response(200)
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            if not body:
                return
            # chunked-N: only the Nth reply is whole. chunked.mp4 always is.
            n = re.match(r"chunked-(\d+)", name)
            whole = not n or len(self.asked) >= int(n.group(1))
            end = len(data) if whole else 100000
            self.send(b"".join(
                b"%x\r\n%s\r\n" % (len(data[i:i + 8192]), data[i:i + 8192])
                for i in range(0, end, 8192)) + (b"0\r\n\r\n" if whole else b""))
            return
        ranged = first and not name.startswith("noseek")
        start = first if ranged else 0
        self.send_response(206 if ranged else 200)
        self.send_header("Content-Length", str(len(data) - start))
        if ranged:
            self.send_header("Content-Range", "bytes %d-%d/%d"
                             % (start, len(data) - 1, len(data)))
        self.end_headers()
        if body:
            step = {"drop": 150000, "dead": 150000}.get(name, len(data))
            if name == "dead" and first:
                step = 0
            self.send(data[start:start + step])

    def send(self, data):
        try:
            self.wfile.write(data)
        except (BrokenPipeError, ConnectionResetError):
            pass


def checksum(data):
    total = 0
    for byte in data:
        total = (total * 31 + byte) & 0xffffffff
    return "%d %d" % (len(data), total)


def main():
    lost, decoder = sys.argv[1:3]
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    server.files = {}
    threading.Thread(target=server.serve_forever, daemon=True).start()
    base = "http://127.0.0.1:%d/" % server.server_port
    good = checksum(BODY)
    failed = 0

    def expect(what, got, wanted):
        nonlocal failed
        ok = got == wanted
        failed += not ok
        print("%s: %s%s" % ("ok  " if ok else "FAIL", what, "" if ok else
                            "\n  got    %r\n  wanted %r" % (got, wanted)))

    with tempfile.TemporaryDirectory() as tmp:
        def fetch(kind, name):
            Handler.asked = []
            r = subprocess.run([lost, kind, base + name, tmp + "/got"],
                               capture_output=True, text=True, timeout=60)
            return r.stdout.strip()

        for kind in "text", "file":
            expect(kind + " in pieces", fetch(kind, "drop"), good)
            expect(kind + " asked on where it stopped", Handler.asked,
                   [0, 150000, 300000, 450000])
            expect(kind + " says how far it got", fetch(kind, "dead"),
                   "error: HTTP %s stopped after 146 of 585 KB: the connection "
                   "was closed" % ("text response" if kind == "text"
                                   else "download"))
        expect("chunked text asked for again", fetch("text", "chunked-3"), good)
        expect("chunked text gives up", fetch("text", "chunked-9").split(":")[:2],
               ["error", " HTTP text response stopped after 104 KB"])
        expect("chunked text asked three times", Handler.asked, [0, 0, 0])

        # Longer than the reader's cache, or it is never short of anything.
        src = tmp + "/end.mp4"
        subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i",
                        "nullsrc=s=320x240:r=25:d=4,geq=random(1)*255:128:128",
                        "-c:v", "libx264", "-preset", "ultrafast", "-qp", "4",
                        "-pix_fmt", "yuv420p", src], check=True)
        subprocess.run(["ffmpeg", "-v", "error", "-i", src, "-c", "copy",
                        "-movflags", "+faststart", tmp + "/front.mp4"],
                       check=True)
        with open(src, "rb") as f:
            end = f.read()
        with open(tmp + "/front.mp4", "rb") as f:
            front = f.read()
        server.files.update({"end.mp4": end, "noseek-end.mp4": end,
                             "noseek-front.mp4": front, "chunked.mp4": front})
        for name, wanted in (
                ("end.mp4", "decoded 100 frames"),
                ("noseek-front.mp4", "decoded 100 frames"),
                ("noseek-end.mp4", "MP4 index (moov) is at the end and this "
                 "server cannot seek: use a faststart MP4"),
                ("chunked.mp4", "this server gives no file length, so only "
                 "fragmented MP4 plays from it")):
            r = subprocess.run([decoder, base + name], capture_output=True,
                               text=True, timeout=120)
            out = r.stdout + r.stderr
            expect(name, wanted if wanted in out else out.strip(), wanted)
    server.shutdown()
    return failed != 0


if __name__ == "__main__":
    sys.exit(main())
