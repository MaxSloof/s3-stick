"""Run with: python3 server/test_bridge.py"""
import threading
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

import bridge

RELAY_TOKEN = bridge.TOKEN


class FakeRelay(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        if self.headers["Authorization"] != f"Bearer {RELAY_TOKEN}":
            return self.answer(401, b"unauthorized")
        if "final=1" not in self.path:
            return self.answer(200, b"ok:" + body)
        self.send_response(200)
        self.send_header("Transfer-Encoding", "chunked")
        self.end_headers()
        for sentence in (b"Hello. ", b"World. "):
            self.wfile.write(b"%x\r\n%s\r\n" % (len(sentence), sentence))
            self.wfile.flush()
        self.wfile.write(b"0\r\n\r\n")

    def answer(self, status, data):
        self.send_response(status)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def log_message(self, *args):
        pass


class Tunnel(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = ThreadingHTTPServer(("127.0.0.1", 0), FakeRelay)
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()
        cls.url = f"http://127.0.0.1:{cls.server.server_port}"

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()

    def run_tunnel(self, *pieces, url=None):
        sent = []
        tunnel = bridge.Tunnel(sent.append, url or self.url)
        for piece in pieces:
            tunnel.feed(piece)
        return b"".join(sent)

    def test_segment_split_over_many_reads_and_log_lines_skipped(self):
        request = b"battery 80%\nPOST 4 3 /stream?id=ab&seq=0&final=0\nx\ny"
        self.assertEqual(self.run_tunnel(*[request[i:i + 5] for i in range(0, len(request), 5)]),
                         b"DATA 4 6\nok:x\nyEND 4 200\n")

    def test_final_streams_each_sentence(self):
        reply = self.run_tunnel(b"POST 9 0 /stream?id=ab&seq=1&final=1\n")
        self.assertTrue(reply.endswith(b"END 9 200\n"))
        self.assertEqual(reply.replace(b"DATA 9 7\n", b"")[:-len(b"END 9 200\n")], b"Hello. World. ")

    def test_errors_send_no_text(self):
        self.assertEqual(self.run_tunnel(b"POST 1 0 /stream?final=1\n", url="http://127.0.0.1:9"), b"END 1 -1\n")
        bridge_token, bridge.TOKEN = bridge.TOKEN, "wrong"
        try:
            self.assertEqual(self.run_tunnel(b"POST 2 0 /stream?final=1\n"), b"END 2 401\n")
        finally:
            bridge.TOKEN = bridge_token

    def test_only_stream_requests(self):
        self.assertEqual(self.run_tunnel(b"POST 1 0 /admin\nPOST 2 0 http://evil/stream?\n"), b"")


if __name__ == "__main__":
    unittest.main()
