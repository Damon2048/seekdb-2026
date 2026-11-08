/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#pragma once

#include <stdint.h>

namespace oceanbase {
namespace transaction { class ObTxReadSnapshot; }
namespace query {
// Not a SQL variable: callers cannot grant themselves maintenance privileges.
class AiColumnExecutionGuard
{
public:
  AiColumnExecutionGuard() { ++depth_; }
  ~AiColumnExecutionGuard() { --depth_; }
  static bool active() { return depth_ != 0; }
  static const char *output_hint() { return hint_; }
  static int64_t embedding_dimension() { return embedding_dimension_; }
  static const transaction::ObTxReadSnapshot *read_snapshot() { return snapshot_; }
  class ReadSnapshotGuard {
  public:
    explicit ReadSnapshotGuard(const transaction::ObTxReadSnapshot *snapshot) : previous_(snapshot_) { snapshot_ = snapshot; }
    ~ReadSnapshotGuard() { snapshot_ = previous_; }
  private:
    const transaction::ObTxReadSnapshot *previous_;
  };
  class OutputHintGuard {
  public:
    explicit OutputHintGuard(const char *hint) : previous_(hint_) { hint_ = hint; }
    ~OutputHintGuard() { hint_ = previous_; }
  private:
    const char *previous_;
  };
  class EmbeddingDimensionGuard {
  public:
    explicit EmbeddingDimensionGuard(int64_t dimension) : previous_(embedding_dimension_)
    {
      embedding_dimension_ = dimension;
    }
    ~EmbeddingDimensionGuard() { embedding_dimension_ = previous_; }
    EmbeddingDimensionGuard(const EmbeddingDimensionGuard &) = delete;
    EmbeddingDimensionGuard &operator=(const EmbeddingDimensionGuard &) = delete;
  private:
    int64_t previous_;
  };
  AiColumnExecutionGuard(const AiColumnExecutionGuard &) = delete;
  AiColumnExecutionGuard &operator=(const AiColumnExecutionGuard &) = delete;
private:
  static inline thread_local unsigned depth_ = 0;
  static inline thread_local const char *hint_ = nullptr;
  static inline thread_local int64_t embedding_dimension_ = 0;
  static inline thread_local const transaction::ObTxReadSnapshot *snapshot_ = nullptr;
};
} }
