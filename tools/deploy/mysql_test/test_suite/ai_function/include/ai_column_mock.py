#!/usr/bin/env python3
"""Deterministic AI-column fixture with controllable faults; no real model keys.

Run --port 19120 (through 19124 for independent mysqltests). POST /control accepts
{"rules": [{"contains": "old body", "delay": 1, "fail_first": 2, "status": 503}]}.
GET /stats records every upstream arrival, completion and maximum concurrency.
"""
import argparse
import hashlib
import json
import socket
import threading
import time
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


class Service(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, address):
        super().__init__(address, Handler)
        self.lock = threading.Lock()
        self.requests = []
        self.rules = []
        self.active = 0
        self.peak_active = 0
        self.occurrences = {}


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, status, value):
        payload = json.dumps(value, ensure_ascii=False, allow_nan=False).encode()
        self.send_response(status)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(payload)))
        self.end_headers()
        try:
            self.wfile.write(payload)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def read_json(self):
        length = int(self.headers.get('Content-Length', 0))
        if length <= 0 or length > 8 * 1024 * 1024:
            raise ValueError('invalid body length')
        return json.loads(self.rfile.read(length))

    def do_GET(self):
        if self.path == '/health':
            self.reply(200, {'service': 'seekdb-ai-column-mock'})
        elif self.path == '/stats':
            with self.server.lock:
                result = {'requests': list(self.server.requests), 'active': self.server.active,
                          'peak_active': self.server.peak_active}
            self.reply(200, result)
        else:
            self.reply(404, {'error': 'unknown route'})

    def do_POST(self):
        request = None
        try:
            body = self.read_json()
            if self.path == '/control':
                rules = body.get('rules', [])
                if not isinstance(rules, list) or not all(isinstance(x, dict) for x in rules):
                    raise ValueError('rules must be objects')
                with self.server.lock:
                    self.server.rules = rules
                    if body.get('reset', False):
                        if self.server.active:
                            raise ValueError('cannot reset while a request is active')
                        self.server.requests.clear()
                        self.server.occurrences.clear()
                        self.server.peak_active = 0
                self.reply(200, {'ok': True})
                return
            if not isinstance(body, dict) or not isinstance(body.get('model'), str):
                raise ValueError('model must be a string')
            embedding = self.path == '/v1/embeddings'
            system = ''
            if embedding:
                texts = body.get('input')
                if not isinstance(texts, list) or not texts or not all(isinstance(x, str) for x in texts):
                    raise ValueError('embedding input must be a string array')
                prompt = '\n'.join(texts)
            elif self.path == '/v1/chat/completions':
                messages = body.get('messages')
                if not isinstance(messages, list) or not messages:
                    raise ValueError('messages must be nonempty')
                prompt = messages[-1].get('content')
                system = next((m.get('content', '') for m in messages if m.get('role') == 'system'), '')
                if not isinstance(prompt, str):
                    raise ValueError('content must be text')
            else:
                self.reply(404, {'error': 'unknown route'})
                return
            with self.server.lock:
                key = (self.path, prompt)
                attempt = self.server.occurrences.get(key, 0) + 1
                self.server.occurrences[key] = attempt
                rule = next((dict(x) for x in self.server.rules
                             if x.get('contains', '') in prompt
                             and x.get('path', self.path) == self.path), {})
                request = {'path': self.path, 'body': body, 'attempt': attempt,
                           'arrived': time.monotonic(), 'completed': False}
                self.server.requests.append(request)
                self.server.active += 1
                self.server.peak_active = max(self.server.peak_active, self.server.active)
            time.sleep(max(0, float(rule.get('delay', 0))))
            if rule.get('drop_response', False):
                with self.server.lock:
                    request['upstream_completed'] = True
                self.connection.shutdown(socket.SHUT_RDWR)
                self.connection.close()
                return
            if attempt <= int(rule.get('fail_first', 0)) or rule.get('always_fail', False):
                self.reply(int(rule.get('status', 503)), {'error': 'injected failure'})
            elif rule.get('malformed', False):
                self.reply(200, [])
            elif embedding:
                dimension = int(rule.get('dimension', body.get('dimensions', 4)))
                if dimension <= 0 or dimension > 65536:
                    raise ValueError('invalid dimension')
                def vector(text):
                    digest = hashlib.sha256(text.encode()).digest()
                    return [(digest[i % len(digest)] - 128) / 128 for i in range(dimension)]
                self.reply(200, {'data': [{'index': i, 'embedding': vector(texts[i])}
                                         for i in reversed(range(len(texts)))]})
            else:
                if 'content' in rule:
                    content = rule['content']
                elif 'valid JSON value' in system:
                    content = json.dumps({'input': prompt, 'system': system}, ensure_ascii=False)
                elif 'valid number' in system or 'base-10 integer' in system:
                    content = '7'
                else:
                    content = 'generated:' + prompt
                self.reply(200, {'choices': [{'index': 0, 'message': {'content': content}}]})
        except (ValueError, TypeError, KeyError, AttributeError) as error:
            self.reply(400, {'error': str(error)})
        finally:
            if request is not None:
                with self.server.lock:
                    request['completed'] = True
                    request['finished'] = time.monotonic()
                    self.server.active -= 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--host', default='127.0.0.1')
    parser.add_argument('--port', type=int, default=19120)
    parser.add_argument('--control', help='send JSON configuration to an existing service')
    parser.add_argument('--assert-calls', type=int, help='assert total upstream requests so far')
    args = parser.parse_args()
    url = f'http://{args.host}:{args.port}'
    if args.control is not None:
        request = urllib.request.Request(url + '/control', args.control.encode(), {'Content-Type': 'application/json'})
        with urllib.request.urlopen(request, timeout=5) as response:
            assert json.load(response)['ok']
    elif args.assert_calls is not None:
        with urllib.request.urlopen(url + '/stats', timeout=5) as response:
            actual = len(json.load(response)['requests'])
        if actual != args.assert_calls:
            raise SystemExit(f'expected {args.assert_calls} upstream arrivals, got {actual}')
    else:
        service = Service((args.host, args.port))
        try:
            service.serve_forever()
        except KeyboardInterrupt:
            pass
        finally:
            service.server_close()


if __name__ == '__main__':
    main()
