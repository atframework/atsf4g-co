// Copyright 2026 atframework
// Created by owent on 2026-11-27.

#pragma once

#include <time/jiffies_timer.h>

#include <config/server_frame_build_feature.h>

#include <trade/trade_index_ulility.h>

#include <cstdint>
#include <unordered_set>
#include <vector>

namespace atframework {
namespace trade {
class DTradeMarketProductBasicIndexInfo;
class DTradeIndexStandardPriceResult;
class DTradeIndexSearchStandardPriceRule;
}  // namespace trade
}  // namespace atframework

namespace atframework {
namespace trade_api {

// 热销推荐排序Key: (有上架->销量->商品ID)
struct ATFW_UTIL_SYMBOL_VISIBLE product_index_hot_sale_key {
  bool has_order = false;
  int64_t deal_count = 0;
  int64_t lowest_price = 0;
  int32_t product_id = 0;

  ATFW_UTIL_FORCEINLINE product_index_hot_sale_key() noexcept {}

  TRADE_SDK_INDEX_API static product_index_hot_sale_key min() noexcept;
  TRADE_SDK_INDEX_API static product_index_hot_sale_key max() noexcept;
};

TRADE_SDK_INDEX_API bool operator==(const product_index_hot_sale_key& l, const product_index_hot_sale_key& r) noexcept;
ATFW_UTIL_FORCEINLINE bool operator!=(const product_index_hot_sale_key& l,
                                      const product_index_hot_sale_key& r) noexcept {
  return !(l == r);
}

TRADE_SDK_INDEX_API bool operator<(const product_index_hot_sale_key& l, const product_index_hot_sale_key& r) noexcept;
ATFW_UTIL_FORCEINLINE bool operator<=(const product_index_hot_sale_key& l,
                                      const product_index_hot_sale_key& r) noexcept {
  return !(r < l);
}
ATFW_UTIL_FORCEINLINE bool operator>(const product_index_hot_sale_key& l,
                                     const product_index_hot_sale_key& r) noexcept {
  return r < l;
}
ATFW_UTIL_FORCEINLINE bool operator>=(const product_index_hot_sale_key& l,
                                      const product_index_hot_sale_key& r) noexcept {
  return !(l < r);
}

// 自定义索引推荐排序Key: ((索引类型, 索引值)->(有上架->稀有度(高到低)->推荐分->商品ID))
// 这个Key比较特别，第一层采用(索引类型, 索引值)推荐隔离，第二层从稀有度索引查找。查找流程为先查找有上架。
struct ATFW_UTIL_SYMBOL_VISIBLE product_index_custom_index_key {
  bool has_order = false;
  int32_t rarity = 0;
  int64_t search_order = 0;
  int64_t recommend_score = 0;
  int64_t lowest_price = 0;
  int32_t product_id = 0;

  ATFW_UTIL_FORCEINLINE product_index_custom_index_key() noexcept {}

  TRADE_SDK_INDEX_API static product_index_custom_index_key min() noexcept;
  TRADE_SDK_INDEX_API static product_index_custom_index_key max() noexcept;
};

TRADE_SDK_INDEX_API bool operator==(const product_index_custom_index_key& l,
                                    const product_index_custom_index_key& r) noexcept;
ATFW_UTIL_FORCEINLINE bool operator!=(const product_index_custom_index_key& l,
                                      const product_index_custom_index_key& r) noexcept {
  return !(l == r);
}

TRADE_SDK_INDEX_API bool operator<(const product_index_custom_index_key& l,
                                   const product_index_custom_index_key& r) noexcept;
ATFW_UTIL_FORCEINLINE bool operator<=(const product_index_custom_index_key& l,
                                      const product_index_custom_index_key& r) noexcept {
  return !(r < l);
}
ATFW_UTIL_FORCEINLINE bool operator>(const product_index_custom_index_key& l,
                                     const product_index_custom_index_key& r) noexcept {
  return r < l;
}
ATFW_UTIL_FORCEINLINE bool operator>=(const product_index_custom_index_key& l,
                                      const product_index_custom_index_key& r) noexcept {
  return !(l < r);
}

struct ATFW_UTIL_SYMBOL_VISIBLE product_index_custom_index_pair {
  int32_t index_type = 0;
  int64_t index_value = 0;
};

ATFW_UTIL_FORCEINLINE bool operator==(const product_index_custom_index_pair& l,
                                      const product_index_custom_index_pair& r) noexcept {
  return l.index_type == r.index_type && l.index_value == r.index_value;
}

ATFW_UTIL_FORCEINLINE bool operator!=(const product_index_custom_index_pair& l,
                                      const product_index_custom_index_pair& r) noexcept {
  return !(l == r);
}

struct ATFW_UTIL_SYMBOL_VISIBLE product_index_custom_index_store_key {
  std::vector<product_index_custom_index_pair> custom_index;
  product_index_custom_index_key index;

