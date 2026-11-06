/* seekdb <-> hipVS bridge: FP32 CAGRA; all cuVS/ROCm dependencies live here. */
#include "seekdb_cuvs_bridge.h"
#include <cuvs/core/c_api.h>
#include <cuvs/neighbors/cagra.h>
#include <dlpack/dlpack.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  cuvsResources_t res;
  cuvsCagraIndexParams_t ip;
  cuvsCagraSearchParams_t sp;
  cuvsCagraIndex_t idx;
  cudaStream_t stream;
  int device;
  long n, dim;
  size_t default_itopk;
  void *device_scratch, *host_scratch;
  size_t scratch_bytes;
  pthread_mutex_t mutex;
} sk_cuvs_index;

static int matrix_bytes(long rows, long columns, size_t *bytes)
{
  if (rows <= 0 || columns <= 0 ||
      (uint64_t)rows > SIZE_MAX / sizeof(float) / (uint64_t)columns) return 0;
  *bytes = (size_t)rows * (size_t)columns * sizeof(float);
  return 1;
}

static DLManagedTensor tensor(void *data, int device_type, int device,
                              uint8_t code, int64_t *shape)
{
  DLManagedTensor value = {0};
  value.dl_tensor.data = data;
  value.dl_tensor.device.device_type = (DLDeviceType)device_type;
  value.dl_tensor.device.device_id = device;
  value.dl_tensor.ndim = 2;
  value.dl_tensor.dtype.code = code;
  value.dl_tensor.dtype.bits = 32;
  value.dl_tensor.dtype.lanes = 1;
  value.dl_tensor.shape = shape;
  return value;
}

static sk_cuvs_index *create_index(void)
{
  sk_cuvs_index *h = (sk_cuvs_index *)calloc(1, sizeof(*h));
  if (!h) return NULL;
  if (pthread_mutex_init(&h->mutex, NULL) != 0) { free(h); return NULL; }
  if (cuvsResourcesCreate(&h->res) != CUVS_SUCCESS) goto fail;
  if (cuvsStreamGet(h->res, &h->stream) != CUVS_SUCCESS ||
      cuvsDeviceIdGet(h->res, &h->device) != CUVS_SUCCESS) goto fail;
  if (cuvsCagraIndexParamsCreate(&h->ip) != CUVS_SUCCESS ||
      cuvsCagraSearchParamsCreate(&h->sp) != CUVS_SUCCESS ||
      cuvsCagraIndexCreate(&h->idx) != CUVS_SUCCESS) goto fail;
  h->default_itopk = h->sp->itopk_size;
  return h;
fail:
  seekdb_cuvs_free(h);
  return NULL;
}

/* Scratch belongs to this index. Large batches do not permanently increase
 * its VRAM high-water mark. Normal single-row SQL queries reuse both buffers. */
static int reserve_scratch(sk_cuvs_index *h, size_t bytes)
{
  void *device = NULL, *host = NULL;
  if (bytes <= h->scratch_bytes) return 0;
  if (h->device_scratch) {
    cuvsRMMFree(h->res, h->device_scratch, h->scratch_bytes);
    cuvsRMMHostFree(h->host_scratch, h->scratch_bytes);
    h->device_scratch = h->host_scratch = NULL;
    h->scratch_bytes = 0;
  }
  if (cuvsRMMAlloc(h->res, &device, bytes) != CUVS_SUCCESS) return 10;
  if (cuvsRMMHostAlloc(&host, bytes) != CUVS_SUCCESS) {
    cuvsRMMFree(h->res, device, bytes);
    return 11;
  }
  h->device_scratch = device;
  h->host_scratch = host;
  h->scratch_bytes = bytes;
  return 0;
}

void *seekdb_cuvs_build(const float *base, long n, long dim)
{
  size_t bytes;
  int64_t shape[2] = {n, dim};
  DLManagedTensor dataset = tensor((void *)base, kDLCPU, 0, kDLFloat, shape);
  sk_cuvs_index *h;
  if (!base || n > UINT32_MAX || !matrix_bytes(n, dim, &bytes)) return NULL;
  h = create_index();
  if (!h) return NULL;
  /* Spend less time building a wide graph, and recover traversal coverage
   * with multi-CTA search below. Both stages use the fixed hipVS library. */
  h->ip->build_algo = NN_DESCENT;
  h->ip->graph_degree = 32;
  h->ip->intermediate_graph_degree = 64;
  h->ip->nn_descent_niter = 10;
  if (cuvsCagraBuild(h->res, h->ip, &dataset, h->idx) != CUVS_SUCCESS ||
      cuvsStreamSync(h->res) != CUVS_SUCCESS) {
    fprintf(stderr, "[seekdb_cuvs] build failed: %s\n", cuvsGetLastErrorText());
    seekdb_cuvs_free(h);
    return NULL;
  }
  h->n = n;
  h->dim = dim;
  return h;
}

