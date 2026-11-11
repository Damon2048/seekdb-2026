/*
 * Copyright (c) 2026 OceanBase.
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

#include <gtest/gtest.h>
#include <array>
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>
#include "storage/fts/ik/ob_ik_char_util.h"
#include "storage/fts/ik/ob_ik_processor.h"
#include "storage/fts/ob_fts_parser_property.h"
#include "storage/fts/ob_fts_stop_word.h"
#include "storage/ob_order_perserving_encoder.h"

#include "lib/alloc/alloc_struct.h"
#include "lib/container/ob_vector.h"
#include "share/rc/ob_server_runtime.h"
#include "storage/fts/dict/ob_ft_cache_container.h"
#include "storage/fts/dict/ob_ft_dict.h"
#include "storage/fts/dict/ob_ft_dict_def.h"
#include "storage/fts/dict/ob_ft_dict_iterator.h"
#define private public
#include "storage/fts/dict/ob_ft_range_dict.h"
#undef private

using namespace oceanbase::common;
using namespace oceanbase::storage;

namespace {
ObObjMeta word_meta(ObCollationType collation)
{
  ObObjMeta meta;
  meta.set_varchar();
  meta.set_collation_type(collation);
  return meta;
}
}

TEST(FtsHotPaths, unicode_classification_boundaries_and_collations)
{
  using Type = ObFTCharUtil::CharType;
  struct Example { const char *text_; Type type_; };
  const Example examples[] = {
    {"A", Type::ENGLISH_LETTER}, {"z", Type::ENGLISH_LETTER},
    {"0", Type::ARABIC_LETTER}, {"9", Type::ARABIC_LETTER},
    {"Ａ", Type::ENGLISH_LETTER}, {"ｚ", Type::ENGLISH_LETTER},
    {"０", Type::ARABIC_LETTER}, {"９", Type::ARABIC_LETTER},
    {"一", Type::CHINESE}, {"龥", Type::CHINESE}, {"㐀", Type::CHINESE},
    {"豈", Type::CHINESE}, {"あ", Type::OTHER_CJK}, {"カ", Type::OTHER_CJK},
    {"한", Type::OTHER_CJK}, {"ㄅ", Type::USELESS},
    {"😀", Type::USELESS}, {"𠀀", Type::USELESS}, {"é", Type::USELESS},
    {"_", Type::USELESS}, {" ", Type::USELESS}, {"。", Type::USELESS},
    {"！", Type::OTHER_CJK}, {"\n", Type::USELESS}
  };
  for (ObCollationType collation : {CS_TYPE_UTF8MB4_BIN, CS_TYPE_UTF8MB4_GENERAL_CI, CS_TYPE_UTF8MB4_UNICODE_CI}) {
    ObArenaAllocator allocator(ObModIds::TEST);
    for (const Example &example : examples) {
      ObString encoded;
      ASSERT_EQ(OB_SUCCESS, ObCharset::charset_convert(allocator, ObString(example.text_),
          CS_TYPE_UTF8MB4_BIN, collation, encoded));
      Type type = Type::USELESS;
      ASSERT_EQ(OB_SUCCESS, ObFTCharUtil::classify_first_char(collation,
          encoded.ptr(), encoded.length(), type));
      ASSERT_EQ(example.type_, type) << example.text_ << "/" << collation;
    }
  }
}

TEST(FtsHotPaths, invalid_character_inputs_are_rejected)
{
  ObFTCharUtil::CharType type;
  ASSERT_EQ(OB_INVALID_ARGUMENT, ObFTCharUtil::classify_first_char(CS_TYPE_UTF8MB4_BIN, nullptr, 1, type));
  ASSERT_NE(OB_SUCCESS, ObFTCharUtil::classify_first_char(CS_TYPE_UTF8MB4_BIN, "\xE4\xB8", 2, type));
  ASSERT_NE(OB_SUCCESS, ObFTCharUtil::classify_first_char(CS_TYPE_UTF8MB4_BIN, "\xFF", 1, type));
  ASSERT_EQ(OB_NOT_SUPPORTED, ObFTCharUtil::classify_first_char(CS_TYPE_LATIN1_BIN, "a", 1, type));
  ASSERT_EQ(OB_NOT_SUPPORTED, ObFTCharUtil::classify_first_char(CS_TYPE_UTF16_BIN, "a", 1, type));
}

TEST(FtsHotPaths, dictionary_single_character_order_matches_binary_collation)
{
  const char *characters[] = {"\x01", " ", "!", "0", "9", "A", "Z", "a", "z",
      "é", "ı", "あ", "カ", "ㄅ", "㐀", "一", "中", "龥", "한", "豈", "Ａ", "１", "😀", "𠀀"};
  for (const char *left : characters) {
    for (const char *right : characters) {
      ObString l(left), r(right);
      const int binary = l.compare(r);
      const int collation = ObCharset::strcmp(CS_TYPE_UTF8MB4_BIN, l, r);
      ASSERT_EQ(binary < 0, collation < 0) << l << "/" << r;
      ASSERT_EQ(binary > 0, collation > 0) << l << "/" << r;
    }
  }
}

TEST(FtsHotPaths, aggregation_preserves_last_collation_equivalent_spelling)
{
  ObArenaAllocator allocator(ObModIds::TEST);
  ObFTWordMap words;
  ASSERT_EQ(OB_SUCCESS, words.create(2, "FtsTest"));
  ObFTParserProperty property;
  ObAddWordFlag flags;
  flags.set_groupby_word();
  ObObjMeta meta = word_meta(CS_TYPE_UTF8MB4_GENERAL_CI);
  ObAddWord add_word(property, meta, flags, allocator, words);
  ASSERT_EQ(OB_SUCCESS, add_word.process_word("Café", 5, 4, 1));
  ASSERT_EQ(OB_SUCCESS, add_word.process_word("CAFE", 4, 4, 3));
  ASSERT_EQ(1, words.size());
  ASSERT_EQ(4, words.begin()->second);
  ASSERT_EQ(ObString("CAFE"), words.begin()->first.get_word().get_string());
  ASSERT_EQ(4, add_word.get_add_word_count());
  ASSERT_EQ(OB_SUCCESS, add_word.process_word("café", 5, 4, 2));
  ASSERT_EQ(6, words.begin()->second);
  ASSERT_EQ(ObString("café"), words.begin()->first.get_word().get_string());
}

TEST(FtsHotPaths, case_sensitive_words_hash_collisions_and_repeated_updates)
{
  ObArenaAllocator allocator(ObModIds::TEST);
  ObFTWordMap words;
  ASSERT_EQ(OB_SUCCESS, words.create(2, "FtsTest"));
  ObFTParserProperty property;
  ObAddWordFlag flags;
  flags.set_groupby_word();
  ObObjMeta meta = word_meta(CS_TYPE_UTF8MB4_BIN);
  ObAddWord add_word(property, meta, flags, allocator, words);
  std::string strings[100];
  for (int i = 0; i < 100; ++i) { strings[i] = "word" + std::to_string(i); }
  for (int repeat = 0; repeat < 20; ++repeat) {
    for (const std::string &text : strings) {
      ASSERT_EQ(OB_SUCCESS, add_word.process_word(text.data(), text.size(), text.size(), 1));
    }
  }
  ASSERT_EQ(100, words.size());
  for (const std::string &text : strings) {
    int64_t count = 0;
    ASSERT_EQ(OB_SUCCESS, words.get_refactored(ObFTWord(text.size(), text.data(), meta), count));
    ASSERT_EQ(20, count);
  }
  ASSERT_EQ(2000, add_word.get_add_word_count());
  ASSERT_EQ(OB_SUCCESS, words.reuse());
  ObAddWord next_document(property, meta, flags, allocator, words);
  ASSERT_EQ(OB_SUCCESS, next_document.process_word("word0", 5, 5, 1));
  ASSERT_EQ(1, words.size());
  ASSERT_EQ(1, words.begin()->second);
}

TEST(FtsHotPaths, filtering_errors_and_ungrouped_mode_preserve_contract)
{
  ObArenaAllocator allocator(ObModIds::TEST);
  ObFTWordMap words;
  ObFTParserProperty property;
  ObAddWordFlag flags;
  ObObjMeta meta = word_meta(CS_TYPE_UTF8MB4_BIN);
  ObAddWord uninitialized(property, meta, flags, allocator, words);
  ASSERT_EQ(OB_NOT_INIT, uninitialized.process_word("abc", 3, 3, 1));
  ASSERT_EQ(OB_SUCCESS, words.create(2, "FtsTest"));
  ObAddWord add_word(property, meta, flags, allocator, words);
  ASSERT_EQ(OB_INVALID_ARGUMENT, add_word.process_word(nullptr, 1, 1, 1));
  ASSERT_EQ(OB_INVALID_ARGUMENT, add_word.process_word("abc", 3, 3, 0));
  ASSERT_EQ(OB_SUCCESS, add_word.process_word("abc", 3, 3, 1));
  ASSERT_EQ(OB_HASH_EXIST, add_word.process_word("abc", 3, 3, 1));
  ASSERT_EQ(1, words.begin()->second);
}

// Run explicitly against each shared library. No timing thresholds in correctness tests.
TEST(FtsHotPaths, DISABLED_measure_hot_paths)
{
  using Clock = std::chrono::steady_clock;
  ObArenaAllocator allocator(ObModIds::TEST);
  std::string text;
  for (int i = 0; i < 2000; ++i) { text += "数据库ＡＢＣ１２３。abc 123 "; }
  int64_t chars = 0;
  auto start = Clock::now();
  for (int repeat = 0; repeat < 100; ++repeat) {
    TokenizeContext context(CS_TYPE_UTF8MB4_BIN, allocator, text.data(), text.size(), true);
    ASSERT_EQ(OB_SUCCESS, context.init());
    int ret = OB_SUCCESS;
    do { ++chars; ret = context.step_next(); } while (OB_SUCCESS == ret);
    ASSERT_EQ(OB_ITER_END, ret);
  }
  double ns = std::chrono::duration<double, std::nano>(Clock::now() - start).count();
  std::printf("character_context_ns_per_char=%.3f chars=%ld\n", ns / chars, chars);
  ObFTWordMap words;
  ASSERT_EQ(OB_SUCCESS, words.create(37, "FtsBench"));
  ObFTParserProperty property;
  ObAddWordFlag flags;
  flags.set_groupby_word();
  ObObjMeta meta = word_meta(CS_TYPE_UTF8MB4_GENERAL_CI);
  ObAddWord add_word(property, meta, flags, allocator, words);
  start = Clock::now();
  for (int i = 0; i < 1000000; ++i) {
    ASSERT_EQ(OB_SUCCESS, add_word.process_word("database", 8, 8, 1));
  }
  ns = std::chrono::duration<double, std::nano>(Clock::now() - start).count();
  ASSERT_EQ(1000000, words.begin()->second);
  std::printf("aggregation_ns_per_word=%.3f words=1000000\n", ns / 1000000);
}

TEST(FtsHotPaths, stopwords_preserve_encoding_and_collation_equivalence)
{
  ASSERT_EQ(OB_SUCCESS, ObCharset::init_charset());
  ObStopWordChecker checker;
  ASSERT_EQ(OB_SUCCESS, checker.init());
  struct Example { const char *text; bool expected; };
  const Example examples[] = {{"the", true}, {"THE", true}, {"thé", true},
      {"The ", true}, {"database", false}, {"数据库", false}, {"th", false}};
  for (ObCollationType collation : {CS_TYPE_UTF8MB4_BIN, CS_TYPE_UTF8MB4_GENERAL_CI,
      CS_TYPE_UTF8MB4_UNICODE_CI, CS_TYPE_BINARY}) {
    ObArenaAllocator allocator(ObModIds::TEST);
    for (const auto &example : examples) {
      ObString encoded;
      ASSERT_EQ(OB_SUCCESS, ObCharset::charset_convert(allocator, ObString(example.text),
          CS_TYPE_UTF8MB4_BIN, collation, encoded)) << example.text << "/" << collation;
      ObFTWord word(encoded.length(), encoded.ptr(), word_meta(collation));
      bool actual = !example.expected;
      ASSERT_EQ(OB_SUCCESS, checker.check_stopword(word, actual));
      EXPECT_EQ(example.expected, actual) << example.text << "/" << collation;
    }
  }
  bool actual = false;
  // seekdb intentionally enables only UTF8MB4 and binary collations.
  for (ObCollationType invalid : {CS_TYPE_INVALID, CS_TYPE_UTF16_BIN, CS_TYPE_LATIN1_BIN}) {
    EXPECT_EQ(OB_INVALID_ARGUMENT, checker.check_stopword(
        ObFTWord(3, "the", word_meta(invalid)), actual));
  }
  checker.destroy();
}

TEST(FtsHotPaths, dictionary_range_search_matches_linear_reference)
{
  ObArenaAllocator allocator(ObModIds::TEST);
  ObFTDictDesc desc(ObString("test"), ObFTDictType::DICT_IK_MAIN,
      CHARSET_UTF8MB4, CS_TYPE_UTF8MB4_BIN);
  ObFTRangeDict dictionary(allocator, nullptr, desc);
  const char *bounds[][2] = {{"a", "c"}, {"f", "z"}, {"中", "国"}, {"Ａ", "Ｚ"}};
  for (const auto &bound : bounds) {
    ObFTRangeDict::ObFTRange range;
    ASSERT_EQ(OB_SUCCESS, range.start_.set_word(bound[0], strlen(bound[0])));
    ASSERT_EQ(OB_SUCCESS, range.end_.set_word(bound[1], strlen(bound[1])));
    // Identity only: find_first_char_range never dereferences the dictionary.
    range.dict_ = reinterpret_cast<ObIFTDict *>(static_cast<uintptr_t>(dictionary.range_dicts_.size() + 1));
    ASSERT_EQ(OB_SUCCESS, dictionary.range_dicts_.push_back(range));
  }
  const char *keys[] = {" ", "a", "b", "c", "d", "f", "z", "é", "中", "国", "日", "Ａ", "Ｚ", "😀"};
  for (const char *key : keys) {
    ObIFTDict *expected = nullptr;
    int expected_ret = OB_ENTRY_NOT_EXIST;
    for (const auto &range : dictionary.range_dicts_) {
      if (range.start_.get_word().compare(ObString(key)) <= 0
          && range.end_.get_word().compare(ObString(key)) >= 0) {
        expected = range.dict_;
        expected_ret = OB_SUCCESS;
        break;
      }
    }
    for (bool ordered : {true, false}) {
      dictionary.ordered_ranges_ = ordered;
      ObIFTDict *actual = nullptr;
      EXPECT_EQ(expected_ret, dictionary.find_first_char_range(ObString(key), actual)) << key;
      EXPECT_EQ(expected, actual) << key;
    }
  }
  // The defensive path must keep the first matching range even when ranges
  // overlap, rather than applying the binary-search ordering assumption.
  ASSERT_EQ(OB_SUCCESS, dictionary.range_dicts_[0].end_.set_word("z", 1));
  dictionary.ordered_ranges_ = false;
  ObIFTDict *result = nullptr;
  ASSERT_EQ(OB_SUCCESS, dictionary.find_first_char_range(ObString("f"), result));
  EXPECT_EQ(dictionary.range_dicts_[0].dict_, result);
  dictionary.range_dicts_.reset();
  for (bool ordered : {true, false}) {
    dictionary.ordered_ranges_ = ordered;
    EXPECT_EQ(OB_ENTRY_NOT_EXIST, dictionary.find_first_char_range(ObString("a"), result));
  }
}


namespace {
void check_encoded_string_order(const std::vector<std::string> &values, ObCollationType collation)
{
  using oceanbase::share::ObEncParam;
  using oceanbase::share::ObSortkeyConditioner;
  ASSERT_EQ(OB_SUCCESS, ObCharset::init_charset());
  for (bool ascending : {false, true}) {
    for (bool null_first : {false, true}) {
      for (bool simd : {false, true}) {
        std::vector<std::string> encoded;
        for (size_t index = 0; index <= values.size(); ++index) {
          ObDatum datum;
          if (index == values.size()) {
            datum.set_null();
          } else {
            datum.set_string(values[index].data(), values[index].size());
          }
          ObEncParam param;
          param.type_ = ObVarcharType;
          param.cs_type_ = collation;
          param.is_asc_ = ascending;
          param.is_nullable_ = true;
          param.is_null_first_ = null_first;
          param.is_memcmp_ = false;
          param.is_simdopt_ = simd;
          std::array<unsigned char, 2048> buffer{};
          int64_t length = 0;
          ASSERT_EQ(OB_SUCCESS, ObSortkeyConditioner::process_key_conditioning(
              datum, buffer.data(), buffer.size(), length, param));
          ASSERT_TRUE(param.is_valid_uni_);
          encoded.emplace_back(reinterpret_cast<const char *>(buffer.data()), length);
        }
        for (size_t left = 0; left < encoded.size(); ++left) {
          for (size_t right = 0; right < encoded.size(); ++right) {
            const bool left_null = left == values.size();
            const bool right_null = right == values.size();
            int expected = 0;
            if (left_null || right_null) {
              expected = left_null == right_null ? 0 : (left_null == null_first ? -1 : 1);
            } else {
              expected = ObCharset::strcmpsp(collation,
                  values[left].data(), values[left].size(),
                  values[right].data(), values[right].size(), false);
              if (!ascending) {
                expected = -expected;
              }
            }
            const int actual = encoded[left].compare(encoded[right]);
            ASSERT_EQ(expected < 0, actual < 0)
                << "collation=" << collation << " ascending=" << ascending
                << " null_first=" << null_first << " simd=" << simd
                << " left=" << left << " right=" << right;
            ASSERT_EQ(expected > 0, actual > 0)
                << "collation=" << collation << " ascending=" << ascending
                << " null_first=" << null_first << " simd=" << simd
                << " left=" << left << " right=" << right;
          }
        }
      }
    }
  }
}
} // namespace

TEST(FtsSortKeys, binary_zero_bytes_preserve_order)
{
  const std::vector<std::string> values{
      "", std::string("\0", 1), std::string("\0\0", 2), std::string("\0\1", 2),
      std::string("\1", 1), std::string("\1\0", 2), " ", "a",
      std::string("a\0", 2), std::string("a\0b", 3), "a ",
      std::string("\x7f", 1), std::string("\xff", 1)};
  check_encoded_string_order(values, CS_TYPE_BINARY);
}

TEST(FtsSortKeys, general_ci_equivalence_and_space_order_match_comparator)
{
  const std::vector<std::string> values{
      "", " ", "   ", std::string("\0", 1), std::string("\0 ", 2),
      "\t", "\n", "a", "A", "a ", "A  ", " a", "a  b", "a b",
      "Café", "CAFE", "cafe ", "İ", "ı", "ß", "中", "国", "😀", "😃"};
  check_encoded_string_order(values, CS_TYPE_UTF8MB4_GENERAL_CI);
}

TEST(FtsSortKeys, variable_length_gate_is_limited_to_supported_collations)
{
  using oceanbase::share::ObOrderPerservingEncoder;
  EXPECT_TRUE(ObOrderPerservingEncoder::can_encode_varlen_sortkey(
      ObVarcharType, CS_TYPE_UTF8MB4_GENERAL_CI));
  EXPECT_TRUE(ObOrderPerservingEncoder::can_encode_varlen_sortkey(
      ObVarcharType, CS_TYPE_BINARY));
  for (ObCollationType collation :
      {CS_TYPE_UTF8MB4_BIN, CS_TYPE_UTF8MB4_UNICODE_CI, CS_TYPE_GBK_CHINESE_CI}) {
    EXPECT_FALSE(ObOrderPerservingEncoder::can_encode_varlen_sortkey(ObVarcharType, collation));
  }
  EXPECT_FALSE(ObOrderPerservingEncoder::can_encode_varlen_sortkey(
      ObTextType, CS_TYPE_UTF8MB4_GENERAL_CI));
}