  ATFW_UTIL_FORCEINLINE product_index_custom_index_store_key() noexcept {}
};

TRADE_SDK_INDEX_API bool operator==(const product_index_custom_index_store_key& l,
                                    const product_index_custom_index_store_key& r) noexcept;
ATFW_UTIL_FORCEINLINE bool operator!=(const product_index_custom_index_store_key& l,
                                      const product_index_custom_index_store_key& r) noexcept {
  return !(l == r);
}

// 搜索排序Key: (有上架->稀有度(低到高)->类型(武器>饰品>防具)->价格(低到高)->商品ID)
struct ATFW_UTIL_SYMBOL_VISIBLE product_index_search_key {
  bool has_order = false;
  int32_t rarity = 0;
  int64_t search_order = 0;
  int64_t recommend_score = 0;
  int64_t lowest_price = 0;
  int32_t product_id = 0;

  ATFW_UTIL_FORCEINLINE product_index_search_key() noexcept {}

  TRADE_SDK_INDEX_API static product_index_search_key min() noexcept;
  TRADE_SDK_INDEX_API static product_index_search_key max() noexcept;
};

TRADE_SDK_INDEX_API bool operator==(const product_index_search_key& l, const product_index_search_key& r) noexcept;
ATFW_UTIL_FORCEINLINE bool operator!=(const product_index_search_key& l, const product_index_search_key& r) noexcept {
  return !(l == r);
}

TRADE_SDK_INDEX_API bool operator<(const product_index_search_key& l, const product_index_search_key& r) noexcept;
ATFW_UTIL_FORCEINLINE bool operator<=(const product_index_search_key& l, const product_index_search_key& r) noexcept {
  return !(r < l);
}
ATFW_UTIL_FORCEINLINE bool operator>(const product_index_search_key& l, const product_index_search_key& r) noexcept {
  return r < l;
}
ATFW_UTIL_FORCEINLINE bool operator>=(const product_index_search_key& l, const product_index_search_key& r) noexcept {
  return !(l < r);
}

struct ATFW_UTIL_SYMBOL_VISIBLE product_index_single_price_key {
  std::unordered_set<int32_t> careers;
  int32_t rarity = 0;
  // int64_t min_price = 0;
  atfw::trade_api::trade_order_ticket_recommend_single_price_value min_price;

  ATFW_UTIL_FORCEINLINE product_index_single_price_key() noexcept {}
};

TRADE_SDK_INDEX_API bool operator==(const product_index_single_price_key& l,
                                    const product_index_single_price_key& r) noexcept;
ATFW_UTIL_FORCEINLINE bool operator!=(const product_index_single_price_key& l,
                                      const product_index_single_price_key& r) noexcept {
  return !(l == r);
}

// 基准价格排序Key: (有上架->销量->商品ID)
struct ATFW_UTIL_SYMBOL_VISIBLE standard_price_index_key {
  int32_t order_type = 0;
  bool price_ascending = false;
  int64_t standard_price = 0;
  int64_t lowest_price = 0;
  int64_t timestamp_second = 0;
  int64_t summary_version = 0;
  int32_t product_id = 0;

  ATFW_UTIL_FORCEINLINE standard_price_index_key() noexcept {}

  TRADE_SDK_INDEX_API standard_price_index_key(
      const atframework::trade::DTradeIndexSearchStandardPriceRule& rule,
      const atframework::trade::DTradeMarketProductBasicIndexInfo& basic_info) noexcept;

  TRADE_SDK_INDEX_API standard_price_index_key(
      const atframework::trade::DTradeIndexStandardPriceResult& result,
      const atframework::trade::DTradeMarketProductBasicIndexInfo& basic_info) noexcept;

  TRADE_SDK_INDEX_API static standard_price_index_key min(
      const atframework::trade::DTradeIndexSearchStandardPriceRule& rule) noexcept;
  TRADE_SDK_INDEX_API static standard_price_index_key min(
      const atframework::trade::DTradeIndexStandardPriceResult& result) noexcept;
  TRADE_SDK_INDEX_API static standard_price_index_key max(
      const atframework::trade::DTradeIndexSearchStandardPriceRule& rule) noexcept;
  TRADE_SDK_INDEX_API static standard_price_index_key max(
      const atframework::trade::DTradeIndexStandardPriceResult& result) noexcept;
};

TRADE_SDK_INDEX_API bool operator==(const standard_price_index_key& l, const standard_price_index_key& r) noexcept;
ATFW_UTIL_FORCEINLINE bool operator!=(const standard_price_index_key& l, const standard_price_index_key& r) noexcept {
  return !(l == r);
}

TRADE_SDK_INDEX_API bool operator<(const standard_price_index_key& l, const standard_price_index_key& r) noexcept;
ATFW_UTIL_FORCEINLINE bool operator<=(const standard_price_index_key& l, const standard_price_index_key& r) noexcept {
  return !(r < l);
}
ATFW_UTIL_FORCEINLINE bool operator>(const standard_price_index_key& l, const standard_price_index_key& r) noexcept {
  return r < l;
}
ATFW_UTIL_FORCEINLINE bool operator>=(const standard_price_index_key& l, const standard_price_index_key& r) noexcept {
  return !(l < r);
}

}  // namespace trade_api
}  // namespace atframework
