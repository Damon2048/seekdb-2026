/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#include <gtest/gtest.h>
#include "lib/vector/cuvs_worker.h"
#include <atomic>
#include <stdexcept>
#include <thread>
#include <vector>

using oceanbase::common::obvsag::CuvsWorker;

namespace {
struct WorkerTask {
  pthread_t thread{};
  size_t stack = 0;
  int value = 0;
};

void *inspect_worker(void *argument)
{
  auto &task = *static_cast<WorkerTask *>(argument);
  task.thread = pthread_self();
#ifdef __linux__
  pthread_attr_t attributes;
  if (pthread_getattr_np(pthread_self(), &attributes) == 0) {
    pthread_attr_getstacksize(&attributes, &task.stack);
    pthread_attr_destroy(&attributes);
  }
#endif
  ++task.value;
  return nullptr;
}
}

TEST(CuvsWorker, reuses_large_stack_and_completes_before_return)
{
  CuvsWorker worker;
  WorkerTask first, second;
  ASSERT_TRUE(worker.run(inspect_worker, &first));
  ASSERT_TRUE(worker.run(inspect_worker, &second));
  EXPECT_TRUE(pthread_equal(first.thread, second.thread));
  EXPECT_FALSE(pthread_equal(first.thread, pthread_self()));
  EXPECT_EQ(1, first.value);
  EXPECT_EQ(1, second.value);
#ifdef __linux__
  EXPECT_GE(first.stack, 32UL * 1024 * 1024);
#endif
}

TEST(CuvsWorker, serializes_concurrent_callers_without_replacing_tasks)
{
  CuvsWorker worker;
  std::vector<std::thread> callers;
  std::atomic<int> completed{0};
  for (int i = 0; i < 8; ++i) {
    callers.emplace_back([&] {
      WorkerTask task;
      for (int j = 0; j < 100; ++j) {
        if (worker.run(inspect_worker, &task)) { ++completed; }
      }
      EXPECT_EQ(100, task.value);
    });
  }
  for (auto &caller : callers) { caller.join(); }
  EXPECT_EQ(800, completed.load());
}

TEST(CuvsWorker, reports_task_exception_and_remains_usable)
{
  CuvsWorker worker;
  EXPECT_FALSE(worker.run([](void *) -> void * { throw std::runtime_error("test"); }, nullptr));
  WorkerTask task;
  EXPECT_TRUE(worker.run(inspect_worker, &task));
  EXPECT_EQ(1, task.value);
}

TEST(CuvsWorker, supports_unused_shutdown_and_rejects_null_task)
{
  CuvsWorker worker;
  EXPECT_FALSE(worker.run(nullptr, nullptr));
}

TEST(CuvsWorker, nested_cleanup_runs_on_same_thread_without_deadlock)
{
  CuvsWorker worker;
  struct Task { CuvsWorker *worker; WorkerTask outer, inner; bool succeeded = false; } task{&worker};
  ASSERT_TRUE(worker.run([](void *argument) -> void * {
    auto &task = *static_cast<Task *>(argument);
    inspect_worker(&task.outer);
    task.succeeded = task.worker->run(inspect_worker, &task.inner);
    return nullptr;
  }, &task));
  EXPECT_TRUE(task.succeeded);
  EXPECT_EQ(1, task.inner.value);
  EXPECT_TRUE(pthread_equal(task.outer.thread, task.inner.thread));
}
