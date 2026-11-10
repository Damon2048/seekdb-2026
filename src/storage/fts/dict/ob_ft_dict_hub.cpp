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

#define USING_LOG_PREFIX STORAGE_FTS

#include "storage/fts/dict/ob_ft_dict_hub.h"

#include "storage/fts/dict/ob_ft_range_dict.h"

namespace oceanbase
{
namespace storage
{
struct ObFTDictHub::IKDictionarySet
{
  explicit IKDictionarySet(common::ObIAllocator &allocator)
      : main_cache_(allocator),
        quantifier_cache_(allocator),
        main_desc_("main_dict", ObFTDictType::DICT_IK_MAIN,
                   common::CHARSET_UTF8MB4, common::CS_TYPE_UTF8MB4_BIN),
        quantifier_desc_("quan_dict", ObFTDictType::DICT_IK_QUAN,
                         common::CHARSET_UTF8MB4, common::CS_TYPE_UTF8MB4_BIN),
        main_(allocator, &main_cache_, main_desc_),
        quantifier_(allocator, &quantifier_cache_, quantifier_desc_)
  {}

  int init()
  {
    int ret = OB_SUCCESS;
    if (OB_FAIL(ObFTRangeDict::build_cache_from_ik_dict(main_desc_, main_cache_))) {
    } else if (OB_FAIL(ObFTRangeDict::build_cache_from_ik_dict(quantifier_desc_, quantifier_cache_))) {
    } else if (OB_FAIL(main_.init())) {
    } else if (OB_FAIL(quantifier_.init())) {
    }
    return ret;
  }

  // The dictionary views borrow trie data pinned by these cache handles.
  ObFTCacheRangeContainer main_cache_;
  ObFTCacheRangeContainer quantifier_cache_;
  ObFTDictDesc main_desc_;
  ObFTDictDesc quantifier_desc_;
  ObFTRangeDict main_;
  ObFTRangeDict quantifier_;
};

ObFTDictHub::~ObFTDictHub()
{
  IKDictionarySet *dicts = ik_dicts_.load(std::memory_order_relaxed);
  OB_DELETEx(IKDictionarySet, &allocator_, dicts);
}

int ObFTDictHub::get_ik_dicts(const ObIFTDict *&main, const ObIFTDict *&quantifier)
{
  int ret = OB_SUCCESS;
  IKDictionarySet *dicts = ik_dicts_.load(std::memory_order_acquire);
  if (OB_ISNULL(dicts)) {
    std::lock_guard<std::mutex> lock(ik_init_lock_);
    dicts = ik_dicts_.load(std::memory_order_relaxed);
    if (OB_NOT_NULL(dicts)) {
      // Another caller finished initialization.
    } else if (OB_ISNULL(dicts = OB_NEWx(IKDictionarySet, &allocator_, allocator_))) {
      ret = OB_ALLOCATE_MEMORY_FAILED;
    } else if (OB_FAIL(dicts->init())) {
      OB_DELETEx(IKDictionarySet, &allocator_, dicts);
    } else {
      ik_dicts_.store(dicts, std::memory_order_release);
    }
  }
  if (OB_SUCC(ret)) {
    main = &dicts->main_;
    quantifier = &dicts->quantifier_;
  }
  return ret;
}

} // namespace storage
} // namespace oceanbase
