/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#pragma once

#include <pthread.h>
#include <mutex>

namespace oceanbase {
namespace common {
namespace obvsag {

// cuVS needs more stack than a SQL worker provides. Keep one synchronous
// executor alive instead of creating a 32 MiB pthread for every SQL query.
// This executor owns no index, graph, query result or cross-build cache.
class CuvsWorker final
{
public:
  CuvsWorker() = default;
  ~CuvsWorker()
  {
    std::lock_guard<std::mutex> submit(submit_mutex_);
    if (started_) {
      pthread_mutex_lock(&mutex_);
      stopping_ = true;
      pthread_cond_signal(&ready_);
      pthread_mutex_unlock(&mutex_);
      pthread_join(thread_, nullptr);
    }
    pthread_cond_destroy(&ready_);
    pthread_cond_destroy(&done_);
    pthread_mutex_destroy(&mutex_);
  }

  bool run(void *(*function)(void *), void *argument)
  {
    if (function == nullptr) { return false; }
    // Replacing a graph can release its previous handle inside a GPU task.
    // Run that cleanup on this same stack without waiting on ourselves.
    if (current() == this) {
      try { function(argument); } catch (...) { return false; }
      return true;
    }
    // A separate submission lock keeps a second caller from replacing the
    // first caller's stack-owned task while the first waits on done_.
    std::lock_guard<std::mutex> submit(submit_mutex_);
    pthread_mutex_lock(&mutex_);
    if (!started_) {
      pthread_attr_t attributes;
      int rc = pthread_attr_init(&attributes);
      if (rc == 0) {
        rc = pthread_attr_setstacksize(&attributes, 32UL * 1024 * 1024);
        if (rc == 0) { rc = pthread_create(&thread_, &attributes, entry, this); }
        pthread_attr_destroy(&attributes);
      }
      if (rc != 0) {
        pthread_mutex_unlock(&mutex_);
        return false;
      }
      started_ = true;
    }
    function_ = function;
    argument_ = argument;
    pending_ = true;
    succeeded_ = false;
    pthread_cond_signal(&ready_);
    while (pending_) { pthread_cond_wait(&done_, &mutex_); }
    const bool result = succeeded_;
    pthread_mutex_unlock(&mutex_);
    return result;
  }

  CuvsWorker(const CuvsWorker &) = delete;
  CuvsWorker &operator=(const CuvsWorker &) = delete;

private:
  static CuvsWorker *&current()
  {
    static thread_local CuvsWorker *worker = nullptr;
    return worker;
  }

  static void *entry(void *argument)
  {
    auto &worker = *static_cast<CuvsWorker *>(argument);
    current() = &worker;
    pthread_mutex_lock(&worker.mutex_);
    for (;;) {
      while (!worker.pending_ && !worker.stopping_) {
        pthread_cond_wait(&worker.ready_, &worker.mutex_);
      }
      if (worker.stopping_) { break; }
      auto function = worker.function_;
      void *task = worker.argument_;
      pthread_mutex_unlock(&worker.mutex_);
      bool succeeded = true;
      try { function(task); } catch (...) { succeeded = false; }
      pthread_mutex_lock(&worker.mutex_);
      worker.function_ = nullptr;
      worker.argument_ = nullptr;
      worker.succeeded_ = succeeded;
      worker.pending_ = false;
      pthread_cond_signal(&worker.done_);
    }
    pthread_mutex_unlock(&worker.mutex_);
    current() = nullptr;
    return nullptr;
  }

  std::mutex submit_mutex_;
  pthread_mutex_t mutex_ = PTHREAD_MUTEX_INITIALIZER;
  pthread_cond_t ready_ = PTHREAD_COND_INITIALIZER;
  pthread_cond_t done_ = PTHREAD_COND_INITIALIZER;
  pthread_t thread_{};
  void *(*function_)(void *) = nullptr;
  void *argument_ = nullptr;
  bool started_ = false;
  bool pending_ = false;
  bool succeeded_ = false;
  bool stopping_ = false;
};

} // namespace obvsag
} // namespace common
} // namespace oceanbase
