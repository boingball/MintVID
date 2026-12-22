#!/usr/bin/env python3
"""Separate video and sound streams (YouTube's DASH), through MintVID's
demuxer and mrberry's: all packets, in time order, read forward only, and a
server that stops serving part way (HTTP 403) must be reported, not taken for
the end."""
import http.server
import os
import re
import subprocess
import sys
import tempfile
import threading

SECONDS = 12


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    refuse_from = None           # fraction of the file, None = serve it all
    asked = []                   # (file, first byte) of every request

    def log_message(self, *args):
        pass

    def do_GET(self):
        with open(os.path.join(self.server.root, os.path.basename(
                self.path.split("?")[0])), "rb") as f:
            data = f.read()
        m = re.match(r"bytes=(\d+)-(\d*)", self.headers.get("Range", ""))
        first = int(m.group(1)) if m else 0
        last = min(int(m.group(2)) if m and m.group(2) else len(data) - 1,
                   len(data) - 1)
        self.asked.append((self.path.split("?")[0], first))
        if self.refuse_from is not None and first >= len(data) * self.refuse_from:
            self.send_response(403)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        body = data[first:last + 1]
        self.send_response(206 if m else 200)
        self.send_header("Content-Type", "video/mp4")
        self.send_header("Accept-Ranges", "bytes")
        if m:
            self.send_header("Content-Range",
                             "bytes %d-%d/%d" % (first, last, len(data)))
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass


def ffmpeg(*args):
    subprocess.run(["ffmpeg", "-v", "error", "-y", *args], check=True)


def run(tool, url):
    r = subprocess.run([tool, url], capture_output=True, text=True, timeout=60)
    return r.stdout.splitlines()


def main():
    tools = sys.argv[1:]
    with tempfile.TemporaryDirectory() as root:
        frag = ["-movflags", "+frag_keyframe+empty_moov+default_base_moof+dash"]
        ffmpeg("-f", "lavfi", "-i", "testsrc2=s=320x180:r=25:d=%d" % SECONDS,
               "-c:v", "libx264", "-g", "50", "-bf", "2", "-b:v", "1500k",
               "-pix_fmt", "yuv420p", *frag, os.path.join(root, "v.mp4"))
        ffmpeg("-f", "lavfi", "-i", "anoisesrc=r=44100:d=%d:a=0.3" % SECONDS,
               "-ac", "2", "-c:a", "aac", "-b:a", "128k", "-frag_duration",
               "2000000", *frag, os.path.join(root, "a.mp4"))
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        server.root = root
        server.daemon_threads = True
        threading.Thread(target=server.serve_forever, daemon=True).start()
        base = "http://127.0.0.1:%d/" % server.server_port

        def url(name):
            return "%s%s?clen=%d&dur=%d" % (
                base, name, os.path.getsize(os.path.join(root, name)), SECONDS)
        pair = "mrdash:%s|%s" % (url("v.mp4"), url("a.mp4"))

        whole = [run(t, pair) for t in tools]
        for tool, lines in zip(tools, whole):
            packets = [l.split() for l in lines if l[:2] in ("V ", "A ")]
            video = [p for p in packets if p[0] == "V"]
            audio = [p for p in packets if p[0] == "A"]
            assert lines[0] == "video 320x180 valid=1", (tool, lines[:3])
            assert "rate=44100 ch=2 valid=1" in lines[1], (tool, lines[:3])
            assert len(video) == 25 * SECONDS, (tool, len(video))
            assert abs(len(audio) - 44100 * SECONDS / 1024) < 4, (tool, len(audio))
            assert all(p[3] == "1" for p in video), tool
            # Sound and picture stay side by side, or one of them runs dry.
            v = a = 0
            for p in packets:
                if p[0] == "V":
                    v = max(v, int(p[1]))
                else:
                    a = int(p[1])
                assert abs(v - a) < 300000, (tool, v, a)
            assert lines[-1] == "end 1 -", (tool, lines[-1])
        assert all(w == whole[0] for w in whole), "the demuxers differ"

        # A plain fragmented MP4 is not a pair but plays the same way.
        for tool in tools:
            lines = run(tool, base + "v.mp4")
            assert sum(l.startswith("V ") for l in lines) == 25 * SECONDS, tool

        # Fragments larger than the HTTP buffer keeps behind the reader, as at
        # 720p: nothing may be asked for twice. (The mdat header used to be
        # read after its pictures, which fetched megabytes again.)
        ffmpeg("-f", "lavfi", "-i", "testsrc2=s=640x360:r=25:d=%d,noise=alls=40:"
               "allf=t" % SECONDS, "-c:v", "libx264", "-preset", "ultrafast",
               "-g", "100", "-b:v", "8M", "-minrate", "8M", "-maxrate", "8M",
               "-bufsize", "8M", "-pix_fmt", "yuv420p", *frag,
               os.path.join(root, "big.mp4"))
        assert os.path.getsize(os.path.join(root, "big.mp4")) > 6 << 20
        for tool in tools:
            Handler.asked.clear()
            lines = run(tool, "mrdash:%s|%s" % (url("big.mp4"), url("a.mp4")))
            assert sum(l.startswith("V ") for l in lines) == 25 * SECONDS, tool
            for name in ("/big.mp4", "/a.mp4"):
                at = [first for n, first in Handler.asked if n == name]
                assert at == sorted(set(at)), (tool, name, "read again", at)

        Handler.refuse_from = 0.4
        cut = [run(t, pair) for t in tools]
        for tool, lines in zip(tools, cut):
            assert any(l.startswith("V ") for l in lines), (tool, lines[:3])
            assert lines[-1] == ("end 0 YouTube cut this video off (HTTP 403). "
                                 "Play it again"), (tool, lines[-1])
    print("separate video and sound streams: %d demuxers agree, %d packets"
          % (len(tools), len(whole[0]) - 3))


if __name__ == "__main__":
    main()