int seekdb_cuvs_search(void *handle, const float *query, long nq, long topk,
                        unsigned int *out_ids, float *out_dist)
{
  sk_cuvs_index *h = (sk_cuvs_index *)handle;
  size_t query_bytes, result_bytes, ids_offset, distances_offset, bytes;
  int rc = 0;
  if (!h || !query || !out_ids || topk > h->n ||
      !matrix_bytes(nq, h->dim, &query_bytes) ||
      !matrix_bytes(nq, topk, &result_bytes) ||
      (uint64_t)topk > SIZE_MAX / 4) return 1;
  /* Align each view and reject overflow before pointer arithmetic. */
  if (query_bytes > SIZE_MAX - 255 || result_bytes > SIZE_MAX - 255) return 1;
  ids_offset = (query_bytes + 255) & ~(size_t)255;
  distances_offset = (result_bytes + 255) & ~(size_t)255;
  if (ids_offset > SIZE_MAX - distances_offset ||
      ids_offset + distances_offset > SIZE_MAX - result_bytes) return 1;
  distances_offset += ids_offset;
  bytes = distances_offset + result_bytes;
  pthread_mutex_lock(&h->mutex);
  rc = reserve_scratch(h, bytes);
  if (rc != 0) goto done;
  {
    char *device = (char *)h->device_scratch;
    char *host = (char *)h->host_scratch;
    int64_t query_shape[2] = {nq, h->dim}, result_shape[2] = {nq, topk};
    DLManagedTensor qt = tensor(device, kDLCUDA, h->device, kDLFloat, query_shape);
    DLManagedTensor nt = tensor(device + ids_offset, kDLCUDA, h->device, kDLUInt, result_shape);
    DLManagedTensor dt = tensor(device + distances_offset, kDLCUDA, h->device, kDLFloat, result_shape);
    cuvsFilter filter;
    size_t required_itopk = (size_t)topk * 4;
    /* Single-row SQL benefits from parallel traversal of a larger candidate
     * set. Keep hipVS AUTO and the existing budget for true batch callers. */
    const size_t minimum_itopk = nq == 1 ? 32768 : 512;
    if (required_itopk < minimum_itopk) required_itopk = minimum_itopk;
    h->sp->itopk_size = required_itopk > h->default_itopk ? required_itopk : h->default_itopk;
    h->sp->search_width = 4;
    h->sp->algo = nq == 1 ? MULTI_CTA : AUTO;
    filter.type = NO_FILTER;
    filter.addr = (uintptr_t)0;
    memcpy(host, query, query_bytes);
    if (cudaMemcpyAsync(device, host, query_bytes, cudaMemcpyHostToDevice, h->stream) != cudaSuccess) {
      rc = 13; goto done;
    }
    if (cuvsCagraSearch(h->res, h->sp, h->idx, &qt, &nt, &dt, filter) != CUVS_SUCCESS) {
      rc = 15; goto done;
    }
    if (cudaMemcpyAsync(host + ids_offset, device + ids_offset, result_bytes,
                        cudaMemcpyDeviceToHost, h->stream) != cudaSuccess) {
      rc = 16; goto done;
    }
    if (out_dist && cudaMemcpyAsync(host + distances_offset, device + distances_offset, result_bytes,
                                    cudaMemcpyDeviceToHost, h->stream) != cudaSuccess) {
      rc = 17; goto done;
    }
  }
done:
  /* A failing API call may also have enqueued work. Drain the same stream
   * before reusing/freeing scratch or publishing the caller's output. */
  if (cuvsStreamSync(h->res) != CUVS_SUCCESS && rc == 0) rc = 18;
  if (rc == 0) {
    memcpy(out_ids, (char *)h->host_scratch + ids_offset, result_bytes);
    if (out_dist) memcpy(out_dist, (char *)h->host_scratch + distances_offset, result_bytes);
  }
  if (h->scratch_bytes > 64UL * 1024 * 1024) {
    cuvsRMMFree(h->res, h->device_scratch, h->scratch_bytes);
    cuvsRMMHostFree(h->host_scratch, h->scratch_bytes);
    h->device_scratch = h->host_scratch = NULL;
    h->scratch_bytes = 0;
  }
  if (rc) fprintf(stderr, "[seekdb_cuvs] search rc=%d: %s\n", rc, cuvsGetLastErrorText());
  pthread_mutex_unlock(&h->mutex);
  return rc;
}

