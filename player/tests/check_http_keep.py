#!/usr/bin/env python3
"""One connection for several fetches, against servers that end it in every way.

usage: check_http_keep.py CLIENT [https]   (tests/mr_http_keep_check.c)
"""
import os
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time

client = sys.argv[1]
secure = len(sys.argv) > 2
tmp = tempfile.TemporaryDirectory()
context = None
if secure:
    cert, key = os.path.join(tmp.name, "c"), os.path.join(tmp.name, "k")
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                    "-days", "2", "-subj", "/CN=127.0.0.1", "-keyout", key,
                    "-out", cert], check=True, stderr=subprocess.DEVNULL)
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(cert, key)

lock = threading.Lock()
open_now = most_open = 0


def body(path):
    number = int(path.rsplit("/", 1)[1])
    return bytes((i * 7 + number) & 255 for i in range(1000 + number * 4000))


class Server:
    """Counts connections; `way` says how it treats them."""

    def __init__(self, way):
        self.way, self.connections = way, 0
        self.sock = socket.create_server(("127.0.0.1", 0))
        self.port = self.sock.getsockname()[1]
        threading.Thread(target=self.accept, daemon=True).start()

    def accept(self):
        while True:
            conn, _ = self.sock.accept()
            self.connections += 1
            threading.Thread(target=self.serve, args=(conn,), daemon=True).start()

    def serve(self, conn):
        global open_now, most_open
        # The end of the connection before may not have been noticed yet. One
        # that the client still holds stays open far longer than this.
        for _ in range(100):
            if not open_now:
                break
            time.sleep(0.01)
        with lock:
            open_now += 1
            most_open = max(most_open, open_now)
        try:
            if context:
                conn = context.wrap_socket(conn, server_side=True)
            conn.settimeout(10)
            self.talk(conn)
        except (OSError, ssl.SSLError):
            pass
        finally:
            with lock:
                open_now -= 1
            conn.close()

    def talk(self, conn):
        served = 0
        while True:
            request = b""
            while b"\r\n\r\n" not in request:
                got = conn.recv(4096)
                if not got:
                    return
                request += got
            if self.way == "dies on second" and served:
                return
            if self.way == "half an answer" and served:
                conn.sendall(b"HTTP/1.1 200 OK\r\nConte")
                return
            path = request.split()[1].decode()
            data = body(path)
            head = b"HTTP/1.1 200 OK\r\n"
            if self.way == "http 1.0":
                head = b"HTTP/1.0 200 OK\r\n"
            if self.way == "missing" and path.endswith("/1"):
                conn.sendall(b"HTTP/1.1 404 Not Found\r\nContent-Length: 4\r\n\r\ngone")
                continue
            if self.way == "says close":
                head += b"Connection: close\r\n"
            if self.way == "chunked":
                head += b"Transfer-Encoding: chunked\r\n\r\n"
                parts = [data[i:i + 900] for i in range(0, len(data), 900)]
                data = b"".join(b"%x\r\n%s\r\n" % (len(p), p) for p in parts)
                data += b"0\r\nX-Trailer: 1\r\n\r\n"
            else:
                head += b"Content-Length: %d\r\n\r\n" % len(data)
            if self.way == "rubbish after":
                data += b"HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nbad"
            conn.sendall(head + data)
            served += 1
            if self.way in ("says close", "http 1.0", "closes quietly"):
                return


def expected(path):
    total = 0
    data = body(path)
    for byte in data:
        total = (total * 31 + byte) & 0xFFFFFF
    return "%d %d" % (len(data), total)


def run(way, connections, kept, servers=None, missing=()):
    global most_open
    servers = servers or [Server(way)]
    most_open = 0
    scheme = "https" if secure else "http"
    paths = ["/f/%d" % i for i in range(6)]
    urls = ["%s://127.0.0.1:%d%s" % (scheme, servers[i // 2 % len(servers)].port, p)
            for i, p in enumerate(paths)]
    out = subprocess.run([client] + urls, capture_output=True, text=True,
                         timeout=60, check=True).stdout.splitlines()
    want = ["failed" if i in missing else expected(p) for i, p in enumerate(paths)]
    time.sleep(0.05)
    made = sum(s.connections for s in servers)
    ok = (out[:-1] == want and made in connections and
          out[-1].endswith("kept=%d" % kept if kept is not None else ""))
    if len(servers) > 1:
        ok = ok and most_open == 1
    print("%-16s %s: %d connections, %s" % (way, "ok" if ok else "FAIL", made, out[-1]))
    if not ok:
        print("\n".join(out))
        sys.exit(1)


run("stays open", (1,), 5)
run("chunked", (1,), 5)
run("says close", (6,), 0)
run("http 1.0", (6,), 0)
run("closes quietly", (6,), None)
run("dies on second", (6,), 5)
run("half an answer", (6,), 5)
# The unread second answer must never be taken for the next fetch's.
run("rubbish after", (6,), None)
run("missing", (2,), 4, missing=(1,))
run("two servers", (3,), 3, [Server("stays open"), Server("stays open")])
print("kept connection checks passed (%s)" % ("https" if secure else "http"))
