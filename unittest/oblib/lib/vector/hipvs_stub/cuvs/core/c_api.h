/* Test-only C ABI double; never linked into seekdb or the production bridge. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef enum { CUVS_ERROR, CUVS_SUCCESS } cuvsError_t;
typedef uintptr_t cuvsResources_t;
typedef void *cudaStream_t;
typedef int cudaError_t;
enum { cudaSuccess = 0, cudaMemcpyHostToDevice = 1, cudaMemcpyDeviceToHost = 2 };
typedef enum { kDLCPU = 1, kDLCUDA = 2 } DLDeviceType;
enum { kDLFloat = 2, kDLUInt = 1 };
typedef struct { DLDeviceType device_type; int device_id; } DLDevice;
typedef struct { uint8_t code, bits; uint16_t lanes; } DLDataType;
typedef struct {
  void *data; DLDevice device; int32_t ndim; DLDataType dtype;
  int64_t *shape, *strides; uint64_t byte_offset;
} DLTensor;
typedef struct DLManagedTensor {
  DLTensor dl_tensor;
  void *manager_ctx;
  void (*deleter)(struct DLManagedTensor *);
} DLManagedTensor;
const char *cuvsGetLastErrorText(void);
cuvsError_t cuvsResourcesCreate(cuvsResources_t *);
cuvsError_t cuvsResourcesDestroy(cuvsResources_t);
cuvsError_t cuvsStreamGet(cuvsResources_t, cudaStream_t *);
cuvsError_t cuvsDeviceIdGet(cuvsResources_t, int *);
cuvsError_t cuvsStreamSync(cuvsResources_t);
cuvsError_t cuvsRMMAlloc(cuvsResources_t, void **, size_t);
cuvsError_t cuvsRMMFree(cuvsResources_t, void *, size_t);
cuvsError_t cuvsRMMHostAlloc(void **, size_t);
cuvsError_t cuvsRMMHostFree(void *, size_t);
cudaError_t cudaMemcpyAsync(void *, const void *, size_t, int, cudaStream_t);
cuvsError_t cuvsMatrixCopy(cuvsResources_t, DLManagedTensor *, DLManagedTensor *);
#ifdef __cplusplus
}
#endif
