# Q2.1 AI function regression tests

The fixture uses only Python's standard library and makes no model calls:

```bash
python3 tools/deploy/mysql_test/test_suite/ai_function/mock_ai_service.py
```

The default address is `0.0.0.0:8000`. `GET /health` checks readiness;
`GET /stats` returns request bodies for inspecting batches and forwarded config.
OpenAI embedding responses deliberately reverse their indices; reranking
deliberately reverses equal-score documents.

The fixture supports OpenAI completion/embedding, native Ollama generation
and embedding, and SiliconFlow reranking. `/empty`, `/malformed`, and `/error`
inject an empty completion, a non-object response, and HTTP 503.
Completion equality assertions use this fixture's `mock:` echo protocol.

Build through the current branch's CMake compatibility builder:

```bash
./build.sh release --init
make -C build_release -j2 sql_tests seekdb
./build_release/unittest/run_tests.sh -R '^sql_tests_shard_'
```

The same unit sources are registered in Bazel:

```bash
python3 bazel.py test //unittest/sql:sql_tests
```

With a seekdb instance deployed through OBD, run the SQL suite:

```bash
./tools/deploy/obd.sh mysqltest -n single --suite ai_function
```

The enhanced case requires model/endpoint management privileges. It creates
and removes names prefixed with `q21_`. Coverage includes JSON config, long and
nested/repeated prompts, 160 rows, NULLs, filtering, LIMIT, per-row dimensions,
45-document reranking, original IDs, mixed-case Ollama providers, empty keys,
and service failures.

The unit tests also use an ephemeral loopback HTTP peer to check request body
ownership, client reuse, batch order, partial failures, and exhausted retries.

`ai_prompt.test` retains the original type, alias, join, grouping, and escaping
coverage, updates the obsolete JSON/LOB rejection expectations, and adds focused
JSON-array and long-value checks. Expected results are under `r/mysql/`.
