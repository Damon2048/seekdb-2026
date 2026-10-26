#!/usr/bin/env python3
"""Deterministic, model-free fixture for the AI function mysqltests."""
import argparse
import hashlib
import json
import math
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


class MockAIService(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, address):
        super().__init__(address, Handler)
        self.requests = []
        self.lock = threading.Lock()


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, status, value):
        payload = json.dumps(value, ensure_ascii=False, allow_nan=False).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)

    def do_GET(self):
        if self.path == "/health":
            self.reply(200, {"status": "ok"})
        elif self.path == "/stats":
            with self.server.lock:
                requests = list(self.server.requests)
            self.reply(200, {"requests": requests})
        else:
            self.reply(404, {"error": "unknown route"})

    def do_POST(self):
        try:
            length = int(self.headers.get("Content-Length", "0"))
            if length <= 0 or length > 8 * 1024 * 1024:
                raise ValueError("invalid body length")
            body = json.loads(self.rfile.read(length))
            if not isinstance(body, dict) or not isinstance(body.get("model"), str):
                raise ValueError("model must be a string")
            with self.server.lock:
                self.server.requests.append({"path": self.path, "body": body})
            if self.path == "/error":
                self.reply(503, {"error": "injected service failure"})
            elif self.path == "/malformed":
                self.reply(200, [])
            elif self.path == "/empty":
                self.reply(200, {"choices": [{"message": {"content": ""}}]})
            elif self.path in ("/v1/embeddings", "/api/embed"):
                inputs = body.get("input")
                dimension = body.get("dimensions", 4)
                if not isinstance(inputs, list) or not inputs or not all(isinstance(x, str) for x in inputs):
                    raise ValueError("input must be a nonempty string array")
                if type(dimension) is not int or dimension <= 0:
                    raise ValueError("dimensions must be a positive integer")
                vectors = []
                for text in inputs:
                    digest = hashlib.sha256(text.encode()).digest()
                    vectors.append([(digest[i % len(digest)] - 128) / 128.0 for i in range(dimension)])
                if self.path == "/api/embed":
                    self.reply(200, {"model": body["model"], "embeddings": vectors})
                else:
                    # Deliberately send indices out of order, including in single batches.
                    self.reply(200, {"data": [
                        {"index": i, "embedding": vectors[i]}
                        for i in reversed(range(len(vectors)))
                    ]})
            elif self.path in ("/v1/chat/completions", "/api/generate"):
                if self.path == "/api/generate":
                    if body.get("stream") is not False:
                        raise ValueError("native generation must disable streaming")
                    content = body.get("prompt")
                else:
                    messages = body.get("messages")
                    if not isinstance(messages, list) or not messages:
                        raise ValueError("messages must be a nonempty array")
                    content = messages[-1].get("content")
                if not isinstance(content, str) or not content:
                    raise ValueError("prompt must be a nonempty string")
                temperature = body.get("temperature", 1)
                if type(temperature) not in (int, float) or not math.isfinite(temperature):
                    raise ValueError("invalid temperature")
                if "max_tokens" in body and (type(body["max_tokens"]) is not int or body["max_tokens"] <= 0):
                    raise ValueError("invalid max_tokens")
                if self.path == "/api/generate":
                    self.reply(200, {"response": "mock:" + content, "done": True})
                else:
                    self.reply(200, {"choices": [{"index": 0, "message": {"content": "mock:" + content}}]})
            elif self.path == "/v1/rerank":
                documents = body.get("documents")
                if not isinstance(documents, list) or not all(isinstance(x, str) for x in documents):
                    raise ValueError("documents must be a string array")
                # Reversed equal-score rows exercise stable original-index ordering.
                results = [{"index": i, "relevance_score": float(len(text))}
                           for i, text in enumerate(documents)]
                results.sort(key=lambda item: (-item["relevance_score"], -item["index"]))
                self.reply(200, {"results": results})
            else:
                self.reply(404, {"error": "unknown route"})
        except (ValueError, TypeError, KeyError, AttributeError) as error:
            self.reply(400, {"error": str(error)})


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="0.0.0.0")
    parser.add_argument("--port", type=int, default=8000)
    args = parser.parse_args()
    service = MockAIService((args.host, args.port))
    try:
        service.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        service.server_close()
