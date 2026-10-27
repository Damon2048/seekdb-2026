/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#pragma once
#include "lib/container/ob_iarray.h"
namespace oceanbase { namespace sql {
class ObExecContext;
int ai_column_check_strict_read(ObExecContext &context, const common::ObIArray<uint64_t> &read_ids);
} }
