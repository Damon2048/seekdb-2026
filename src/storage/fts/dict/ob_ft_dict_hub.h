/*
 * Copyright (c) 2025 OceanBase.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef _OCEANBASE_STORAGE_FTS_DICT_OB_FT_DICT_HUB_H_
#define _OCEANBASE_STORAGE_FTS_DICT_OB_FT_DICT_HUB_H_

#include <atomic>
#include <mutex>

namespace oceanbase
{
namespace common
{
class ObIAllocator;
}
namespace storage
{
class ObIFTDict;

class ObFTDictHub
{
public:
  explicit ObFTDictHub(common::ObIAllocator &allocator)
      : allocator_(allocator), ik_dicts_(nullptr) {}
  ~ObFTDictHub();

  int get_ik_dicts(const ObIFTDict *&main, const ObIFTDict *&quantifier);

private:
  struct IKDictionarySet;

  common::ObIAllocator &allocator_;
  std::mutex ik_init_lock_;
  std::atomic<IKDictionarySet *> ik_dicts_;
};

} //  namespace storage
} //  namespace oceanbase

#endif // _OCEANBASE_STORAGE_FTS_DICT_OB_FT_DICT_HUB_H_
