#!/usr/bin/env python3
"""Supplemental reproducible FTS workload, not the competition scoring harness.

Uses a dedicated q3_fts_bench database, which is dropped and recreated.
Connect with --client 'path/to/obclient -h127.0.0.1 -P2883 -uroot'.
"""
import argparse
import hashlib
import json
import platform
import random
import shlex
import statistics
import subprocess
import time
from pathlib import Path


def literal(text):
    return "CONVERT(UNHEX('" + text.encode().hex() + "') USING utf8mb4)"


class Runner:
    def __init__(self, client):
        self.client = shlex.split(client) + ['--batch', '--raw', '--skip-column-names', '--default-character-set=utf8mb4']

    def run(self, sql, database=True):
        prefix = 'SET ob_query_timeout=600000000; SET ob_trx_timeout=600000000; '
        if database:
            prefix += 'USE q3_fts_bench; '
        start = time.perf_counter()
        result = subprocess.run(self.client, input=prefix + sql, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if result.returncode:
            raise RuntimeError(result.stderr)
        return time.perf_counter() - start, result.stdout.strip()


def documents(rows):
    rng = random.Random(20261026)
    cn = [
        '数据库全文索引支持中文分词和查询优化。', '我们研究人工智能和信息检索的性能。',
        '海洋科学研究关注气候变化与生态环境。', '上海北京深圳的城市交通持续发展。',
        '金融交易系统需要稳定可靠的数据服务。', '多媒体搜索包含音乐电影和图像内容。',
        '软件工程团队分析内存开销和磁盘访问。', '机器学习模型使用训练数据完成预测。',
    ]
    en = [
        'Database indexing improves document retrieval and ranking performance.',
        'Concurrent transactions require durable storage and reliable recovery.',
        'Search engines combine token streams with inverted index statistics.',
        'Ocean research investigates climate patterns and ecological changes.',
        'Machine learning systems analyze training examples and model accuracy.',
        'Software engineers measure memory allocation and asynchronous disk access.',
        'Music and film collections contain diverse multilingual descriptions.',
        'Financial applications process secure events and customer records.',
    ]
    result = []
    for i in range(rows):
        body_cn = ''.join(rng.choices(cn, k=6)) + ' ' + ' '.join(rng.choices(en, k=3))
        body_en = ' '.join(rng.choices(en, k=10))
        result.append((i, '文档 research ' + str(i), body_cn, 'Research document ' + str(i), body_en))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--client', required=True)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--label', required=True)
    parser.add_argument('--rows', default=20000, type=int)
    parser.add_argument('--batch', default=500, type=int)
    parser.add_argument('--rounds', default=3000, type=int)
    parser.add_argument('--query-rounds', default=200, type=int)
    parser.add_argument('--samples', default=3, type=int)
    parser.add_argument('--warmup', default=30, type=int)
    args = parser.parse_args()
    for value in (args.rows, args.batch, args.rounds, args.query_rounds, args.samples, args.warmup):
        if value <= 0:
            parser.error('all workload parameters must be positive')
    runner = Runner(args.client)
    data = documents(args.rows)
    report = {'label': args.label, 'harness': 'supplemental, not official scoring',
              'parameters': {k: getattr(args, k) for k in ('rows', 'batch', 'rounds', 'query_rounds', 'samples', 'warmup')},
              'dataset_sha256': hashlib.sha256(json.dumps(data, ensure_ascii=False).encode()).hexdigest(),
              'machine': platform.platform(), 'metrics': {}, 'samples': {}, 'correctness': {}}
    runner.run('DROP DATABASE IF EXISTS q3_fts_bench; CREATE DATABASE q3_fts_bench;', False)
    runner.run('CREATE TABLE docs(id BIGINT PRIMARY KEY,title VARCHAR(200),body TEXT); '
               'CREATE TABLE english_docs LIKE docs;')
    for start in range(0, len(data), args.batch):
        batch = data[start:start + args.batch]
        sql = 'INSERT INTO docs VALUES ' + ','.join(f'({i},{literal(t)},{literal(b)})' for i, t, b, _, _ in batch) + ';'
        sql += 'INSERT INTO english_docs VALUES ' + ','.join(f'({i},{literal(t)},{literal(b)})' for i, _, _, t, b in batch) + ';'
        runner.run(sql)
    for name, ddl in (
        ('build_ik_all_sec', 'ALTER TABLE docs ADD FULLTEXT INDEX ik_all(title,body) WITH PARSER ik'),
        ('build_ik_content_sec', 'ALTER TABLE docs ADD FULLTEXT INDEX ik_content(body) WITH PARSER ik'),
        ('build_beng_en_sec', 'ALTER TABLE english_docs ADD FULLTEXT INDEX beng_all(title,body) WITH PARSER beng'),
    ):
        elapsed, _ = runner.run(ddl + ';')
        report['metrics'][name] = elapsed
        print(name, elapsed, flush=True)
    # Literal output snapshots cover full tokens/frequencies; query snapshots cover IDs and scores.
    corpus = ['', 'Hello HELLO hello, WORLD! a I 123 abc123', '数据库数据库，全文索引性能优化。',
              'ＡＢＣ１２３ 数据库 database', 'Cafe café CAFÉ Straße İstanbul Iİıi',
              'ab_cd x.y a@b.com 1,234.56 foo-bar', '日本語 한글 中文 😀🚀',
              ('数据库 database １２３，测试。\n' * 300)]
    for mode in ('ik', 'beng'):
        sql = ';'.join('SELECT TOKENIZE(' + literal(text) + ",'" + mode + "','[{\"output\":\"all\"}]')" for text in corpus) + ';'
        _, snapshot = runner.run(sql)
        report['correctness']['tokens_' + mode] = snapshot
    for mode, text in (('ik', data[0][2]), ('beng', data[0][4])):
        prefix = 'SET @fts_document=' + literal(text) + '; '
        runner.run(prefix + f"SELECT BENCHMARK({args.warmup},TOKENIZE(@fts_document,'{mode}'));")
        times = []
        for _ in range(args.samples):
            elapsed, _ = runner.run(prefix + f"SELECT BENCHMARK({args.rounds},TOKENIZE(@fts_document,'{mode}'));")
            times.append(elapsed * 1000 / args.rounds)
        name = 'tokenize_' + mode + '_avg_ms'
        report['samples'][name] = times
        report['metrics'][name] = statistics.mean(times)
        print(name, report['metrics'][name], flush=True)
    for name, table, columns, search, limit in (
        ('query_cn_avg_ms', 'docs', 'title,body', '全文 数据库', ''),
        ('query_beng_avg_ms', 'english_docs', 'title,body', 'database retrieval', ''),
        ('query_mixed_avg_ms', 'docs', 'title,body', '数据库 database', ''),
        ('query_limit_avg_ms', 'docs', 'body', '全文 数据库', ' ORDER BY score DESC,id LIMIT 20'),
    ):
        match = f'MATCH({columns}) AGAINST ({literal(search)} IN NATURAL LANGUAGE MODE)'
        query = f'SELECT id,{match} AS score FROM {table} WHERE {match}' + limit
        _, snapshot = runner.run(query + (';' if limit else ' ORDER BY id;'))
        report['correctness'][name] = snapshot
        aggregate = f'SELECT COUNT(*),COALESCE(SUM(id),0) INTO n,total FROM ({query}) q;'
        runner.run('DROP PROCEDURE IF EXISTS repeat_query;\nDELIMITER //\n'
                   'CREATE PROCEDURE repeat_query(IN rounds INT) BEGIN DECLARE i INT DEFAULT 0; '
                   'DECLARE n BIGINT; DECLARE total BIGINT; WHILE i<rounds DO ' + aggregate +
                   ' SET i=i+1; END WHILE; SELECT n,total; END//\nDELIMITER ;\n')
        runner.run(f'CALL repeat_query({args.warmup});')
        times = []
        for _ in range(args.samples):
            elapsed, output = runner.run(f'CALL repeat_query({args.query_rounds});')
            times.append(elapsed * 1000 / args.query_rounds)
        report['samples'][name] = times
        report['metrics'][name] = statistics.mean(times)
        print(name, report['metrics'][name], output, flush=True)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, ensure_ascii=False, indent=2) + '\n')


if __name__ == '__main__':
    main()
