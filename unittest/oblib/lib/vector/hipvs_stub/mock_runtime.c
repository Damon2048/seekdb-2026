/* Test-only deferred stream: copies/search execute at sync, not at enqueue. */
#include <cuvs/neighbors/cagra.h>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <functional>
#include <map>
#include <vector>

namespace {
struct Stream { std::vector<std::function<void()>> operations; };
long counts[10] = {};
int failure = 0;
std::map<void *, size_t> device_allocations, host_allocations;
bool fail(int point) { if (failure != point) return false; failure = 0; return true; }
bool valid(const DLManagedTensor *t, int code) {
  return t && t->dl_tensor.data && t->dl_tensor.device.device_id == 3 &&
      t->dl_tensor.device.device_type == kDLCUDA && t->dl_tensor.dtype.code == code &&
      t->dl_tensor.dtype.bits == 32 && t->dl_tensor.dtype.lanes == 1 &&
      t->dl_tensor.ndim == 2 && t->dl_tensor.strides == nullptr &&
      t->dl_tensor.byte_offset == 0 && !t->manager_ctx && !t->deleter;
}
}
extern "C" {
void mock_fail(int point) { failure = point; }
long mock_count(int counter) { return counts[counter]; }
const char *cuvsGetLastErrorText() { return "test runtime"; }
cuvsError_t cuvsResourcesCreate(cuvsResources_t *r) { *r = (uintptr_t)new Stream; ++counts[0]; return CUVS_SUCCESS; }
cuvsError_t cuvsResourcesDestroy(cuvsResources_t r) { delete (Stream *)r; --counts[0]; return CUVS_SUCCESS; }
cuvsError_t cuvsStreamGet(cuvsResources_t r, cudaStream_t *s) { *s = (void *)r; return CUVS_SUCCESS; }
cuvsError_t cuvsDeviceIdGet(cuvsResources_t, int *d) { *d = 3; return CUVS_SUCCESS; }
cuvsError_t cuvsStreamSync(cuvsResources_t r) {
  auto &ops = ((Stream *)r)->operations;
  for (auto &op : ops) op();
  ops.clear(); ++counts[6];
  return fail(5) ? CUVS_ERROR : CUVS_SUCCESS;
}
cuvsError_t cuvsRMMAlloc(cuvsResources_t, void **p, size_t n) {
  if (fail(1)) return CUVS_ERROR;
  *p = malloc(n); device_allocations[*p] = n; ++counts[1]; ++counts[2]; return CUVS_SUCCESS;
}
cuvsError_t cuvsRMMFree(cuvsResources_t, void *p, size_t n) {
  if (device_allocations.at(p) != n) abort();
  device_allocations.erase(p); free(p); --counts[2]; return CUVS_SUCCESS;
}
cuvsError_t cuvsRMMHostAlloc(void **p, size_t n) {
  if (fail(2)) return CUVS_ERROR;
  *p = malloc(n); host_allocations[*p] = n; ++counts[3]; return CUVS_SUCCESS;
}
cuvsError_t cuvsRMMHostFree(void *p, size_t n) {
  if (host_allocations.at(p) != n) abort();
  host_allocations.erase(p); free(p); --counts[3]; return CUVS_SUCCESS;
}
cudaError_t cudaMemcpyAsync(void *d, const void *s, size_t n, int, cudaStream_t stream) {
  if (fail(3)) return 1;
  ((Stream *)stream)->operations.push_back([=] { memcpy(d, s, n); }); return cudaSuccess;
}
cuvsError_t cuvsCagraIndexParamsCreate(cuvsCagraIndexParams_t *p) { *p = (cuvsCagraIndexParams_t)calloc(1,sizeof(**p)); return CUVS_SUCCESS; }
cuvsError_t cuvsCagraIndexParamsDestroy(cuvsCagraIndexParams_t p) { free(p); return CUVS_SUCCESS; }
cuvsError_t cuvsCagraSearchParamsCreate(cuvsCagraSearchParams_t *p) {
  if (fail(6)) return CUVS_ERROR;
  *p = (cuvsCagraSearchParams_t)calloc(1,sizeof(**p)); (*p)->itopk_size = 64; ++counts[4]; return CUVS_SUCCESS;
}
cuvsError_t cuvsCagraSearchParamsDestroy(cuvsCagraSearchParams_t p) { free(p); --counts[4]; return CUVS_SUCCESS; }
cuvsError_t cuvsCagraIndexCreate(cuvsCagraIndex_t *p) { *p = (cuvsCagraIndex_t)calloc(1,sizeof(**p)); return CUVS_SUCCESS; }
cuvsError_t cuvsCagraIndexDestroy(cuvsCagraIndex_t p) { free(p->vectors); free(p); return CUVS_SUCCESS; }
cuvsError_t cuvsCagraBuild(cuvsResources_t r, cuvsCagraIndexParams_t p, DLManagedTensor *t, cuvsCagraIndex_t i) {
  if (p->build_algo != NN_DESCENT || !p->graph_degree ||
      p->intermediate_graph_degree < p->graph_degree || !p->nn_descent_niter) return CUVS_ERROR;
  i->n = t->dl_tensor.shape[0]; i->dim = t->dl_tensor.shape[1];
  i->vectors = (float *)malloc(i->n * i->dim * sizeof(float));
  memcpy(i->vectors, t->dl_tensor.data, i->n * i->dim * sizeof(float));
  ((Stream *)r)->operations.push_back([] { ++counts[5]; }); return CUVS_SUCCESS;
}
cuvsError_t cuvsCagraSearch(cuvsResources_t r, cuvsCagraSearchParams_t p, cuvsCagraIndex_t i,
                           DLManagedTensor *q, DLManagedTensor *n, DLManagedTensor *d, cuvsFilter) {
  if (fail(4) || !valid(q, kDLFloat) || !valid(n, kDLUInt) || !valid(d, kDLFloat)) return CUVS_ERROR;
  long nq = q->dl_tensor.shape[0], k = n->dl_tensor.shape[1], dim = i->dim, size = i->n;
  if (p->itopk_size != std::max(nq == 1 ? size_t(32768) : size_t(512), size_t(k)*4) ||
      p->algo != (nq == 1 ? MULTI_CTA : AUTO) || p->search_width != 4) return CUVS_ERROR;
  auto *queries = (float *)q->dl_tensor.data;
  auto *ids = (unsigned *)n->dl_tensor.data;
  auto *dist = (float *)d->dl_tensor.data;
  ((Stream *)r)->operations.push_back([=] {
    for (long row = 0; row < nq; ++row) for (long j = 0; j < k; ++j) {
      ids[row*k+j] = ((unsigned)queries[row*dim] + j) % size;
      dist[row*k+j] = float(j);
    }
    ++counts[7];
  });
  return CUVS_SUCCESS;
}
cuvsError_t cuvsCagraSerialize(cuvsResources_t, const char *path, cuvsCagraIndex_t i, bool dataset) {
  if (!dataset) return CUVS_ERROR;
  FILE *f = fopen(path, "wb"); if (!f) return CUVS_ERROR;
  bool ok = fwrite(&i->n, sizeof(i->n), 1, f) == 1 && fwrite(&i->dim, sizeof(i->dim), 1, f) == 1 &&
      fwrite(i->vectors, sizeof(float), i->n * i->dim, f) == size_t(i->n * i->dim);
  fclose(f); return ok ? CUVS_SUCCESS : CUVS_ERROR;
}
cuvsError_t cuvsCagraDeserialize(cuvsResources_t, const char *path, cuvsCagraIndex_t i) {
  FILE *f = fopen(path, "rb"); if (!f) return CUVS_ERROR;
  bool ok = fread(&i->n, sizeof(i->n), 1, f) == 1 && fread(&i->dim, sizeof(i->dim), 1, f) == 1;
  if (ok) {
    i->vectors = (float *)malloc(i->n * i->dim * sizeof(float));
    ok = fread(i->vectors, sizeof(float), i->n * i->dim, f) == size_t(i->n * i->dim);
  }
  fclose(f); return ok ? CUVS_SUCCESS : CUVS_ERROR;
}
cuvsError_t cuvsCagraIndexGetSize(cuvsCagraIndex_t i, int64_t *n) { *n = i->n; return CUVS_SUCCESS; }
cuvsError_t cuvsCagraIndexGetDims(cuvsCagraIndex_t i, int64_t *d) { *d = i->dim; return CUVS_SUCCESS; }
cuvsError_t cuvsCagraIndexGetDataset(cuvsCagraIndex_t i, DLManagedTensor *view) {
  *view = {};
  view->dl_tensor.data = i->vectors;
  view->dl_tensor.ndim = 2;
  view->dl_tensor.shape = (int64_t *)malloc(2*sizeof(int64_t));
  view->dl_tensor.shape[0] = i->n; view->dl_tensor.shape[1] = i->dim;
  view->deleter = [](DLManagedTensor *v) { free(v->dl_tensor.shape); --counts[8]; };
  ++counts[8];
  return CUVS_SUCCESS;
}
cuvsError_t cuvsMatrixCopy(cuvsResources_t r, DLManagedTensor *source, DLManagedTensor *destination) {
  if (fail(7)) return CUVS_ERROR;
  void *out = destination->dl_tensor.data;
  void *in = source->dl_tensor.data;
  size_t bytes = source->dl_tensor.shape[0] * source->dl_tensor.shape[1] * sizeof(float);
  ((Stream *)r)->operations.push_back([=] { memcpy(out, in, bytes); });
  return CUVS_SUCCESS;
}
}
