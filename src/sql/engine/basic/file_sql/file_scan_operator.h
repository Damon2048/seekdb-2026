/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#pragma once
namespace oceanbase
{
namespace sql
{
struct FileScanState;
int rescan_file_state(FileScanState *state);
int check_file_state(FileScanState *state);
void destroy_file_state(FileScanState *&state);
struct FileCopyState;
void destroy_file_copy(FileCopyState *&state);
}  // namespace sql
}  // namespace oceanbase
