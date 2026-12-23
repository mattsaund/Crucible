# SPDX-License-Identifier: MIT
"""MLX's server with no MLX and no model, for the core's tests.

The core serves an MLX model by starting `python -m mlx_lm.server` on
Crucible's own Python and waiting for it to answer. A test puts this file
there as mlx_lm/server.py, in an environment of its own (see
bring_mlx_stand_in in test_chat.cpp), so when the core starts a server and
when it stops one can be tested on any machine with a Python.

    python -m mlx_lm.server --model <folder> --host 127.0.0.1 --port <port>

Every start is a line in starts.txt in the model's folder. It answers any GET
with an empty list, which is how the core hears that the model is up, and any
question with one word, which is how it hears that it can answer. It serves
until it is ended.
"""

import http.server
import os
import socketserver
import sys


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        self.answer(b'{"object": "list", "data": []}')

    def do_POST(self):
        self.rfile.read(int(self.headers.get("Content-Length", 0)))
        self.answer(b'{"choices": [{"index": 0, "message": {"role": "assistant", "content": "Yes"}, '
                    b'"finish_reason": "stop"}]}')

    def answer(self, body):
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


class Server(http.server.ThreadingHTTPServer):
    def server_bind(self):
        # Not http.server's, which looks this machine's name up and waits
        # for it (see scripted_provider.py).
        socketserver.TCPServer.server_bind(self)
        self.server_name, self.server_port = self.server_address[:2]


def main():
    asked = dict(zip(sys.argv[1::2], sys.argv[2::2]))
    with open(os.path.join(asked["--model"], "starts.txt"), "a", encoding="utf-8") as starts:
        starts.write(asked["--port"] + "\n")
    Server((asked["--host"], int(asked["--port"])), Handler).serve_forever()


if __name__ == "__main__":
    main()
