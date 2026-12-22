#!/usr/bin/env python3
"""Ranged playback (YouTube's MP4 pieces) keeps one connection.

    check_http_range_keep.py ./mr_decode

Decodes a clip in small ranges from a server that (keep) leaves connections
open, (close) closes each after one reply, or (drop) promises to keep them
and then drops them. The pictures must match the local file's every time,
and only the first may do with few connections.
"""
import pathlib
import socket
import subprocess
import sys
import tempfile
import threading

CLIP = pathlib.Path("tests/assets/test_h264_high.mp4")
CHUNK = 4096


class Server:
    def __init__(self, mode):
        self.mode, self.data = mode, CLIP.read_bytes()
        self.connections = self.requests = 0
        self.sock = socket.create_server(("127.0.0.1", 0))
        self.url = "http://127.0.0.1:%d/clip.mp4" % self.sock.getsockname()[1]
        threading.Thread(target=self.accept, daemon=True).start()

    def accept(self):
        while True:
            try:
                conn, _ = self.sock.accept()
            except OSError:
                return
            self.connections += 1
            threading.Thread(target=self.serve, args=(conn,), daemon=True).start()

    def serve(self, conn):
        with conn, conn.makefile("rb") as f:
            while True:
                lines = []
                while (line := f.readline()) not in (b"\r\n", b""):
                    lines.append(line.decode("latin1").strip())
                if not lines:
                    return
                self.requests += 1
                spec = next(v[6:] for v in (x.split(": ", 1)[1] for x in lines
                                            if x.lower().startswith("range:")))
                first, _, last = spec.partition("-")
                first = int(first)
                last = min(int(last or 1 << 60), len(self.data) - 1)
                body = self.data[first:last + 1]
                conn.sendall((
                    "HTTP/1.1 206 Partial Content\r\n"
                    "Content-Length: %d\r\nContent-Range: bytes %d-%d/%d\r\n"
                    "Connection: %s\r\n\r\n" % (
                        len(body), first, last, len(self.data),
                        "close" if self.mode == "close" else "keep-alive")
                ).encode() + body)
                if self.mode != "keep":
                    return


def pictures(decoder, source, *extra):
    with tempfile.TemporaryDirectory() as out:
        subprocess.run([decoder, source, *extra, "--ppm", out], check=True,
                       stdout=subprocess.DEVNULL, timeout=120)
        return [p.read_bytes() for p in sorted(pathlib.Path(out).iterdir())]


def main():
    decoder = sys.argv[1]
    want = pictures(decoder, str(CLIP))
    assert want
    for mode in ("keep", "close", "drop"):
        server = Server(mode)
        got = pictures(decoder, server.url, "--range-chunk=%d" % CHUNK)
        server.sock.close()
        print("ranges, %s: %d requests, %d connections" %
              (mode, server.requests, server.connections))
        assert got == want, mode + ": pictures differ from the local file's"
        assert server.requests >= len(server.data) // CHUNK, mode
        if mode == "keep":
            assert server.connections <= 3, "connections were not kept"
        else:
            assert server.connections >= server.requests, mode


main()
