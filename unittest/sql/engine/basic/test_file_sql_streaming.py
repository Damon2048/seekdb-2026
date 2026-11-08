#!/usr/bin/env python3
"""Opt-in native SQL regression for bounded-memory scanning and CSV export.

Requires a dedicated running instance and a Unix-socket client connection. Uses
only its own TemporaryDirectory, restores secure_file_priv, and does not stop the
server. No Arrow or external query engine is used.
"""
import argparse
from pathlib import Path
import subprocess
import tempfile
import threading


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mysql', required=True, type=Path)
    parser.add_argument('--socket', required=True, type=Path)
    parser.add_argument('--workdir', required=True, type=Path)
    parser.add_argument('--pid', required=True, type=int)
    parser.add_argument('--rows', type=int, default=200000)
    args = parser.parse_args()
    command = Path(f'/proc/{args.pid}/cmdline').read_bytes()
    if b'seekdb\0' not in command or str(args.socket.parent.parent).encode() not in command:
        raise SystemExit('server PID does not match the dedicated instance socket')
    if not 1 <= args.rows <= 1000000:
        raise SystemExit('rows must be in 1..1000000')
    client = [str(args.mysql.resolve()), '--no-defaults', '--socket=' + str(args.socket.resolve()),
              '-uroot', '-Dtest', '-N', '-s', '--raw', '-e']

    def literal(value):
        return "'" + str(value).replace('\\', '\\\\').replace("'", "''") + "'"

    def sql(statement):
        # Sampling only after execution misses transient full-file materialization.
        stop = threading.Event()

        def sample():
            while not stop.is_set():
                peak[0] = max(peak[0], rss())
                stop.wait(0.01)

        monitor = threading.Thread(target=sample, daemon=True)
        monitor.start()
        try:
            return subprocess.check_output(client + ['SET enable_file_sql=ON;SET ob_query_timeout=600000000;' + statement],
                                           text=True, stderr=subprocess.PIPE).strip()
        finally:
            stop.set()
            monitor.join()
            peak[0] = max(peak[0], rss())

    def rss():
        for line in Path(f'/proc/{args.pid}/status').read_text().splitlines():
            if line.startswith('VmRSS:'):
                return int(line.split()[1])
        raise AssertionError('no RSS counter')

    peak = [rss()]
    previous = sql('SELECT @@GLOBAL.secure_file_priv')
    before = rss()
    peak[0] = before
    with tempfile.TemporaryDirectory(prefix='seekdb-file-stream-', dir=args.workdir) as temporary:
        directory = Path(temporary)
        source, output = directory / 'input.csv', directory / 'output.csv'
        with source.open('w') as stream:
            stream.write('id,payload\n')
            for i in range(args.rows):
                stream.write(f'{i},' + 'x' * 512 + '\n')
        try:
            sql('SET GLOBAL secure_file_priv=' + literal(directory))
            expected = f'{args.rows}\t{args.rows * (args.rows - 1) // 2}'
            assert sql(f'SELECT COUNT(*),SUM(id) FROM read_csv({literal(source)})') == expected
            plan = sql(f'EXPLAIN SELECT COUNT(*) FROM read_csv({literal(source)})')
            assert 'FUNCTION_TABLE' in plan or 'FUNCTION TABLE' in plan or 'FILE SCAN' in plan, plan
            sql(f'COPY (SELECT id,payload FROM read_csv({literal(source)})) TO {literal(output)} (HEADER true)')
            assert sql(f'SELECT COUNT(*),SUM(id) FROM read_csv({literal(output)})') == expected
            assert not list(directory.glob('.seekdb-copy-*')), 'temporary output leaked'
            delta = max(0, peak[0] - before)
            assert delta < 64 * 1024, f'RSS increased by {delta} KiB; source is {source.stat().st_size} bytes'
            print(f'PASS rows={args.rows} input_bytes={source.stat().st_size} peak_rss_delta_kib={delta}')
        finally:
            sql('SET GLOBAL secure_file_priv=' + ('NULL' if previous == 'NULL' else literal(previous)))


if __name__ == '__main__':
    main()