void seekdb_cuvs_free(void *handle)
{
  sk_cuvs_index *h = (sk_cuvs_index *)handle;
  if (!h) return;
  if (h->res) cuvsStreamSync(h->res);
  if (h->device_scratch) cuvsRMMFree(h->res, h->device_scratch, h->scratch_bytes);
  if (h->host_scratch) cuvsRMMHostFree(h->host_scratch, h->scratch_bytes);
  if (h->idx) cuvsCagraIndexDestroy(h->idx);
  if (h->sp) cuvsCagraSearchParamsDestroy(h->sp);
  if (h->ip) cuvsCagraIndexParamsDestroy(h->ip);
  if (h->res) cuvsResourcesDestroy(h->res);
  pthread_mutex_destroy(&h->mutex);
  free(h);
}

int seekdb_cuvs_serialize(void *handle, const char *filename)
{
  sk_cuvs_index *h = (sk_cuvs_index *)handle;
  int rc;
  if (!h || !filename) return 1;
  pthread_mutex_lock(&h->mutex);
  rc = cuvsCagraSerialize(h->res, filename, h->idx, true) == CUVS_SUCCESS ? 0 : 1;
  if (cuvsStreamSync(h->res) != CUVS_SUCCESS) rc = 1;
  pthread_mutex_unlock(&h->mutex);
  return rc;
}

int seekdb_cuvs_copy_dataset(void *handle, float *output, long n, long dim)
{
  sk_cuvs_index *h = (sk_cuvs_index *)handle;
  DLManagedTensor source = {0};
  int64_t shape[2] = {n, dim};
  DLManagedTensor destination = tensor(output, kDLCPU, 0, kDLFloat, shape);
  int rc = 1;
  if (!h || !output || n != h->n || dim != h->dim) return 1;
  pthread_mutex_lock(&h->mutex);
  if (cuvsCagraIndexGetDataset(h->idx, &source) == CUVS_SUCCESS &&
      cuvsMatrixCopy(h->res, &source, &destination) == CUVS_SUCCESS) rc = 0;
  if (cuvsStreamSync(h->res) != CUVS_SUCCESS) rc = 1;
  if (source.deleter) source.deleter(&source);
  pthread_mutex_unlock(&h->mutex);
  return rc;
}

void *seekdb_cuvs_deserialize(const char *filename, long n, long dim)
{
  size_t bytes;
  sk_cuvs_index *h;
  int64_t actual_n = 0, actual_dim = 0;
  if (!filename || n > UINT32_MAX || !matrix_bytes(n, dim, &bytes)) return NULL;
  h = create_index();
  if (!h) return NULL;
  if (cuvsCagraDeserialize(h->res, filename, h->idx) != CUVS_SUCCESS ||
      cuvsCagraIndexGetSize(h->idx, &actual_n) != CUVS_SUCCESS ||
      cuvsCagraIndexGetDims(h->idx, &actual_dim) != CUVS_SUCCESS ||
      actual_n != n || actual_dim != dim || cuvsStreamSync(h->res) != CUVS_SUCCESS) {
    fprintf(stderr, "[seekdb_cuvs] snapshot load/shape failed: %s\n", cuvsGetLastErrorText());
    seekdb_cuvs_free(h);
    return NULL;
  }
  h->n = n;
  h->dim = dim;
  return h;
}

int seekdb_cuvs_cagra_knn(const float *base, long n, long dim,
                          const float *query, long nq, long topk,
                          unsigned int *out_ids)
{
  void *h = seekdb_cuvs_build(base, n, dim);
  int rc;
  if (!h) return 10;
  rc = seekdb_cuvs_search(h, query, nq, topk, out_ids, NULL);
  seekdb_cuvs_free(h);
  return rc;
}
