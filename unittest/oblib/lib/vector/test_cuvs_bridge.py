#!/usr/bin/env python3
"""CPU-only bridge lifetime/stream tests against a deferred C ABI double.

These tests do not execute CAGRA and provide no GPU/Recall/performance evidence.
Run: python3 unittest/oblib/lib/vector/test_cuvs_bridge.py -v
"""
import concurrent.futures
import ctypes as c
from pathlib import Path
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]


class BridgeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = tempfile.TemporaryDirectory(prefix="seekdb-bridge-test-")
        library = Path(cls.directory.name) / "bridge.so"
        source = ROOT / "tools/hipvs_bridge/seekdb_cuvs_bridge.c"
        # Also check the production file remains plain C, independently of hipcc.
        subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-pthread",
                        "-I" + str(HERE / "hipvs_stub"), "-fsyntax-only", str(source)], check=True)
        subprocess.run(["g++", "-std=c++17", "-shared", "-fPIC", "-pthread",
                        "-I" + str(HERE / "hipvs_stub"), str(source),
                        str(HERE / "hipvs_stub/mock_runtime.c"), "-o", str(library)], check=True)
        cls.api = c.CDLL(str(library))
        cls.api.seekdb_cuvs_build.argtypes = [c.POINTER(c.c_float), c.c_long, c.c_long]
        cls.api.seekdb_cuvs_build.restype = c.c_void_p
        cls.api.seekdb_cuvs_free.argtypes = [c.c_void_p]
        cls.api.seekdb_cuvs_search.argtypes = [c.c_void_p, c.POINTER(c.c_float), c.c_long,
                                              c.c_long, c.POINTER(c.c_uint), c.POINTER(c.c_float)]
        cls.api.seekdb_cuvs_serialize.argtypes = [c.c_void_p, c.c_char_p]
        cls.api.seekdb_cuvs_deserialize.argtypes = [c.c_char_p, c.c_long, c.c_long]
        cls.api.seekdb_cuvs_deserialize.restype = c.c_void_p
        cls.api.seekdb_cuvs_copy_dataset.argtypes = [c.c_void_p, c.POINTER(c.c_float), c.c_long, c.c_long]
        cls.api.mock_count.argtypes = [c.c_int]
        cls.api.mock_count.restype = c.c_long
        cls.api.mock_fail.argtypes = [c.c_int]

    @classmethod
    def tearDownClass(cls):
        cls.directory.cleanup()

    def setUp(self):
        self.vectors = (c.c_float * (512 * 4))(*(i / 1234 for i in range(512 * 4)))
        self.handle = self.api.seekdb_cuvs_build(self.vectors, 512, 4)
        self.assertTrue(self.handle)

    def tearDown(self):
        self.api.mock_fail(0)
        self.api.seekdb_cuvs_free(self.handle)
        for counter in (0, 2, 3, 4, 8):
            self.assertEqual(self.api.mock_count(counter), 0, f"resource leak: counter {counter}")

    def search(self, nq=1, k=10, seed=23, distances=True):
        query = (c.c_float * (nq * 4))()
        for row in range(nq):
            query[row * 4] = seed + row
        ids = (c.c_uint * (nq * k))(*([0xFFFFFFFF] * (nq * k)))
        distance = (c.c_float * (nq * k))()
        rc = self.api.seekdb_cuvs_search(self.handle, query, nq, k, ids,
                                        distance if distances else None)
        if rc == 0:
            self.assertEqual(list(ids), [(seed + row + j) % 512
                                        for row in range(nq) for j in range(k)])
            if distances:
                self.assertEqual(list(distance), [float(j) for _ in range(nq) for j in range(k)])
        return rc, ids

    def test_build_completes_before_return(self):
        self.assertGreater(self.api.mock_count(5), 0)

    def test_repeated_queries_reuse_scratch_and_search_params(self):
        before = self.api.mock_count(1)
        for seed in range(100):
            self.assertEqual(self.search(seed=seed)[0], 0)
        self.assertEqual(self.api.mock_count(1) - before, 1)
        self.assertEqual(self.api.mock_count(2), 1)
        self.assertEqual(self.api.mock_count(4), 1)

    def test_resize_topk_and_batch_then_return_to_small_query(self):
        for nq, k in ((1, 10), (1, 100), (4, 150), (2, 10), (1, 100)):
            self.assertEqual(self.search(nq, k)[0], 0)
        self.assertEqual(self.search(distances=False)[0], 0)

    def test_allocation_and_enqueue_failures_do_not_publish_outputs(self):
        for point in (1, 2, 3, 4, 5):
            self.api.mock_fail(point)
            rc, ids = self.search(nq=point * 50, k=100)
            self.assertNotEqual(rc, 0)
            self.assertTrue(all(value == 0xFFFFFFFF for value in ids))
            self.assertEqual(self.search()[0], 0)

    def test_invalid_shape_overflow_and_nulls(self):
        query = (c.c_float * 4)()
        ids = (c.c_uint * 10)()
        for nq, k in ((0, 10), (-1, 10), (1, 0), (1, -1), (1, 513), (2**62, 10)):
            self.assertNotEqual(self.api.seekdb_cuvs_search(self.handle, query, nq, k, ids, None), 0)
        self.assertFalse(self.api.seekdb_cuvs_build(None, 512, 4))
        self.assertFalse(self.api.seekdb_cuvs_build(query, 2**32, 4))
        self.assertFalse(self.api.seekdb_cuvs_build(query, 512, -1))

    def test_partial_initialization_is_cleaned_up(self):
        self.api.mock_fail(6)
        self.assertFalse(self.api.seekdb_cuvs_build(self.vectors, 512, 4))
        self.assertEqual(self.api.mock_count(0), 1)
        self.assertEqual(self.api.mock_count(4), 1)

    def test_dataset_copy_is_exact_and_releases_view_on_error(self):
        output = (c.c_float * len(self.vectors))()
        self.assertEqual(self.api.seekdb_cuvs_copy_dataset(self.handle, output, 512, 4), 0)
        self.assertEqual(list(output), list(self.vectors))
        self.assertNotEqual(self.api.seekdb_cuvs_copy_dataset(self.handle, output, 511, 4), 0)
        self.api.mock_fail(7)
        self.assertNotEqual(self.api.seekdb_cuvs_copy_dataset(self.handle, output, 512, 4), 0)
        self.assertEqual(self.api.mock_count(8), 0)

    def test_snapshot_reload_does_not_rebuild(self):
        path = str(Path(self.directory.name) / "index.bin").encode()
        self.assertEqual(self.api.seekdb_cuvs_serialize(self.handle, path), 0)
        before = self.api.mock_count(5)
        self.assertFalse(self.api.seekdb_cuvs_deserialize(path, 511, 4))
        self.assertFalse(self.api.seekdb_cuvs_deserialize(path, 512, 5))
        loaded = self.api.seekdb_cuvs_deserialize(path, 512, 4)
        self.assertTrue(loaded)
        original, self.handle = self.handle, loaded
        try:
            self.assertEqual(self.search()[0], 0)
            output = (c.c_float * len(self.vectors))()
            self.assertEqual(self.api.seekdb_cuvs_copy_dataset(self.handle, output, 512, 4), 0)
            self.assertEqual(list(output), list(self.vectors))
            self.assertEqual(self.api.mock_count(5), before)
        finally:
            self.api.seekdb_cuvs_free(self.handle)
            self.handle = original

    def test_same_index_concurrent_queries_have_private_outputs(self):
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
            results = list(pool.map(lambda seed: self.search(seed=seed)[0], range(100)))
        self.assertEqual(results, [0] * 100)


if __name__ == "__main__":
    unittest.main()
