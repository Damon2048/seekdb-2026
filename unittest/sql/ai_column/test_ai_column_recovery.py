#!/usr/bin/env python3
"""Crash-recovery integration test. Requires a dedicated, running seekdb instance.

The caller explicitly supplies the owned process, executable, base directory and
port. The test verifies all four before sending SIGKILL, then restarts that same
instance. See docs/developer-guide/AI_COLUMN.md. Not an unattended unit test.
"""
import argparse
import json
import os
from pathlib import Path
import signal
import subprocess
import time
import urllib.request
import uuid


def eventually(probe, timeout=60):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = probe()
        if value:
            return value
        time.sleep(0.1)
    raise AssertionError('timed out waiting for committed AI-column progress')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--pid', required=True, type=int)
    parser.add_argument('--server', required=True, type=Path)
    parser.add_argument('--base-dir', required=True, type=Path)
    parser.add_argument('--mysql', required=True, type=Path)
    parser.add_argument('--port', required=True, type=int)
    parser.add_argument('--mock-port', default=19122, type=int)
    parser.add_argument('--database', default='test')
    parser.add_argument('--user', default='root')
    parser.add_argument('--restart-log', required=True, type=Path)
    args = parser.parse_args()
    process = Path(f'/proc/{args.pid}')
    command = [os.fsdecode(x) for x in (process / 'cmdline').read_bytes().split(b'\0') if x]
    assert (process / 'exe').resolve() == args.server.resolve(), 'executable mismatch'
    assert command[command.index('--base-dir') + 1] == str(args.base_dir.resolve()), 'base-dir mismatch'
    assert command[command.index('--port') + 1] == str(args.port), 'port mismatch'
    assert '--nodaemon' in command, 'test needs a foreground server process'
    client = [str(args.mysql.resolve()), '--no-defaults', '-h127.0.0.1', f'-P{args.port}',
              f'-u{args.user}', f'-D{args.database}', '-N', '-s', '--raw', '--default-character-set=utf8mb4', '-e']

    def sql(statement):
        return subprocess.check_output(client + [statement], text=True, stderr=subprocess.PIPE).strip()

    url = f'http://127.0.0.1:{args.mock_port}'

    def control(rules):
        request = urllib.request.Request(url + '/control', json.dumps({'rules': rules}).encode(),
                                         {'Content-Type': 'application/json'})
        with urllib.request.urlopen(request, timeout=5) as response:
            assert json.load(response)['ok']

    trace = 'recovery-' + uuid.uuid4().hex

    def requests():
        with urllib.request.urlopen(url + '/stats', timeout=5) as response:
            return [r for r in json.load(response)['requests']
                    if trace in json.dumps(r['body'], ensure_ascii=False)]

    control([{'contains': trace, 'path': '/v1/embeddings', 'delay': 10}])
    sql("DROP TABLE IF EXISTS q23_recovery")
    for name, kind, path in [('text', 'completion', '/v1/chat/completions'),
                             ('embed', 'dense_embedding', '/v1/embeddings')]:
        # Unique names keep this test independent of the mysqltest model fixtures.
        model = f'q23_recovery_{name}_{args.pid}'
        config = json.dumps({'type': kind, 'model_name': f'mock-{name}'})
        endpoint = json.dumps({'ai_model_name': model, 'scope': 'ALL', 'url': url + path,
                               'provider': 'openai', 'access_key': 'mock-key'})
        sql(f"CALL dbms_ai_service.create_ai_model('{model}','{config}');"
            f"CALL dbms_ai_service.create_ai_model_endpoint('{model}_ep','{endpoint}')")
    text_model = f'q23_recovery_text_{args.pid}'
    embed_model = f'q23_recovery_embed_{args.pid}'
    sql(f"CREATE TABLE q23_recovery(id INT PRIMARY KEY,body TEXT,"
        f"tags JSON AI COLUMN(AI_COMPLETE('{text_model}',body)),"
        f"emb VECTOR(4) AI COLUMN(AI_EMBED('{embed_model}',body)));"
        f"INSERT INTO q23_recovery(id,body) VALUES(1,'{trace}')")

    def staged():
        value = sql('SELECT __ai_column_state FROM q23_recovery WHERE id=1')
        if not value or value == 'NULL':
            return False
        state = json.loads(value)
        return (any(v.get('done') == 1 and v.get('success') == 1
                    for v in state.get('columns', {}).values())
                and any(r['path'] == '/v1/embeddings' for r in requests()))

    eventually(staged)
    assert sql('SELECT tags IS NULL AND emb IS NULL FROM q23_recovery') == '1'
    assert len(requests()) == 2, 'one completion was staged; one embedding is in flight'
    os.kill(args.pid, signal.SIGKILL)
    eventually(lambda: not process.exists())
    control([])
    with args.restart_log.open('ab') as output:
        restarted = subprocess.Popen(command, stdout=output, stderr=subprocess.STDOUT,
                                     start_new_session=True)
    # Report immediately so a caller can clean up even if readiness assertions fail.
    print(json.dumps({'restarted_pid': restarted.pid}), flush=True)

    def ready():
        if restarted.poll() is not None:
            raise AssertionError('restarted server exited')
        try:
            return sql('SELECT COUNT(*) FROM q23_recovery WHERE tags IS NOT NULL AND emb IS NOT NULL') == '1'
        except subprocess.CalledProcessError:
            return False

    start = time.monotonic()
    eventually(ready, timeout=90)
    elapsed = time.monotonic() - start
    state = json.loads(sql('SELECT __ai_column_state FROM q23_recovery WHERE id=1'))
    assert all(v['status'] == 'READY' for v in state['columns'].values())
    assert all('owner' != key and 'lease' != key for key in state), 'published work releases ownership'
    calls = requests()
    assert len([r for r in calls if r['path'] == '/v1/chat/completions']) == 1, 'staged success must not be recomputed'
    assert len([r for r in calls if r['path'] == '/v1/embeddings']) == 2, 'only the interrupted call is repeated'
    assert sql(f"SELECT JSON_UNQUOTE(JSON_EXTRACT(tags,'$.input')) LIKE '{trace}%' FROM q23_recovery") == '1'
    sql('DROP TABLE q23_recovery')
    for model in [text_model, embed_model]:
        sql(f"CALL dbms_ai_service.drop_ai_model_endpoint('{model}_ep');"
            f"CALL dbms_ai_service.drop_ai_model('{model}')")
    print(json.dumps({'passed': True, 'recovery_seconds': round(elapsed, 3),
                      'completion_calls': 1, 'embedding_calls': 2}), flush=True)


if __name__ == '__main__':
    main()
