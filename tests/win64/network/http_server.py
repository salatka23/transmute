"""Loopback HTTP/1.1 test server for the WinINet/WinHTTP fixtures.

http_server.py [--tls CERT KEY] : binds 127.0.0.1 on an ephemeral port,
prints "port N" and serves until stdin closes.
"""
import http.server
import socketserver
import ssl
import sys
import threading
import time


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def reply(self, code, body, headers=(), length=True):
        self.send_response(code)
        for name, value in headers:
            self.send_header(name, value)
        if length:
            self.send_header("Content-Length", str(len(body)))
        else:
            self.send_header("Connection", "close")
        self.end_headers()
        if self.command != "HEAD":
            time.sleep(0.02)  # the head arrives alone
            self.wfile.write(body)

    def do_HEAD(self):
        self.do_GET()

    def do_GET(self):
        path = self.path
        if path == "/hello":
            self.reply(200, b"hello from host\n", [("Content-Type", "text/plain"), ("X-Test", "one"), ("X-Test", "two"),
                                                  ("Last-Modified", "Tue, 15 Nov 1994 08:12:31 GMT")])
        elif path == "/chunked":
            self.send_response(200)
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            for part in (b"alpha-", b"beta-", b"gamma" * 1000):
                self.wfile.write(b"%x\r\n%s\r\n" % (len(part), part))
            self.wfile.write(b"0\r\nX-Trailer: done\r\n\r\n")
        elif path == "/close":
            self.close_connection = True
            self.reply(200, b"until close", length=False)
        elif path == "/redirect":
            self.reply(302, b"", [("Location", "/hello")])
        elif path.startswith("/redirect-abs"):
            host = self.headers.get("Host")
            self.reply(301, b"", [("Location", "http://%s/headers" % host)])
        elif path == "/cookies":
            self.reply(302, b"", [("Set-Cookie", "first=1; Path=/"), ("Set-Cookie", "second=two; Path=/headers; HttpOnly"),
                                  ("Set-Cookie", "elsewhere=x; Path=/other"), ("Set-Cookie", "secret=x; Secure"),
                                  ("Set-Cookie", "gone=x; Max-Age=0"), ("Location", "/headers")])
        elif path == "/headers":
            text = "".join("%s: %s\n" % (k, v) for k, v in self.headers.items())
            self.reply(200, text.encode())
        elif path.startswith("/big/"):
            n = int(path[5:])
            self.reply(200, bytes((i * 7 + 3) & 255 for i in range(n)))
        elif path == "/missing":
            self.reply(404, b"no such thing", [("Content-Type", "text/plain")])
        else:
            self.reply(400, b"bad path")

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(length)
        if self.path == "/see-other":
            self.reply(303, b"", [("Location", "/headers")])
            return
        self.reply(200, body, [("X-Seen-Length", str(length)), ("X-Method", self.command)])

    do_PUT = do_POST


class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def server_bind(self):
        socketserver.TCPServer.server_bind(self)
        self.server_name, self.server_port = "localhost", self.server_address[1]


def main():
    server = Server(("127.0.0.1", 0), Handler)
    if len(sys.argv) == 4 and sys.argv[1] == "--tls":
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(sys.argv[2], sys.argv[3])
        server.socket = context.wrap_socket(server.socket, server_side=True)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    print("port", server.server_address[1], flush=True)
    sys.stdin.read()
    server.shutdown()


if __name__ == "__main__":
    main()
