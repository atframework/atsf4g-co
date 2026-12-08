// Copyright 2024 Tencent
// Create by owent on 2023-08-07

#include "logic/global_search_cache_manager.h"

#include <log/log_wrapper.h>
#include <time/time_utility.h>

#include <gsl/select-gsl.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/common/svr.trade.common.pb.h>
#include <protocol/config/svr.protocol.config.pb.h>
#include <protocol/log/osslog.pb.h>
#include <protocol/pbdesc/trade_index_service.pb.h>
#include <protocol/pbdesc/trade_order_service.pb.h>
#include <protocol/pbdesc/trade_search_service.pb.h>
#include "protocol/pbdesc/com.const.pb.h"

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <utility/random_engine.h>

#include <config/extern_service_types.h>
#include <config/logic_config.h>

#include <absl/container/btree_map.h>
#include <xxhash.h>

#include <tsf4g_migrate/tsf4g_migrate_helper.h>
#include <tsf4g_migrate/tsf4g_migrate_module.h>
#include <tsf4g_migrate/tsf4g_migrate_tbuspp.h>
#include <tsf4g_migrate/tsf4g_migrate_tbuspp_connector.h>

#include <tdr2pb/telemetry_log_oss.h>
#include <trade/search_algorithm.h>
#include <trade/sharding.h>
#include <trade/trade_index_ulility.h>

#include <config/excel/config_easy_api.h>
#include <config/excel/config_set_ExcelTradeMarket.h>
#include <dispatcher/task_manager.h>
#include <logic/hpa/logic_hpa_easy_api.h>
#include <rpc/rpc_async_invoke.h>
#include <rpc/rpc_common_types.h>
#include <rpc/rpc_utils.h>
#include <rpc/trade/indexing.h>
#include <rpc/trade/tradeindexservice.h>
#include <rpc/trade/tradeorderservice.h>
#include <rpc/trade/tradesearchservice.h>
#include <utility/protobuf_mini_dumper.h>
#include <algorithm>
#include <chrono>
#include <memory>
#include <sstream>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "dispatcher/task_type_traits.h"
#include "rpc/telemetry/opentelemetry_utility.h"
#include "rpc/telemetry/rpc_global_service.h"

#if defined(max)
#  undef max
#endif

#if defined(PROJECT_TRADE_DEBUG_VERBOSE) && PROJECT_TRADE_DEBUG_VERBOSE
#  define TRADE_SEARCH_DEBUG_QUERY_PRODUCT 1
#  define LOCAL_DEBUG_LOG(...) FWLOGDEBUG(__VA_ARGS__)
#else
#  define TRADE_SEARCH_DEBUG_QUERY_PRODUCT 0
#  define LOCAL_DEBUG_LOG(...) \
    do {                       \
    } while (false)
#endif

constexpr const char* kOrderSearchIndexTelemetryCheckLeakEventName = "tgf-tradesvr-search-leak";

using trade_order_ticket_price_index_key = global_trade_order_ticket_price_index_key;
using trade_order_ticket_recommend_score_index_key = global_trade_order_ticket_recommend_score_index_key;

template <class Value>
using order_ticket_price_map = global_order_ticket_price_map<Value>;

template <class Value>
using order_ticket_recommend_score_map = global_order_ticket_recommend_score_map<Value>;

struct global_search_index_view_data {
  // Key为 (价格, 订单ID)
  order_ticket_price_map<atfw::trade::DTradeOrderTicketMeta> orders;
};

struct global_search_order_data {
  atfw::trade::DTradeOrderTicketDetail detail;
};

struct global_search_product_data {
  atfw::trade::DTradeMarketProductBasicIndexInfo basic;
};

struct global_recommend_order_ticket_custom_index_data {
  bool more_data = false;
  order_ticket_recommend_score_map<atfw::trade::DTradeOrderTicketMeta> orders;

  global_recommend_order_ticket_custom_index_data() {}
};

enum class global_recommend_order_ticket_view_data_type : uint32_t {
  kBasic = 0,
  kRarityWearPart = 1,
};

struct global_recommend_order_ticket_view_data {
  // Key: (推荐分, 订单ID)
  order_ticket_recommend_score_map<atfw::trade::DTradeOrderTicketMeta> basic_orders;

  // Key: (自定义索引类型, 值) -> (推荐分, 订单ID)
  absl::btree_map<global_search_cache_manager::query_custom_index_key, global_recommend_order_ticket_custom_index_data,
                  global_search_cache_manager::query_custom_index_hash>
      custom_index_orders;

  size_t order_count = 0;

  global_recommend_order_ticket_view_data() {}
};

template <class Key>
struct global_query_product_view_impl {
  // <搜索/推荐 Bound Key, 缓存数据集>
  absl::btree_map<Key, atfw::trade::DTradeIndexRecommendIndexInfo> index_data;

  inline global_query_product_view_impl() {}
};

struct global_query_product_view_data_hot_sale
    : public global_query_product_view_impl<atfw::trade_api::product_index_hot_sale_key> {
  global_query_product_view_data_hot_sale() {}
};

struct global_query_product_view_data_custom_index
    : public global_query_product_view_impl<atfw::trade_api::product_index_custom_index_key> {
  global_query_product_view_data_custom_index() {}
};

struct global_query_product_view_data_gear_sub_type
    : public global_query_product_view_impl<atfw::trade_api::product_index_gear_sub_type_key> {
  global_query_product_view_data_gear_sub_type() {}
};

struct global_query_product_view_data_custom_search
    : public global_query_product_view_impl<atfw::trade_api::product_index_search_key> {
  global_query_product_view_data_custom_search() {}
};

struct global_query_product_group_cache_wear_part {
  atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache_wear_part> cache;

  inline global_query_product_group_cache_wear_part() noexcept {}
};

struct global_query_product_group_cache_career_rarity_price {
  atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_cache_for_career_rarity_price_result>
      cache;

  inline global_query_product_group_cache_career_rarity_price() noexcept {}
};

using global_query_product_group_cache_wear_part_cache_map =
    atfw::memory::stl::unordered_map<global_search_cache_manager::query_product_custom_index_map_key,
                                     global_query_product_group_cache_wear_part,
                                     global_search_cache_manager::query_product_wear_part_map_hasher>;

struct global_query_product_group_cache_gear_sub_type {
  atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache_gear_sub_type> cache;

  inline global_query_product_group_cache_gear_sub_type() noexcept {}
};

using global_query_product_group_cache_gear_sub_type_cache_map =
    atfw::memory::stl::unordered_map<global_search_cache_manager::query_product_gear_sub_type_map_key,
                                     global_query_product_group_cache_gear_sub_type,
                                     global_search_cache_manager::query_product_gear_sub_type_map_hasher>;

struct global_query_product_group_cache {
  int32_t group_id = 0;
  int32_t area_code = 0;
  int32_t trade_market_id = 0;
  int32_t order_type = 0;

  atfw::trade::SSTradeConditionIndexReq* index_fetch_request = nullptr;
  atfw::trade::SSTradeConditionIndexRsp* index_fetch_response = nullptr;

  atfw::trade::SSTradeSearchQueryProductByGroupReq::GroupRule* search_fetch_request = nullptr;
  atfw::trade::SSTradeSearchQueryProductByGroupRsp::GroupResult* search_fetch_response = nullptr;

  const atfw::trade::DTradeIndexHotSaleSearchRule* hot_sale_query_rule = nullptr;
  atfw::util::memory::strong_rc_ptr<atfw::trade_api::area_product_view_key> hot_sale_with_view;
  atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache_hot_sale> hot_sale_cache;

  atfw::memory::stl::unordered_map<
      global_search_cache_manager::query_rarity_key,
      // <wear_part, query>
      atfw::memory::stl::unordered_map<int32_t, const atfw::trade::DTradeIndexRarityWearingTypeSearchRule*>,
      global_search_cache_manager::query_rarity_hash>
      wear_part_query_rule;
  atfw::memory::stl::unordered_map<global_search_cache_manager::query_rarity_key,
                                   atfw::util::memory::strong_rc_ptr<atfw::trade_api::area_product_view_key>,
                                   global_search_cache_manager::query_rarity_hash>
      wear_part_with_view;
  global_query_product_group_cache_wear_part_cache_map wear_part_cache;

  atfw::memory::stl::unordered_map<
      global_search_cache_manager::query_rarity_key,
      // <gear_sub_type, query>
      atfw::memory::stl::unordered_map<int32_t, const atfw::trade::DTradeIndexRarityGearSubTypeSearchRule*>,
      global_search_cache_manager::query_rarity_hash>
      gear_sub_type_query_rule;
  atfw::memory::stl::unordered_map<global_search_cache_manager::query_rarity_key,
                                   atfw::util::memory::strong_rc_ptr<atfw::trade_api::area_product_view_key>,
                                   global_search_cache_manager::query_rarity_hash>
      gear_sub_type_with_view;
  global_query_product_group_cache_gear_sub_type_cache_map gear_sub_type_cache;

  const atfw::trade::DTradeIndexCustomSearchRule* custom_search_query_rule = nullptr;
  atfw::util::memory::strong_rc_ptr<atfw::trade_api::area_product_view_key> custom_search_with_view;
  atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache_search> custom_search_cache;

  atfw::memory::stl::unordered_map<global_search_cache_manager::query_rarity_key,
                                   const atfw::trade::DTradeIndexCareerRarityAffixGearsetPriceRule*,
                                   global_search_cache_manager::query_rarity_hash>
      career_rarity_price_query_rule;

  atfw::memory::stl::unordered_map<global_search_cache_manager::query_rarity_key,
                                   global_query_product_group_cache_career_rarity_price,
                                   global_search_cache_manager::query_rarity_hash>
      career_rarity_price_cache;

  inline global_query_product_group_cache() noexcept {}
};

struct global_query_product_combine_existed_group {
  atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache_hot_sale>
      select_cache_hot_sale;
  atfw::memory::stl::unordered_map<
      global_search_cache_manager::query_product_custom_index_map_key,
      atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache_wear_part>,
      global_search_cache_manager::query_product_wear_part_map_hasher>
      select_cache_wear_part;
  atfw::memory::stl::unordered_map<
      global_search_cache_manager::query_product_gear_sub_type_map_key,
      atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache_gear_sub_type>,
      global_search_cache_manager::query_product_gear_sub_type_map_hasher>
      select_cache_gear_sub_type;
  atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache_search>
      select_cache_custom_search;

  atfw::memory::stl::unordered_map<global_search_cache_manager::query_rarity_key,
                                   atfw::util::memory::strong_rc_ptr<
                                       global_search_cache_manager::query_product_cache_for_career_rarity_price_result>,
                                   global_search_cache_manager::query_rarity_hash>
      select_cache_career_rarity_price;

  inline global_query_product_combine_existed_group() noexcept {}
};

struct global_query_product_combine_existed_cache {
  atfw::trade_api::product_index_hot_sale_key limit_max_bound_hot_sale =
      atfw::trade_api::product_index_hot_sale_key::max();
  atfw::memory::stl::unordered_map<global_search_cache_manager::query_product_custom_index_map_key,
                                   atfw::trade_api::product_index_custom_index_key,
                                   global_search_cache_manager::query_product_wear_part_map_hasher>
      limit_max_bound_wear_part;
  atfw::memory::stl::unordered_map<global_search_cache_manager::query_product_gear_sub_type_map_key,
                                   atfw::trade_api::product_index_gear_sub_type_key,
                                   global_search_cache_manager::query_product_gear_sub_type_map_hasher>
      limit_max_bound_gear_sub_type;
  atfw::trade_api::product_index_search_key limit_max_bound_custom_search =
      atfw::trade_api::product_index_search_key::max();

  atfw::memory::stl::unordered_map<int32_t, global_query_product_combine_existed_group> existed_groups;
  inline global_query_product_combine_existed_cache() noexcept {}
};

struct global_query_standard_price_data {
  // <搜索/推荐 Bound Key, 缓存数据集>
  absl::btree_map<atfw::trade_api::standard_price_index_key, atfw::trade::DTradeMarketProductBasicIndexInfo> index_data;
  global_query_standard_price_data() {}
};

struct global_query_standard_price_one_rule_data {
  const atfw::trade::DTradeIndexSearchStandardPriceRule* rule = nullptr;
  atfw::util::memory::strong_rc_ptr<atfw::trade_api::area_product_view_key> view;

  atfw::trade::DTradeIndexStandardPriceResult* result = nullptr;

  inline global_query_standard_price_one_rule_data() noexcept {};
};

struct global_query_standard_price_group_cache {
  int32_t group_id = 0;
  int32_t area_code = 0;
  int32_t trade_market_id = 0;

  atfw::trade::SSTradeIndexQueryStandardPriceReq* index_query_request = nullptr;
  atfw::trade::SSTradeIndexQueryStandardPriceRsp* index_query_response = nullptr;

  atfw::trade::SSTradeQueryStandardPriceByGroupReq::GroupRule* search_query_request = nullptr;
  atfw::trade::SSTradeQueryStandardPriceByGroupRsp::GroupResult* search_query_response = nullptr;

  std::unordered_map<int64_t, global_query_standard_price_one_rule_data> query_standard_price_rule;
  atfw::memory::stl::unordered_map<
      int64_t,  // 使用callback_sequence关联Batch的请求和回包
      atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_standard_price_view_cache>>
      standard_price_cache;

  inline global_query_standard_price_group_cache() noexcept {}
};

struct global_query_standard_price_combine_existed_group {
  atfw::memory::stl::unordered_map<
      int64_t,  // 使用callback_sequence关联Batch的请求和回包
      atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_standard_price_view_cache>>
      select_cache_standard_price;

  inline global_query_standard_price_combine_existed_group() noexcept {}
};

struct global_query_standard_price_combine_existed_cache {
  atfw::memory::stl::unordered_map<int64_t,  // 使用callback_sequence关联Batch的请求和回包
                                   atfw::trade_api::standard_price_index_key>
      limit_max_bound_standard_price;

  atfw::memory::stl::unordered_map<int32_t, global_query_standard_price_combine_existed_group> existed_groups;
  inline global_query_standard_price_combine_existed_cache() noexcept {}
};

namespace {

static size_t get_ready_task_count(const std::vector<task_type_trait::task_type>& tasks) {
  size_t ret = 0;
  for (auto& t : tasks) {
    if (task_type_trait::is_exiting(t)) {
      ++ret;
    }
  }

  return ret;
}

template <class... ValueType>
ATFW_UTIL_FORCEINLINE static void _hash_combine_ignore_trait_result(ValueType&&...) {}

template <typename T>
ATFW_UTIL_FORCEINLINE static int _hash_combine(size_t& seed, const T& val) noexcept {
  seed ^= std::hash<T>()(val) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
  return 0;
}
template <typename... Types>
ATFW_UTIL_FORCEINLINE static size_t hash_combine(const Types&... args) noexcept {
  size_t seed = 0;
  _hash_combine_ignore_trait_result(_hash_combine(seed, args)...);  // create hash value with seed over all args
  return seed;
}

static inline global_recommend_order_ticket_view_data_type get_order_ticket_data_type(
    global_search_cache_manager::recommend_order_ticket_kind kind) {
  if (kind == global_search_cache_manager::recommend_order_ticket_kind::kRarityWearPart) {
    return global_recommend_order_ticket_view_data_type::kRarityWearPart;
  }

  return global_recommend_order_ticket_view_data_type::kBasic;
}

static global_search_cache_manager::query_custom_index_key get_custom_index_key(
    const atfw::trade::DTradeIndexCustomSearchRule& rule) noexcept {
  const auto& product_rule = rule.filter_rule().product_rule();
  if (product_rule.custom_index_type_size() != 1) {
    return {0, 0};
  }

  const auto& cit = product_rule.custom_index_type(0);
  if (cit.type_id() == 0 || cit.type_value_size() != 1) {
    return {0, 0};
  }

  return {cit.type_id(), cit.type_value_size()};
}

static void assign_query_product_key(atfw::trade_api::product_index_hot_sale_key& search_bound,
                                     const atfw::trade::DTradeIndexSearchBound& source) {
  search_bound.has_order = source.has_order();
  search_bound.deal_count = source.sale_num();
  search_bound.lowest_price = source.lowest_price();
  search_bound.product_id = source.trade_product_id();
}

static void assign_query_product_key(atfw::trade_api::product_index_search_key& search_bound,
                                     const atfw::trade::DTradeIndexSearchBound& source) {
  search_bound.has_order = source.has_order();
  search_bound.rarity = source.rarity();
  search_bound.search_order = source.search_order();
  search_bound.recommend_score = source.recommend_score();
  search_bound.lowest_price = source.lowest_price();
  search_bound.product_id = source.trade_product_id();
}

static void assign_query_product_key(atfw::trade_api::product_index_custom_index_key& search_bound,
                                     const atfw::trade::DTradeIndexSearchBound& source) {
  search_bound.has_order = source.has_order();
  search_bound.rarity = source.rarity();
  search_bound.search_order = source.search_order();
  search_bound.recommend_score = source.recommend_score();
  search_bound.lowest_price = source.lowest_price();
  search_bound.product_id = source.trade_product_id();
}

static void assign_query_product_key(atfw::trade_api::product_index_gear_sub_type_key& search_bound,
                                     const atfw::trade::DTradeIndexSearchBound& source) {
  search_bound.has_order = source.has_order();
  search_bound.rarity = source.rarity();
  search_bound.search_order = source.search_order();
  search_bound.recommend_score = source.recommend_score();
  search_bound.lowest_price = source.lowest_price();
  search_bound.product_id = source.trade_product_id();
}

static bool sort_query_product_hot_sale(
    ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeIndexRecommendHotSaleResult>& result, bool truncate_data,
    int32_t truncate_count) {
  std::sort(result.begin(), result.end(),
            [](const atfw::trade::DTradeIndexRecommendHotSaleResult& l,
               const atfw::trade::DTradeIndexRecommendHotSaleResult& r) {
              auto& ls = l.info().extra_info();
              auto& rs = r.info().extra_info();

              // 注意以下几个位置算法保持一致
              //   index_algorithm.cpp(sdk)中operator<(const product_index_hot_sale_key& l, const
              //   product_index_hot_sale_key& r)

              if (ls.has_order() != rs.has_order()) {
                return ls.has_order();
              }
              if (ls.sale_num() != rs.sale_num()) {
                return ls.sale_num() > rs.sale_num();
              }
              if (ls.lowest_price() != rs.lowest_price()) {
                return ls.lowest_price() < rs.lowest_price();
              }
              return ls.trade_product_id() < rs.trade_product_id();
            });

  bool has_truncate_data = false;
  if (truncate_data) {
    int32_t recommend_product_max_count =
        logic_config::me()->get_server_cfg().tradesvr().search().recommend_product_max_count();
    if (recommend_product_max_count <= 0) {
      recommend_product_max_count = 32;
    }
    if (truncate_count <= 0 || truncate_count > recommend_product_max_count) {
      truncate_count = recommend_product_max_count;
    }
    while (result.size() > truncate_count) {
      result.RemoveLast();
      has_truncate_data = true;
    }
  }

  return has_truncate_data;
}

static bool sort_query_product_wear_part(
    ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeIndexRecommendIndexInfo>& result, bool truncate_data,
    int32_t truncate_count) {
  std::sort(
      result.begin(), result.end(),
      [](const atfw::trade::DTradeIndexRecommendIndexInfo& l, const atfw::trade::DTradeIndexRecommendIndexInfo& r) {
        auto& ls = l.extra_info();
        auto& rs = r.extra_info();

        // 注意以下几个位置算法保持一致
        //   index_algorithm.cpp(sdk)中operator<(const product_index_custom_index_key& l, const
        //   product_index_custom_index_key& r)

        if (ls.has_order() != rs.has_order()) {
          return ls.has_order();
        }
        if (ls.rarity() != rs.rarity()) {
          return ls.rarity() > rs.rarity();
        }
        if (ls.search_order() != rs.search_order()) {
          return ls.search_order() < rs.search_order();
        }
        if (ls.recommend_score() != rs.recommend_score()) {
          return ls.recommend_score() < rs.recommend_score();
        }
        if (ls.lowest_price() != rs.lowest_price()) {
          return ls.lowest_price() < rs.lowest_price();
        }
        return ls.trade_product_id() < rs.trade_product_id();
      });

  bool has_truncate_data = false;
  if (truncate_data) {
    int32_t recommend_product_max_count =
        logic_config::me()->get_server_cfg().tradesvr().search().recommend_product_max_count();
    if (recommend_product_max_count <= 0) {
      recommend_product_max_count = 32;
    }
    if (truncate_count <= 0 || truncate_count > recommend_product_max_count) {
      truncate_count = recommend_product_max_count;
    }
    while (result.size() > truncate_count) {
      result.RemoveLast();
      has_truncate_data = true;
    }
  }

  return has_truncate_data;
}

static bool sort_query_product_gear_sub_type(
    ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeIndexRecommendIndexInfo>& result, bool truncate_data,
    int32_t truncate_count) {
  std::sort(
      result.begin(), result.end(),
      [](const atfw::trade::DTradeIndexRecommendIndexInfo& l, const atfw::trade::DTradeIndexRecommendIndexInfo& r) {
        auto& ls = l.extra_info();
        auto& rs = r.extra_info();

        // 注意以下几个位置算法保持一致
        //   index_algorithm.cpp(sdk)中operator<(const product_index_gear_sub_type_key& l, const
        //   product_index_gear_sub_type_key& r)

        if (ls.has_order() != rs.has_order()) {
          return ls.has_order();
        }
        if (ls.rarity() != rs.rarity()) {
          return ls.rarity() > rs.rarity();
        }
        if (ls.search_order() != rs.search_order()) {
          return ls.search_order() < rs.search_order();
        }
        if (ls.recommend_score() != rs.recommend_score()) {
          return ls.recommend_score() < rs.recommend_score();
        }
        if (ls.lowest_price() != rs.lowest_price()) {
          return ls.lowest_price() < rs.lowest_price();
        }
        return ls.trade_product_id() < rs.trade_product_id();
      });

  bool has_truncate_data = false;
  if (truncate_data) {
    int32_t recommend_product_max_count =
        logic_config::me()->get_server_cfg().tradesvr().search().recommend_product_max_count();
    if (recommend_product_max_count <= 0) {
      recommend_product_max_count = 32;
    }
    if (truncate_count <= 0 || truncate_count > recommend_product_max_count) {
      truncate_count = recommend_product_max_count;
    }
    while (result.size() > truncate_count) {
      result.RemoveLast();
      has_truncate_data = true;
    }
  }

  return has_truncate_data;
}

static void sort_query_standard_price(
    global_query_standard_price_combine_existed_cache& combine_existed_cache,
    const ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeIndexSearchStandardPriceRule>& query,
    ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeIndexStandardPriceResult>& result, bool truncate_data) {
  int32_t standard_price_max_count =
      logic_config::me()->get_server_cfg().tradesvr().search().standard_price_max_count();
  if (standard_price_max_count <= 0) {
    standard_price_max_count = 1024;
  }

  std::unordered_map<int64_t, int32_t> query_limit_count;
  if (truncate_data) {
    query_limit_count.reserve(static_cast<size_t>(query.size()));
    for (auto& one_query : query) {
      query_limit_count[one_query.callback_sequence()] = one_query.count();
    }
  }

  for (auto& one_result_set : result) {
    atfw::trade_api::standard_price_index_key limit_max_bound_standard_price =
        atfw::trade_api::standard_price_index_key::max(one_result_set);
    {
      auto iter_limit_bound =
          combine_existed_cache.limit_max_bound_standard_price.find(one_result_set.callback_sequence());
      if (iter_limit_bound != combine_existed_cache.limit_max_bound_standard_price.end()) {
        limit_max_bound_standard_price = iter_limit_bound->second;
      }
    }

    std::sort(one_result_set.mutable_basic_info()->begin(), one_result_set.mutable_basic_info()->end(),
              [&one_result_set](const atfw::trade::DTradeMarketProductBasicIndexInfo& l,
                                const atfw::trade::DTradeMarketProductBasicIndexInfo& r) {
                atfw::trade_api::standard_price_index_key lkey{one_result_set, l};
                atfw::trade_api::standard_price_index_key rkey{one_result_set, r};
                return lkey < rkey;
              });

    if (truncate_data) {
      int32_t truncate_count = standard_price_max_count;
      auto iter_count = query_limit_count.find(one_result_set.callback_sequence());
      if (iter_count != query_limit_count.end() && iter_count->second > 0 && iter_count->second < truncate_count) {
        truncate_count = iter_count->second;
      }
      while (one_result_set.basic_info_size() > 0 &&
             (one_result_set.basic_info_size() > truncate_count ||
              atfw::trade_api::standard_price_index_key{
                  one_result_set, one_result_set.basic_info(one_result_set.basic_info_size() - 1)} >
                  limit_max_bound_standard_price)) {
        one_result_set.mutable_basic_info()->RemoveLast();
        one_result_set.set_has_more(true);
      }
    }
  }
}

static gsl::string_view get_recommend_order_ticket_kind_name(
    global_search_cache_manager::recommend_order_ticket_kind kind) {
  switch (kind) {
    case global_search_cache_manager::recommend_order_ticket_kind::kRecommendScore: {
      return "sp_score";
    }
    case global_search_cache_manager::recommend_order_ticket_kind::kBestSellingAmount: {
      return "best_selling_amount";
    }
    case global_search_cache_manager::recommend_order_ticket_kind::kBestSellingPriceIncrease: {
      return "best_selling_increase";
    }
    case global_search_cache_manager::recommend_order_ticket_kind::kPublishNew: {
      return "publish_new";
    }
    case global_search_cache_manager::recommend_order_ticket_kind::kRarityWearPart: {
      return "rarity_wear_part";
    }
    default:
      return "unknown";
  }
}

static bool sort_query_product_custom_search(
    ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeIndexCustomSearchResult>& result, bool truncate_data,
    int32_t truncate_count) {
  std::sort(
      result.begin(), result.end(),
      [](const atfw::trade::DTradeIndexCustomSearchResult& l, const atfw::trade::DTradeIndexCustomSearchResult& r) {
        auto& ls = l.info().extra_info();
        auto& rs = r.info().extra_info();

        // 注意以下几个位置算法保持一致
        //   index_algorithm.cpp(sdk) 中 operator<(const product_index_search_key& l, const
        //   product_index_search_key& r)
        if (ls.has_order() != rs.has_order()) {
          return ls.has_order();
        }
        if (ls.rarity() != rs.rarity()) {
          return ls.rarity() < rs.rarity();
        }
        if (ls.search_order() != rs.search_order()) {
          return ls.search_order() < rs.search_order();
        }
        if (ls.recommend_score() != rs.recommend_score()) {
          return ls.recommend_score() < rs.recommend_score();
        }
        if (ls.lowest_price() != rs.lowest_price()) {
          return ls.lowest_price() < rs.lowest_price();
        }
        return ls.trade_product_id() < rs.trade_product_id();
      });

  bool has_truncate_data = false;
  // 热销限制下发量，不然下发太多的话会失去热销的意义
  if (truncate_data) {
    int32_t search_product_max_count =
        logic_config::me()->get_server_cfg().tradesvr().search().search_product_max_count();
    if (search_product_max_count <= 0) {
      search_product_max_count = 32;
    }
    if (truncate_count <= 0 || truncate_count > search_product_max_count) {
      truncate_count = search_product_max_count;
    }
    while (result.size() > truncate_count) {
      result.RemoveLast();
      has_truncate_data = true;
    }
  }

  return has_truncate_data;
}

ATFW_EXPLICIT_NODISCARD_ATTR static rpc::result_code_type initialize_query_product_request_to_index(
    rpc::context& ctx, std::unordered_set<dispatcher_await_options>& rpc_waiters,
    global_query_product_group_cache& cache) {
  if (nullptr == cache.index_fetch_request) {
    RPC_RETURN_CODE(0);
  }
  int32_t index_slot_id =
      atfw::trade_api::get_index_random_slot_of_group_id(cache.group_id, atfw::trade_api::EnIndexSlotType::kAll);
  if (index_slot_id <= 0) {
    RPC_RETURN_CODE(0);
  }

  auto server_node = atfw::trade_api::get_server_node_of_index_slot(cache.area_code, index_slot_id,
                                                                    logic_hpa_discovery_select_mode::kReady);
  if (!server_node) {
    FWLOGERROR("Trade index server node for area_code {}, slot {} not found", cache.area_code, index_slot_id);
    RPC_RETURN_CODE(0);
  }

  if (cache.index_fetch_response == nullptr) {
    cache.index_fetch_response = ctx.create<atfw::trade::SSTradeConditionIndexRsp>();
  }

  if (nullptr == cache.index_fetch_response) {
    FWLOGERROR("Trade index create request/response object for area_code {}, slot {} failed", cache.area_code,
               index_slot_id);
    RPC_RETURN_CODE(0);
  }

  cache.index_fetch_request->set_slot_id(index_slot_id);
  dispatcher_await_options await_option = dispatcher_make_default<dispatcher_await_options>();
  int32_t res = RPC_AWAIT_CODE_RESULT(rpc::trade::unicast::condition_index(
      ctx, *server_node, *cache.index_fetch_request, *cache.index_fetch_response, false, &await_option));
  if (res < 0) {
    FCTXLOGERROR(
        ctx, "condition index {},{} failed when call rpc::trade::unicast::condition_index to {}({}), result: {}({})",
        cache.area_code, index_slot_id, server_node->get_discovery_info().id(),
        server_node->get_discovery_info().name(), res, protobuf_mini_dumper_get_error_msg(res));
  } else {
    rpc_waiters.insert(await_option);
  }

  RPC_RETURN_CODE(res);
}

static rpc::result_code_type::value_type initialize_query_product_request_to_search(
    rpc::context& ctx, atfw::trade::SSTradeSearchQueryProductByGroupReq& rpc_req_body,
    atfw::trade::SSTradeSearchQueryProductByGroupRsp& /*rpc_rsp_body*/, global_query_product_group_cache& cache) {
  if (nullptr == cache.search_fetch_request) {
    return 0;
  }

  if (cache.search_fetch_response == nullptr) {
    cache.search_fetch_response = ctx.create<atfw::trade::SSTradeSearchQueryProductByGroupRsp::GroupResult>();
  }

  if (nullptr == cache.search_fetch_response) {
    FWLOGERROR("Trade search create request/response object for area_code {}, slot {} failed", cache.area_code,
               rpc_req_body.slot_id());
    return 0;
  }

  protobuf_copy_message(*rpc_req_body.add_group_query(), *cache.search_fetch_request);
  return 0;
}

static void setup_io_task(const task_type_trait::task_type& task_inst, global_query_product_group_cache& group_cache,
                          bool io_task_main_slot) {
  if (group_cache.hot_sale_cache) {
    if (!group_cache.hot_sale_cache->io_task_main_slot || io_task_main_slot) {
      group_cache.hot_sale_cache->io_task = task_inst;
      group_cache.hot_sale_cache->io_task_main_slot = io_task_main_slot;

      // FWLOGWARNING("IO_TASK {} group_id {} hot_sale reset io_task {} io_task_main_slot {}",
      //              task_type_trait::get_task_id(task_inst), group_cache.group_id, io_task_main_slot);
    }
  }
  for (auto& wear_part_data : group_cache.wear_part_cache) {
    if (!wear_part_data.second.cache) {
      continue;
    }
    if (!wear_part_data.second.cache->io_task_main_slot || io_task_main_slot) {
      wear_part_data.second.cache->io_task = task_inst;
      wear_part_data.second.cache->io_task_main_slot = io_task_main_slot;
      // FWLOGWARNING("IO_TASK {} group_id {} wear_part reset io_task {} io_task_main_slot {}",
      //              task_type_trait::get_task_id(task_inst), group_cache.group_id, io_task_main_slot);
    }
  }
  for (auto& gear_sub_type_data : group_cache.gear_sub_type_cache) {
    if (!gear_sub_type_data.second.cache) {
      continue;
    }
    if (!gear_sub_type_data.second.cache->io_task_main_slot || io_task_main_slot) {
      gear_sub_type_data.second.cache->io_task = task_inst;
      gear_sub_type_data.second.cache->io_task_main_slot = io_task_main_slot;
      // FWLOGWARNING("IO_TASK {} group_id {} gear_sub_type reset io_task {} io_task_main_slot {}",
      //              task_type_trait::get_task_id(task_inst), group_cache.group_id, io_task_main_slot);
    }
  }
  if (group_cache.custom_search_cache) {
    if (!group_cache.custom_search_cache->io_task_main_slot || io_task_main_slot) {
      group_cache.custom_search_cache->io_task = task_inst;
      group_cache.custom_search_cache->io_task_main_slot = io_task_main_slot;
      // FWLOGWARNING("IO_TASK {} group_id {} custom_search reset io_task {} io_task_main_slot {}",
      //              task_type_trait::get_task_id(task_inst), group_cache.group_id, io_task_main_slot);
    }
  }
}

static void clear_io_task(const task_type_trait::task_type& task_inst, global_query_product_group_cache& group_cache) {
  auto task_id = task_type_trait::get_task_id(task_inst);

  if (group_cache.hot_sale_cache) {
    if (task_type_trait::get_task_id(group_cache.hot_sale_cache->io_task) == task_id) {
      task_type_trait::reset_task(group_cache.hot_sale_cache->io_task);
      group_cache.hot_sale_cache->io_task_main_slot = false;
    }
  }
  for (auto& wear_part_data : group_cache.wear_part_cache) {
    if (!wear_part_data.second.cache) {
      continue;
    }
    if (task_type_trait::get_task_id(wear_part_data.second.cache->io_task) == task_id) {
      task_type_trait::reset_task(wear_part_data.second.cache->io_task);
      wear_part_data.second.cache->io_task_main_slot = false;
    }
  }
  for (auto& gear_sub_type_data : group_cache.gear_sub_type_cache) {
    if (!gear_sub_type_data.second.cache) {
      continue;
    }
    if (task_type_trait::get_task_id(gear_sub_type_data.second.cache->io_task) == task_id) {
      task_type_trait::reset_task(gear_sub_type_data.second.cache->io_task);
      gear_sub_type_data.second.cache->io_task_main_slot = false;
    }
  }
  if (group_cache.custom_search_cache) {
    if (task_type_trait::get_task_id(group_cache.custom_search_cache->io_task) == task_id) {
      task_type_trait::reset_task(group_cache.custom_search_cache->io_task);
      group_cache.custom_search_cache->io_task_main_slot = false;
    }
  }
}
static void setup_io_task(const task_type_trait::task_type& task_inst,
                          atfw::memory::stl::unordered_map<int32_t, global_query_product_group_cache>& group_caches,
                          bool io_task_main_slot) {
  for (auto& group_cache : group_caches) {
    setup_io_task(task_inst, group_cache.second, io_task_main_slot);
  }
}

static void clear_io_task(const task_type_trait::task_type& task_inst,
                          atfw::memory::stl::unordered_map<int32_t, global_query_product_group_cache>& group_caches) {
  for (auto& group_cache : group_caches) {
    clear_io_task(task_inst, group_cache.second);
  }
}

ATFW_EXPLICIT_NODISCARD_ATTR static rpc::result_code_type initialize_query_standard_price_request_to_index(
    rpc::context& ctx, std::unordered_set<dispatcher_await_options>& rpc_waiters,
    global_query_standard_price_group_cache& cache) {
  if (nullptr == cache.index_query_request) {
    RPC_RETURN_CODE(0);
  }
  int32_t index_slot_id =
      atfw::trade_api::get_index_random_slot_of_group_id(cache.group_id, atfw::trade_api::EnIndexSlotType::kAll);
  if (index_slot_id <= 0) {
    RPC_RETURN_CODE(0);
  }

  auto server_node = atfw::trade_api::get_server_node_of_index_slot(cache.area_code, index_slot_id,
                                                                    logic_hpa_discovery_select_mode::kReady);
  if (!server_node) {
    FWLOGERROR("Trade index server node for area_code {}, slot {} not found", cache.area_code, index_slot_id);
    RPC_RETURN_CODE(0);
  }

  if (cache.index_query_response == nullptr) {
    cache.index_query_response = ctx.create<atfw::trade::SSTradeIndexQueryStandardPriceRsp>();
  }

  if (nullptr == cache.index_query_response) {
    FWLOGERROR("Trade index create request/response object for area_code {}, slot {} failed", cache.area_code,
               index_slot_id);
    RPC_RETURN_CODE(0);
  }

  cache.index_query_request->set_slot_id(index_slot_id);
  dispatcher_await_options await_option = dispatcher_make_default<dispatcher_await_options>();
  int32_t res = RPC_AWAIT_CODE_RESULT(rpc::trade::unicast::query_standard_price(
      ctx, *server_node, *cache.index_query_request, *cache.index_query_response, false, &await_option));
  if (res < 0) {
    FCTXLOGERROR(
        ctx, "condition index {},{} failed when call rpc::trade::unicast::condition_index to {}({}), result: {}({})",
        cache.area_code, index_slot_id, server_node->get_discovery_info().id(),
        server_node->get_discovery_info().name(), res, protobuf_mini_dumper_get_error_msg(res));
  } else {
    rpc_waiters.insert(await_option);
  }

  RPC_RETURN_CODE(res);
}

static rpc::result_code_type::value_type initialize_query_standard_price_request_to_search(
    rpc::context& ctx, atfw::trade::SSTradeQueryStandardPriceByGroupReq& rpc_req_body,
    atfw::trade::SSTradeQueryStandardPriceByGroupRsp& /*rpc_rsp_body*/,
    global_query_standard_price_group_cache& cache) {
  if (nullptr == cache.search_query_request) {
    return 0;
  }

  if (cache.search_query_response == nullptr) {
    cache.search_query_response = ctx.create<atfw::trade::SSTradeQueryStandardPriceByGroupRsp::GroupResult>();
  }

  if (nullptr == cache.search_query_response) {
    FWLOGERROR("Trade search create request/response object for area_code {}, slot {} failed", cache.area_code,
               rpc_req_body.slot_id());
    return 0;
  }

  protobuf_copy_message(*rpc_req_body.add_group_query(), *cache.search_query_request);
  return 0;
}

static void setup_io_task(const task_type_trait::task_type& task_inst,
                          global_query_standard_price_group_cache& group_cache, bool io_task_main_slot) {
  for (auto& standard_price_data : group_cache.standard_price_cache) {
    if (!standard_price_data.second) {
      continue;
    }

    if (!standard_price_data.second->io_task_main_slot || io_task_main_slot) {
      standard_price_data.second->io_task = task_inst;
      standard_price_data.second->io_task_main_slot = io_task_main_slot;
    }
  }
}

static void clear_io_task(const task_type_trait::task_type& task_inst,
                          global_query_standard_price_group_cache& group_cache) {
  auto task_id = task_type_trait::get_task_id(task_inst);

  for (auto& standard_price_data : group_cache.standard_price_cache) {
    if (!standard_price_data.second) {
      continue;
    }
    if (task_type_trait::get_task_id(standard_price_data.second->io_task) == task_id) {
      task_type_trait::reset_task(standard_price_data.second->io_task);
      standard_price_data.second->io_task_main_slot = false;
    }
  }
}
static void setup_io_task(
    const task_type_trait::task_type& task_inst,
    atfw::memory::stl::unordered_map<int32_t, global_query_standard_price_group_cache>& group_caches,
    bool io_task_main_slot) {
  for (auto& group_cache : group_caches) {
    setup_io_task(task_inst, group_cache.second, io_task_main_slot);
  }
}

static void clear_io_task(
    const task_type_trait::task_type& task_inst,
    atfw::memory::stl::unordered_map<int32_t, global_query_standard_price_group_cache>& group_caches) {
  for (auto& group_cache : group_caches) {
    clear_io_task(task_inst, group_cache.second);
  }
}

static size_t calcute_permille(size_t a, size_t b) {
  if (b == 0) {
    return 1000;
  }

  return a * 1000 / b;
}

static trade_order_ticket_price_index_key get_order_ticket_price_index(atfw::trade::EnTradePriceMode price_mode,
                                                                       const atfw::trade::DTradeOrderTicketMeta& meta) {
  return trade_order_ticket_price_index_key{price_mode, meta};
}

static trade_order_ticket_recommend_score_index_key get_order_ticket_recommend_sp_index_key(
    const atfw::trade::DTradeOrderTicketMeta& meta) {
  return trade_order_ticket_recommend_score_index_key{PROJECT_NAMESPACE_ID::EN_TRADE_PRICE_MODE_CURRENT, meta};
}

static std::string collect_order_ticket_id(
    gsl::span<atfw::util::memory::strong_rc_ptr<global_search_cache_manager::order_ticket_cache>> order_caches) {
  std::stringstream ss;
  ss << "[";
  bool is_first = true;
  for (auto& order_cache : order_caches) {
    if (!order_cache) {
      continue;
    }
    if (order_cache->order_ticket_key.trade_order_ticket_id() <= 0) {
      continue;
    }

    if (!is_first) {
      ss << ", ";
    }
    ss << order_cache->order_ticket_key.trade_order_ticket_id();
    is_first = false;
  }
  ss << "]";
  return ss.str();
}

static std::string collect_order_ticket_id(
    const atfw::memory::stl::unordered_map<
        int64_t, atfw::util::memory::strong_rc_ptr<global_search_cache_manager::order_ticket_cache>>& order_caches) {
  std::stringstream ss;
  ss << "[";
  bool is_first = true;
  for (auto& order_cache : order_caches) {
    if (!order_cache.second) {
      continue;
    }
    if (order_cache.second->order_ticket_key.trade_order_ticket_id() <= 0) {
      continue;
    }

    if (!is_first) {
      ss << ", ";
    }
    ss << order_cache.second->order_ticket_key.trade_order_ticket_id();
    is_first = false;
  }
  ss << "]";
  return ss.str();
}

static std::string collect_order_ticket_id(
    const google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::trade_order_ticket_key> order_keys) {
  std::stringstream ss;
  ss << "[";
  bool is_first = true;
  for (auto& order_key : order_keys) {
    if (order_key.trade_order_ticket_id() <= 0) {
      continue;
    }

    if (!is_first) {
      ss << ", ";
    }
    ss << order_key.trade_order_ticket_id();
    is_first = false;
  }
  ss << "]";
  return ss.str();
}

static void reset_cache_data_count(global_recommend_order_ticket_view_data& target) {
  target.order_count = static_cast<size_t>(target.basic_orders.size());

  for (auto& rarity_wear_part_set : target.rarity_wear_part_orders) {
    target.order_count += static_cast<size_t>(rarity_wear_part_set.second.orders.size());
  }
}

static void merge_cache_data(global_search_cache_manager::recommend_order_ticket_view_cache& target,
                             const atfw::trade::DTradeRecommendOrderTicketBasicResult& results) {
  target.loaded = true;

  if (!target.response) {
    target.response = atfw::util::memory::make_strong_rc<global_recommend_order_ticket_view_data>();
  }
  if (!target.response) {
    return;
  }

  for (auto& order_ticket_meta : results.order_tickets()) {
    trade_order_ticket_recommend_score_index_key key = get_order_ticket_recommend_sp_index_key(order_ticket_meta);
    protobuf_copy_message(target.response->basic_orders[key], order_ticket_meta);
  }

  if (results.has_more()) {
    target.more_data = true;
  }
  reset_cache_data_count(*target.response);
}

static void merge_cache_data(
    global_search_cache_manager::recommend_order_ticket_view_cache& target,
    const ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeRecommendOrderTicketRarityWearPartResult>& results) {
  target.loaded = true;

  if (!target.response) {
    target.response = atfw::util::memory::make_strong_rc<global_recommend_order_ticket_view_data>();
  }
  if (!target.response) {
    return;
  }

  for (auto& wear_part_set : results) {
    auto& rarity_wear_part_set = target.response->rarity_wear_part_orders[wear_part_set.wear_part()];
    for (auto& order_ticket_meta : wear_part_set.order_tickets()) {
      trade_order_ticket_recommend_score_index_key key = get_order_ticket_recommend_sp_index_key(order_ticket_meta);
      rarity_wear_part_set.orders.insert_or_assign(key, order_ticket_meta);
    }

    if (wear_part_set.has_more()) {
      rarity_wear_part_set.more_data = true;
    }
  }
  reset_cache_data_count(*target.response);
}

enum class internal_recommend_reorder : int8_t {
  kNone,
  kPublishTime,
};

template <class>
struct order_ticket_map_key_getter;

template <>
struct order_ticket_map_key_getter<global_trade_order_ticket_price_index_key> {
  static global_trade_order_ticket_price_index_key get_bound_exclude_key(
      const atfw::trade::DTradeOrderTicketSearchBound& bound_exclude, atfw::trade::EnTradePriceMode price_mode) {
    return global_trade_order_ticket_price_index_key{price_mode, bound_exclude};
  }

  static global_trade_order_ticket_price_index_key get_meta_index_key(const atfw::trade::DTradeOrderTicketMeta& meta,
                                                                      atfw::trade::EnTradePriceMode price_mode) {
    return global_trade_order_ticket_price_index_key{price_mode, meta};
  }
};

template <>
struct order_ticket_map_key_getter<global_trade_order_ticket_recommend_score_index_key> {
  static global_trade_order_ticket_recommend_score_index_key get_bound_exclude_key(
      const atfw::trade::DTradeOrderTicketSearchBound& bound_exclude, atfw::trade::EnTradePriceMode /*price_mode*/) {
    return global_trade_order_ticket_recommend_score_index_key{bound_exclude};
  }

  static global_trade_order_ticket_recommend_score_index_key get_meta_index_key(
      const atfw::trade::DTradeOrderTicketMeta& meta, atfw::trade::EnTradePriceMode price_mode) {
    return global_trade_order_ticket_recommend_score_index_key{price_mode, meta};
  }
};

template <class Key>
static bool check_order_ticket_match(time_t now, atfw::trade::EnTradePriceMode price_mode,
                                     const atfw::trade::DTradeOrderTicketMeta& meta,
                                     const atfw::trade::DTradeOrderTicketSearchRule* rule) {
  int64_t price = atfw::trade_api::get_order_ticket_price(price_mode, meta);
  if (nullptr != rule) {
    if (rule->min_price() >= 0 && price < rule->min_price()) {
      return false;
    }
    if (rule->max_price() >= 0 && price > rule->max_price()) {
      return false;
    }

    if (rule->has_bound_exclude()) {
      auto bound_exclude = order_ticket_map_key_getter<Key>::get_bound_exclude_key(rule->bound_exclude(), price_mode);
      auto meta_index_key = order_ticket_map_key_getter<Key>::get_meta_index_key(meta, price_mode);
      if (meta_index_key <= bound_exclude) {
        return false;
      }
    }
  }

  if (meta.valid_end_timestamp().seconds() > 0 && now > meta.valid_end_timestamp().seconds()) {
    return false;
  }

  return true;
}

template <class Key, class Less, class Compare>
static bool internal_append_recommend_response(
    global_order_ticket_recommend_result_group& output, atfw::trade::EnTradePriceMode price_mode,
    const absl::btree_map<Key, atfw::trade::DTradeOrderTicketMeta, Less, Compare>& source, size_t count,
    const global_search_cache_manager::area_product_view_key_with_group* with_view, internal_recommend_reorder reorder,
    bool is_source_cache = true) {
  bool more_data = false;
  auto iter = source.begin();
  if (nullptr != with_view && with_view->view_key.get_label_view().get_search_rule().has_bound_exclude()) {
    iter =
        source.lower_bound(order_ticket_map_key_getter<atfw::util::nostd::remove_cvref_t<Key>>::get_bound_exclude_key(
            with_view->view_key.get_label_view().get_search_rule().bound_exclude(), price_mode));
  }

  time_t now = atfw::util::time::time_utility::get_now();

  if (reorder == internal_recommend_reorder::kPublishTime) {
    auto counter_iter = iter;
    size_t reserve_count = 0;
    while (counter_iter != source.end()) {
      ++counter_iter;
      ++reserve_count;
    }
    std::vector<std::pair<Key, const atfw::trade::DTradeOrderTicketMeta*>> orders;
    if (reserve_count > 0) {
      orders.reserve(reserve_count);
    }
    for (; iter != source.end(); ++iter) {
      orders.push_back(std::make_pair(iter->first, &iter->second));
    }

    std::sort(orders.begin(), orders.end(), global_search_cache_manager::compare_order_ticket_for_search_publish_time);

    for (size_t i = 0; i < orders.size(); ++i) {
      if (nullptr != with_view && !is_source_cache) {
        if (!check_order_ticket_match<atfw::util::nostd::remove_cvref_t<Key>>(
                now, price_mode, *orders[i].second, &with_view->view_key.get_label_view().get_search_rule())) {
          continue;
        }
      } else if (!check_order_ticket_match<atfw::util::nostd::remove_cvref_t<Key>>(now, price_mode, *orders[i].second,
                                                                                   nullptr)) {
        continue;
      }

      if (static_cast<size_t>(output.orders.size()) >= count) {
        more_data = true;
        break;
      }

      output.orders.insert_or_assign(orders[i].first, *orders[i].second);
    }
  } else {
    for (; iter != source.end(); ++iter) {
      // 如果是原始请求缓存的话，不需要做额外条件检查
      if (nullptr != with_view && !is_source_cache) {
        if (!check_order_ticket_match<atfw::util::nostd::remove_cvref_t<Key>>(
                now, price_mode, iter->second, &with_view->view_key.get_label_view().get_search_rule())) {
          continue;
        }
      } else if (!check_order_ticket_match<atfw::util::nostd::remove_cvref_t<Key>>(now, price_mode, iter->second,
                                                                                   nullptr)) {
        continue;
      }

      if (static_cast<size_t>(output.orders.size()) >= count) {
        more_data = true;
        break;
      }

      output.orders.insert_or_assign(iter->first, iter->second);
    }
  }

  return more_data;
}

static void internal_select_basic_recommend_response(
    rpc::context& /*ctx*/, uint64_t group_id, const atfw::trade::DTradeRecommendOrderTicketRule& rules,
    global_order_ticket_recommend_result_group& output,
    const atfw::util::memory::strong_rc_ptr<global_search_cache_manager::recommend_order_ticket_view_cache>&
        current_cache,
    const atfw::util::memory::strong_rc_ptr<global_search_cache_manager::recommend_order_ticket_view_cache>&
        zero_page_cache,
    size_t count, const global_search_cache_manager::area_product_view_key_with_group* with_view,
    gsl::string_view group_name) {
  if (count <= 0) {
    return;
  }

  if (current_cache && current_cache->loaded) {
    atfw::trade::EnTradePriceMode price_mode = PROJECT_NAMESPACE_ID::EN_TRADE_PRICE_MODE_CURRENT;
    if (nullptr != with_view) {
      price_mode = with_view->view_key.get_label_view().get_search_rule().price_mode();
    }

    bool trancate_data = false;
    if (current_cache->response) {
      trancate_data = internal_append_recommend_response(output, price_mode, current_cache->response->basic_orders,
                                                         count, with_view, internal_recommend_reorder::kNone);
    }
    if (current_cache->more_data || trancate_data) {
      output.more_data = true;
    }
    LOCAL_DEBUG_LOG(
        "SEARCH_CACHE Recommend order_ticket group_id {}, area_code {}, market_id {}, order_type "
        "{} kind {} exact {} order tickets from source with {} order tickets(basic)",
        group_id, rules.area_code(), rules.trade_market_id(), rules.order_ticket_type(), group_name,
        output.orders.size(), current_cache->response ? current_cache->response->basic_orders.size() : 0);
    return;
  }

  if (current_cache->is_zero_page_cache) {
    // 上方的current_cache就是zero_page_cache，跳过下方的zero_page_cache判断
    return;
  }

  if (zero_page_cache && zero_page_cache->loaded) {
    atfw::trade::EnTradePriceMode price_mode = PROJECT_NAMESPACE_ID::EN_TRADE_PRICE_MODE_CURRENT;
    if (nullptr != with_view) {
      price_mode = with_view->view_key.get_label_view().get_search_rule().price_mode();
    }

    bool trancate_data = false;
    if (zero_page_cache->response) {
      trancate_data =
          internal_append_recommend_response(output, price_mode, zero_page_cache->response->basic_orders, count,
                                             // 过滤规则要用非零页规则
                                             with_view, internal_recommend_reorder::kNone, false);
    }
    if (zero_page_cache->more_data || trancate_data) {
      output.more_data = true;
    }

    LOCAL_DEBUG_LOG(
        "SEARCH_CACHE Recommend order_ticket - group_id: {}, area_code: {}, market_id: {}, order_type: "
        "{}, kind: {}, exact {} order tickets from source with {} order tickets(zero page)",
        group_id, rules.area_code(), rules.trade_market_id(), rules.order_ticket_type(), group_name,
        output.orders.size(), zero_page_cache->response ? zero_page_cache->response->basic_orders.size() : 0);
  }
}

// 缓存融合
static void combine_existed_caches_hot_sale(const atfw::trade::DTradeRecommendProductRule& query,
                                            global_query_product_combine_existed_cache& existed_cache) {
  if (!query.has_hot_sale_rule() && query.hot_sale_rule().count() <= 0) {
    return;
  }

  int32_t cache_count = 0;
  atfw::trade_api::product_index_hot_sale_key search_bound = atfw::trade_api::product_index_hot_sale_key::min();

  if (query.hot_sale_rule().has_filter_rule() && query.hot_sale_rule().filter_rule().has_bound()) {
    assign_query_product_key(search_bound, query.hot_sale_rule().filter_rule().bound());
  }

  // 先计数所有分组内有效数据
  for (auto& group_cache : existed_cache.existed_groups) {
    if (cache_count >= query.hot_sale_rule().count()) {
      break;
    }

    if (!group_cache.second.select_cache_hot_sale) {
      continue;
    }
    if (!group_cache.second.select_cache_hot_sale->response) {
      continue;
    }

    auto& index_data = group_cache.second.select_cache_hot_sale->response->index_data;
    auto iter_begin = index_data.lower_bound(search_bound);
    if (iter_begin == index_data.end()) {
      continue;
    }
    if (iter_begin->first == search_bound) {
      ++iter_begin;
      if (iter_begin == index_data.end()) {
        continue;
      }
    }

    // 计数到共享最大值
    while (iter_begin != index_data.end()) {
      if (existed_cache.limit_max_bound_hot_sale < iter_begin->first) {
        break;
      }
      ++iter_begin;
      ++cache_count;
    }
  }

  // 如果有效数据不够，则有search_bound不同且有more_data的分组要重新拉取，不能直接使用
  if (cache_count < query.hot_sale_rule().count()) {
    for (auto& group_cache : existed_cache.existed_groups) {
      if (!group_cache.second.select_cache_hot_sale) {
        continue;
      }

      if (!group_cache.second.select_cache_hot_sale->loaded ||
          (group_cache.second.select_cache_hot_sale->more_data &&
           group_cache.second.select_cache_hot_sale->bound_key != search_bound)) {
        group_cache.second.select_cache_hot_sale.reset();

#if TRADE_SEARCH_DEBUG_QUERY_PRODUCT
        FWLOGDEBUG(
            "[OWenT DEBUG]: Hot sale - group {}, area_code {}, market_id {}, search_bound: {},{},{} - cache "
            "count "
            "not enough and drop cache",
            group_cache.first, query.area_code(), query.trade_market_id(), search_bound.has_order,
            search_bound.deal_count, search_bound.product_id);
#endif
      }
    }
  }
}

static void combine_existed_caches_wear_part(const atfw::trade::DTradeIndexRarityWearingTypeSearchRule& query,
                                             global_query_product_combine_existed_cache& existed_cache) {
  if (query.count() <= 0 || query.wearing_type_size() == 0) {
    return;
  }

  atfw::trade_api::product_index_custom_index_key search_bound = atfw::trade_api::product_index_custom_index_key::min();
  if (query.has_filter_rule() && query.filter_rule().has_bound()) {
    assign_query_product_key(search_bound, query.filter_rule().bound());
  }

  // 先计数所有分组内有效数据
  for (auto& wearing_type : query.wearing_type()) {
    global_search_cache_manager::query_product_custom_index_map_key wear_part_key =
        global_search_cache_manager::make_product_wear_part_map_key(
            static_cast<PROJECT_NAMESPACE_ID::EnItemWearPart>(wearing_type), query.min_rarity(), query.max_rarity());

    int32_t cache_count = 0;
    for (auto& group_cache : existed_cache.existed_groups) {
      if (cache_count >= query.count()) {
        break;
      }

      auto iter_wear_part_cache = group_cache.second.select_cache_wear_part.find(wear_part_key);
      if (iter_wear_part_cache == group_cache.second.select_cache_wear_part.end()) {
        continue;
      }

      if (!iter_wear_part_cache->second) {
        continue;
      }
      if (!iter_wear_part_cache->second->response) {
        continue;
      }

      auto& index_data = iter_wear_part_cache->second->response->index_data;
      auto iter_begin = index_data.lower_bound(search_bound);
      if (iter_begin == index_data.end()) {
        continue;
      }
      if (iter_begin->first == search_bound) {
        ++iter_begin;
        if (iter_begin == index_data.end()) {
          continue;
        }
      }

      auto iter_limit_max_bound = existed_cache.limit_max_bound_wear_part.find(iter_wear_part_cache->first);
      // 计数到共享最大值
      while (iter_begin != index_data.end()) {
        if (iter_limit_max_bound != existed_cache.limit_max_bound_wear_part.end()) {
          if (iter_limit_max_bound->second < iter_begin->first) {
            break;
          }
        }
        ++iter_begin;
        ++cache_count;
      }
    }

    // 如果有效数据不够，则有search_bound不同且有more_data的分组要重新拉取，不能直接使用
    if (cache_count < query.count()) {
      for (auto& group_cache : existed_cache.existed_groups) {
        auto iter_wear_part_cache = group_cache.second.select_cache_wear_part.find(wear_part_key);
        if (iter_wear_part_cache == group_cache.second.select_cache_wear_part.end()) {
          continue;
        }

        if (!iter_wear_part_cache->second) {
          continue;
        }

        if (!iter_wear_part_cache->second->loaded ||
            (iter_wear_part_cache->second->more_data && iter_wear_part_cache->second->bound_key != search_bound)) {
          iter_wear_part_cache->second.reset();
        }
      }
    }
  }
}

static void combine_existed_caches_gear_sub_type(const atfw::trade::DTradeIndexRarityGearSubTypeSearchRule& query,
                                                 global_query_product_combine_existed_cache& existed_cache) {
  if (query.count() <= 0 || query.gear_sub_type_size() == 0) {
    return;
  }

  atfw::trade_api::product_index_gear_sub_type_key search_bound =
      atfw::trade_api::product_index_gear_sub_type_key::min();
  if (query.has_filter_rule() && query.filter_rule().has_bound()) {
    assign_query_product_key(search_bound, query.filter_rule().bound());
  }

  // 先计数所有分组内有效数据
  for (auto& gear_sub_type : query.gear_sub_type()) {
    global_search_cache_manager::query_product_gear_sub_type_map_key gear_sub_type_key =
        global_search_cache_manager::make_product_gear_sub_type_map_key(
            static_cast<PROJECT_NAMESPACE_ID::EnGearEquipSubType>(gear_sub_type), query.min_rarity(),
            query.max_rarity());

    int32_t cache_count = 0;
    for (auto& group_cache : existed_cache.existed_groups) {
      if (cache_count >= query.count()) {
        break;
      }

      auto iter_gear_sub_type_cache = group_cache.second.select_cache_gear_sub_type.find(gear_sub_type_key);
      if (iter_gear_sub_type_cache == group_cache.second.select_cache_gear_sub_type.end()) {
        continue;
      }

      if (!iter_gear_sub_type_cache->second) {
        continue;
      }
      if (!iter_gear_sub_type_cache->second->response) {
        continue;
      }

      auto& index_data = iter_gear_sub_type_cache->second->response->index_data;
      auto iter_begin = index_data.lower_bound(search_bound);
      if (iter_begin == index_data.end()) {
        continue;
      }
      if (iter_begin->first == search_bound) {
        ++iter_begin;
        if (iter_begin == index_data.end()) {
          continue;
        }
      }

      auto iter_limit_max_bound = existed_cache.limit_max_bound_gear_sub_type.find(iter_gear_sub_type_cache->first);
      // 计数到共享最大值
      while (iter_begin != index_data.end()) {
        if (iter_limit_max_bound != existed_cache.limit_max_bound_gear_sub_type.end()) {
          if (iter_limit_max_bound->second < iter_begin->first) {
            break;
          }
        }
        ++iter_begin;
        ++cache_count;
      }
    }

    // 如果有效数据不够，则有search_bound不同且有more_data的分组要重新拉取，不能直接使用
    if (cache_count < query.count()) {
      for (auto& group_cache : existed_cache.existed_groups) {
        auto iter_gear_sub_type_cache = group_cache.second.select_cache_gear_sub_type.find(gear_sub_type_key);
        if (iter_gear_sub_type_cache == group_cache.second.select_cache_gear_sub_type.end()) {
          continue;
        }

        if (!iter_gear_sub_type_cache->second) {
          continue;
        }

        if (!iter_gear_sub_type_cache->second->loaded ||
            (iter_gear_sub_type_cache->second->more_data &&
             iter_gear_sub_type_cache->second->bound_key != search_bound)) {
          iter_gear_sub_type_cache->second.reset();
        }
      }
    }
  }
}

static void combine_existed_caches_custom_search(const atfw::trade::DTradeRecommendProductRule& query,
                                                 global_query_product_combine_existed_cache& existed_cache) {
  if (!query.has_custom_search_rule() || query.custom_search_rule().count() <= 0) {
    return;
  }

  int32_t cache_count = 0;
  atfw::trade_api::product_index_search_key search_bound = atfw::trade_api::product_index_search_key::min();
  if (query.custom_search_rule().has_filter_rule() && query.custom_search_rule().filter_rule().has_bound()) {
    assign_query_product_key(search_bound, query.custom_search_rule().filter_rule().bound());
  }

  // 先计数所有分组内有效数据
  for (auto& group_cache : existed_cache.existed_groups) {
    if (cache_count >= query.custom_search_rule().count()) {
      break;
    }

    if (!group_cache.second.select_cache_custom_search) {
      continue;
    }
    if (!group_cache.second.select_cache_custom_search->response) {
      continue;
    }

    auto& index_data = group_cache.second.select_cache_custom_search->response->index_data;
    auto iter_begin = index_data.lower_bound(search_bound);
    if (iter_begin == index_data.end()) {
      continue;
    }
    if (iter_begin->first == search_bound) {
      ++iter_begin;
      if (iter_begin == index_data.end()) {
        continue;
      }
    }

    // 计数到共享最大值
    while (iter_begin != index_data.end()) {
      if (existed_cache.limit_max_bound_custom_search < iter_begin->first) {
        break;
      }
      ++iter_begin;
      ++cache_count;
    }
  }

  // 如果有效数据不够，则有search_bound不同且有more_data的分组要重新拉取，不能直接使用
  if (cache_count < query.custom_search_rule().count()) {
    for (auto& group_cache : existed_cache.existed_groups) {
      if (!group_cache.second.select_cache_custom_search) {
        continue;
      }

      if (!group_cache.second.select_cache_custom_search->loaded ||
          (group_cache.second.select_cache_custom_search->more_data &&
           group_cache.second.select_cache_custom_search->bound_key != search_bound)) {
        group_cache.second.select_cache_custom_search.reset();

#if TRADE_SEARCH_DEBUG_QUERY_PRODUCT
        FWLOGDEBUG(
            "[OWenT DEBUG]: Custom search - group {}, area_code {}, market_id {}, search_bound: {},{},{},{},{} - "
            "cache "
            "count "
            "not enough and drop cache",
            group_cache.first, query.area_code(), query.trade_market_id(), search_bound.has_order, search_bound.rarity,
            search_bound.search_order, search_bound.recommend_score, search_bound.product_id);
#endif
      }
    }
  }
}

static void combine_existed_caches_career_rarity_price(
    const atfw::trade::DTradeIndexCareerRarityAffixGearsetPriceRule& query,
    global_query_product_combine_existed_cache& existed_cache) {
  // 职业稀有度低价，没有数量的概念，也不需要search_bound，缓存有数据就复用
  global_search_cache_manager::query_rarity_key key{query.career(), query.rarity()};
  for (auto& group_cache : existed_cache.existed_groups) {
    auto iter = group_cache.second.select_cache_career_rarity_price.find(key);
    if (iter == group_cache.second.select_cache_career_rarity_price.end()) {
      continue;
    }
    if (!iter->second) {
      continue;
    }
    if (!iter->second->response) {
      iter->second.reset();
      continue;
    }
    if (!iter->second->loaded) {
      iter->second.reset();
    }
  }
}

template <class Key, class Value>
static void combine_existed_caches_reset_max_bound(
    Key& limit_bound, const global_search_cache_manager::query_product_view_cache<Key, Value>& cache) {
  if (!cache.more_data) {
    return;
  }
  if (!cache.response) {
    return;
  }
  if (cache.response->index_data.empty()) {
    return;
  }

  limit_bound = cache.response->index_data.rbegin()->first;
}

template <class Key, class BoundValue, class CacheValue, class Hasher>
static void combine_existed_caches_reset_max_bound(
    atfw::memory::stl::unordered_map<Key, BoundValue, Hasher>& limit_bound,
    const atfw::memory::stl::unordered_map<Key, atfw::util::memory::strong_rc_ptr<CacheValue>, Hasher>& cache_map) {
  for (auto& kv : cache_map) {
    if (!kv.second) {
      continue;
    }
    if (!kv.second->more_data) {
      continue;
    }
    if (!kv.second->response) {
      continue;
    }
    if (kv.second->response->index_data.empty()) {
      continue;
    }

    auto iter_limit = limit_bound.find(kv.first);
    if (iter_limit == limit_bound.end()) {
      limit_bound[kv.first] = kv.second->response->index_data.rbegin()->first;
    } else {
      if (kv.second->response->index_data.rbegin()->first < iter_limit->second) {
        iter_limit->second = kv.second->response->index_data.rbegin()->first;
      }
    }
  }
}

static void combine_existed_caches_reset_max_bound(global_query_product_combine_existed_cache& existed_cache) {
  for (auto& group_data : existed_cache.existed_groups) {
    // 热销
    if (group_data.second.select_cache_hot_sale) {
      combine_existed_caches_reset_max_bound(existed_cache.limit_max_bound_hot_sale,
                                             *group_data.second.select_cache_hot_sale);
    }

    // 穿戴位置
    combine_existed_caches_reset_max_bound(existed_cache.limit_max_bound_wear_part,
                                           group_data.second.select_cache_wear_part);

    // 装备类型
    combine_existed_caches_reset_max_bound(existed_cache.limit_max_bound_gear_sub_type,
                                           group_data.second.select_cache_gear_sub_type);

    // 自定义搜索
    if (group_data.second.select_cache_custom_search) {
      combine_existed_caches_reset_max_bound(existed_cache.limit_max_bound_custom_search,
                                             *group_data.second.select_cache_custom_search);
    }
  }
}

static void combine_existed_caches(const atfw::trade::DTradeRecommendProductRule& query,
                                   global_query_product_combine_existed_cache& existed_cache) {
  // 合并搜索边界
  combine_existed_caches_reset_max_bound(existed_cache);

  // 热销
  combine_existed_caches_hot_sale(query, existed_cache);

  // 穿戴位置
  if (query.has_rarity_wear_part_rule()) {
    combine_existed_caches_wear_part(query.rarity_wear_part_rule(), existed_cache);
  }
  // 装备类型
  for (auto& batch_query : query.batch_rarity_wear_part_rule()) {
    combine_existed_caches_wear_part(batch_query, existed_cache);
  }

  for (auto& batch_query : query.batch_rarity_gear_sub_type_rule()) {
    combine_existed_caches_gear_sub_type(batch_query, existed_cache);
  }

  // 自定义搜索
  combine_existed_caches_custom_search(query, existed_cache);

  // 职业稀有度低价
  for (auto& batch_query : query.batch_career_rarity_price_rule()) {
    combine_existed_caches_career_rarity_price(batch_query, existed_cache);
  }
}

template <class Key, class Value>
static void collect_io_tasks_in_existed_cache(
    std::vector<task_type_trait::task_type>& pending_to_wait_io_tasks,
    const global_search_cache_manager::query_product_view_cache<Key, Value>& cache, bool from_main_slot) {
  if (!task_type_trait::is_exiting(cache.io_task) && (cache.io_task_main_slot || !from_main_slot)) {
    pending_to_wait_io_tasks.push_back(cache.io_task);
  }
}

template <class Key, class CacheValue, class Hasher>
static void collect_io_tasks_in_existed_cache(
    std::vector<task_type_trait::task_type>& pending_to_wait_io_tasks,
    const atfw::memory::stl::unordered_map<Key, atfw::util::memory::strong_rc_ptr<CacheValue>, Hasher>& cache_map,
    bool from_main_slot) {
  for (auto& kv : cache_map) {
    if (!kv.second) {
      continue;
    }
    if (!task_type_trait::is_exiting(kv.second->io_task) && (kv.second->io_task_main_slot || !from_main_slot)) {
      pending_to_wait_io_tasks.push_back(kv.second->io_task);
    }
  }
}

static void collect_io_tasks_in_existed_caches(std::vector<task_type_trait::task_type>& pending_to_wait_io_tasks,
                                               const global_query_product_combine_existed_cache& existed_cache,
                                               bool from_main_slot) {
  pending_to_wait_io_tasks.reserve(64);

  for (auto& group_data : existed_cache.existed_groups) {
    // 热销
    if (group_data.second.select_cache_hot_sale) {
      collect_io_tasks_in_existed_cache(pending_to_wait_io_tasks, *group_data.second.select_cache_hot_sale,
                                        from_main_slot);
    }

    // 穿戴位置
    collect_io_tasks_in_existed_cache(pending_to_wait_io_tasks, group_data.second.select_cache_wear_part,
                                      from_main_slot);

    // 装备类型
    collect_io_tasks_in_existed_cache(pending_to_wait_io_tasks, group_data.second.select_cache_gear_sub_type,
                                      from_main_slot);

    // 自定义搜索
    if (group_data.second.select_cache_custom_search) {
      collect_io_tasks_in_existed_cache(pending_to_wait_io_tasks, *group_data.second.select_cache_custom_search,
                                        from_main_slot);
    }

    // 职业稀有度最低价
    collect_io_tasks_in_existed_cache(pending_to_wait_io_tasks, group_data.second.select_cache_career_rarity_price,
                                      from_main_slot);
  }
}

static void combine_existed_caches_reset_max_bound(global_query_standard_price_combine_existed_cache& existed_cache) {
  for (auto& group_data : existed_cache.existed_groups) {
    // 基准价数据合并
    for (auto& data_pair : group_data.second.select_cache_standard_price) {
      if (!data_pair.second) {
        continue;
      }

      if (!data_pair.second->more_data) {
        continue;
      }

      if (!data_pair.second->response) {
        continue;
      }

      if (data_pair.second->response->index_data.empty()) {
        continue;
      }

      auto iter_limit_max = existed_cache.limit_max_bound_standard_price.find(data_pair.first);
      if (iter_limit_max == existed_cache.limit_max_bound_standard_price.end()) {
        existed_cache.limit_max_bound_standard_price[data_pair.first] =
            data_pair.second->response->index_data.rbegin()->first;
      } else if (iter_limit_max->second > data_pair.second->response->index_data.rbegin()->first) {
        iter_limit_max->second = data_pair.second->response->index_data.rbegin()->first;
      }
    }
  }
}

static void combine_existed_caches_standard_price(const atfw::trade::DTradeIndexSearchStandardPriceRule& query,
                                                  global_query_standard_price_combine_existed_cache& existed_cache) {
  if (query.count() <= 0) {
    return;
  }

  for (auto& group_cache : existed_cache.existed_groups) {
    auto iter_group = group_cache.second.select_cache_standard_price.find(query.callback_sequence());
    if (iter_group == group_cache.second.select_cache_standard_price.end()) {
      continue;
    }

    if (!iter_group->second) {
      continue;
    }

    // SP拉取暂不支持翻页,不用判定 more_data 和 search_bound
    if (!iter_group->second->loaded) {
      iter_group->second.reset();
    }
  }
}

static void combine_existed_caches(const atfw::trade::DTradeBatchQueryStandardPriceRule& query,
                                   global_query_standard_price_combine_existed_cache& existed_cache) {
  // 合并搜索边界
  combine_existed_caches_reset_max_bound(existed_cache);

  // 基准价数据合并
  for (auto& query_standard_price_rule : query.batch_query_standard_price_rule()) {
    combine_existed_caches_standard_price(query_standard_price_rule, existed_cache);
  }
}

static void collect_io_tasks_in_existed_caches(std::vector<task_type_trait::task_type>& pending_to_wait_io_tasks,
                                               const global_query_standard_price_combine_existed_cache& existed_cache,
                                               bool from_main_slot) {
  pending_to_wait_io_tasks.reserve(64);

  for (auto& group_data : existed_cache.existed_groups) {
    for (auto& cache : group_data.second.select_cache_standard_price) {
      if (!cache.second) {
        continue;
      }
      if (!task_type_trait::is_exiting(cache.second->io_task) && (cache.second->io_task_main_slot || !from_main_slot)) {
        pending_to_wait_io_tasks.push_back(cache.second->io_task);
      }
    }
  }
}

atfw::trade::DTradeIndexRarityWearingTypeSearchRule* mutable_recommend_wear_part_for_rarity_range(
    atfw::trade::DTradeRecommendProductRule& request,
    const global_search_cache_manager::query_product_custom_index_map_key& wear_part_key) {
  int32_t min_rarity = global_search_cache_manager::get_min_rarity(wear_part_key);
  int32_t max_rarity = global_search_cache_manager::get_max_rarity(wear_part_key);
  atfw::trade::DTradeIndexRarityWearingTypeSearchRule* ret = nullptr;
  for (int i = 0; i < request.batch_rarity_wear_part_rule_size(); ++i) {
    ret = request.mutable_batch_rarity_wear_part_rule(i);
    if (nullptr == ret) {
      continue;
    }
    if (min_rarity == ret->min_rarity() && max_rarity == ret->max_rarity()) {
      return ret;
    }
  }

  ret = request.add_batch_rarity_wear_part_rule();
  ret->set_min_rarity(min_rarity);
  ret->set_max_rarity(max_rarity);
  return ret;
}

atfw::trade::DTradeIndexRarityGearSubTypeSearchRule* mutable_recommend_gear_sub_type_for_rarity_range(
    atfw::trade::DTradeRecommendProductRule& request,
    const global_search_cache_manager::query_product_gear_sub_type_map_key& gear_sub_type_key) {
  int32_t min_rarity = global_search_cache_manager::get_min_rarity(gear_sub_type_key);
  int32_t max_rarity = global_search_cache_manager::get_max_rarity(gear_sub_type_key);
  atfw::trade::DTradeIndexRarityGearSubTypeSearchRule* ret = nullptr;
  for (int i = 0; i < request.batch_rarity_gear_sub_type_rule_size(); ++i) {
    ret = request.mutable_batch_rarity_gear_sub_type_rule(i);
    if (nullptr == ret) {
      continue;
    }
    if (min_rarity == ret->min_rarity() && max_rarity == ret->max_rarity()) {
      return ret;
    }
  }

  ret = request.add_batch_rarity_gear_sub_type_rule();
  ret->set_min_rarity(min_rarity);
  ret->set_max_rarity(max_rarity);
  return ret;
}
}  // namespace

struct global_search_cache_manager_internal_utility {
  ATFW_EXPLICIT_NODISCARD_ATTR static rpc::result_void_type internal_fetch_product_query_cache_wear_part_response(
      rpc::context& ctx, global_search_cache_manager& mgr, global_query_product_group_cache& group_cache) {
    using query_product_view_cache_wear_part_map = atfw::memory::stl::unordered_map<
        global_search_cache_manager::query_product_custom_index_map_key,
        atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache_wear_part>,
        global_search_cache_manager::query_product_wear_part_map_hasher>;

    for (auto& wear_part_data : group_cache.wear_part_cache) {
      if (!wear_part_data.second.cache) {
        continue;
      }

      auto query_iter = group_cache.wear_part_query_rule.find(mgr.make_product_rarity_map_key(wear_part_data.first));
      if (query_iter == group_cache.wear_part_query_rule.end()) {
        continue;
      }
      if (query_iter->second.empty()) {
        continue;
      }
      auto wear_part_iter = query_iter->second.find(mgr.get_wear_part(wear_part_data.first));
      if (wear_part_iter == query_iter->second.end()) {
        continue;
      }
      if (wear_part_iter->second == nullptr) {
        continue;
      }
      query_product_view_cache_wear_part_map one_cache_set;
      one_cache_set[wear_part_data.first] = wear_part_data.second.cache;

      int result = RPC_AWAIT_CODE_RESULT(mgr.internal_fetch_product_query_cache_wear_part(
          ctx, group_cache, *wear_part_iter->second, false, one_cache_set, nullptr));
      if (result < 0) {
        FWLOGERROR("Fetch query cache failed, result: {}({})", result, protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
    }

    RPC_RETURN_VOID;
  }

  ATFW_EXPLICIT_NODISCARD_ATTR static rpc::result_void_type internal_fetch_product_query_cache_gear_sub_type_response(
      rpc::context& ctx, global_search_cache_manager& mgr, global_query_product_group_cache& group_cache) {
    using query_product_view_cache_gear_sub_type_map = atfw::memory::stl::unordered_map<
        global_search_cache_manager::query_product_gear_sub_type_map_key,
        atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache_gear_sub_type>,
        global_search_cache_manager::query_product_gear_sub_type_map_hasher>;

    for (auto& gear_sub_type_data : group_cache.gear_sub_type_cache) {
      if (!gear_sub_type_data.second.cache) {
        continue;
      }

      auto query_iter =
          group_cache.gear_sub_type_query_rule.find(mgr.make_product_rarity_map_key(gear_sub_type_data.first));
      if (query_iter == group_cache.gear_sub_type_query_rule.end()) {
        continue;
      }
      if (query_iter->second.empty()) {
        continue;
      }
      auto gear_sub_type_iter = query_iter->second.find(mgr.get_gear_sub_type(gear_sub_type_data.first));
      if (gear_sub_type_iter == query_iter->second.end()) {
        continue;
      }
      if (gear_sub_type_iter->second == nullptr) {
        continue;
      }
      query_product_view_cache_gear_sub_type_map one_cache_set;
      one_cache_set[gear_sub_type_data.first] = gear_sub_type_data.second.cache;

      int result = RPC_AWAIT_CODE_RESULT(mgr.internal_fetch_product_query_cache_gear_sub_type(
          ctx, group_cache, *gear_sub_type_iter->second, false, one_cache_set, nullptr));
      if (result < 0) {
        FWLOGERROR("Fetch query cache failed, result: {}({})", result, protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
    }

    RPC_RETURN_VOID;
  }

  ATFW_EXPLICIT_NODISCARD_ATTR static rpc::result_void_type
  internal_fetch_product_query_cache_career_rarity_price_response(rpc::context& ctx, global_search_cache_manager& mgr,
                                                                  global_query_product_group_cache& group_cache) {
    LOCAL_DEBUG_LOG("CAREER_RARITY_AFFIX group_id {} career_rarity_price_cache size {}", group_cache.group_id,
                    group_cache.career_rarity_price_cache.size());
    for (auto& career_rarity_price_data : group_cache.career_rarity_price_cache) {
      if (!career_rarity_price_data.second.cache) {
        continue;
      }

      auto query_iter = group_cache.career_rarity_price_query_rule.find(career_rarity_price_data.first);
      if (query_iter == group_cache.career_rarity_price_query_rule.end()) {
        continue;
      }
      if (!query_iter->second) {
        continue;
      }

      int result = RPC_AWAIT_CODE_RESULT(mgr.internal_fetch_product_query_cache_career_rarity_price(
          ctx, group_cache, *query_iter->second, false, career_rarity_price_data.second.cache, nullptr));
      if (result < 0) {
        FWLOGERROR("CAREER_RARITY_AFFIX Fetch query cache failed, result: {}({})", result,
                   protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
    }

    RPC_RETURN_VOID;
  }

  ATFW_EXPLICIT_NODISCARD_ATTR static rpc::result_void_type internal_fetch_standard_price_query_cache(
      rpc::context& ctx, global_search_cache_manager& mgr, global_query_standard_price_group_cache& group_cache,
      bool from_main_slot) {
#if defined(PROJECT_TRADE_DEBUG_VERBOSE) && PROJECT_TRADE_DEBUG_VERBOSE
    size_t total_count = 0;
#endif
    for (auto& standard_price_data : group_cache.standard_price_cache) {
      if (!standard_price_data.second) {
        continue;
      }

#if defined(PROJECT_TRADE_DEBUG_VERBOSE) && PROJECT_TRADE_DEBUG_VERBOSE
      if (standard_price_data.second->response) {
        total_count += static_cast<size_t>(standard_price_data.second->response->index_data.size());
      }
#endif

      auto query_iter = group_cache.query_standard_price_rule.find(standard_price_data.first);
      if (query_iter == group_cache.query_standard_price_rule.end()) {
        continue;
      }
      if (nullptr == query_iter->second.rule) {
        continue;
      }

      int result = RPC_AWAIT_CODE_RESULT(mgr.internal_fetch_standard_price_query_cache(
          ctx, group_cache, *query_iter->second.rule, from_main_slot, standard_price_data.second, nullptr));
      if (result < 0) {
        FWLOGERROR("STANDARD_PRICE Fetch query cache failed, result: {}({})", result,
                   protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
    }

    LOCAL_DEBUG_LOG("STANDARD_PRICE group_id {} callback sequence size {}, response standard price size {}",
                    group_cache.group_id, group_cache.standard_price_cache.size(), total_count);

    RPC_RETURN_VOID;
  }
};

global_search_cache_manager::area_product_view_key_with_group::area_product_view_key_with_group(
    uint64_t gid, const atfw::trade_api::area_product_view_key& input)
    : group_id(gid), view_key(input) {}

global_search_cache_manager::area_product_view_key_with_group::area_product_view_key_with_group(
    uint64_t gid, atfw::trade_api::area_product_view_key&& input)
    : group_id(gid), view_key(std::move(input)) {}

size_t global_search_cache_manager::area_product_view_key_with_group::hash_type::operator()(
    const area_product_view_key_with_group& input) const noexcept {
  return hash_combine(std::hash<uint64_t>()(input.group_id),
                      atfw::trade_api::area_product_view_key::hash_type()(input.view_key));
}

size_t global_search_cache_manager::area_product_view_key_with_group::ignore_bound_hash_type::operator()(
    const area_product_view_key_with_group& input) const noexcept {
  return hash_combine(std::hash<uint64_t>()(input.group_id),
                      atfw::trade_api::area_product_view_key::ignore_bound_hash_type()(input.view_key));
}

size_t global_search_cache_manager::area_product_view_key_with_group::equal_type::operator()(
    const area_product_view_key_with_group& l, const area_product_view_key_with_group& r) const noexcept {
  if (l.group_id != r.group_id) {
    return false;
  }

  return atfw::trade_api::area_product_view_key::equal_type()(l.view_key, r.view_key);
}

size_t global_search_cache_manager::area_product_view_key_with_group::ignore_bound_equal_type::operator()(
    const area_product_view_key_with_group& l, const area_product_view_key_with_group& r) const noexcept {
  if (l.group_id != r.group_id) {
    return false;
  }

  return atfw::trade_api::area_product_view_key::ignore_bound_equal_type()(l.view_key, r.view_key);
}

const atfw::trade::DTradeOrderTicketSearchBound&
global_search_cache_manager::area_product_view_key_with_group::get_bound_exclude() const noexcept {
  return view_key.get_bound_exclude();
}

global_search_cache_manager::global_search_cache_manager()
    : need_cleanup_index_groups_{false},
      next_leak_checking_timepoint_(std::chrono::system_clock::from_time_t(0)),
      need_rebuild_tradesvr_order_recommend_groups_{true},
      need_rebuild_tradesvr_order_search_groups_{true},
      last_second_clear_timepoint_{0},
      last_minute_clear_timepoint_{0} {
  init_stats_group(stats_search_);
  init_stats_group(stats_recommend_order_ticket_);
  init_stats_group(stats_query_product_);
  init_stats_group(stats_order_);
  init_stats_group(stats_product_);
  init_stats_group(stats_standard_price_);

  stats_page_zero_cache_hit_count_sum_.store(0, std::memory_order_release);
  stats_page_zero_cache_miss_count_sum_.store(0, std::memory_order_release);

  lru_cache_order_detail_count_second_count_.store(0, std::memory_order_release);
  lru_cache_order_detail_count_minute_count_.store(0, std::memory_order_release);
}

global_search_cache_manager::~global_search_cache_manager() {}

void global_search_cache_manager::ready() {
  setup_metrics();

  std::shared_ptr<tsf4g_migrate_tbuspp> tbuspp_mod = tsf4g_migrate_get_tbupp_handle();
  if (!tbuspp_mod) {
    FWLOGERROR("tbuspp module not found");
    return;
  }

  if (!tbuspp_mod->get_connector()) {
    FWLOGERROR("tbuspp connector not found");
    return;
  }

  tbuspp_mod->get_connector()->add_listener_on_bind(
      [](const tsf4g_migrate_tbuspp_ins_t&, const atapp::etcd_discovery_node& discovery) {
        if (global_search_cache_manager::is_instance_destroyed()) {
          return;
        }

        if (atframe::component::logic_service_type::EN_LST_TRADESVR_ORDER == discovery.get_discovery_info().type_id()) {
          global_search_cache_manager::me()->need_rebuild_tradesvr_order_recommend_groups_ = true;
          global_search_cache_manager::me()->need_rebuild_tradesvr_order_search_groups_ = true;
        }
      });

  tbuspp_mod->get_connector()->add_listener_on_unbind(
      [](const tsf4g_migrate_tbuspp_ins_t&, const atapp::etcd_discovery_node& discovery) {
        if (global_search_cache_manager::is_instance_destroyed()) {
          return;
        }

        if (atframe::component::logic_service_type::EN_LST_TRADESVR_ORDER == discovery.get_discovery_info().type_id()) {
          global_search_cache_manager::me()->need_rebuild_tradesvr_order_recommend_groups_ = true;
          global_search_cache_manager::me()->need_rebuild_tradesvr_order_search_groups_ = true;
        }
      });

  tbuspp_mod->get_connector()->add_listener_on_update(
      [](const tsf4g_migrate_tbuspp_ins_t&, const atapp::etcd_discovery_node& discovery) {
        if (global_search_cache_manager::is_instance_destroyed()) {
          return;
        }

        if (atframe::component::logic_service_type::EN_LST_TRADESVR_ORDER == discovery.get_discovery_info().type_id()) {
          global_search_cache_manager::me()->need_rebuild_tradesvr_order_recommend_groups_ = true;
          global_search_cache_manager::me()->need_rebuild_tradesvr_order_search_groups_ = true;
        }
      });
}

int global_search_cache_manager::reload() {
  need_cleanup_index_groups_ = true;
  need_rebuild_tradesvr_order_recommend_groups_ = true;
  need_rebuild_tradesvr_order_search_groups_ = true;
  market_id_anchoring_base_rate_map_.clear();
  market_id_gear_sub_type_anchoring_rate_map_.clear();
  return 0;
}

static void set_index_leak_oss_log_internal(const int32_t area_code, const int32_t market_id, const int32_t product_id,
                                            const int32_t group_id, const int32_t pool_id, const int32_t order_type,
                                            std::string index_name, std::string reason) {
  rpc::context ctx{rpc::context::create_without_task()};
  rpc::context::message_holder<tdr2pb::oss::TradeCommonIndexLeak> oss_log{ctx};

  oss_log->set_areaid(area_code);
  oss_log->set_marketid(market_id);
  oss_log->set_productid(product_id);
  oss_log->set_groupid(group_id);
  oss_log->set_poolid(pool_id);
  oss_log->set_type(order_type);
  oss_log->set_indexname(index_name);
  oss_log->set_leakreason(reason);

  telemetry_oss_player_information user;
  telemetry::oss::send_tradecommonindexleak(ctx, user, std::move(*oss_log));
}

static void send_index_leak_oss_log_price_pool(rpc::context& ctx, const int32_t area_code, const int32_t market_id,
                                               const int32_t group_id, const int32_t order_type, std::string index_name,
                                               std::string reason) {
  set_index_leak_oss_log_internal(area_code, market_id, 0, group_id, 0, order_type, index_name, reason);
  rpc::telemetry::opentelemetry_utility::attribute_pair_type attributes[] = {
      {"area_code", area_code}, {"market_id", market_id}, {"group_id", group_id}, {"order_type", order_type}};
  rpc::telemetry::opentelemetry_utility::send_notification_event(ctx, rpc::telemetry::notification_domain::kWarning,
                                                                 kOrderSearchIndexTelemetryCheckLeakEventName,
                                                                 index_name, attributes);
}

static global_search_cache_manager::area_market_order_type_product_key get_area_market_order_type_key(
    const atfw::trade_api::area_product_view_key& key) {
  return global_search_cache_manager::area_market_order_type_product_key{
      key.get_area_code(), key.get_label_view().get_search_rule().trade_market_id(), key.get_order_type()};
}

static global_search_cache_manager::area_market_order_type_product_key get_area_market_order_type_key(
    const global_search_cache_manager::area_market_order_type_product_key& key) {
  return key;
}

static global_search_cache_manager::area_market_order_type_product_key get_area_market_order_type_key(
    const global_search_cache_manager::query_product_custom_index_map_key& /*key*/) {
  return global_search_cache_manager::area_market_order_type_product_key{0, 0, 0};
}

// static global_search_cache_manager::area_market_order_type_product_key get_area_market_order_type_key(const
// global_search_cache_manager::query_product_gear_sub_type_map_key& /*key*/) {
//   return global_search_cache_manager::area_market_order_type_product_key{0, 0, 0};
// }

template <class Value>
static void clear_invalid_bound(rpc::context& ctx, Value& view_cache, int32_t group_id,
                                global_search_cache_manager::area_market_order_type_product_key key,
                                const std::string& index_name) {
  for (auto iter = view_cache.begin(); iter != view_cache.end();) {
    for (auto bound_iter = iter->second.sort_bound_data.begin(); bound_iter != iter->second.sort_bound_data.end();) {
      if (!bound_iter->second || bound_iter->second->expired_timepoint < atfw::util::time::time_utility::now()) {
        if (key.area_code == 0 || key.trade_market_id == 0) {
          key = get_area_market_order_type_key(iter->first);
        }
        send_index_leak_oss_log_price_pool(ctx, key.area_code, key.trade_market_id, group_id, key.order_ticket_type,
                                           index_name, "");
        bound_iter = iter->second.sort_bound_data.erase(bound_iter);
      } else {
        bound_iter++;
      }
    }
    if (iter->second.sort_bound_data.empty()) {
      iter = view_cache.erase(iter);
    } else {
      iter++;
    }
  }
}
template <class Value>
static void clear_invalid_sub_map(rpc::context& ctx, Value& view_cache, int32_t group_id,
                                  const std::string& index_name) {
  for (auto iter = view_cache.begin(); iter != view_cache.end();) {
    global_search_cache_manager::area_market_order_type_product_key key = get_area_market_order_type_key(iter->first);
    clear_invalid_bound(ctx, iter->second, group_id, key, index_name);
    if (iter->second.empty()) {
      iter = view_cache.erase(iter);
    } else {
      iter++;
    }
  }
}

template <class Value>
static void clear_invalid_standard_price_bound(rpc::context& ctx, Value& view_cache, int32_t group_id,
                                               const std::string& index_name) {
  for (auto iter_standard_price = view_cache.begin(); iter_standard_price != view_cache.end();) {
    if (!iter_standard_price->second.sort_bound_data ||
        iter_standard_price->second.sort_bound_data->expired_timepoint < atfw::util::time::time_utility::now()) {
      global_search_cache_manager::area_market_order_type_product_key key =
          get_area_market_order_type_key(iter_standard_price->first);
      send_index_leak_oss_log_price_pool(ctx, key.area_code, key.trade_market_id, group_id, key.order_ticket_type,
                                         index_name, "");
      iter_standard_price = view_cache.erase(iter_standard_price);
    } else {
      iter_standard_price++;
    }
  }
}

template <class Value>
static void stat_view_index_bound(Value& view_cache, size_t& view_count) {
  for (const auto& cache : view_cache) {
    view_count += static_cast<size_t>(cache.second.sort_bound_data.size());
  }
}

template <class Value>
static void stat_sub_map_count(Value& view_cache, size_t& view_count) {
  for (auto& cache : view_cache) {
    stat_view_index_bound(cache.second, view_count);
  }
}

int global_search_cache_manager::tick() {
  int ret = 0;
  auto now = atfw::util::time::time_utility::now();
  rpc::context ctx{rpc::context::create_without_task()};
  bool update_count = false;
  while (!lru_cache_search_.empty()) {
    if (!lru_cache_search_.front().second) {
      view_key_bound_[lru_cache_search_.front().first].sort_bound_data.erase(
          // TODO(owent): 一口价支持
          lru_cache_search_.front().first.view_key.make_price_bound_key(
              PROJECT_NAMESPACE_ID::EN_TRADE_PRICE_MODE_CURRENT));
      lru_cache_search_.pop_front();
      ++stats_search_.minute.remove_cache_count;
      ++stats_search_.hour.remove_cache_count;
      ++stats_search_.day.remove_cache_count;
      ++stats_search_.sum.remove_cache_count;
      ++ret;
      update_count = true;
      continue;
    }

    if (lru_cache_search_.front().second->expired_timepoint < now) {
      view_key_bound_[lru_cache_search_.front().first].sort_bound_data.erase(
          // TODO(owent): 一口价支持
          lru_cache_search_.front().first.view_key.make_price_bound_key(
              PROJECT_NAMESPACE_ID::EN_TRADE_PRICE_MODE_CURRENT));
      lru_cache_search_.pop_front();
      ++stats_search_.minute.remove_cache_count;
      ++stats_search_.hour.remove_cache_count;
      ++stats_search_.day.remove_cache_count;
      ++stats_search_.sum.remove_cache_count;
      ++ret;
      update_count = true;
    } else {
      break;
    }
  }
  if (update_count) {
    lru_cache_search_count_.store(lru_cache_search_.size(), std::memory_order_release);
  }

  for (uint32_t i = 0; i < static_cast<size_t>(recommend_order_ticket_kind::kMax); ++i) {
    // 带视图的推荐缓存
    auto& lru_cache = lru_cache_recomend_order_ticket_view_[i];
    auto& lower_bound_cache = recommend_order_ticket_lower_bound_view_[i];

    while (!lru_cache.empty()) {
      auto& first_cache = lru_cache.front();

      // 未过期
      if (first_cache.second && first_cache.second->expired_timepoint > now) {
        break;
      }

      do {
        auto iter_no_bound = lower_bound_cache.find(first_cache.first);
        if (iter_no_bound == lower_bound_cache.end()) {
          FWLOGWARNING(
              "Can not find group {}, view_key {} in lru_cache_recomend_order_ticket_lower_bound_view, index mismatch",
              first_cache.first.group_id,
              first_cache.first.view_key.get_label_view().get_search_rule().ShortDebugString());
          break;
        }
        atfw::trade_api::trade_order_ticket_recommend_score_index_key bound =
            atfw::trade_api::trade_order_ticket_recommend_score_index_key::get_invalid_instance();
        if (first_cache.first.view_key.has_bound_exclude()) {
          bound = atfw::trade_api::trade_order_ticket_recommend_score_index_key{
              first_cache.first.view_key.get_bound_exclude()};
        }
        auto iter_bound = iter_no_bound->second.find(bound);
        if (iter_bound == iter_no_bound->second.end()) {
          FWLOGWARNING(
              "Can not find bound ({}, {}, {}, {}) in group {}, view_key {} in "
              "lru_cache_recomend_order_ticket_lower_bound_view, "
              "index mismatch",
              bound.recommend_sp, bound.rarity, bound.price, bound.order_ticket_id, first_cache.first.group_id,
              first_cache.first.view_key.get_label_view().get_search_rule().ShortDebugString());
          break;
        }

        LOCAL_DEBUG_LOG("SEARCH_CACHE kind {}, group_id {}, view_key {} remove bound ({}, {}, {}, {})", i,
                        first_cache.first.group_id,
                        first_cache.first.view_key.get_label_view().get_search_rule().ShortDebugString(),
                        bound.recommend_sp, bound.rarity, bound.price, bound.order_ticket_id);

        iter_no_bound->second.erase(iter_bound);
        if (iter_no_bound->second.empty()) {
          lower_bound_cache.erase(iter_no_bound);
        }

        ++stats_recommend_order_ticket_.minute.remove_cache_count;
        ++stats_recommend_order_ticket_.hour.remove_cache_count;
        ++stats_recommend_order_ticket_.day.remove_cache_count;
        ++stats_recommend_order_ticket_.sum.remove_cache_count;
        ++ret;
      } while (false);

      lru_cache.pop_front();
    }

    // 不带视图的推荐缓存
    while (!lru_cache_recomend_order_ticket_default_[i].empty()) {
      if (!lru_cache_recomend_order_ticket_default_[i].front().second) {
        lru_cache_recomend_order_ticket_default_[i].pop_front();
        ++stats_recommend_order_ticket_.minute.remove_cache_count;
        ++stats_recommend_order_ticket_.hour.remove_cache_count;
        ++stats_recommend_order_ticket_.day.remove_cache_count;
        ++stats_recommend_order_ticket_.sum.remove_cache_count;
        ++ret;
        continue;
      }

      if (lru_cache_recomend_order_ticket_default_[i].front().second->expired_timepoint < now) {
        lru_cache_recomend_order_ticket_default_[i].pop_front();
        ++stats_recommend_order_ticket_.minute.remove_cache_count;
        ++stats_recommend_order_ticket_.hour.remove_cache_count;
        ++stats_recommend_order_ticket_.day.remove_cache_count;
        ++stats_recommend_order_ticket_.sum.remove_cache_count;
        ++ret;
      } else {
        break;
      }
    }
  }

  while (!product_query_expire_list_.empty()) {
    auto& top = product_query_expire_list_.front();
    if (!top.second) {
      product_query_expire_list_.pop_front();
      ++ret;
      continue;
    }
    if (now < top.first) {
      break;
    }

    if (top.second()) {
      ++stats_query_product_.minute.remove_cache_count;
      ++stats_query_product_.hour.remove_cache_count;
      ++stats_query_product_.day.remove_cache_count;
      ++stats_query_product_.sum.remove_cache_count;
      ++ret;
    }

    product_query_expire_list_.pop_front();
  }

  while (!standard_price_query_expire_list_.empty()) {
    auto& top = standard_price_query_expire_list_.front();
    if (!top.second) {
      standard_price_query_expire_list_.pop_front();
      ++ret;
      continue;
    }
    if (now < top.first) {
      break;
    }

    if (top.second()) {
      ++stats_standard_price_.minute.remove_cache_count;
      ++stats_standard_price_.hour.remove_cache_count;
      ++stats_standard_price_.day.remove_cache_count;
      ++stats_standard_price_.sum.remove_cache_count;
      ++ret;
    }

    standard_price_query_expire_list_.pop_front();
  }

  update_count = false;
  while (!lru_cache_order_detail_.empty()) {
    if (!lru_cache_order_detail_.front().second) {
      lru_cache_order_detail_.pop_front();
      ++stats_order_.minute.remove_cache_count;
      ++stats_order_.hour.remove_cache_count;
      ++stats_order_.day.remove_cache_count;
      ++stats_order_.sum.remove_cache_count;
      ++ret;
      // update_count = true;
      continue;
    }

    if (lru_cache_order_detail_.front().second->expired_timepoint < now) {
      lru_cache_order_detail_.pop_front();
      ++stats_order_.minute.remove_cache_count;
      ++stats_order_.hour.remove_cache_count;
      ++stats_order_.day.remove_cache_count;
      ++stats_order_.sum.remove_cache_count;
      ++ret;
      // update_count = true;
    } else {
      break;
    }
  }
  // if (update_count) {
  //   lru_cache_order_detail_count_.store(lru_cache_order_detail_.size(), std::memory_order_release);
  // }

  update_count = false;
  while (!lru_cache_product_detail_.empty()) {
    if (!lru_cache_product_detail_.front().second) {
      lru_cache_product_detail_.pop_front();
      ++stats_product_.minute.remove_cache_count;
      ++stats_product_.hour.remove_cache_count;
      ++stats_product_.day.remove_cache_count;
      ++stats_product_.sum.remove_cache_count;
      ++ret;
      update_count = true;
      continue;
    }

    if (lru_cache_product_detail_.front().second->expired_timepoint < now) {
      lru_cache_product_detail_.pop_front();
      ++stats_product_.minute.remove_cache_count;
      ++stats_product_.hour.remove_cache_count;
      ++stats_product_.day.remove_cache_count;
      ++stats_product_.sum.remove_cache_count;
      ++ret;
      update_count = true;
    } else {
      break;
    }
  }
  if (update_count) {
    lru_cache_product_detail_count_.store(lru_cache_product_detail_.size(), std::memory_order_release);
  }

  time_t stats_timepoint = atfw::util::time::time_utility::get_now() / atfw::util::time::time_utility::MINITE_SECONDS;
  if (stats_timepoint != stats_search_.minute.timepoint) {
    update_stats_group(stats_search_, "search view");
    stats_search_.minute.timepoint = stats_timepoint;
  }

  if (stats_timepoint != stats_recommend_order_ticket_.minute.timepoint) {
    update_stats_group(stats_recommend_order_ticket_, "recommend order ticket");
    stats_recommend_order_ticket_.minute.timepoint = stats_timepoint;
  }

  if (stats_timepoint != stats_query_product_.minute.timepoint) {
    update_stats_group(stats_query_product_, "query product");
    stats_query_product_.minute.timepoint = stats_timepoint;
  }

  if (stats_timepoint != stats_order_.minute.timepoint) {
    update_stats_group(stats_order_, "order ticket");
    stats_order_.minute.timepoint = stats_timepoint;
  }

  if (stats_timepoint != stats_product_.minute.timepoint) {
    update_stats_group(stats_product_, "market product");
    stats_product_.minute.timepoint = stats_timepoint;
  }

  if (stats_timepoint != stats_standard_price_.minute.timepoint) {
    update_stats_group(stats_standard_price_, "standard price");
    stats_standard_price_.minute.timepoint = stats_timepoint;
  }

  // 清理无效的Index缓存Group
  if (need_cleanup_index_groups_) {
    need_cleanup_index_groups_ = false;
    cleanup_invalid_index_groups();
  }

  // Clear metric second and minute lru cache order detail count
  time_t sys_now = atfw::util::time::time_utility::get_sys_now();
  if (sys_now != last_second_clear_timepoint_) {
    last_second_clear_timepoint_ = sys_now;
    lru_cache_order_detail_count_second_count_.store(0, std::memory_order_release);
  }

  if ((sys_now / atfw::util::time::time_utility::MINITE_SECONDS) != last_minute_clear_timepoint_) {
    last_minute_clear_timepoint_ = sys_now / atfw::util::time::time_utility::MINITE_SECONDS;
    lru_cache_order_detail_count_minute_count_.store(0, std::memory_order_release);
  }

  // 泄露检查
  if (atfw::util::time::time_utility::sys_now() > next_leak_checking_timepoint_) {
    std::chrono::system_clock::duration global_index_leak_check_interval =
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::seconds{
                logic_config::me()->get_server_cfg().tradesvr().search().index_leak_check_interval().seconds()} +
            std::chrono::nanoseconds{
                logic_config::me()->get_server_cfg().tradesvr().search().index_leak_check_interval().nanos()});
    if (global_index_leak_check_interval < std::chrono::minutes{1}) {
      global_index_leak_check_interval =
          std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::minutes{5});
    }

    next_leak_checking_timepoint_ = atfw::util::time::time_utility::sys_now() + global_index_leak_check_interval;
    leak_checking_global_index(ctx);
  }

  return ret;
}

void global_search_cache_manager::leak_checking_global_index(rpc::context& ctx) {
  auto now = atfw::util::time::time_utility::now();
  atfw::memory::stl::unordered_map<
      area_product_view_key_with_group,
      std::unordered_set<trade_order_ticket_price_index_key, trade_order_ticket_price_index_key::hash_type>,
      area_product_view_key_with_group::ignore_bound_hash_type,
      area_product_view_key_with_group::ignore_bound_equal_type>
      price_view_bound_set;
  for (const auto& view_key : view_key_bound_) {
    for (const auto& view_bound : view_key.second.sort_bound_data) {
      price_view_bound_set[view_key.first].insert(view_bound.first);
    }
  }

  for (const auto& view_key : lru_cache_search_) {
    auto view_iter = price_view_bound_set.find(view_key.first);
    if (view_iter != price_view_bound_set.end()) {
      view_iter->second.erase(
          view_key.first.view_key.make_price_bound_key(PROJECT_NAMESPACE_ID::EN_TRADE_PRICE_MODE_CURRENT));
    }
  }

  for (auto& invalid_view_key : price_view_bound_set) {
    for (auto& invalid_view_bound : invalid_view_key.second) {
      view_key_bound_[invalid_view_key.first].sort_bound_data.erase(invalid_view_bound);
      std::string append_reason =
          atfw::util::log::format(" order_ticket_id={} price={} price_type={}", invalid_view_bound.order_ticket_id,
                                  invalid_view_bound.price, static_cast<int32_t>(invalid_view_bound.price_type));
      send_index_leak_oss_log_price_pool(
          ctx, invalid_view_key.first.view_key.get_area_code(),
          invalid_view_key.first.view_key.get_label_view().get_search_rule().trade_market_id(),
          static_cast<int32_t>(invalid_view_key.first.group_id), invalid_view_key.first.view_key.get_order_type(),
          "global_search_cache_manager::view_key_bound_", append_reason);
      if (view_key_bound_[invalid_view_key.first].sort_bound_data.empty()) {
        view_key_bound_.erase(invalid_view_key.first);
      }
    }
  }

  for (uint32_t i = 0; i < static_cast<size_t>(recommend_order_ticket_kind::kMax); ++i) {
    atfw::memory::stl::unordered_map<area_product_view_key_with_group,
                                     std::unordered_set<global_trade_order_ticket_recommend_score_index_key,
                                                        global_trade_order_ticket_recommend_score_index_key::hash_type>,
                                     area_product_view_key_with_group::ignore_bound_hash_type,
                                     area_product_view_key_with_group::ignore_bound_equal_type>
        recommend_view_bound_set;
    for (const auto& view_key : recommend_order_ticket_lower_bound_view_[i]) {
      for (auto& view_bound : view_key.second) {
        recommend_view_bound_set[view_key.first].insert(view_bound.first);
      }
    }
    for (const auto& view_key : lru_cache_recomend_order_ticket_view_[i]) {
      auto view_iter = recommend_view_bound_set.find(view_key.first);
      if (view_iter != recommend_view_bound_set.end()) {
        if (view_key.first.has_bound_exclude()) {
          view_iter->second.erase(view_key.first.get_bound_exclude());
        } else {
          view_iter->second.erase(
              atfw::trade_api::trade_order_ticket_recommend_score_index_key::get_invalid_instance());
        }
        if (view_iter->second.empty()) {
          recommend_view_bound_set.erase(view_iter);
        }
      }
    }
    for (auto& invalid_view_key : recommend_view_bound_set) {
      for (auto& invalid_view_bound : invalid_view_key.second) {
        recommend_order_ticket_lower_bound_view_[i][invalid_view_key.first].erase(invalid_view_bound);
        std::string append_reason = atfw::util::log::format(
            " recommend_sp={} order_ticket_id={} price={} rarity={}", invalid_view_bound.recommend_sp,
            invalid_view_bound.order_ticket_id, invalid_view_bound.price, invalid_view_bound.rarity);
        send_index_leak_oss_log_price_pool(
            ctx, invalid_view_key.first.view_key.get_area_code(),
            invalid_view_key.first.view_key.get_label_view().get_search_rule().trade_market_id(),
            static_cast<int32_t>(invalid_view_key.first.group_id), invalid_view_key.first.view_key.get_order_type(),
            "global_search_cache_manager::recommend_order_ticket_lower_bound_view_", append_reason);
        if (recommend_order_ticket_lower_bound_view_[i][invalid_view_key.first].empty()) {
          recommend_order_ticket_lower_bound_view_[i].erase(invalid_view_key.first);
        }
      }
    }
  }

  // 如果最晚插入的定时器过大，直接清理掉，让后续定时器正常释放
  while (!product_query_expire_list_.empty() &&
         product_query_expire_list_.front().first > now + std::chrono::seconds{logic_config::me()
                                                                                   ->get_server_cfg()
                                                                                   .tradesvr()
                                                                                   .search()
                                                                                   .market_product_view_leak_timeout()
                                                                                   .seconds()}) {
    auto& top = product_query_expire_list_.front();
    if (!top.second) {
      product_query_expire_list_.pop_front();
      continue;
    }
    top.second();
    product_query_expire_list_.pop_front();
  }

  while (!standard_price_query_expire_list_.empty() &&
         standard_price_query_expire_list_.front().first >
             now + std::chrono::seconds{logic_config::me()
                                            ->get_server_cfg()
                                            .tradesvr()
                                            .search()
                                            .market_product_view_leak_timeout()
                                            .seconds()}) {
    auto& top = standard_price_query_expire_list_.front();
    if (!top.second) {
      standard_price_query_expire_list_.pop_front();
      continue;
    }
    top.second();
    standard_price_query_expire_list_.pop_front();
  }

  size_t view_count = 0, standard_price_count = 0;

  for (const auto& group : product_query_group_cache_) {
    if (!group.second) {
      continue;
    }
    stat_view_index_bound(group.second->hot_sale_view, view_count);
    stat_view_index_bound(group.second->hot_sale_default, view_count);
    stat_view_index_bound(group.second->custom_search_view, view_count);
    stat_view_index_bound(group.second->custom_search_default, view_count);
    for (const auto& career_rarity_price : group.second->career_rarity_price_default) {
      view_count += career_rarity_price.second.size();
    }
    stat_sub_map_count(group.second->wear_part_default, view_count);
    stat_sub_map_count(group.second->wear_part_view, view_count);
    stat_sub_map_count(group.second->gear_sub_type_view, view_count);
    stat_sub_map_count(group.second->gear_sub_type_default, view_count);
  }

  // 如果view数量比timer多，说明有索引泄露了
  if (view_count > product_query_expire_list_.size()) {
    for (auto iter_group = product_query_group_cache_.begin(); iter_group != product_query_group_cache_.end();) {
      if (!iter_group->second) {
        iter_group = product_query_group_cache_.erase(iter_group);
        continue;
      }
      clear_invalid_bound(ctx, iter_group->second->hot_sale_view, iter_group->second->group_id,
                          global_search_cache_manager::area_market_order_type_product_key{0, 0, 0},
                          "global_search_cache_manager::hot_sale_view");
      clear_invalid_bound(ctx, iter_group->second->hot_sale_default, iter_group->second->group_id,
                          global_search_cache_manager::area_market_order_type_product_key{0, 0, 0},
                          "global_search_cache_manager::hot_sale_default");
      clear_invalid_bound(ctx, iter_group->second->custom_search_view, iter_group->second->group_id,
                          global_search_cache_manager::area_market_order_type_product_key{0, 0, 0},
                          "global_search_cache_manager::custom_search_view");
      clear_invalid_bound(ctx, iter_group->second->custom_search_default, iter_group->second->group_id,
                          global_search_cache_manager::area_market_order_type_product_key{0, 0, 0},
                          "global_search_cache_manager::custom_search_default");
      clear_invalid_sub_map(ctx, iter_group->second->wear_part_view, iter_group->second->group_id,
                            "global_search_cache_manager::wear_part_view");
      clear_invalid_sub_map(ctx, iter_group->second->wear_part_default, iter_group->second->group_id,
                            "global_search_cache_manager::wear_part_default");
      clear_invalid_sub_map(ctx, iter_group->second->gear_sub_type_view, iter_group->second->group_id,
                            "global_search_cache_manager::gear_sub_type_view");
      clear_invalid_sub_map(ctx, iter_group->second->gear_sub_type_default, iter_group->second->group_id,
                            "global_search_cache_manager::gear_sub_type_default");
      for (auto career_rarity_price_iter = iter_group->second->career_rarity_price_default.begin();
           career_rarity_price_iter != iter_group->second->career_rarity_price_default.end();) {
        for (auto iter = career_rarity_price_iter->second.begin(); iter != career_rarity_price_iter->second.end();) {
          if (!iter->second || iter->second->expired_timepoint < now) {
            send_index_leak_oss_log_price_pool(
                ctx, career_rarity_price_iter->first.area_code, career_rarity_price_iter->first.trade_market_id,
                iter_group->second->group_id, career_rarity_price_iter->first.order_ticket_type,
                "global_search_cache_manager::career_rarity_price_default", "");
            iter = career_rarity_price_iter->second.erase(iter);
          } else {
            iter++;
          }
        }
        if (career_rarity_price_iter->second.empty()) {
          career_rarity_price_iter = iter_group->second->career_rarity_price_default.erase(career_rarity_price_iter);
        } else {
          career_rarity_price_iter++;
        }
      }
      iter_group++;
    }
  }

  for (const auto& group : standard_price_query_group_cache_) {
    standard_price_count += group.second->standard_price_view.size();
    standard_price_count += group.second->standard_price_default.size();
  }
  if (standard_price_count > standard_price_query_expire_list_.size()) {
    for (auto iter_group = standard_price_query_group_cache_.begin();
         iter_group != standard_price_query_group_cache_.end();) {
      if (!iter_group->second) {
        iter_group = standard_price_query_group_cache_.erase(iter_group);
        continue;
      }
      clear_invalid_standard_price_bound(ctx, iter_group->second->standard_price_view, iter_group->second->group_id,
                                         "global_search_cache_manager::standard_price_view");
      clear_invalid_standard_price_bound(ctx, iter_group->second->standard_price_default, iter_group->second->group_id,
                                         "global_search_cache_manager::standard_price_default");
      iter_group++;
    }
  }
#if TRADE_SEARCH_DEBUG_QUERY_PRODUCT
  FWLOGDEBUG("[chenxuma DEBUG]: leak_checking_global_index");
#endif
}

rpc::result_code_type global_search_cache_manager::recommend_order_ticket(
    rpc::context& ctx, int32_t request_slot, int32_t request_ttl,
    const atfw::trade::DTradeRecommendOrderTicketRule& request_query,
    global_order_ticket_recommend_result_data& response, recommend_order_ticket_batch_rule_map& batch_rules,
    uint64_t seed, bool allow_count_multiplier) {
  auto& search_configure = logic_config::me()->get_server_cfg().tradesvr().search();
  if (request_ttl > search_configure.search_max_ttl()) {
    FCTXLOGERROR(ctx, "search order ttl {}, slot_id {}, query {} failed, max ttl", request_ttl, request_slot,
                 protobuf_mini_dumper_get_readable(request_query));
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SEARCH_SYSTEM_BUSY);
  }

  int32_t recommend_count_max_multiplier_percentage = search_configure.recommend_count_max_multiplier_percentage();
  if (recommend_count_max_multiplier_percentage < 100) {
    recommend_count_max_multiplier_percentage = 100;
  }
  time_t now = atfw::util::time::time_utility::get_now();

  const atfw::trade::DTradeRecommendOrderTicketRule& rules = request_query;
  std::array<int32_t, static_cast<size_t>(recommend_order_ticket_kind::kMax)> kind_count = {0};
  recommend_order_ticket_view_group cache_group{get_recommend_order_ticket_order_group_id(seed)};
  if (rules.has_sp_score_rule() && rules.sp_score_rule().count() > 0) {
    auto index = static_cast<size_t>(recommend_order_ticket_kind::kRecommendScore);
    if (rules.sp_score_rule().has_filter_rule()) {
      cache_group.view_keys[index] = atfw::util::memory::make_strong_rc<area_product_view_key_with_group>(
          cache_group.group_id,
          atfw::trade_api::area_product_view_key{
              rules.area_code(), static_cast<atfw::trade::DTradeOrderTicketMeta::TypeCase>(rules.order_ticket_type()),
              rules.sp_score_rule().filter_rule()});
    }
    if (!allow_count_multiplier) {
      kind_count[index] = rules.sp_score_rule().count();
    } else if (request_query.no_limit_count()) {
      // slot请求main_slot，不进行数量裁剪
      kind_count[index] = search_configure.recommend_order_max_count();
    } else {
      // 正常请求，count乘以翻倍系数（可配置），多返回数据给客户端
      kind_count[index] = (rules.sp_score_rule().count() * recommend_count_max_multiplier_percentage + 99) / 100;
    }
    response.sp_score_count_limit = kind_count[index];
  }
  if (rules.has_publish_new_rule() && rules.publish_new_rule().count() > 0) {
    auto index = static_cast<size_t>(recommend_order_ticket_kind::kPublishNew);
    if (rules.publish_new_rule().has_filter_rule()) {
      cache_group.view_keys[index] = atfw::util::memory::make_strong_rc<area_product_view_key_with_group>(
          cache_group.group_id,
          atfw::trade_api::area_product_view_key{
              rules.area_code(), static_cast<atfw::trade::DTradeOrderTicketMeta::TypeCase>(rules.order_ticket_type()),
              rules.publish_new_rule().filter_rule()});
    }
    if (!allow_count_multiplier) {
      kind_count[index] = rules.publish_new_rule().count();
    } else if (request_query.no_limit_count()) {
      // slot请求main_slot，不进行数量裁剪
      kind_count[index] = search_configure.recommend_order_max_count();
    } else {
      // 正常请求，count乘以翻倍系数（可配置），多返回数据给客户端
      kind_count[index] = (rules.publish_new_rule().count() * recommend_count_max_multiplier_percentage + 99) / 100;
    }
    response.publish_new_count_limit = kind_count[index];
  }
  if (rules.has_best_selling_amount_rule() && rules.best_selling_amount_rule().count() > 0) {
    auto index = static_cast<size_t>(recommend_order_ticket_kind::kBestSellingAmount);
    if (rules.best_selling_amount_rule().has_filter_rule()) {
      cache_group.view_keys[index] = atfw::util::memory::make_strong_rc<area_product_view_key_with_group>(
          cache_group.group_id,
          atfw::trade_api::area_product_view_key{
              rules.area_code(), static_cast<atfw::trade::DTradeOrderTicketMeta::TypeCase>(rules.order_ticket_type()),
              rules.best_selling_amount_rule().filter_rule()});
    }
    if (!allow_count_multiplier) {
      kind_count[index] = rules.best_selling_amount_rule().count();
    } else if (request_query.no_limit_count()) {
      // slot请求main_slot，不进行数量裁剪
      kind_count[index] = search_configure.recommend_order_max_count();
    } else {
      // 正常请求，count乘以翻倍系数（可配置），多返回数据给客户端
      kind_count[index] =
          (rules.best_selling_amount_rule().count() * recommend_count_max_multiplier_percentage + 99) / 100;
    }
    response.best_selling_amount_count_limit = kind_count[index];
  }
  if (rules.has_best_selling_price_increase_rule() && rules.best_selling_price_increase_rule().count() > 0) {
    auto index = static_cast<size_t>(recommend_order_ticket_kind::kBestSellingPriceIncrease);
    if (rules.best_selling_price_increase_rule().has_filter_rule()) {
      cache_group.view_keys[index] = atfw::util::memory::make_strong_rc<area_product_view_key_with_group>(
          cache_group.group_id,
          atfw::trade_api::area_product_view_key{
              rules.area_code(), static_cast<atfw::trade::DTradeOrderTicketMeta::TypeCase>(rules.order_ticket_type()),
              rules.best_selling_price_increase_rule().filter_rule()});
    }
    if (!allow_count_multiplier) {
      kind_count[index] = rules.best_selling_price_increase_rule().count();
    } else if (request_query.no_limit_count()) {
      // slot请求main_slot，不进行数量裁剪
      kind_count[index] = search_configure.recommend_order_max_count();
    } else {
      // 正常请求，count乘以翻倍系数（可配置），多返回数据给客户端
      kind_count[index] =
          (rules.best_selling_price_increase_rule().count() * recommend_count_max_multiplier_percentage + 99) / 100;
    }
    response.best_selling_price_increase_count_limit = kind_count[index];
  }
  if (rules.has_rarity_wear_part_rule() && rules.rarity_wear_part_rule().wear_parts_size() > 0) {
    auto index = static_cast<size_t>(recommend_order_ticket_kind::kRarityWearPart);
    if (rules.rarity_wear_part_rule().has_filter_rule()) {
      cache_group.view_keys[index] = atfw::util::memory::make_strong_rc<area_product_view_key_with_group>(
          cache_group.group_id,
          atfw::trade_api::area_product_view_key{
              rules.area_code(), static_cast<atfw::trade::DTradeOrderTicketMeta::TypeCase>(rules.order_ticket_type()),
              rules.rarity_wear_part_rule().filter_rule()});
    }
    if (!allow_count_multiplier) {
      kind_count[index] = rules.rarity_wear_part_rule().count();
    } else if (request_query.no_limit_count()) {
      // slot请求main_slot，不进行数量裁剪
      kind_count[index] = search_configure.recommend_order_max_count();
    } else {
      // 正常请求，count乘以翻倍系数（可配置），多返回数据给客户端
      kind_count[index] =
          (rules.rarity_wear_part_rule().count() * recommend_count_max_multiplier_percentage + 99) / 100;
    }
    response.rarity_wear_part_count_limit = kind_count[index];
  }

  if (batch_rules.empty() && rules.batch_rule().size() > 0) {
    batch_rules.reserve(static_cast<size_t>(rules.batch_rule().size()));
    uint64_t max_sequence = 0;
    for (auto& batch_rule : rules.batch_rule()) {
      if (batch_rule.sequence() > max_sequence) {
        max_sequence = batch_rule.sequence();
      }
    }
    ++max_sequence;

    for (auto& batch_rule : rules.batch_rule()) {
      if (!batch_rule.has_rule()) {
        continue;
      }

      uint64_t batch_sequence = batch_rule.sequence();
      if (batch_sequence == 0) {
        batch_sequence = ++max_sequence;
      }

      batch_rules[batch_sequence] = &batch_rule;
    }
  }
  {
    for (auto& batch_rule_pair : batch_rules) {
      if (nullptr == batch_rule_pair.second) {
        continue;
      }

      if (!batch_rule_pair.second->has_rule()) {
        continue;
      }

      uint64_t batch_sequence = batch_rule_pair.first;
      auto& batch_cache = cache_group.batch[batch_sequence];
      if (batch_rule_pair.second->rule().has_filter_rule()) {
        batch_cache.view_key = atfw::util::memory::make_strong_rc<area_product_view_key_with_group>(
            cache_group.group_id,
            atfw::trade_api::area_product_view_key{
                rules.area_code(), static_cast<atfw::trade::DTradeOrderTicketMeta::TypeCase>(rules.order_ticket_type()),
                batch_rule_pair.second->rule().filter_rule()});
      }
      if (!allow_count_multiplier) {
        batch_cache.count = batch_rule_pair.second->rule().count();
      } else if (request_query.no_limit_count()) {
        // slot请求main_slot，不进行数量裁剪
        batch_cache.count = search_configure.recommend_order_max_count();
      } else {
        // 正常请求，count乘以翻倍系数（可配置），多返回数据给客户端
        batch_cache.count =
            (batch_rule_pair.second->rule().count() * recommend_count_max_multiplier_percentage + 99) / 100;
      }
      response.batch_sp_score[batch_sequence].count_limit = batch_cache.count;
    }
  }

  LOCAL_DEBUG_LOG("@@@@@@@@@ SEARCH_CACHE recommend_order_ticket is_main_slot {} slot_id {} seed {}",
                  atfw::trade_api::is_main_search_view_index_slot(request_slot), request_slot, seed);

  // 带view_key的缓存都会放入recomend_order_ticket_lower_bound_view_
  // 零页也是特殊的带view_key的缓存
  // recomend_order_ticket_lower_bound_view_存储顺序是： zero_page_view， view1， view2... 递增
  // 查询分两个步骤
  // 先尝试判断零页索引是否需要拉取
  // 再尝试从view_key中的bound，查找历史其他view_key的缓存是否可以复用，不能复用在进行当前rules的数据拉取

  rpc::result_code_type::value_type ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;
  recommend_order_ticket_view_group zero_page_cache_group{cache_group.group_id};

  // 1，先判断零页索引是否需要拉取
  do {
    bool need_try_from_zero_page = false;
    for (uint32_t i = 0; i < static_cast<uint32_t>(recommend_order_ticket_kind::kMax); ++i) {
      if (kind_count[i] <= 0) {
        continue;
      }

      // 传统推荐维度
      if (cache_group.view_keys[i] && !cache_group.view_keys[i]->view_key.is_page_start()) {
        need_try_from_zero_page = true;
        zero_page_cache_group.view_keys[i] = atfw::util::memory::make_strong_rc<area_product_view_key_with_group>(
            cache_group.view_keys[i]->group_id, cache_group.view_keys[i]->view_key.make_page_start());
        zero_page_cache_group.caches[i] = mutable_recommend_order_ticket_cache(
            static_cast<recommend_order_ticket_kind>(i), cache_group.group_id, rules.area_code(),
            rules.trade_market_id(), rules.order_ticket_type(), zero_page_cache_group.view_keys[i].get());

#if TRADE_SEARCH_DEBUG_QUERY_PRODUCT
        FCTXLOGDEBUG(ctx,
                     "[OWenT DEBUG]: Recommend order_ticket - group_id: {}, area_code: {}, market_id: {}, order_type: "
                     "{}, kind: {}, "
                     "query: {} - search from zero page",
                     zero_page_cache_group.group_id, rules.area_code(), rules.trade_market_id(),
                     rules.order_ticket_type(), i,
                     cache_group.view_keys[i]->view_key.get_label_view().get_search_rule().ShortDebugString());
#endif
      }
    }

    // 批量请求
    for (auto& batch_cache : cache_group.batch) {
      if (batch_cache.second.view_key && !batch_cache.second.view_key->view_key.is_page_start()) {
        need_try_from_zero_page = true;
        auto& zero_batch_cache = zero_page_cache_group.batch[batch_cache.first];
        zero_batch_cache.count = batch_cache.second.count;
        zero_batch_cache.view_key = atfw::util::memory::make_strong_rc<area_product_view_key_with_group>(
            batch_cache.second.view_key->group_id, batch_cache.second.view_key->view_key.make_page_start());
        // 批量请求和普通sp共享缓存
        zero_batch_cache.caches = mutable_recommend_order_ticket_cache(
            recommend_order_ticket_kind::kRecommendScore, cache_group.group_id, rules.area_code(),
            rules.trade_market_id(), rules.order_ticket_type(), zero_batch_cache.view_key.get());

#if TRADE_SEARCH_DEBUG_QUERY_PRODUCT
        FCTXLOGDEBUG(ctx,
                     "[OWenT DEBUG]: Recommend order_ticket - group_id: {}, area_code: {}, market_id: {}, order_type: "
                     "{}, kind: {}, "
                     "query: {} - search from zero page",
                     zero_page_cache_group.group_id, rules.area_code(), rules.trade_market_id(),
                     rules.order_ticket_type(), static_cast<int32_t>(recommend_order_ticket_kind::kRecommendScore),
                     batch_cache.second.view_key->view_key.get_label_view().get_search_rule().ShortDebugString());
#endif
      }
    }

    if (!need_try_from_zero_page) {
      break;
    }

    // 1.1，零页索引尝试拉取，内部会判断是否真的需要拉取
    ret = RPC_AWAIT_CODE_RESULT(internal_recommend_order_ticket(ctx, request_slot, request_ttl, rules, batch_rules,
                                                                zero_page_cache_group, seed));
    if (ret < 0) {
      break;
    }

  } while (false);

  std::vector<int32_t> wear_parts;
  if (rules.has_rarity_wear_part_rule()) {
    for (auto wear_part : rules.rarity_wear_part_rule().wear_parts()) {
      wear_parts.push_back(wear_part);
    }
  }

  // 2，判断bound的缓存数据（里面包含零页缓存）是否可以复用，可以复用则使用，不能复用则拉取对应请求的数据
  do {
    bool need_fetch = false;
    for (uint32_t i = 0; i < static_cast<uint32_t>(recommend_order_ticket_kind::kMax); ++i) {
      if (kind_count[i] <= 0) {
        continue;
      }
      bool need_new_fetch = false;
      do {
        const atfw::trade::DTradeOrderTicketSearchRule* search_rule = nullptr;
        atfw::trade::EnTradePriceMode price_mode = PROJECT_NAMESPACE_ID::EN_TRADE_PRICE_MODE_CURRENT;
        global_trade_order_ticket_recommend_score_index_key search_bound =
            global_trade_order_ticket_recommend_score_index_key::min(price_mode);
        if (cache_group.view_keys[i]) {
          search_rule = &cache_group.view_keys[i]->view_key.get_label_view().get_search_rule();
          price_mode = search_rule->price_mode();
          if (search_rule->has_bound_exclude()) {
            search_bound = global_trade_order_ticket_recommend_score_index_key{search_rule->bound_exclude()};
          }
        }

        // 2.1，判断缓存bound对应orders是否满足（包含零页索引）
        auto check_res = check_reuse_recommend_order_tickets_bound_view_cache(
            i, cache_group.view_keys[i].get(), static_cast<size_t>(kind_count[i]), search_bound, now, price_mode,
            search_rule, wear_parts);
        if (check_res.first) {
          need_new_fetch = false;
          // 复用了旧缓存，直接将旧缓存放到当前缓存上，后续也不会进行拉取操作
          cache_group.caches[i] = check_res.second;
          LOCAL_DEBUG_LOG("SEARCH_CACHE use old bound view cache!!! is_zero_page_cache {}",
                          check_res.second->is_zero_page_cache);
          break;
        }
        need_new_fetch = true;
        break;
      } while (false);

      if (!need_new_fetch) {
        continue;
      }

      cache_group.caches[i] = mutable_recommend_order_ticket_cache(
          static_cast<recommend_order_ticket_kind>(i), cache_group.group_id, rules.area_code(), rules.trade_market_id(),
          rules.order_ticket_type(), cache_group.view_keys[i].get());
      need_fetch = true;

#if TRADE_SEARCH_DEBUG_QUERY_PRODUCT
      if (cache_group.view_keys[i]) {
        FCTXLOGDEBUG(ctx,
                     "[OWenT DEBUG]: Recommend order_ticket - group id: {}, area_code: {}, market_id: {}, order_type: "
                     "{}, kind: {}, "
                     "query: {} - search view",
                     cache_group.group_id, rules.area_code(), rules.trade_market_id(), rules.order_ticket_type(), i,
                     cache_group.view_keys[i]->view_key.get_label_view().get_search_rule().ShortDebugString());
      } else {
        FCTXLOGDEBUG(ctx,
                     "[OWenT DEBUG]: Recommend order_ticket - group id: {}, area_code: {}, market_id: {}, order_type: "
                     "{}, kind: {} - "
                     "search without view",
                     cache_group.group_id, rules.area_code(), rules.trade_market_id(), rules.order_ticket_type(), i);
      }
#endif
    }

    for (auto& batch_cache : cache_group.batch) {
      bool use_old_page_cache = false;
      do {
        const atfw::trade::DTradeOrderTicketSearchRule* search_rule = nullptr;
        atfw::trade::EnTradePriceMode price_mode = PROJECT_NAMESPACE_ID::EN_TRADE_PRICE_MODE_CURRENT;
        global_trade_order_ticket_recommend_score_index_key search_bound =
            global_trade_order_ticket_recommend_score_index_key::min(price_mode);
        if (batch_cache.second.view_key) {
          search_rule = &batch_cache.second.view_key->view_key.get_label_view().get_search_rule();
          price_mode = search_rule->price_mode();

          if (search_rule->has_bound_exclude()) {
            search_bound = global_trade_order_ticket_recommend_score_index_key{search_rule->bound_exclude()};
          }
        }

        // 2.1，判断缓存bound对应orders是否满足（包含零页索引）
        auto check_res = check_reuse_recommend_order_tickets_bound_view_cache(
            static_cast<uint32_t>(recommend_order_ticket_kind::kRecommendScore), batch_cache.second.view_key.get(),
            static_cast<size_t>(batch_cache.second.count), search_bound, now, price_mode, search_rule, wear_parts);
        if (check_res.first) {
          use_old_page_cache = true;
          // 复用了旧缓存，直接将旧缓存放到当前缓存上，后续也不会进行拉取操作
          batch_cache.second.caches = check_res.second;
          LOCAL_DEBUG_LOG("SEARCH_CACHE use old bound view cache!!! is_zero_page_cache {}",
                          check_res.second->is_zero_page_cache);
          break;
        }
      } while (false);
      if (!use_old_page_cache) {
        // 批量请求和普通sp共享缓存
        batch_cache.second.caches = mutable_recommend_order_ticket_cache(
            recommend_order_ticket_kind::kRecommendScore, cache_group.group_id, rules.area_code(),
            rules.trade_market_id(), rules.order_ticket_type(), batch_cache.second.view_key.get());
        need_fetch = true;

#if TRADE_SEARCH_DEBUG_QUERY_PRODUCT
        if (batch_cache.second.view_key) {
          FCTXLOGDEBUG(
              ctx,
              "[OWenT DEBUG]: Recommend order_ticket - group id: {}, area_code: {}, market_id: {}, order_type: "
              "{}, kind: {},  query: {} - search without view",
              cache_group.group_id, rules.area_code(), rules.trade_market_id(), rules.order_ticket_type(), "batch",
              batch_cache.second.view_key->view_key.get_label_view().get_search_rule().ShortDebugString());
        } else {
          FCTXLOGDEBUG(
              ctx,
              "[OWenT DEBUG]: Recommend order_ticket - group id: {}, area_code: {}, market_id: {}, order_type: "
              "{}, kind: {} -  search without view",
              cache_group.group_id, rules.area_code(), rules.trade_market_id(), rules.order_ticket_type(), "batch");
        }
#endif
      }
    }

    if (!need_fetch) {
      break;
    }
    ret = RPC_AWAIT_CODE_RESULT(
        internal_recommend_order_ticket(ctx, request_slot, request_ttl, rules, batch_rules, cache_group, seed));
    if (ret < 0) {
      break;
    }
  } while (false);

  // 3，将缓存的数据选取，然后放入response
  do {
    auto current_kind = recommend_order_ticket_kind::kRecommendScore;
    auto index = static_cast<size_t>(current_kind);
    if (kind_count[index] <= 0) {
      break;
    }
    internal_select_basic_recommend_response(ctx, cache_group.group_id, rules, response.sp_score_result,
                                             cache_group.caches[index], zero_page_cache_group.caches[index],
                                             static_cast<size_t>(kind_count[index]), cache_group.view_keys[index].get(),
                                             get_recommend_order_ticket_kind_name(current_kind));

#if defined(PROJECT_TRADE_DEBUG_VERBOSE) && PROJECT_TRADE_DEBUG_VERBOSE
    // TODO(supercwang) delete debug code
    if (response.sp_score_result.orders.size() > 0) {
      int32_t ii = 0;
      for (auto& order : response.sp_score_result.orders) {
        ii++;
        LOCAL_DEBUG_LOG("\tSEARCH_CACHE response {} / {} recommend_sp {} rarity {} price {} order_id {}", ii,
                        response.sp_score_result.orders.size(), order.first.recommend_sp, order.first.rarity,
                        order.first.price, order.first.order_ticket_id);
      }
    }
#endif
  } while (false);

  do {
    auto current_kind = recommend_order_ticket_kind::kPublishNew;
    auto index = static_cast<size_t>(current_kind);
    if (kind_count[index] <= 0) {
      break;
    }
    internal_select_basic_recommend_response(ctx, cache_group.group_id, rules, response.publish_new_result,
                                             cache_group.caches[index], zero_page_cache_group.caches[index],
                                             static_cast<size_t>(kind_count[index]), cache_group.view_keys[index].get(),
                                             get_recommend_order_ticket_kind_name(current_kind));
  } while (false);

  do {
    auto current_kind = recommend_order_ticket_kind::kBestSellingAmount;
    auto index = static_cast<size_t>(current_kind);
    if (kind_count[index] <= 0) {
      break;
    }
    internal_select_basic_recommend_response(ctx, cache_group.group_id, rules, response.best_selling_amount_result,
                                             cache_group.caches[index], zero_page_cache_group.caches[index],
                                             static_cast<size_t>(kind_count[index]), cache_group.view_keys[index].get(),
                                             get_recommend_order_ticket_kind_name(current_kind));
  } while (false);

  do {
    auto current_kind = recommend_order_ticket_kind::kBestSellingPriceIncrease;
    auto index = static_cast<size_t>(current_kind);
    if (kind_count[index] <= 0) {
      break;
    }
    internal_select_basic_recommend_response(
        ctx, cache_group.group_id, rules, response.best_selling_price_increase_result, cache_group.caches[index],
        zero_page_cache_group.caches[index], static_cast<size_t>(kind_count[index]), cache_group.view_keys[index].get(),
        get_recommend_order_ticket_kind_name(current_kind));
  } while (false);

  do {
    auto index = static_cast<size_t>(recommend_order_ticket_kind::kRarityWearPart);
    if (kind_count[index] <= 0) {
      break;
    }

    // 仅需摘取请求中需要的类型
    std::unordered_set<int32_t> request_wear_parts;
    request_wear_parts.reserve(static_cast<size_t>(rules.rarity_wear_part_rule().wear_parts_size()));
    for (auto& select_wear_part : rules.rarity_wear_part_rule().wear_parts()) {
      request_wear_parts.insert(select_wear_part);
    }

    if (cache_group.caches[index] && cache_group.caches[index]->response) {
      atfw::trade::EnTradePriceMode price_mode = PROJECT_NAMESPACE_ID::EN_TRADE_PRICE_MODE_CURRENT;
      if (cache_group.view_keys[index]) {
        price_mode = cache_group.view_keys[index]->view_key.get_label_view().get_search_rule().price_mode();
      }

      for (auto& wear_part_set : cache_group.caches[index]->response->rarity_wear_part_orders) {
        if (request_wear_parts.end() == request_wear_parts.find(wear_part_set.first)) {
          continue;
        }

        auto& one_wear_part_result = response.rarity_wear_part_result[wear_part_set.first];

        bool trancate_data = internal_append_recommend_response(
            one_wear_part_result, price_mode, wear_part_set.second.orders, static_cast<size_t>(kind_count[index]),
            cache_group.view_keys[index].get(), internal_recommend_reorder::kNone);
        if (wear_part_set.second.more_data || trancate_data) {
          one_wear_part_result.more_data = true;
        }

#if TRADE_SEARCH_DEBUG_QUERY_PRODUCT
        FCTXLOGDEBUG(ctx,
                     "[OWenT DEBUG]: Recommend order_ticket - group_id: {}, area_code: {}, market_id: {}, order_type: "
                     "{}, kind: {}, "
                     "exact {} order tickets of wear part {} from source with {} order tickets(basic)",
                     cache_group.group_id, rules.area_code(), rules.trade_market_id(), rules.order_ticket_type(), index,
                     one_wear_part_result.orders.size(), wear_part_set.first, wear_part_set.second.orders.size());
#endif
      }

      break;
    }
    if (zero_page_cache_group.caches[index] && zero_page_cache_group.caches[index]->response) {
      atfw::trade::EnTradePriceMode price_mode = PROJECT_NAMESPACE_ID::EN_TRADE_PRICE_MODE_CURRENT;
      if (cache_group.view_keys[index]) {
        price_mode = cache_group.view_keys[index]->view_key.get_label_view().get_search_rule().price_mode();
      }

      for (auto& wear_part_set : zero_page_cache_group.caches[index]->response->rarity_wear_part_orders) {
        if (request_wear_parts.end() == request_wear_parts.find(wear_part_set.first)) {
          continue;
        }

        auto& one_wear_part_result = response.rarity_wear_part_result[wear_part_set.first];
        bool trancate_data = internal_append_recommend_response(
            one_wear_part_result, price_mode, wear_part_set.second.orders, static_cast<size_t>(kind_count[index]),
            // 过滤规则要用非零页规则
            cache_group.view_keys[index].get(), internal_recommend_reorder::kNone, false);
        if (wear_part_set.second.more_data || trancate_data) {
          one_wear_part_result.more_data = true;
        }

#if TRADE_SEARCH_DEBUG_QUERY_PRODUCT
        FCTXLOGDEBUG(ctx,
                     "[OWenT DEBUG]: Recommend order_ticket - group_id: {}, area_code: {}, market_id: {}, order_type: "
                     "{}, kind: {}, "
                     "exact {} order tickets of wear part {} from source with {} order tickets(basic)",
                     zero_page_cache_group.group_id, rules.area_code(), rules.trade_market_id(),
                     rules.order_ticket_type(), index, one_wear_part_result.orders.size(), wear_part_set.first,
                     wear_part_set.second.orders.size());
#endif
      }
      break;
    }
  } while (false);

  // Batch
  for (auto& batch_cache : cache_group.batch) {
    if (batch_cache.second.count <= 0) {
      continue;
    }
    auto& response_result = response.batch_sp_score[batch_cache.first];
    auto& zero_page_cache = zero_page_cache_group.batch[batch_cache.first];

    internal_select_basic_recommend_response(
        ctx, cache_group.group_id, rules, response_result.result, batch_cache.second.caches, zero_page_cache.caches,
        static_cast<size_t>(batch_cache.second.count), batch_cache.second.view_key.get(), "batch");
  }
  RPC_RETURN_CODE(ret);
}

rpc::result_code_type global_search_cache_manager::recommend_product(
    rpc::context& ctx, const atfw::trade::SSTradeSearchGetRecommendProductReq& request_body,
    atfw::trade::SSTradeSearchGetRecommendProductRsp& response) {
  auto& search_configure = logic_config::me()->get_server_cfg().tradesvr().search();
  if (request_body.ttl() > search_configure.search_max_ttl()) {
    FCTXLOGERROR(ctx, "recommend order {} failed, max ttl", protobuf_mini_dumper_get_readable(request_body));
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SEARCH_SYSTEM_BUSY);
  }

  // FWLOGWARNING("IO_TASK {} src recommend_product", ctx.get_task_context().task_id);

  // 同质化交易行推荐,索引服务每个分组可以平行扩容，暂时不需要缓存
  bool is_main_slot = atfw::trade_api::is_main_search_view_index_slot(request_body.slot_id());

  rpc::result_code_type::value_type ret = RPC_AWAIT_CODE_RESULT(
      internal_recommend_product(ctx, is_main_slot, request_body.query(), *response.mutable_result()));

  response.set_result_code(ret);

  RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
}

ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type global_search_cache_manager::query_aggregation_standard_price(
    rpc::context& ctx, const atfw::trade::SSTradeQueryAggregationStandardPriceReq& request_body,
    atfw::trade::SSTradeQueryAggregationStandardPriceRsp& response_body) {
  rpc::result_code_type::value_type ret =
      RPC_AWAIT_CODE_RESULT(internal_query_standard_price_as_replicate(ctx, request_body, response_body));
  RPC_RETURN_CODE(ret);
}

ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type global_search_cache_manager::query_standard_price_by_group(
    rpc::context& ctx, const atfw::trade::SSTradeQueryStandardPriceByGroupReq& request_body,
    atfw::trade::SSTradeQueryStandardPriceByGroupRsp& response_body) {
  auto& search_configure = logic_config::me()->get_server_cfg().tradesvr().search();
  if (request_body.ttl() > search_configure.search_max_ttl()) {
    FCTXLOGERROR(ctx, "recommend order {} failed, max ttl", protobuf_mini_dumper_get_readable(request_body));
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SEARCH_SYSTEM_BUSY);
  }

  rpc::result_code_type::value_type ret =
      RPC_AWAIT_CODE_RESULT(internal_query_standard_price_as_main(ctx, request_body, response_body));
  RPC_RETURN_CODE(ret);
}

ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type global_search_cache_manager::query_product(
    rpc::context& ctx, const atfw::trade::SSTradeSearchQueryProductByGroupReq& request_body,
    atfw::trade::SSTradeSearchQueryProductByGroupRsp& response_body) {
  auto& search_configure = logic_config::me()->get_server_cfg().tradesvr().search();
  if (request_body.ttl() > search_configure.search_max_ttl()) {
    FCTXLOGERROR(ctx, "recommend order {} failed, max ttl", protobuf_mini_dumper_get_readable(request_body));
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SEARCH_SYSTEM_BUSY);
  }

  // 同质化交易行推荐,索引服务每个分组可以平行扩容，暂时不需要缓存
  bool is_main_slot = atfw::trade_api::is_main_search_view_index_slot(request_body.slot_id());

  rpc::result_code_type::value_type ret;
  if (is_main_slot) {
    // FWLOGWARNING("IO_TASK {} query_product internal_query_product_as_main", ctx.get_task_context().task_id);
    ret = RPC_AWAIT_CODE_RESULT(internal_query_product_as_main(ctx, request_body, response_body));
  } else {
    // FWLOGWARNING("IO_TASK {} query_product internal_query_product_as_replicate", ctx.get_task_context().task_id);
    ret = RPC_AWAIT_CODE_RESULT(internal_query_product_as_replicate(ctx, request_body, response_body));
  }

  RPC_RETURN_CODE(ret);
}

rpc::result_code_type global_search_cache_manager::search_query(rpc::context& ctx,
                                                                const atfw::trade::SSTradeSearchQueryReq& request_body,
                                                                global_order_ticket_search_result_data& result,
                                                                uint64_t seed) {
  auto& search_configure = logic_config::me()->get_server_cfg().tradesvr().search();
  if (request_body.ttl() > search_configure.search_max_ttl()) {
    FCTXLOGERROR(ctx, "search order {} failed, max ttl", protobuf_mini_dumper_get_readable(request_body));
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SEARCH_SYSTEM_BUSY);
  }

  if (request_body.count() <= 0) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
  }

  if (request_body.count() > search_configure.search_max_count()) {
    const_cast<atfw::trade::SSTradeSearchQueryReq*>(&request_body)->set_count(search_configure.search_max_count());
  }

  int32_t prefetch_count = search_configure.search_prefetch_count();
  if (prefetch_count <= 0) {
    prefetch_count = 20;
  }
  if (request_body.count() > prefetch_count) {
    prefetch_count = request_body.count();
  }
  int32_t fetch_count = request_body.count();
  if (fetch_count <= 0) {
    fetch_count = 20;
  }

  rpc::result_code_type::value_type ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;
  auto price_mode = request_body.query().price_mode();

  // 从视图索引本地缓存读取
  atfw::util::memory::strong_rc_ptr<search_index_view_cache> index_cache;
  area_product_view_key_with_group view_key{
      get_search_order_ticket_order_group_id(seed),
      atfw::trade_api::area_product_view_key{
          request_body.area_code(),
          static_cast<atfw::trade::DTradeOrderTicketMeta::TypeCase>(request_body.order_type()), request_body.query()}};

  do {
    if (view_key.view_key.is_page_start()) {
      // 如果是第一页,直接拉取
      break;
    }

    // 通过Bound查询最接近的区块
    const auto& bound_data = view_key_bound_[view_key].sort_bound_data;
    area_product_view_key_with_group product_view_key{view_key.group_id, view_key.view_key.make_page_start()};
    bool page_zero = true;
    if (bound_data.empty()) {
      // 为空 直接从第一页开始找 make_page_start
    } else {
      // 非空 找最接近
      // TODO(owent): 一口价支持
      auto bound_iter = bound_data.upper_bound(
          view_key.view_key.make_price_bound_key(PROJECT_NAMESPACE_ID::EN_TRADE_PRICE_MODE_CURRENT));
      if (bound_iter == bound_data.begin()) {
        // 先从第一页开始找 make_page_start
      } else {
        // 最近的上一页
        product_view_key = (--bound_iter)->second;
        page_zero = false;
      }
    }

    ret = RPC_AWAIT_CODE_RESULT(internal_search_query(ctx, product_view_key, prefetch_count, request_body.slot_id(),
                                                      request_body.ttl(), index_cache, seed, !page_zero));
    if (ret < 0) {
      break;
    }

    if (!index_cache) {
      break;
    }

    if (!index_cache->response) {
      if (page_zero) {
        ++stats_page_zero_cache_miss_count_sum_;
      }
      break;
    }

    auto& search_bound = view_key.view_key.get_label_view().get_search_rule().bound_exclude();
    auto page_start_iter = index_cache->response->orders.lower_bound(trade_order_ticket_price_index_key{
        view_key.view_key.get_label_view().get_search_rule().price_mode(),
        std::max(search_bound.price(), view_key.view_key.get_label_view().get_search_rule().min_price()),
        search_bound.trade_order_ticket_id()});
    if (page_start_iter == index_cache->response->orders.end()) {
      if (page_zero) {
        ++stats_page_zero_cache_miss_count_sum_;
      }
      break;
    }

    if (page_start_iter->first == global_trade_order_ticket_price_index_key{page_start_iter->first.price_type,
                                                                            search_bound.price(),
                                                                            search_bound.trade_order_ticket_id()}) {
      ++page_start_iter;
    }

    // 如果存量不足，不能复用缓存
    bool price_extend = false;
    {
      int32_t copy_count = 0;
      auto copy_iter = page_start_iter;
      while (copy_count < request_body.count() && copy_iter != index_cache->response->orders.end()) {
        if (request_body.query().max_price() >= 0 &&
            atfw::trade_api::get_order_ticket_price(price_mode, copy_iter->second) > request_body.query().max_price()) {
          price_extend = true;
          break;
        }
        ++copy_iter;
        ++copy_count;
      }

      // 如果触达价格上限中断或者视图包含全部数据了，则可以直接返回
      if (!price_extend && copy_count < request_body.count() && index_cache->more_data) {
        if (page_zero) {
          ++stats_page_zero_cache_miss_count_sum_;
        }
        break;
      }
    }

    if (ret != 0) {
      result.result_code = ret;
    }
    if (!price_extend && index_cache->more_data) {
      result.more_data = true;
    }

    for (; page_start_iter != index_cache->response->orders.end(); ++page_start_iter) {
      if (request_body.query().max_price() >= 0 &&
          atfw::trade_api::get_order_ticket_price(price_mode, page_start_iter->second) >
              request_body.query().max_price()) {
        break;
      }

      // 有数据裁剪时，总是要把more_data设为true
      if (static_cast<int64_t>(result.orders.size()) >= request_body.count()) {
        result.more_data = true;
        break;
      }

      result.orders.insert_or_assign(page_start_iter->first, page_start_iter->second);
    }

    if (page_zero) {
      ++stats_page_zero_cache_hit_count_sum_;
    }
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
  } while (false);

  ret = RPC_AWAIT_CODE_RESULT(
      internal_search_query(ctx, view_key, view_key.view_key.is_page_start() ? prefetch_count : fetch_count,
                            request_body.slot_id(), request_body.ttl(), index_cache, seed, false));

  if (!index_cache) {
    RPC_RETURN_CODE(ret);
  }

  if (!index_cache->response) {
    RPC_RETURN_CODE(ret);
  }

  if (ret != 0) {
    result.result_code = ret;
  }
  if (index_cache->more_data) {
    result.more_data = true;
  }

  auto iter = index_cache->response->orders.begin();
  for (; iter != index_cache->response->orders.end(); ++iter) {
    if (request_body.query().max_price() >= 0 &&
        atfw::trade_api::get_order_ticket_price(price_mode, iter->second) > request_body.query().max_price()) {
      break;
    }

    // 有数据裁剪时，总是要把more_data设为true
    if (static_cast<int64_t>(result.orders.size()) >= request_body.count()) {
      result.more_data = true;
      break;
    }
    result.orders.insert_or_assign(iter->first, iter->second);
  }

  RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
}

rpc::result_code_type global_search_cache_manager::get_orders(rpc::context& ctx,
                                                              const atfw::trade::SSTradeSearchGetOrderReq& request_body,
                                                              atfw::trade::SSTradeSearchGetOrderRsp& response) {
  auto& search_configure = logic_config::me()->get_server_cfg().tradesvr().search();
  if (request_body.ttl() > search_configure.order_max_ttl()) {
    FCTXLOGERROR(ctx, "get order {} failed, max ttl", protobuf_mini_dumper_get_readable(request_body));
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SEARCH_SYSTEM_BUSY);
  }

  std::chrono::system_clock::time_point cache_timeout = atfw::util::time::time_utility::now();
  cache_timeout += std::chrono::seconds{logic_config::me()->get_logic().trade().order_ticket_cache_timeout().seconds()};
  cache_timeout +=
      std::chrono::nanoseconds{logic_config::me()->get_logic().trade().order_ticket_cache_timeout().nanos()};

  std::vector<atfw::util::memory::strong_rc_ptr<order_ticket_cache>> order_caches;
  order_caches.reserve(static_cast<size_t>(request_body.ticket_key_size()));

  for (auto& order_ticket_key : request_body.ticket_key()) {
    auto iter = lru_cache_order_detail_.find(order_ticket_key.trade_order_ticket_id());
    if (iter != lru_cache_order_detail_.end() && iter->second) {
      order_caches.push_back(iter->second);
    } else {
      atfw::util::memory::strong_rc_ptr<order_ticket_cache> new_cache =
          atfw::util::memory::make_strong_rc<order_ticket_cache>();
      new_cache->order_ticket_key = order_ticket_key;
      new_cache->expired_timepoint = cache_timeout;
      new_cache->io_task_main_slot = false;
      new_cache->response_not_found = false;

      lru_cache_order_detail_.insert_key_value(order_ticket_key.trade_order_ticket_id(), new_cache);
      order_caches.emplace_back(std::move(new_cache));

      ++stats_order_.minute.add_cache_count;
      ++stats_order_.hour.add_cache_count;
      ++stats_order_.day.add_cache_count;
      ++stats_order_.sum.add_cache_count;

      ++lru_cache_order_detail_count_second_count_;
      ++lru_cache_order_detail_count_minute_count_;
      // lru_cache_order_detail_count_.store(lru_cache_order_detail_.size(), std::memory_order_release);
    }
  }

  rpc::result_code_type::value_type ret =
      RPC_AWAIT_CODE_RESULT(internal_get_orders(ctx, request_body.slot_id(), request_body.ttl(), order_caches));

  response.set_result_code(ret);

  for (auto& order_cache : order_caches) {
    if (!order_cache) {
      continue;
    }

    if (order_cache->response_not_found) {
      protobuf_copy_message(*response.add_not_found_ticket_key(), order_cache->order_ticket_key);
      continue;
    }

    if (order_cache->response) {
      protobuf_copy_message(*response.add_order_detail(), order_cache->response->detail);
    }
  }

  RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
}

rpc::result_code_type global_search_cache_manager::batch_get_product_basic(
    rpc::context& ctx, const atfw::trade::SSTradeSearchBatchGetSalesBasicIndexReq& request_body,
    atfw::trade::SSTradeSearchBatchGetSalesBasicIndexRsp& response) {
  std::chrono::system_clock::time_point cache_timeout = atfw::util::time::time_utility::now();
  cache_timeout +=
      std::chrono::seconds{logic_config::me()->get_logic().trade().market_product_cache_timeout().seconds()};
  cache_timeout +=
      std::chrono::nanoseconds{logic_config::me()->get_logic().trade().market_product_cache_timeout().nanos()};

  atfw::memory::stl::unordered_map<atfw::trade::DTradeMarketProductKey,
                                   atfw::util::memory::strong_rc_ptr<market_product_cache>,
                                   atfw::trade_api::product_key_hash_type, atfw::trade_api::product_key_equal_type>
      product_caches;
  product_caches.reserve(static_cast<size_t>(request_body.trade_product_key_size()));

  for (auto& product_key : request_body.trade_product_key()) {
    auto iter = lru_cache_product_detail_.find(product_key);
    if (iter != lru_cache_product_detail_.end() && iter->second) {
      product_caches[product_key] = iter->second;
    } else {
      atfw::util::memory::strong_rc_ptr<market_product_cache> new_cache =
          atfw::util::memory::make_strong_rc<market_product_cache>();
      protobuf_copy_message(new_cache->product_key, product_key);
      new_cache->expired_timepoint = cache_timeout;
      new_cache->response_not_found = false;

      lru_cache_product_detail_.insert_key_value(product_key, new_cache);
      product_caches[product_key] = std::move(new_cache);

      ++stats_product_.minute.add_cache_count;
      ++stats_product_.hour.add_cache_count;
      ++stats_product_.day.add_cache_count;
      ++stats_product_.sum.add_cache_count;

      lru_cache_product_detail_count_.store(lru_cache_product_detail_.size(), std::memory_order_release);
    }
  }

  rpc::result_code_type::value_type ret =
      RPC_AWAIT_CODE_RESULT(internal_batch_get_product_basic(ctx, request_body.order_type(), product_caches));

  response.set_result_code(ret);
  response.set_order_type(request_body.order_type());

  for (auto& product_cache : product_caches) {
    if (!product_cache.second) {
      continue;
    }

    if (product_cache.second->response_not_found) {
      protobuf_copy_message(*response.add_not_found_product_key(), product_cache.first);
      continue;
    }

    if (product_cache.second->response) {
      protobuf_copy_message(*response.add_sales_product_basic_info(), product_cache.second->response->basic);
    }
  }

  RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
}

static bool is_recommend_order_ticket_view_cache_valid(
    atfw::util::memory::strong_rc_ptr<global_search_cache_manager::recommend_order_ticket_view_cache> cache_ptr) {
  if (!cache_ptr) {
    return false;
  }
  if (!cache_ptr->loaded) {
    return false;
  }
  if (!cache_ptr->response) {
    return false;
  }
  if (cache_ptr->expired_timepoint > atfw::util::time::time_utility::now()) {
    return true;
  }
  return false;
}

atfw::util::memory::strong_rc_ptr<global_search_cache_manager::recommend_order_ticket_view_cache>
global_search_cache_manager::lower_bound_recommend_order_ticket_cache(
    uint32_t kind, const area_product_view_key_with_group* with_view) {
  if (kind >= static_cast<uint32_t>(recommend_order_ticket_kind::kMax)) {
    return nullptr;
  }

  if (!with_view) {
    LOCAL_DEBUG_LOG("SEARCH_CACHE kind {} nullptr with_view", kind);
    return nullptr;
  }

  auto& kind_all_cache = recommend_order_ticket_lower_bound_view_[kind];

#if defined(PROJECT_TRADE_DEBUG_VERBOSE) && PROJECT_TRADE_DEBUG_VERBOSE
  // TODO(supercwang) delete debug code
  LOCAL_DEBUG_LOG("SEARCH_CACHE kind {} group_id {} cache size {}", kind, with_view->group_id, kind_all_cache.size());
  int32_t index = 0;
  for (auto& bound_cache : kind_all_cache) {
    index++;
    LOCAL_DEBUG_LOG("SEARCH_CACHE \t\t cached view {}/{} {}", index, kind_all_cache.size(),
                    area_product_view_key_with_group::ignore_bound_hash_type()(bound_cache.first));
  }
#endif

  auto iter_no_bound = kind_all_cache.find(*with_view);
  if (iter_no_bound == kind_all_cache.end()) {
    LOCAL_DEBUG_LOG("SEARCH_CACHE kind {} group_id {} cache {} fail to find view {}", kind, with_view->group_id,
                    reinterpret_cast<const void*>(&kind_all_cache),
                    area_product_view_key_with_group::ignore_bound_hash_type()(*with_view));
    return nullptr;
  }

  auto& kind_cache = iter_no_bound->second;
  if (kind_cache.empty()) {
    LOCAL_DEBUG_LOG("SEARCH_CACHE kind {} group_id {} bound cache empty", kind, with_view->group_id);
    return nullptr;
  }
  LOCAL_DEBUG_LOG("SEARCH_CACHE kind {} group_id {} bound cache size {}", kind, with_view->group_id, kind_cache.size());

  auto bound_exclude = atfw::trade_api::trade_order_ticket_recommend_score_index_key::get_invalid_instance();
  if (!with_view->view_key.is_page_start()) {
    bound_exclude = atfw::trade_api::trade_order_ticket_recommend_score_index_key{with_view->get_bound_exclude()};
  }

  auto iter = kind_cache.lower_bound(bound_exclude);
  // lower_bound失败，尝试返回rbegin
  if (iter == kind_cache.end()) {
    if (is_recommend_order_ticket_view_cache_valid(kind_cache.rbegin()->second)) {
      LOCAL_DEBUG_LOG("SEARCH_CACHE kind {} group_id {} return rbegin", kind, with_view->group_id);
      return kind_cache.rbegin()->second;
    } else {
      LOCAL_DEBUG_LOG("SEARCH_CACHE kind {} group_id {} return nullptr", kind, with_view->group_id);
      return nullptr;
    }
  }

  // 不断尝试向前回退，找到小于等于bound的可用缓存
  while (iter->first > bound_exclude) {
    if (iter == kind_cache.begin()) {
      LOCAL_DEBUG_LOG("SEARCH_CACHE kind {} group_id {} return nullptr", kind, with_view->group_id);
      return nullptr;
    }
    iter--;
  }
  if (is_recommend_order_ticket_view_cache_valid(iter->second)) {
    return iter->second;
  }

  // 不断向前回退，找到可用缓存
  while (!is_recommend_order_ticket_view_cache_valid(iter->second)) {
    LOCAL_DEBUG_LOG("SEARCH_CACHE kind {} group_id {} cache invalid. back iter", kind, with_view->group_id);
    if (iter == kind_cache.begin()) {
      return nullptr;
    }
    iter--;
  }

  if (is_recommend_order_ticket_view_cache_valid(iter->second)) {
    return iter->second;
  }
  LOCAL_DEBUG_LOG("SEARCH_CACHE kind {} group_id {} return nullptr", kind, with_view->group_id);
  return nullptr;
}

bool global_search_cache_manager::check_recommend_order_tickets_cache_valid_count(
    uint32_t kind, order_ticket_recommend_score_map<atfw::trade::DTradeOrderTicketMeta>& basic_orders, size_t count,
    global_trade_order_ticket_recommend_score_index_key& search_bound, time_t now,
    atfw::trade::EnTradePriceMode price_mode, const atfw::trade::DTradeOrderTicketSearchRule* search_rule,
    std::string info, bool more_data) {
  if (!more_data) {
    LOCAL_DEBUG_LOG("SEARCH_CACHE !more_data. return");
    return true;
  }

  auto iter = basic_orders.lower_bound(search_bound);
  LOCAL_DEBUG_LOG("SEARCH_CACHE iter==end {}", iter == basic_orders.end());
  if (iter != basic_orders.end()) {
    LOCAL_DEBUG_LOG(
        "SEARCH_CACHE {}. lower_bound iter recommend_sp {} rarity {} price {} order_id "
        "{}",
        info, iter->first.recommend_sp, iter->first.rarity, iter->first.price, iter->first.order_ticket_id);
  }

#if defined(PROJECT_TRADE_DEBUG_VERBOSE) && PROJECT_TRADE_DEBUG_VERBOSE
  // TODO(supercwang) delete debug code
  if (!basic_orders.empty()) {
    auto begin_key = basic_orders.begin()->first;
    LOCAL_DEBUG_LOG("SEARCH_CACHE {}. begin recommend_sp {} rarity {} price {} order_id {}", info,
                    begin_key.recommend_sp, begin_key.rarity, begin_key.price, begin_key.order_ticket_id);

    auto rbegin_key = basic_orders.rbegin()->first;
    LOCAL_DEBUG_LOG("SEARCH_CACHE {}. rbegin recommend_sp {} rarity {} price {} order_id {}", info,
                    rbegin_key.recommend_sp, rbegin_key.rarity, rbegin_key.price, rbegin_key.order_ticket_id);
  }
#endif

  size_t valid_count = 0;
  int32_t ii = 0;
  for (; iter != basic_orders.end(); ++iter) {
    if (valid_count >= count) {
      break;
    }
    ii++;
    LOCAL_DEBUG_LOG("SEARCH_CACHE {}. check {} / {} recommend_sp {} rarity {} price {} order_id {}", info, ii,
                    basic_orders.size(), iter->first.recommend_sp, iter->first.rarity, iter->first.price,
                    iter->first.order_ticket_id);
    if (check_order_ticket_match<atfw::util::nostd::remove_cvref_t<decltype(iter->first)>>(now, price_mode,
                                                                                           iter->second, search_rule)) {
      ++valid_count;
    } else {
      LOCAL_DEBUG_LOG("SEARCH_CACHE {}. not check_order_ticket_match", info);
    }
  }
  LOCAL_DEBUG_LOG("SEARCH_CACHE kind {} valid_count {} count {} more_data {}", kind, valid_count, count, more_data);
  if (valid_count >= count) {
    return true;
  }
  return false;
}

std::pair<bool, atfw::util::memory::strong_rc_ptr<global_search_cache_manager::recommend_order_ticket_view_cache>>
global_search_cache_manager::check_reuse_recommend_order_tickets_bound_view_cache(
    uint32_t kind, const area_product_view_key_with_group* with_view, size_t count,
    global_trade_order_ticket_recommend_score_index_key& search_bound, time_t now,
    atfw::trade::EnTradePriceMode price_mode, const atfw::trade::DTradeOrderTicketSearchRule* search_rule,
    const std::vector<int32_t>& wear_parts) {
  if (!with_view) {
    return {false, nullptr};
  }
  auto bound_cache_ptr = lower_bound_recommend_order_ticket_cache(kind, with_view);
  if (!bound_cache_ptr) {
    LOCAL_DEBUG_LOG("SEARCH_CACHE !bound_cache_ptr. return false");
    return {false, nullptr};
  }
  if (!bound_cache_ptr->loaded) {
    LOCAL_DEBUG_LOG("SEARCH_CACHE !bound_cache_ptr->loaded. return false");
    return {false, nullptr};
  }
  if (!bound_cache_ptr->response) {
    LOCAL_DEBUG_LOG("SEARCH_CACHE !bound_cache_ptr->response. return false");
    return {false, nullptr};
  }
  if (!bound_cache_ptr->more_data) {
    // 没有more_data则只能尝试复用缓存
    LOCAL_DEBUG_LOG("SEARCH_CACHE !bound_cache_ptr->more_data. return true");
    return {true, bound_cache_ptr};
  }

  auto& orders = bound_cache_ptr->response->basic_orders;
  if (static_cast<size_t>(orders.size()) < count && bound_cache_ptr->more_data) {
    LOCAL_DEBUG_LOG("SEARCH_CACHE orders.size {} < count {}. return false", orders.size(), count);
    return {false, nullptr};
  }

  // wear_part
  if (global_recommend_order_ticket_view_data_type::kRarityWearPart ==
      get_order_ticket_data_type(static_cast<recommend_order_ticket_kind>(kind))) {
    for (auto& wear_part : wear_parts) {
      auto one_iter = bound_cache_ptr->response->rarity_wear_part_orders.find(wear_part);
      if (bound_cache_ptr->response->rarity_wear_part_orders.end() == one_iter) {
        LOCAL_DEBUG_LOG("SEARCH_CACHE missing_partly true. kind {} missing wear_part {}", kind, wear_part);
        return {false, nullptr};
      }

      if (!one_iter->second.more_data) {
        // 非more_data，无需判断后续拉取
        continue;
      }
      // wear_part，判断对应零页缓存
      if (check_recommend_order_tickets_cache_valid_count(kind, one_iter->second.orders, count, search_bound, now,
                                                          price_mode, search_rule, " wear_part",
                                                          one_iter->second.more_data)) {
        LOCAL_DEBUG_LOG("SEARCH_CACHE missing_partly true.kind {} wear_part {} count {} more_data {}", kind, wear_part,
                        count, one_iter->second.more_data);
        return {false, nullptr};
      }
    }
  }

  LOCAL_DEBUG_LOG(
      "SEARCH_CACHE kind {} BOUND_CACHE. search_bound recommend_sp {} rarity {} price {} "
      "order_id {}",
      kind, search_bound.recommend_sp, search_bound.rarity, search_bound.price, search_bound.order_ticket_id);

  if (check_recommend_order_tickets_cache_valid_count(kind, orders, count, search_bound, now, price_mode, search_rule,
                                                      "BOUND_CACHE", bound_cache_ptr->more_data)) {
    return {true, bound_cache_ptr};
  }

  return {false, nullptr};
}

atfw::util::memory::strong_rc_ptr<global_search_cache_manager::recommend_order_ticket_view_cache>
global_search_cache_manager::mutable_recommend_order_ticket_cache(recommend_order_ticket_kind kind, uint64_t group_id,
                                                                  int32_t area_code, int32_t trade_market_id,
                                                                  int32_t order_ticket_type,
                                                                  const area_product_view_key_with_group* with_view) {
  auto int_kind = static_cast<uint32_t>(kind);
  if (int_kind >= static_cast<uint32_t>(recommend_order_ticket_kind::kMax)) {
    return nullptr;
  }

  if (nullptr == with_view) {
    area_market_order_type_order_key key{area_code, trade_market_id, order_ticket_type, group_id};

    auto iter = lru_cache_recomend_order_ticket_default_[int_kind].find(key, false);
    if (iter != lru_cache_recomend_order_ticket_default_[int_kind].end()) {
      if (iter->second && iter->second->expired_timepoint > atfw::util::time::time_utility::now()) {
        return iter->second;
      }
      lru_cache_recomend_order_ticket_default_[int_kind].erase(iter);
      ++stats_recommend_order_ticket_.minute.remove_cache_count;
      ++stats_recommend_order_ticket_.hour.remove_cache_count;
      ++stats_recommend_order_ticket_.day.remove_cache_count;
      ++stats_recommend_order_ticket_.sum.remove_cache_count;
    }

    atfw::util::memory::strong_rc_ptr<recommend_order_ticket_view_cache> new_cache =
        atfw::util::memory::make_strong_rc<recommend_order_ticket_view_cache>();
    if (new_cache) {
      new_cache->expired_timepoint = atfw::util::time::time_utility::now();
      new_cache->expired_timepoint +=
          std::chrono::seconds{logic_config::me()->get_logic().trade().order_ticket_recommend_timeout().seconds()};
      new_cache->expired_timepoint +=
          std::chrono::nanoseconds{logic_config::me()->get_logic().trade().order_ticket_recommend_timeout().nanos()};
      new_cache->more_data = false;
      new_cache->is_zero_page_cache = false;

      lru_cache_recomend_order_ticket_default_[int_kind].insert_key_value(key, new_cache);
      ++stats_recommend_order_ticket_.minute.add_cache_count;
      ++stats_recommend_order_ticket_.hour.add_cache_count;
      ++stats_recommend_order_ticket_.day.add_cache_count;
      ++stats_recommend_order_ticket_.sum.add_cache_count;
    }

    return new_cache;
  } else {
    // 零页索引为了兼容bound查找，赋值最小bound
    auto bound_exclude = atfw::trade_api::trade_order_ticket_recommend_score_index_key::get_invalid_instance();
    if (with_view->view_key.has_bound_exclude()) {
      bound_exclude = atfw::trade_api::trade_order_ticket_recommend_score_index_key{with_view->get_bound_exclude()};
    }

    LOCAL_DEBUG_LOG("SEARCH_CACHE kind {}, group_id {} view {} bound ({}, {}, {}, {})", int_kind, with_view->group_id,
                    area_product_view_key_with_group::ignore_bound_hash_type()(*with_view), bound_exclude.recommend_sp,
                    bound_exclude.rarity, bound_exclude.price, bound_exclude.order_ticket_id);

    auto& lru_cache = lru_cache_recomend_order_ticket_view_[int_kind];
    auto& kind_all_cache = recommend_order_ticket_lower_bound_view_[int_kind];
    auto iter_lru = lru_cache.find(*with_view);
    if (iter_lru != lru_cache.end()) {
      if (iter_lru->second && iter_lru->second->expired_timepoint > atfw::util::time::time_utility::now()) {
        LOCAL_DEBUG_LOG("SEARCH_CACHE kind {} group_id {} bound ({}, {}, {}, {}) found cache {}", int_kind,
                        with_view->group_id, bound_exclude.recommend_sp, bound_exclude.rarity, bound_exclude.price,
                        bound_exclude.order_ticket_id,
                        iter_lru->first.view_key.get_label_view().get_search_rule().ShortDebugString());
        return iter_lru->second;
      }
      // 按照bound精准查找删除
      auto view_iter = kind_all_cache.find(*with_view);
      if (view_iter != kind_all_cache.end()) {
        auto bound_iter = view_iter->second.find(bound_exclude);
        if (bound_iter != view_iter->second.end()) {
          view_iter->second.erase(bound_exclude);
          if (view_iter->second.empty()) {
            kind_all_cache.erase(*with_view);
          }
        } else {
          FWLOGWARNING(
              "SEARCH_CACHE can not find bound ({}, {}, {}, {}) in kind {}, group {}, view_key {} in "
              "lru_cache_recomend_order_ticket_lower_bound_view, "
              "index mismatch",
              bound_exclude.recommend_sp, bound_exclude.rarity, bound_exclude.price, bound_exclude.order_ticket_id,
              int_kind, with_view->group_id, with_view->view_key.get_label_view().get_search_rule().ShortDebugString());
        }
      } else {
        FWLOGWARNING(
            "SEARCH_CACHE can not find kind {}, group {}, view_key {} in "
            "lru_cache_recomend_order_ticket_lower_bound_view, "
            "index mismatch",
            int_kind, with_view->group_id, with_view->view_key.get_label_view().get_search_rule().ShortDebugString());
      }

      LOCAL_DEBUG_LOG(
          "SEARCH_CACHE kind {}, group_id {}, view_key {} remove bound ({}, {}, {}, {})", int_kind, with_view->group_id,
          iter_lru->first.view_key.get_label_view().get_search_rule().ShortDebugString(), bound_exclude.recommend_sp,
          bound_exclude.rarity, bound_exclude.price, bound_exclude.order_ticket_id);

      ++stats_recommend_order_ticket_.minute.remove_cache_count;
      ++stats_recommend_order_ticket_.hour.remove_cache_count;
      ++stats_recommend_order_ticket_.day.remove_cache_count;
      ++stats_recommend_order_ticket_.sum.remove_cache_count;
      lru_cache.erase(iter_lru);
    }

    atfw::util::memory::strong_rc_ptr<recommend_order_ticket_view_cache> new_cache =
        atfw::util::memory::make_strong_rc<recommend_order_ticket_view_cache>();
    if (new_cache) {
      new_cache->expired_timepoint = atfw::util::time::time_utility::now();
      new_cache->expired_timepoint +=
          std::chrono::seconds{logic_config::me()->get_logic().trade().order_ticket_recommend_timeout().seconds()};
      new_cache->expired_timepoint +=
          std::chrono::nanoseconds{logic_config::me()->get_logic().trade().order_ticket_recommend_timeout().nanos()};
      new_cache->more_data = false;
      new_cache->is_zero_page_cache = with_view->view_key.is_page_start();

      lru_cache.insert_key_value(*with_view, new_cache);
      kind_all_cache[*with_view][bound_exclude] = new_cache;
      LOCAL_DEBUG_LOG(
          "SEARCH_CACHE kind {} group_id {} put into cache. view {} bound "
          "({}, {}, {}, {}) cache {} size {}",
          int_kind, with_view->group_id, area_product_view_key_with_group::ignore_bound_hash_type()(*with_view),
          bound_exclude.recommend_sp, bound_exclude.rarity, bound_exclude.price, bound_exclude.order_ticket_id,
          reinterpret_cast<const void*>(&kind_all_cache), kind_all_cache.size());
      ++stats_recommend_order_ticket_.minute.add_cache_count;
      ++stats_recommend_order_ticket_.hour.add_cache_count;
      ++stats_recommend_order_ticket_.day.add_cache_count;
      ++stats_recommend_order_ticket_.sum.add_cache_count;
    }

    return new_cache;
  }
}

namespace {

template <class Key, class Value>
static atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<Key, Value>>
mutable_query_product_cache_from_default_set(
    const atfw::util::memory::strong_rc_ptr<global_search_cache_manager::product_query_group>& lifetime,
    global_search_cache_manager::stats_group& stats,
    std::list<std::pair<std::chrono::system_clock::time_point, std::function<bool()>>>& timer_list,
    global_search_cache_manager::area_market_order_type_product_key key, const Key& search_bound,
    typename global_search_cache_manager::query_product_view_type_traits<Key, Value>::default_type& default_cache) {
  auto iter_key = default_cache.find(key);
  int32_t group_id = lifetime ? lifetime->group_id : 0;

  do {
    if (iter_key == default_cache.end()) {
      break;
    }

    auto iter_bound = iter_key->second.sort_bound_data.find(search_bound);
    if (iter_bound == iter_key->second.sort_bound_data.end()) {
      break;
    }
    if (!iter_bound->second) {
      break;
    }

    if (iter_bound->second->expired_timepoint > atfw::util::time::time_utility::now()) {
      FWLOGDEBUG("group {} query product use normal default cache {}:{}:{} @{}", group_id, key.area_code,
                 key.order_ticket_type, key.trade_market_id, reinterpret_cast<const void*>(iter_bound->second.get()));
      return iter_bound->second;
    }

    iter_key->second.sort_bound_data.erase(iter_bound);
    ++stats.minute.remove_cache_count;
    ++stats.hour.remove_cache_count;
    ++stats.day.remove_cache_count;
    ++stats.sum.remove_cache_count;
  } while (false);

  atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<Key, Value>> new_cache =
      atfw::util::memory::make_strong_rc<global_search_cache_manager::query_product_view_cache<Key, Value>>();
  if (new_cache) {
    new_cache->bound_key = search_bound;
    new_cache->expired_timepoint = atfw::util::time::time_utility::now();
    new_cache->expired_timepoint +=
        std::chrono::seconds{logic_config::me()->get_logic().trade().market_product_recommend_timeout().seconds()};
    new_cache->expired_timepoint +=
        std::chrono::nanoseconds{logic_config::me()->get_logic().trade().market_product_recommend_timeout().nanos()};
    new_cache->more_data = false;

    default_cache[key].sort_bound_data[search_bound] = new_cache;
    ++stats.minute.add_cache_count;
    ++stats.hour.add_cache_count;
    ++stats.day.add_cache_count;
    ++stats.sum.add_cache_count;

    // 定时器删除
    atfw::util::memory::weak_rc_ptr<global_search_cache_manager::query_product_view_cache<Key, Value>> watcher =
        new_cache;
    auto owner = &default_cache;
    FWLOGDEBUG("group {} query product add normal default cache {}:{}:{} @{}", group_id, key.area_code,
               key.order_ticket_type, key.trade_market_id, reinterpret_cast<const void*>(new_cache.get()));

    timer_list.push_back({new_cache->expired_timepoint, [lifetime, watcher, owner, key, search_bound]() {
                            // remove callback from timer
                            auto ptr = watcher.lock();
                            int32_t inner_group_id = lifetime ? lifetime->group_id : 0;

                            if (global_search_cache_manager::is_instance_destroyed()) {
                              return false;
                            }

                            if (!ptr) {
                              return false;
                            }

                            auto iter_k = owner->find(key);
                            if (iter_k == owner->end()) {
                              return false;
                            }
                            auto iter_b = iter_k->second.sort_bound_data.find(search_bound);
                            if (iter_b == iter_k->second.sort_bound_data.end()) {
                              return false;
                            }
                            bool ret = static_cast<bool>(iter_b->second);
                            if (iter_b->second && iter_b->second != ptr) {
                              return false;
                            }

                            iter_k->second.sort_bound_data.erase(iter_b);
                            if (iter_k->second.sort_bound_data.empty()) {
                              owner->erase(iter_k);
                            }

                            if (ret) {
                              FWLOGDEBUG("group {} query product remove normal default cache {}:{}:{} @{}",
                                         inner_group_id, key.area_code, key.order_ticket_type, key.trade_market_id,
                                         reinterpret_cast<const void*>(ptr.get()));
                            }
                            return ret;
                          }});
  }

  return new_cache;
}

template <class Key, class Value>
static atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<Key, Value>>
mutable_query_product_cache_from_view_set(
    const atfw::util::memory::strong_rc_ptr<global_search_cache_manager::product_query_group>& lifetime,
    global_search_cache_manager::stats_group& stats,
    std::list<std::pair<std::chrono::system_clock::time_point, std::function<bool()>>>& timer_list,
    const atfw::trade_api::area_product_view_key& with_view, const Key& search_bound,
    typename global_search_cache_manager::query_product_view_type_traits<Key, Value>::view_type& view_cache) {
  auto iter_key = view_cache.find(with_view);

  int32_t group_id = lifetime ? lifetime->group_id : 0;
  do {
    if (iter_key == view_cache.end()) {
      break;
    }

    auto iter_bound = iter_key->second.sort_bound_data.find(search_bound);
    if (iter_bound == iter_key->second.sort_bound_data.end()) {
      break;
    }
    if (!iter_bound->second) {
      break;
    }

    if (iter_bound->second->expired_timepoint > atfw::util::time::time_utility::now()) {
      FWLOGDEBUG("group {} query product use view cache {}:{}:{} @{}", group_id, with_view.get_area_code(),
                 static_cast<int32_t>(with_view.get_order_type()),
                 with_view.get_label_view().get_search_rule().trade_market_id(),
                 reinterpret_cast<const void*>(iter_bound->second.get()));
      return iter_bound->second;
    }

    iter_key->second.sort_bound_data.erase(iter_bound);
    ++stats.minute.remove_cache_count;
    ++stats.hour.remove_cache_count;
    ++stats.day.remove_cache_count;
    ++stats.sum.remove_cache_count;
  } while (false);

  atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<Key, Value>> new_cache =
      atfw::util::memory::make_strong_rc<global_search_cache_manager::query_product_view_cache<Key, Value>>();
  if (new_cache) {
    new_cache->bound_key = search_bound;
    new_cache->expired_timepoint = atfw::util::time::time_utility::now();
    new_cache->expired_timepoint +=
        std::chrono::seconds{logic_config::me()->get_logic().trade().market_product_recommend_timeout().seconds()};
    new_cache->expired_timepoint +=
        std::chrono::nanoseconds{logic_config::me()->get_logic().trade().market_product_recommend_timeout().nanos()};
    new_cache->more_data = false;

    view_cache[with_view].sort_bound_data[search_bound] = new_cache;
    ++stats.minute.add_cache_count;
    ++stats.hour.add_cache_count;
    ++stats.day.add_cache_count;
    ++stats.sum.add_cache_count;

    // 定时器删除
    atfw::util::memory::weak_rc_ptr<global_search_cache_manager::query_product_view_cache<Key, Value>> watcher =
        new_cache;
    auto owner = &view_cache;

    FWLOGDEBUG("group {} query product add view cache {}:{}:{} @{}", group_id, with_view.get_area_code(),
               static_cast<int32_t>(with_view.get_order_type()),
               with_view.get_label_view().get_search_rule().trade_market_id(),
               reinterpret_cast<const void*>(new_cache.get()));

    timer_list.push_back({new_cache->expired_timepoint, [lifetime, watcher, owner, with_view, search_bound]() {
                            // remove callback from timer
                            auto ptr = watcher.lock();
                            int32_t inner_group_id = lifetime ? lifetime->group_id : 0;

                            if (global_search_cache_manager::is_instance_destroyed()) {
                              return false;
                            }

                            if (!ptr) {
                              return false;
                            }

                            auto iter_k = owner->find(with_view);
                            if (iter_k == owner->end()) {
                              return false;
                            }
                            auto iter_b = iter_k->second.sort_bound_data.find(search_bound);
                            if (iter_b == iter_k->second.sort_bound_data.end()) {
                              return false;
                            }
                            bool ret = static_cast<bool>(iter_b->second);
                            if (iter_b->second && iter_b->second != ptr) {
                              return false;
                            }

                            iter_k->second.sort_bound_data.erase(iter_b);
                            if (iter_k->second.sort_bound_data.empty()) {
                              owner->erase(iter_k);
                            }

                            if (ret) {
                              FWLOGDEBUG("group {} query product remove view cache {}:{}:{} @{}", inner_group_id,
                                         with_view.get_area_code(), static_cast<int32_t>(with_view.get_order_type()),
                                         with_view.get_label_view().get_search_rule().trade_market_id(),
                                         reinterpret_cast<const void*>(ptr.get()));
                            }
                            return ret;
                          }});
  }

  return new_cache;
}

template <class Key, class Value>
static atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<Key, Value>>
mutable_query_product_cache(
    const atfw::util::memory::strong_rc_ptr<global_search_cache_manager::product_query_group>& lifetime,
    global_search_cache_manager::stats_group& stats,
    std::list<std::pair<std::chrono::system_clock::time_point, std::function<bool()>>>& timer_list, int32_t area_code,
    int32_t trade_market_id, int32_t order_ticket_type, const Key& search_bound,
    typename global_search_cache_manager::query_product_view_type_traits<Key, Value>::view_type& view_cache,
    typename global_search_cache_manager::query_product_view_type_traits<Key, Value>::default_type& default_cache,
    const atfw::trade_api::area_product_view_key* with_view) {
  if (nullptr == with_view) {
    global_search_cache_manager::area_market_order_type_product_key key{area_code, trade_market_id, order_ticket_type};

    return mutable_query_product_cache_from_default_set<Key, Value>(lifetime, stats, timer_list, key, search_bound,
                                                                    default_cache);
  } else {
    return mutable_query_product_cache_from_view_set<Key, Value>(lifetime, stats, timer_list, *with_view, search_bound,
                                                                 view_cache);
  }
}

template <class Key, class Value>
static atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<Key, Value>>
mutable_query_product_cache_from_default_set(
    const atfw::util::memory::strong_rc_ptr<global_search_cache_manager::product_query_group>& lifetime,
    global_search_cache_manager::stats_group& stats,
    std::list<std::pair<std::chrono::system_clock::time_point, std::function<bool()>>>& timer_list,
    global_search_cache_manager::area_market_order_type_product_key key,
    global_search_cache_manager::query_product_custom_index_map_key wear_part_key, const Key& search_bound,
    typename global_search_cache_manager::query_product_view_type_traits<Key, Value>::wear_part_default_type&
        default_cache) {
  auto iter_key = default_cache.find(key);
  int32_t group_id = lifetime ? lifetime->group_id : 0;

  do {
    if (iter_key == default_cache.end()) {
      break;
    }

    auto iter_wear_part = iter_key->second.find(wear_part_key);
    if (iter_wear_part == iter_key->second.end()) {
      break;
    }

    auto iter_bound = iter_wear_part->second.sort_bound_data.find(search_bound);
    if (iter_bound == iter_wear_part->second.sort_bound_data.end()) {
      break;
    }
    if (!iter_bound->second) {
      break;
    }

    if (iter_bound->second->expired_timepoint > atfw::util::time::time_utility::now()) {
      FWLOGDEBUG("group {} query product use wear part default cache {}:{}:{} wear_part/gear_sub_type: {} @{}",
                 group_id, key.area_code, key.order_ticket_type, key.trade_market_id,
                 static_cast<int32_t>(global_search_cache_manager::get_wear_part(wear_part_key)),
                 reinterpret_cast<const void*>(iter_bound->second.get()));
      return iter_bound->second;
    }

    iter_wear_part->second.sort_bound_data.erase(iter_bound);
    ++stats.minute.remove_cache_count;
    ++stats.hour.remove_cache_count;
    ++stats.day.remove_cache_count;
    ++stats.sum.remove_cache_count;
  } while (false);

  atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<Key, Value>> new_cache =
      atfw::util::memory::make_strong_rc<global_search_cache_manager::query_product_view_cache<Key, Value>>();
  if (new_cache) {
    new_cache->bound_key = search_bound;
    new_cache->expired_timepoint = atfw::util::time::time_utility::now();
    new_cache->expired_timepoint +=
        std::chrono::seconds{logic_config::me()->get_logic().trade().market_product_recommend_timeout().seconds()};
    new_cache->expired_timepoint +=
        std::chrono::nanoseconds{logic_config::me()->get_logic().trade().market_product_recommend_timeout().nanos()};
    new_cache->more_data = false;

    default_cache[key][wear_part_key].sort_bound_data[search_bound] = new_cache;
    ++stats.minute.add_cache_count;
    ++stats.hour.add_cache_count;
    ++stats.day.add_cache_count;
    ++stats.sum.add_cache_count;

    // 定时器删除
    atfw::util::memory::weak_rc_ptr<global_search_cache_manager::query_product_view_cache<Key, Value>> watcher =
        new_cache;
    auto owner = &default_cache;
    FWLOGDEBUG("group {} query product add wear part default cache {}:{}:{} wear_part/gear_sub_type: {} @{}", group_id,
               key.area_code, key.order_ticket_type, key.trade_market_id,
               static_cast<int32_t>(global_search_cache_manager::get_wear_part(wear_part_key)),
               reinterpret_cast<const void*>(new_cache.get()));

    timer_list.push_back(
        {new_cache->expired_timepoint, [lifetime, watcher, owner, key, wear_part_key, search_bound]() {
           // remove callback from timer
           auto ptr = watcher.lock();
           int32_t inner_group_id = lifetime ? lifetime->group_id : 0;

           if (global_search_cache_manager::is_instance_destroyed()) {
             return false;
           }

           if (!ptr) {
             return false;
           }

           auto iter_k = owner->find(key);
           if (iter_k == owner->end()) {
             return false;
           }
           auto iter_w = iter_k->second.find(wear_part_key);
           if (iter_w == iter_k->second.end()) {
             return false;
           }
           auto iter_b = iter_w->second.sort_bound_data.find(search_bound);
           if (iter_b == iter_w->second.sort_bound_data.end()) {
             return false;
           }
           bool ret = static_cast<bool>(iter_b->second);
           if (iter_b->second && iter_b->second != ptr) {
             return false;
           }

           iter_w->second.sort_bound_data.erase(iter_b);
           if (iter_w->second.sort_bound_data.empty()) {
             iter_k->second.erase(iter_w);
           }

           if (iter_k->second.empty()) {
             owner->erase(iter_k);
           }

           if (ret) {
             FWLOGDEBUG(
                 "group {} query product remove wear part default cache {}:{}:{} wear_part/gear_sub_type: {} @{}",
                 inner_group_id, key.area_code, key.order_ticket_type, key.trade_market_id,
                 static_cast<int32_t>(global_search_cache_manager::get_wear_part(wear_part_key)),
                 reinterpret_cast<const void*>(ptr.get()));
           }
           return ret;
         }});
  }

  return new_cache;
}

template <class Key, class Value>
static atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<Key, Value>>
mutable_query_product_cache_from_view_set(
    const atfw::util::memory::strong_rc_ptr<global_search_cache_manager::product_query_group>& lifetime,
    global_search_cache_manager::stats_group& stats,
    std::list<std::pair<std::chrono::system_clock::time_point, std::function<bool()>>>& timer_list,
    const atfw::trade_api::area_product_view_key& with_view,
    global_search_cache_manager::query_product_custom_index_map_key wear_part_key, const Key& search_bound,
    typename global_search_cache_manager::query_product_view_type_traits<Key, Value>::wear_part_view_type& view_cache) {
  auto iter_key = view_cache.find(with_view);
  int32_t group_id = lifetime ? lifetime->group_id : 0;

  do {
    if (iter_key == view_cache.end()) {
      break;
    }

    auto iter_wear_part = iter_key->second.find(wear_part_key);
    if (iter_wear_part == iter_key->second.end()) {
      break;
    }

    auto iter_bound = iter_wear_part->second.sort_bound_data.find(search_bound);
    if (iter_bound == iter_wear_part->second.sort_bound_data.end()) {
      break;
    }
    if (!iter_bound->second) {
      break;
    }

    if (iter_bound->second->expired_timepoint > atfw::util::time::time_utility::now()) {
      FWLOGDEBUG("group {} query product use wear part view cache {}:{}:{} wear_part: {} @{}", group_id,
                 with_view.get_area_code(), static_cast<int32_t>(with_view.get_order_type()),
                 with_view.get_label_view().get_search_rule().trade_market_id(),
                 static_cast<int32_t>(global_search_cache_manager::get_wear_part(wear_part_key)),
                 reinterpret_cast<const void*>(iter_bound->second.get()));
      return iter_bound->second;
    }

    iter_wear_part->second.sort_bound_data.erase(iter_bound);
    ++stats.minute.remove_cache_count;
    ++stats.hour.remove_cache_count;
    ++stats.day.remove_cache_count;
    ++stats.sum.remove_cache_count;
  } while (false);

  atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<Key, Value>> new_cache =
      atfw::util::memory::make_strong_rc<global_search_cache_manager::query_product_view_cache<Key, Value>>();
  if (new_cache) {
    new_cache->bound_key = search_bound;
    new_cache->expired_timepoint = atfw::util::time::time_utility::now();
    new_cache->expired_timepoint +=
        std::chrono::seconds{logic_config::me()->get_logic().trade().market_product_recommend_timeout().seconds()};
    new_cache->expired_timepoint +=
        std::chrono::nanoseconds{logic_config::me()->get_logic().trade().market_product_recommend_timeout().nanos()};
    new_cache->more_data = false;

    view_cache[with_view][wear_part_key].sort_bound_data[search_bound] = new_cache;
    ++stats.minute.add_cache_count;
    ++stats.hour.add_cache_count;
    ++stats.day.add_cache_count;
    ++stats.sum.add_cache_count;

    // 定时器删除
    atfw::util::memory::weak_rc_ptr<global_search_cache_manager::query_product_view_cache<Key, Value>> watcher =
        new_cache;
    auto owner = &view_cache;

    FWLOGDEBUG("group {} query product add wear part view cache {}:{}:{} wear_part: {} @{}", group_id,
               with_view.get_area_code(), static_cast<int32_t>(with_view.get_order_type()),
               with_view.get_label_view().get_search_rule().trade_market_id(),
               static_cast<int32_t>(global_search_cache_manager::get_wear_part(wear_part_key)),
               reinterpret_cast<const void*>(new_cache.get()));

    timer_list.push_back(
        {new_cache->expired_timepoint, [lifetime, watcher, owner, with_view, wear_part_key, search_bound]() {
           // remove callback from timer
           auto ptr = watcher.lock();
           int32_t inner_group_id = lifetime ? lifetime->group_id : 0;

           if (global_search_cache_manager::is_instance_destroyed()) {
             return false;
           }

           if (!ptr) {
             return false;
           }

           auto iter_k = owner->find(with_view);
           if (iter_k == owner->end()) {
             return false;
           }
           auto iter_w = iter_k->second.find(wear_part_key);
           if (iter_w == iter_k->second.end()) {
             return false;
           }
           auto iter_b = iter_w->second.sort_bound_data.find(search_bound);
           if (iter_b == iter_w->second.sort_bound_data.end()) {
             return false;
           }
           bool ret = static_cast<bool>(iter_b->second);
           if (iter_b->second && iter_b->second != ptr) {
             return false;
           }

           iter_w->second.sort_bound_data.erase(iter_b);
           if (iter_w->second.sort_bound_data.empty()) {
             iter_k->second.erase(iter_w);
           }

           if (iter_k->second.empty()) {
             owner->erase(iter_k);
           }

           if (ret) {
             FWLOGDEBUG("group {} query product remove wear part view cache {}:{}:{} wear_part: {} @{}", inner_group_id,
                        with_view.get_area_code(), static_cast<int32_t>(with_view.get_order_type()),
                        with_view.get_label_view().get_search_rule().trade_market_id(),
                        static_cast<int32_t>(global_search_cache_manager::get_wear_part(wear_part_key)),
                        reinterpret_cast<const void*>(ptr.get()));
           }
           return ret;
         }});
  }

  return new_cache;
}

template <class Key, class Value>
static atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<Key, Value>>
mutable_query_product_cache(
    const atfw::util::memory::strong_rc_ptr<global_search_cache_manager::product_query_group>& lifetime,
    global_search_cache_manager::stats_group& stats,
    std::list<std::pair<std::chrono::system_clock::time_point, std::function<bool()>>>& timer_list, int32_t area_code,
    int32_t trade_market_id, int32_t order_ticket_type,
    global_search_cache_manager::query_product_custom_index_map_key wear_part_key, const Key& search_bound,
    typename global_search_cache_manager::query_product_view_type_traits<Key, Value>::wear_part_view_type& view_cache,
    typename global_search_cache_manager::query_product_view_type_traits<Key, Value>::wear_part_default_type&
        default_cache,
    const atfw::trade_api::area_product_view_key* with_view) {
  if (nullptr == with_view) {
    global_search_cache_manager::area_market_order_type_product_key key{area_code, trade_market_id, order_ticket_type};

    return mutable_query_product_cache_from_default_set<Key, Value>(lifetime, stats, timer_list, key, wear_part_key,
                                                                    search_bound, default_cache);
  } else {
    return mutable_query_product_cache_from_view_set<Key, Value>(lifetime, stats, timer_list, *with_view, wear_part_key,
                                                                 search_bound, view_cache);
  }
}

template <class Key, class Value>
static atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<Key, Value>>
select_query_product_cache(const global_search_cache_manager::query_product_view_bound_group<Key, Value>& cache_set,
                           const Key& search_bound) {
  if (cache_set.sort_bound_data.empty()) {
    return nullptr;
  }

  auto iter = cache_set.sort_bound_data.lower_bound(search_bound);

  // 找不到可能需要反向找最后一个
  if (iter == cache_set.sort_bound_data.end()) {
    auto riter = cache_set.sort_bound_data.rbegin();
    if (search_bound < riter->first) {
      return nullptr;
    } else {
      return riter->second;
    }
  }

  // 相等则直接返回
  if (iter->first == search_bound) {
    return iter->second;
  }

  if (iter == cache_set.sort_bound_data.begin()) {
    // 向前没有数据
    return nullptr;
  }
  // 否则退到上一个迭代器
  --iter;
  return iter->second;
}

template <class Value>
static atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<void, Value>>
mutable_query_standard_price_cache_from_default_set(
    const atfw::util::memory::strong_rc_ptr<global_search_cache_manager::standard_price_query_group>& lifetime,
    global_search_cache_manager::stats_group& stats,
    std::list<std::pair<std::chrono::system_clock::time_point, std::function<bool()>>>& timer_list,
    global_search_cache_manager::area_market_order_type_product_key key,
    typename global_search_cache_manager::query_standard_price_view_type_traits<void, Value>::default_type&
        default_cache) {
  auto iter_key = default_cache.find(key);
  int32_t group_id = lifetime ? lifetime->group_id : 0;

  do {
    if (iter_key == default_cache.end()) {
      break;
    }

    if (iter_key->second.sort_bound_data &&
        iter_key->second.sort_bound_data->expired_timepoint > atfw::util::time::time_utility::now()) {
      FWLOGDEBUG("group {} query standard price use normal default cache {}:{}:{} @{}", group_id, key.area_code,
                 key.order_ticket_type, key.trade_market_id,
                 reinterpret_cast<const void*>(iter_key->second.sort_bound_data.get()));
      return iter_key->second.sort_bound_data;
    }

    default_cache.erase(iter_key);
    ++stats.minute.remove_cache_count;
    ++stats.hour.remove_cache_count;
    ++stats.day.remove_cache_count;
    ++stats.sum.remove_cache_count;
  } while (false);

  atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<void, Value>> new_cache =
      atfw::util::memory::make_strong_rc<global_search_cache_manager::query_product_view_cache<void, Value>>();
  if (new_cache) {
    new_cache->expired_timepoint = atfw::util::time::time_utility::now();
    new_cache->expired_timepoint +=
        std::chrono::seconds{logic_config::me()->get_logic().trade().market_product_recommend_timeout().seconds()};
    new_cache->expired_timepoint +=
        std::chrono::nanoseconds{logic_config::me()->get_logic().trade().market_product_recommend_timeout().nanos()};

    default_cache[key].sort_bound_data = new_cache;
    ++stats.minute.add_cache_count;
    ++stats.hour.add_cache_count;
    ++stats.day.add_cache_count;
    ++stats.sum.add_cache_count;

    // 定时器删除
    atfw::util::memory::weak_rc_ptr<global_search_cache_manager::query_product_view_cache<void, Value>> watcher =
        new_cache;
    auto owner = &default_cache;
    FWLOGDEBUG("group {} query standard price add normal default cache {}:{}:{} @{}", group_id, key.area_code,
               key.order_ticket_type, key.trade_market_id, reinterpret_cast<const void*>(new_cache.get()));

    timer_list.push_back({new_cache->expired_timepoint, [lifetime, watcher, owner, key]() {
                            // remove callback from timer
                            auto ptr = watcher.lock();
                            int32_t inner_group_id = lifetime ? lifetime->group_id : 0;

                            if (global_search_cache_manager::is_instance_destroyed()) {
                              return false;
                            }

                            if (!ptr) {
                              return false;
                            }

                            auto iter_k = owner->find(key);
                            if (iter_k == owner->end()) {
                              return false;
                            }
                            if (!iter_k->second.sort_bound_data) {
                              owner->erase(iter_k);
                              return false;
                            }

                            if (iter_k->second.sort_bound_data && iter_k->second.sort_bound_data != ptr) {
                              return false;
                            }

                            owner->erase(iter_k);

                            FWLOGDEBUG("group {} query standard price remove normal default cache {}:{}:{} @{}",
                                       inner_group_id, key.area_code, key.order_ticket_type, key.trade_market_id,
                                       reinterpret_cast<const void*>(ptr.get()));
                            return true;
                          }});
  }

  return new_cache;
}

template <class Value>
static atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<void, Value>>
mutable_query_standard_price_cache_from_view_set(
    const atfw::util::memory::strong_rc_ptr<global_search_cache_manager::standard_price_query_group>& lifetime,
    global_search_cache_manager::stats_group& stats,
    std::list<std::pair<std::chrono::system_clock::time_point, std::function<bool()>>>& timer_list,
    const atfw::trade_api::area_product_view_key& with_view,
    typename global_search_cache_manager::query_standard_price_view_type_traits<void, Value>::view_type& view_cache) {
  auto iter_key = view_cache.find(with_view);

  int32_t group_id = lifetime ? lifetime->group_id : 0;
  do {
    if (iter_key == view_cache.end()) {
      break;
    }

    if (!iter_key->second.sort_bound_data) {
      break;
    }

    if (iter_key->second.sort_bound_data->expired_timepoint > atfw::util::time::time_utility::now()) {
      FWLOGDEBUG("group {} query standard price use view cache {}:{}:{} @{}", group_id, with_view.get_area_code(),
                 static_cast<int32_t>(with_view.get_order_type()),
                 with_view.get_label_view().get_search_rule().trade_market_id(),
                 reinterpret_cast<const void*>(iter_key->second.sort_bound_data.get()));
      return iter_key->second.sort_bound_data;
    }

    view_cache.erase(iter_key);
    ++stats.minute.remove_cache_count;
    ++stats.hour.remove_cache_count;
    ++stats.day.remove_cache_count;
    ++stats.sum.remove_cache_count;
  } while (false);

  atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<void, Value>> new_cache =
      atfw::util::memory::make_strong_rc<global_search_cache_manager::query_product_view_cache<void, Value>>();
  if (new_cache) {
    new_cache->expired_timepoint = atfw::util::time::time_utility::now();
    new_cache->expired_timepoint +=
        std::chrono::seconds{logic_config::me()->get_logic().trade().market_product_recommend_timeout().seconds()};
    new_cache->expired_timepoint +=
        std::chrono::nanoseconds{logic_config::me()->get_logic().trade().market_product_recommend_timeout().nanos()};

    view_cache[with_view].sort_bound_data = new_cache;
    ++stats.minute.add_cache_count;
    ++stats.hour.add_cache_count;
    ++stats.day.add_cache_count;
    ++stats.sum.add_cache_count;

    // 定时器删除
    atfw::util::memory::weak_rc_ptr<global_search_cache_manager::query_product_view_cache<void, Value>> watcher =
        new_cache;
    auto owner = &view_cache;

    FWLOGDEBUG("group {} query standard price add view cache {}:{}:{} @{}", group_id, with_view.get_area_code(),
               static_cast<int32_t>(with_view.get_order_type()),
               with_view.get_label_view().get_search_rule().trade_market_id(),
               reinterpret_cast<const void*>(new_cache.get()));

    timer_list.push_back({new_cache->expired_timepoint, [lifetime, watcher, owner, with_view]() {
                            // remove callback from timer
                            auto ptr = watcher.lock();
                            int32_t inner_group_id = lifetime ? lifetime->group_id : 0;

                            if (global_search_cache_manager::is_instance_destroyed()) {
                              return false;
                            }

                            if (!ptr) {
                              return false;
                            }

                            auto iter_k = owner->find(with_view);
                            if (iter_k == owner->end()) {
                              return false;
                            }
                            if (!iter_k->second.sort_bound_data) {
                              owner->erase(iter_k);
                              return false;
                            }

                            if (iter_k->second.sort_bound_data && iter_k->second.sort_bound_data != ptr) {
                              return false;
                            }

                            owner->erase(iter_k);

                            FWLOGDEBUG("group {} query standard price remove view cache {}:{}:{} @{}", inner_group_id,
                                       with_view.get_area_code(), static_cast<int32_t>(with_view.get_order_type()),
                                       with_view.get_label_view().get_search_rule().trade_market_id(),
                                       reinterpret_cast<const void*>(ptr.get()));
                            return true;
                          }});
  }

  return new_cache;
}

template <class Value>
static atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<void, Value>>
mutable_query_standard_price_cache_internal(
    const atfw::util::memory::strong_rc_ptr<global_search_cache_manager::standard_price_query_group>& lifetime,
    global_search_cache_manager::stats_group& stats,
    std::list<std::pair<std::chrono::system_clock::time_point, std::function<bool()>>>& timer_list, int32_t area_code,
    int32_t trade_market_id, int32_t order_ticket_type,
    typename global_search_cache_manager::query_standard_price_view_type_traits<void, Value>::view_type& view_cache,
    typename global_search_cache_manager::query_standard_price_view_type_traits<void, Value>::default_type&
        default_cache,
    const atfw::trade_api::area_product_view_key* with_view) {
  if (nullptr == with_view) {
    global_search_cache_manager::area_market_order_type_product_key key{area_code, trade_market_id, order_ticket_type};

    return mutable_query_standard_price_cache_from_default_set<Value>(lifetime, stats, timer_list, key, default_cache);
  } else {
    return mutable_query_standard_price_cache_from_view_set<Value>(lifetime, stats, timer_list, *with_view, view_cache);
  }
}

}  // namespace

atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<
    atfw::trade_api::product_index_hot_sale_key, global_query_product_view_data_hot_sale>>
global_search_cache_manager::select_query_product_cache_hot_sale(
    int32_t group_id, int32_t area_code, int32_t trade_market_id, int32_t order_ticket_type,
    const atfw::trade_api::product_index_hot_sale_key& search_bound,
    const atfw::trade_api::area_product_view_key* with_view) const {
  auto iter_group = product_query_group_cache_.find(group_id);
  if (iter_group == product_query_group_cache_.end()) {
    return nullptr;
  }
  if (!iter_group->second) {
    return nullptr;
  }

  if (nullptr == with_view) {
    global_search_cache_manager::area_market_order_type_product_key key{area_code, trade_market_id, order_ticket_type};

    auto iter_key = iter_group->second->hot_sale_default.find(key);
    if (iter_key == iter_group->second->hot_sale_default.end()) {
      return nullptr;
    }

    return select_query_product_cache(iter_key->second, search_bound);
  } else {
    auto iter_key = iter_group->second->hot_sale_view.find(*with_view);
    if (iter_key == iter_group->second->hot_sale_view.end()) {
      return nullptr;
    }

    return select_query_product_cache(iter_key->second, search_bound);
  }
}

atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache_hot_sale>
global_search_cache_manager::mutable_query_product_cache_hot_sale(
    int32_t group_id, int32_t area_code, int32_t trade_market_id, int32_t order_ticket_type,
    const atfw::trade_api::product_index_hot_sale_key& search_bound,
    const atfw::trade_api::area_product_view_key* with_view) {
  if (group_id <= 0) {
    return nullptr;
  }
  auto& group_data_ptr = product_query_group_cache_[group_id];
  if (!group_data_ptr) {
    group_data_ptr = atfw::util::memory::make_strong_rc<product_query_group>(group_id);
    if (!group_data_ptr) {
      return nullptr;
    }
    group_data_ptr->group_id = group_id;
  }

  return mutable_query_product_cache<atfw::trade_api::product_index_hot_sale_key,
                                     global_query_product_view_data_hot_sale>(
      group_data_ptr, stats_query_product_, product_query_expire_list_, area_code, trade_market_id, order_ticket_type,
      search_bound, group_data_ptr->hot_sale_view, group_data_ptr->hot_sale_default, with_view);
}

void global_search_cache_manager::pack_query_product_request_to_index_hot_sale(
    rpc::context& ctx, global_query_product_group_cache& group_cache) {
  if (nullptr == group_cache.hot_sale_query_rule) {
    return;
  }

  atfw::trade_api::product_index_hot_sale_key search_bound = atfw::trade_api::product_index_hot_sale_key::min();

  if (group_cache.hot_sale_query_rule->has_filter_rule() &&
      group_cache.hot_sale_query_rule->filter_rule().has_bound()) {
    assign_query_product_key(search_bound, group_cache.hot_sale_query_rule->filter_rule().bound());
  }

  if (group_cache.index_fetch_request == nullptr) {
    group_cache.index_fetch_request = ctx.create<atfw::trade::SSTradeConditionIndexReq>();
    if (group_cache.index_fetch_request == nullptr) {
      return;
    }
    group_cache.index_fetch_request->mutable_query()->set_area_code(group_cache.area_code);
    group_cache.index_fetch_request->mutable_query()->set_trade_market_id(group_cache.trade_market_id);
    group_cache.index_fetch_request->mutable_query()->set_order_type(group_cache.order_type);
  }

  protobuf_copy_message(*group_cache.index_fetch_request->mutable_query()->mutable_hot_sale_rule(),
                        *group_cache.hot_sale_query_rule);

  group_cache.hot_sale_cache =
      mutable_query_product_cache_hot_sale(group_cache.group_id, group_cache.area_code, group_cache.trade_market_id,
                                           group_cache.order_type, search_bound, group_cache.hot_sale_with_view.get());
}

void global_search_cache_manager::pack_query_product_request_to_search_hot_sale(
    rpc::context& ctx, global_query_product_group_cache& group_cache, int32_t average_prefect_group_count) {
  if (nullptr == group_cache.hot_sale_query_rule) {
    return;
  }

  atfw::trade_api::product_index_hot_sale_key search_bound = atfw::trade_api::product_index_hot_sale_key::min();

  if (group_cache.hot_sale_query_rule->has_filter_rule() &&
      group_cache.hot_sale_query_rule->filter_rule().has_bound()) {
    assign_query_product_key(search_bound, group_cache.hot_sale_query_rule->filter_rule().bound());
  }

  if (group_cache.search_fetch_request == nullptr) {
    group_cache.search_fetch_request = ctx.create<atfw::trade::SSTradeSearchQueryProductByGroupReq::GroupRule>();
    if (group_cache.search_fetch_request == nullptr) {
      return;
    }
    group_cache.search_fetch_request->set_group_id(group_cache.group_id);
    group_cache.search_fetch_request->mutable_query()->set_area_code(group_cache.area_code);
    group_cache.search_fetch_request->mutable_query()->set_trade_market_id(group_cache.trade_market_id);
    group_cache.search_fetch_request->mutable_query()->set_order_type(group_cache.order_type);
  }

  protobuf_copy_message(*group_cache.search_fetch_request->mutable_query()->mutable_hot_sale_rule(),
                        *group_cache.hot_sale_query_rule);
  if (average_prefect_group_count > 1) {
    int32_t prefetch_count = group_cache.search_fetch_request->query().hot_sale_rule().count();
    prefetch_count = (prefetch_count + average_prefect_group_count - 1) / average_prefect_group_count;
    int32_t recommend_product_max_prefetch_count_per_group =
        logic_config::me()->get_server_cfg().tradesvr().search().recommend_product_max_prefetch_count_per_group();
    if (recommend_product_max_prefetch_count_per_group > 0 &&
        prefetch_count > recommend_product_max_prefetch_count_per_group) {
      prefetch_count = recommend_product_max_prefetch_count_per_group;
    }
    int32_t recommend_product_min_prefetch_count_per_group =
        logic_config::me()->get_server_cfg().tradesvr().search().recommend_product_min_prefetch_count_per_group();
    if (recommend_product_min_prefetch_count_per_group > 0 &&
        prefetch_count < recommend_product_min_prefetch_count_per_group) {
      prefetch_count = recommend_product_min_prefetch_count_per_group;
    }
    group_cache.search_fetch_request->mutable_query()->mutable_hot_sale_rule()->set_count(prefetch_count);
  }

  group_cache.hot_sale_cache =
      mutable_query_product_cache_hot_sale(group_cache.group_id, group_cache.area_code, group_cache.trade_market_id,
                                           group_cache.order_type, search_bound, group_cache.hot_sale_with_view.get());
}

void global_search_cache_manager::unpack_query_product_response_hot_sale(
    global_query_product_group_cache& group_cache, atfw::trade::DTradeRecommendProductResult& result) {
  if (nullptr == group_cache.hot_sale_query_rule || nullptr == group_cache.hot_sale_cache) {
    return;
  }

  atfw::trade_api::product_index_hot_sale_key search_bound = atfw::trade_api::product_index_hot_sale_key::min();

  if (group_cache.hot_sale_query_rule->has_filter_rule() &&
      group_cache.hot_sale_query_rule->filter_rule().has_bound()) {
    assign_query_product_key(search_bound, group_cache.hot_sale_query_rule->filter_rule().bound());
  }

  if (!group_cache.hot_sale_cache->response) {
    group_cache.hot_sale_cache->response =
        atfw::util::memory::make_strong_rc<global_query_product_view_data_hot_sale>();
    if (!group_cache.hot_sale_cache->response) {
      return;
    }
  } else {
    group_cache.hot_sale_cache->response->index_data.clear();
  }
  group_cache.hot_sale_cache->more_data = result.hot_sale_more_info();
  group_cache.hot_sale_cache->loaded = true;

  for (auto& hot_sale : *result.mutable_hot_sale_result()) {
    atfw::trade_api::product_index_hot_sale_key key = atfw::trade_api::product_index_hot_sale_key::min();
    assign_query_product_key(key, hot_sale.info().extra_info());

    protobuf_copy_message(group_cache.hot_sale_cache->response->index_data[key], *hot_sale.mutable_info());
  }
}

atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<
    atfw::trade_api::product_index_custom_index_key, global_query_product_view_data_custom_index>>
global_search_cache_manager::select_query_product_cache_wear_part(
    int32_t group_id, int32_t area_code, int32_t trade_market_id, int32_t order_ticket_type,
    query_product_custom_index_map_key wear_part_key,
    const atfw::trade_api::product_index_custom_index_key& search_bound,
    const atfw::trade_api::area_product_view_key* with_view) const {
  auto iter_group = product_query_group_cache_.find(group_id);
  if (iter_group == product_query_group_cache_.end()) {
    return nullptr;
  }
  if (!iter_group->second) {
    return nullptr;
  }

  if (nullptr == with_view) {
    global_search_cache_manager::area_market_order_type_product_key key{area_code, trade_market_id, order_ticket_type};

    auto iter_key = iter_group->second->wear_part_default.find(key);
    if (iter_key == iter_group->second->wear_part_default.end()) {
      return nullptr;
    }

    auto iter_wear_part = iter_key->second.find(wear_part_key);
    if (iter_wear_part == iter_key->second.end()) {
      return nullptr;
    }

    return select_query_product_cache(iter_wear_part->second, search_bound);
  } else {
    auto iter_key = iter_group->second->wear_part_view.find(*with_view);
    if (iter_key == iter_group->second->wear_part_view.end()) {
      return nullptr;
    }

    auto iter_wear_part = iter_key->second.find(wear_part_key);
    if (iter_wear_part == iter_key->second.end()) {
      return nullptr;
    }

    return select_query_product_cache(iter_wear_part->second, search_bound);
  }
}

atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache_wear_part>
global_search_cache_manager::mutable_query_product_cache_wear_part(
    int32_t group_id, int32_t area_code, int32_t trade_market_id, int32_t order_ticket_type,
    query_product_custom_index_map_key wear_part_key,
    const atfw::trade_api::product_index_custom_index_key& search_bound,
    const atfw::trade_api::area_product_view_key* with_view) {
  if (group_id <= 0) {
    return nullptr;
  }
  auto& group_data_ptr = product_query_group_cache_[group_id];
  if (!group_data_ptr) {
    group_data_ptr = atfw::util::memory::make_strong_rc<product_query_group>(group_id);
    if (!group_data_ptr) {
      return nullptr;
    }
    group_data_ptr->group_id = group_id;
  }

  return mutable_query_product_cache<atfw::trade_api::product_index_custom_index_key,
                                     global_query_product_view_data_custom_index>(
      group_data_ptr, stats_query_product_, product_query_expire_list_, area_code, trade_market_id, order_ticket_type,
      wear_part_key, search_bound, group_data_ptr->wear_part_view, group_data_ptr->wear_part_default, with_view);
}

void global_search_cache_manager::pack_query_product_request_to_index_custom_index(
    rpc::context& ctx, global_query_product_group_cache& group_cache,
    query_product_custom_index_map_key custom_index_key,
    const atfw::trade::DTradeIndexCustomSearchRule* custom_index_query_rule) {
  if (custom_index_query_rule == nullptr) {
    return;
  }

  atfw::trade_api::product_index_custom_index_key search_bound = atfw::trade_api::product_index_custom_index_key::min();

  if (custom_index_query_rule->has_filter_rule() && custom_index_query_rule->filter_rule().has_bound()) {
    assign_query_product_key(search_bound, custom_index_query_rule->filter_rule().bound());
  }

  if (group_cache.index_fetch_request == nullptr) {
    group_cache.index_fetch_request = ctx.create<atfw::trade::SSTradeConditionIndexReq>();
    if (group_cache.index_fetch_request == nullptr) {
      return;
    }
    group_cache.index_fetch_request->mutable_query()->set_area_code(group_cache.area_code);
    group_cache.index_fetch_request->mutable_query()->set_trade_market_id(group_cache.trade_market_id);
    group_cache.index_fetch_request->mutable_query()->set_order_type(group_cache.order_type);
  }

  auto request_rule =
      mutable_recommend_wear_part_for_rarity_range(*group_cache.index_fetch_request->mutable_query(), custom_index_key);
  if (nullptr == request_rule) {
    return;
  }
  if (request_rule->wearing_type_size() == 0) {
    protobuf_copy_message(*request_rule, *custom_index_query_rule);
    request_rule->clear_wearing_type();
  }
  request_rule->add_wearing_type(get_wear_part(custom_index_key));

  const atfw::trade_api::area_product_view_key* wear_part_view_key = nullptr;
  {
    auto iter_view = group_cache.wear_part_with_view.find(make_product_rarity_map_key(*custom_index_query_rule));
    if (iter_view != group_cache.wear_part_with_view.end()) {
      wear_part_view_key = iter_view->second.get();
    }
  }
  group_cache.wear_part_cache[custom_index_key].cache =
      mutable_query_product_cache_wear_part(group_cache.group_id, group_cache.area_code, group_cache.trade_market_id,
                                            group_cache.order_type, custom_index_key, search_bound, wear_part_view_key);
}

void global_search_cache_manager::pack_query_product_request_to_search_custom_index(
    rpc::context& ctx, global_query_product_group_cache& group_cache, query_product_custom_index_map_key wear_part_key,
    const atfw::trade::DTradeIndexCustomSearchRule* wear_part_query_rule, int32_t average_prefect_group_count) {
  if (!wear_part_query_rule) {
    return;
  }

  atfw::trade_api::product_index_custom_index_key search_bound = atfw::trade_api::product_index_custom_index_key::min();

  if (wear_part_query_rule->has_filter_rule() && wear_part_query_rule->filter_rule().has_bound()) {
    assign_query_product_key(search_bound, wear_part_query_rule->filter_rule().bound());
  }

  if (group_cache.search_fetch_request == nullptr) {
    group_cache.search_fetch_request = ctx.create<atfw::trade::SSTradeSearchQueryProductByGroupReq::GroupRule>();
    if (group_cache.search_fetch_request == nullptr) {
      return;
    }
    group_cache.search_fetch_request->set_group_id(group_cache.group_id);
    group_cache.search_fetch_request->mutable_query()->set_area_code(group_cache.area_code);
    group_cache.search_fetch_request->mutable_query()->set_trade_market_id(group_cache.trade_market_id);
    group_cache.search_fetch_request->mutable_query()->set_order_type(group_cache.order_type);
  }

  auto request_rule =
      mutable_recommend_wear_part_for_rarity_range(*group_cache.search_fetch_request->mutable_query(), wear_part_key);
  if (nullptr == request_rule) {
    return;
  }
  if (request_rule->wearing_type_size() == 0) {
    protobuf_copy_message(*request_rule, *wear_part_query_rule);
    request_rule->clear_wearing_type();
  }
  request_rule->add_wearing_type(get_wear_part(wear_part_key));

  if (average_prefect_group_count > 1) {
    int32_t prefetch_count = wear_part_query_rule->count();
    prefetch_count = (prefetch_count + average_prefect_group_count - 1) / average_prefect_group_count;
    int32_t recommend_product_max_prefetch_count_per_group =
        logic_config::me()->get_server_cfg().tradesvr().search().recommend_product_max_prefetch_count_per_group();
    if (recommend_product_max_prefetch_count_per_group > 0 &&
        prefetch_count > recommend_product_max_prefetch_count_per_group) {
      prefetch_count = recommend_product_max_prefetch_count_per_group;
    }
    int32_t recommend_product_min_prefetch_count_per_group =
        logic_config::me()->get_server_cfg().tradesvr().search().recommend_product_min_prefetch_count_per_group();
    if (recommend_product_min_prefetch_count_per_group > 0 &&
        prefetch_count < recommend_product_min_prefetch_count_per_group) {
      prefetch_count = recommend_product_min_prefetch_count_per_group;
    }
    request_rule->set_count(prefetch_count);
  }

  const atfw::trade_api::area_product_view_key* wear_part_view_key = nullptr;
  {
    auto iter_view = group_cache.wear_part_with_view.find(make_product_rarity_map_key(*wear_part_query_rule));
    if (iter_view != group_cache.wear_part_with_view.end()) {
      wear_part_view_key = iter_view->second.get();
    }
  }

  group_cache.wear_part_cache[wear_part_key].cache =
      mutable_query_product_cache_wear_part(group_cache.group_id, group_cache.area_code, group_cache.trade_market_id,
                                            group_cache.order_type, wear_part_key, search_bound, wear_part_view_key);
}

void global_search_cache_manager::unpack_query_product_response_custom_index(
    global_query_product_group_cache& group_cache, atfw::trade::DTradeRecommendProductResult& result) {
  if (group_cache.wear_part_query_rule.empty()) {
    return;
  }

  for (auto& wear_part_result : *result.mutable_rarity_wear_part_result()) {
    query_product_custom_index_map_key wear_part_key = make_product_wear_part_map_key(wear_part_result);
    auto iter_wear_part = group_cache.wear_part_cache.find(wear_part_key);
    if (iter_wear_part == group_cache.wear_part_cache.end()) {
      FWLOGWARNING("Wear part {} not found in pending caches", static_cast<int32_t>(wear_part_result.wearing_type()));
      continue;
    }
    if (!iter_wear_part->second.cache) {
      FWLOGWARNING("Wear part {} do not cache in pending caches",
                   static_cast<int32_t>(wear_part_result.wearing_type()));
      continue;
    }

    if (!iter_wear_part->second.cache->response) {
      iter_wear_part->second.cache->response =
          atfw::util::memory::make_strong_rc<global_query_product_view_data_custom_index>();
      if (!iter_wear_part->second.cache->response) {
        continue;
      }
    } else {
      iter_wear_part->second.cache->response->index_data.clear();
    }
    iter_wear_part->second.cache->more_data = wear_part_result.more_info();
    iter_wear_part->second.cache->loaded = true;

    for (auto& wear_part_info : *wear_part_result.mutable_info()) {
      atfw::trade_api::product_index_custom_index_key key = atfw::trade_api::product_index_custom_index_key::min();
      assign_query_product_key(key, wear_part_info.extra_info());
      protobuf_copy_message(iter_wear_part->second.cache->response->index_data[key], wear_part_info);
    }
  }
}

atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<
    atfw::trade_api::product_index_gear_sub_type_key, global_query_product_view_data_gear_sub_type>>
global_search_cache_manager::select_query_product_cache_gear_sub_type(
    int32_t group_id, int32_t area_code, int32_t trade_market_id, int32_t order_ticket_type,
    query_product_gear_sub_type_map_key gear_sub_type_key,
    const atfw::trade_api::product_index_gear_sub_type_key& search_bound,
    const atfw::trade_api::area_product_view_key* with_view) const {
  auto iter_group = product_query_group_cache_.find(group_id);
  if (iter_group == product_query_group_cache_.end()) {
    return nullptr;
  }
  if (!iter_group->second) {
    return nullptr;
  }

  if (nullptr == with_view) {
    global_search_cache_manager::area_market_order_type_product_key key{area_code, trade_market_id, order_ticket_type};

    auto iter_key = iter_group->second->gear_sub_type_default.find(key);
    if (iter_key == iter_group->second->gear_sub_type_default.end()) {
      return nullptr;
    }

    auto iter_gear_sub_type = iter_key->second.find(gear_sub_type_key);
    if (iter_gear_sub_type == iter_key->second.end()) {
      return nullptr;
    }

    return select_query_product_cache(iter_gear_sub_type->second, search_bound);
  } else {
    auto iter_key = iter_group->second->gear_sub_type_view.find(*with_view);
    if (iter_key == iter_group->second->gear_sub_type_view.end()) {
      return nullptr;
    }

    auto iter_gear_sub_type = iter_key->second.find(gear_sub_type_key);
    if (iter_gear_sub_type == iter_key->second.end()) {
      return nullptr;
    }

    return select_query_product_cache(iter_gear_sub_type->second, search_bound);
  }
}

atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache_gear_sub_type>
global_search_cache_manager::mutable_query_product_cache_gear_sub_type(
    int32_t group_id, int32_t area_code, int32_t trade_market_id, int32_t order_ticket_type,
    query_product_gear_sub_type_map_key gear_sub_type_key,
    const atfw::trade_api::product_index_gear_sub_type_key& search_bound,
    const atfw::trade_api::area_product_view_key* with_view) {
  if (group_id <= 0) {
    return nullptr;
  }
  auto& group_data_ptr = product_query_group_cache_[group_id];
  if (!group_data_ptr) {
    group_data_ptr = atfw::util::memory::make_strong_rc<product_query_group>(group_id);
    if (!group_data_ptr) {
      return nullptr;
    }
    group_data_ptr->group_id = group_id;
  }

  return mutable_query_product_cache<atfw::trade_api::product_index_gear_sub_type_key,
                                     global_query_product_view_data_gear_sub_type>(
      group_data_ptr, stats_query_product_, product_query_expire_list_, area_code, trade_market_id, order_ticket_type,
      gear_sub_type_key, search_bound, group_data_ptr->gear_sub_type_view, group_data_ptr->gear_sub_type_default,
      with_view);
}

void global_search_cache_manager::pack_query_product_request_to_index_gear_sub_type(
    rpc::context& ctx, global_query_product_group_cache& group_cache,
    query_product_gear_sub_type_map_key gear_sub_type_key,
    const atfw::trade::DTradeIndexRarityGearSubTypeSearchRule* gear_sub_type_query_rule) {
  if (!gear_sub_type_query_rule) {
    return;
  }

  atfw::trade_api::product_index_gear_sub_type_key search_bound =
      atfw::trade_api::product_index_gear_sub_type_key::min();

  if (gear_sub_type_query_rule->has_filter_rule() && gear_sub_type_query_rule->filter_rule().has_bound()) {
    assign_query_product_key(search_bound, gear_sub_type_query_rule->filter_rule().bound());
  }

  if (group_cache.index_fetch_request == nullptr) {
    group_cache.index_fetch_request = ctx.create<atfw::trade::SSTradeConditionIndexReq>();
    if (group_cache.index_fetch_request == nullptr) {
      return;
    }
    group_cache.index_fetch_request->mutable_query()->set_area_code(group_cache.area_code);
    group_cache.index_fetch_request->mutable_query()->set_trade_market_id(group_cache.trade_market_id);
    group_cache.index_fetch_request->mutable_query()->set_order_type(group_cache.order_type);
  }

  auto request_rule = mutable_recommend_gear_sub_type_for_rarity_range(
      *group_cache.index_fetch_request->mutable_query(), gear_sub_type_key);
  if (nullptr == request_rule) {
    return;
  }
  if (request_rule->gear_sub_type_size() == 0) {
    protobuf_copy_message(*request_rule, *gear_sub_type_query_rule);
    request_rule->clear_gear_sub_type();
  }
  request_rule->add_gear_sub_type(get_gear_sub_type(gear_sub_type_key));

  const atfw::trade_api::area_product_view_key* gear_sub_type_view_key = nullptr;
  {
    auto iter_view = group_cache.gear_sub_type_with_view.find(make_product_rarity_map_key(*gear_sub_type_query_rule));
    if (iter_view != group_cache.gear_sub_type_with_view.end()) {
      gear_sub_type_view_key = iter_view->second.get();
    }
  }
  group_cache.gear_sub_type_cache[gear_sub_type_key].cache = mutable_query_product_cache_gear_sub_type(
      group_cache.group_id, group_cache.area_code, group_cache.trade_market_id, group_cache.order_type,
      gear_sub_type_key, search_bound, gear_sub_type_view_key);
}

void global_search_cache_manager::pack_query_product_request_to_index_career_rarity_price(
    rpc::context& ctx, global_query_product_group_cache& group_cache, query_rarity_key career_rarity_price_key,
    const atfw::trade::DTradeIndexCareerRarityAffixGearsetPriceRule* career_rarity_price_query_rule) {
  if (!career_rarity_price_query_rule) {
    return;
  }

  if (group_cache.index_fetch_request == nullptr) {
    group_cache.index_fetch_request = ctx.create<atfw::trade::SSTradeConditionIndexReq>();
    if (group_cache.index_fetch_request == nullptr) {
      return;
    }
    group_cache.index_fetch_request->mutable_query()->set_area_code(group_cache.area_code);
    group_cache.index_fetch_request->mutable_query()->set_trade_market_id(group_cache.trade_market_id);
    group_cache.index_fetch_request->mutable_query()->set_order_type(group_cache.order_type);
  }

  auto request_rule = group_cache.index_fetch_request->mutable_query()->add_batch_career_rarity_price_rule();
  if (nullptr == request_rule) {
    return;
  }
  request_rule->set_career(get_career(career_rarity_price_key));
  request_rule->set_rarity(get_rarity(career_rarity_price_key));

  group_cache.career_rarity_price_cache[career_rarity_price_key].cache =
      mutable_query_product_cache_career_rarity_price(group_cache.group_id, group_cache.area_code,
                                                      group_cache.trade_market_id, group_cache.order_type,
                                                      career_rarity_price_key);
}

void global_search_cache_manager::pack_query_product_request_to_search_gear_sub_type(
    rpc::context& ctx, global_query_product_group_cache& group_cache,
    query_product_gear_sub_type_map_key gear_sub_type_key,
    const atfw::trade::DTradeIndexRarityGearSubTypeSearchRule* gear_sub_type_query_rule,
    int32_t average_prefect_group_count) {
  if (!gear_sub_type_query_rule) {
    return;
  }

  atfw::trade_api::product_index_gear_sub_type_key search_bound =
      atfw::trade_api::product_index_gear_sub_type_key::min();

  if (gear_sub_type_query_rule->has_filter_rule() && gear_sub_type_query_rule->filter_rule().has_bound()) {
    assign_query_product_key(search_bound, gear_sub_type_query_rule->filter_rule().bound());
  }

  if (group_cache.search_fetch_request == nullptr) {
    group_cache.search_fetch_request = ctx.create<atfw::trade::SSTradeSearchQueryProductByGroupReq::GroupRule>();
    if (group_cache.search_fetch_request == nullptr) {
      return;
    }
    group_cache.search_fetch_request->set_group_id(group_cache.group_id);
    group_cache.search_fetch_request->mutable_query()->set_area_code(group_cache.area_code);
    group_cache.search_fetch_request->mutable_query()->set_trade_market_id(group_cache.trade_market_id);
    group_cache.search_fetch_request->mutable_query()->set_order_type(group_cache.order_type);
  }

  auto request_rule = mutable_recommend_gear_sub_type_for_rarity_range(
      *group_cache.search_fetch_request->mutable_query(), gear_sub_type_key);
  if (nullptr == request_rule) {
    return;
  }
  if (average_prefect_group_count > 1) {
    int32_t prefetch_count = gear_sub_type_query_rule->count();
    ;
    prefetch_count = (prefetch_count + average_prefect_group_count - 1) / average_prefect_group_count;
    int32_t recommend_product_max_prefetch_count_per_group =
        logic_config::me()->get_server_cfg().tradesvr().search().recommend_product_max_prefetch_count_per_group();
    if (recommend_product_max_prefetch_count_per_group > 0 &&
        prefetch_count > recommend_product_max_prefetch_count_per_group) {
      prefetch_count = recommend_product_max_prefetch_count_per_group;
    }
    int32_t recommend_product_min_prefetch_count_per_group =
        logic_config::me()->get_server_cfg().tradesvr().search().recommend_product_min_prefetch_count_per_group();
    if (recommend_product_min_prefetch_count_per_group > 0 &&
        prefetch_count < recommend_product_min_prefetch_count_per_group) {
      prefetch_count = recommend_product_min_prefetch_count_per_group;
    }

    request_rule->set_count(prefetch_count);
  }

  if (request_rule->gear_sub_type_size() == 0) {
    protobuf_copy_message(*request_rule, *gear_sub_type_query_rule);
    request_rule->clear_gear_sub_type();
  }
  request_rule->add_gear_sub_type(get_gear_sub_type(gear_sub_type_key));

  const atfw::trade_api::area_product_view_key* gear_sub_type_view_key = nullptr;
  {
    auto iter_view = group_cache.gear_sub_type_with_view.find(make_product_rarity_map_key(*gear_sub_type_query_rule));
    if (iter_view != group_cache.gear_sub_type_with_view.end()) {
      gear_sub_type_view_key = iter_view->second.get();
    }
  }

  group_cache.gear_sub_type_cache[gear_sub_type_key].cache = mutable_query_product_cache_gear_sub_type(
      group_cache.group_id, group_cache.area_code, group_cache.trade_market_id, group_cache.order_type,
      gear_sub_type_key, search_bound, gear_sub_type_view_key);
}

atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_cache_for_career_rarity_price_result>
global_search_cache_manager::mutable_query_product_cache_career_rarity_price(int32_t group_id, int32_t area_code,
                                                                             int32_t trade_market_id,
                                                                             int32_t order_ticket_type,
                                                                             query_rarity_key career_rarity_price_key) {
  if (group_id <= 0) {
    return nullptr;
  }
  auto& group_data_ptr = product_query_group_cache_[group_id];
  if (!group_data_ptr) {
    group_data_ptr = atfw::util::memory::make_strong_rc<product_query_group>(group_id);
    if (!group_data_ptr) {
      return nullptr;
    }
    group_data_ptr->group_id = group_id;
  }

  // 缓存结构为  area_market_order_type_product_key   query_rarity_key
  // atfw::util::memory::strong_rc_ptr<query_product_view_cache<Key, Value>>
  global_search_cache_manager::area_market_order_type_product_key key{area_code, trade_market_id, order_ticket_type};
  auto& default_cache = group_data_ptr->career_rarity_price_default;
  auto iter_key = default_cache.find(key);
  do {
    if (iter_key == default_cache.end()) {
      break;
    }

    auto iter_career_rarity_price = iter_key->second.find(career_rarity_price_key);
    if (iter_career_rarity_price == iter_key->second.end()) {
      break;
    }

    if (!iter_career_rarity_price->second) {
      break;
    }

    if (iter_career_rarity_price->second->expired_timepoint > atfw::util::time::time_utility::now()) {
      FWLOGDEBUG("group {} query product use career_rarity_price default cache {}:{}:{} career_rarity_price: {} {} @{}",
                 group_id, key.area_code, key.order_ticket_type, key.trade_market_id,
                 get_career(career_rarity_price_key), get_rarity(career_rarity_price_key),
                 reinterpret_cast<const void*>(iter_career_rarity_price->second.get()));
      return iter_career_rarity_price->second;
    }

    iter_key->second.erase(iter_career_rarity_price);
    ++stats_query_product_.minute.remove_cache_count;
    ++stats_query_product_.hour.remove_cache_count;
    ++stats_query_product_.day.remove_cache_count;
    ++stats_query_product_.sum.remove_cache_count;
  } while (false);

  using cache_key_value_type =
      global_search_cache_manager::query_product_view_cache<query_rarity_key, cache_for_career_rarity_price_result>;

  atfw::util::memory::strong_rc_ptr<cache_key_value_type> new_cache =
      atfw::util::memory::make_strong_rc<cache_key_value_type>();
  if (new_cache) {
    new_cache->bound_key = career_rarity_price_key;
    new_cache->expired_timepoint = atfw::util::time::time_utility::now();
    new_cache->expired_timepoint +=
        std::chrono::seconds{logic_config::me()->get_logic().trade().market_product_recommend_timeout().seconds()};
    new_cache->expired_timepoint +=
        std::chrono::nanoseconds{logic_config::me()->get_logic().trade().market_product_recommend_timeout().nanos()};
    new_cache->more_data = false;

    default_cache[key][career_rarity_price_key] = new_cache;
    ++stats_query_product_.minute.add_cache_count;
    ++stats_query_product_.hour.add_cache_count;
    ++stats_query_product_.day.add_cache_count;
    ++stats_query_product_.sum.add_cache_count;

    // 定时器删除
    atfw::util::memory::weak_rc_ptr<cache_key_value_type> watcher = new_cache;
    auto owner = &default_cache;
    FWLOGDEBUG("group {} query product add career_rarity_price default cache {}:{}:{} career_rarity_price: {} {} @{}",
               group_id, key.area_code, key.order_ticket_type, key.trade_market_id, get_career(career_rarity_price_key),
               get_rarity(career_rarity_price_key), reinterpret_cast<const void*>(new_cache.get()));

    product_query_expire_list_.push_back(
        {new_cache->expired_timepoint, [group_data_ptr, watcher, owner, key, career_rarity_price_key]() {
           // remove callback from timer
           auto ptr = watcher.lock();
           int32_t inner_group_id = group_data_ptr ? group_data_ptr->group_id : 0;

           if (global_search_cache_manager::is_instance_destroyed()) {
             return false;
           }

           if (!ptr) {
             return false;
           }

           auto iter_k = owner->find(key);
           if (iter_k == owner->end()) {
             return false;
           }
           auto iter_w = iter_k->second.find(career_rarity_price_key);
           if (iter_w == iter_k->second.end()) {
             return false;
           }
           bool ret = static_cast<bool>(iter_w->second);
           if (iter_w->second && iter_w->second != ptr) {
             return false;
           }

           iter_k->second.erase(iter_w);
           if (iter_k->second.empty()) {
             owner->erase(iter_k);
           }

           if (ret) {
             FWLOGDEBUG(
                 "group {} query product removecareer_rarity_price default cache {}:{}:{} career_rarity_price: {} "
                 "{}@{}",
                 inner_group_id, key.area_code, key.order_ticket_type, key.trade_market_id,
                 global_search_cache_manager::me()->get_career(career_rarity_price_key),
                 global_search_cache_manager::me()->get_rarity(career_rarity_price_key),
                 reinterpret_cast<const void*>(ptr.get()));
           }
           return ret;
         }});
  }

  return new_cache;
}

void global_search_cache_manager::pack_query_product_request_to_search_career_rarity_price(
    rpc::context& ctx, global_query_product_group_cache& group_cache, query_rarity_key career_rarity_price_key,
    const atfw::trade::DTradeIndexCareerRarityAffixGearsetPriceRule* career_rarity_price_rule) {
  if (!career_rarity_price_rule) {
    return;
  }

  if (group_cache.search_fetch_request == nullptr) {
    group_cache.search_fetch_request = ctx.create<atfw::trade::SSTradeSearchQueryProductByGroupReq::GroupRule>();
    if (group_cache.search_fetch_request == nullptr) {
      return;
    }
    auto query_ptr = group_cache.search_fetch_request->mutable_query();
    if (!query_ptr) {
      return;
    }
    group_cache.search_fetch_request->set_group_id(group_cache.group_id);
    query_ptr->set_area_code(group_cache.area_code);
    query_ptr->set_trade_market_id(group_cache.trade_market_id);
    query_ptr->set_order_type(group_cache.order_type);
  }

  auto request_rule = group_cache.search_fetch_request->mutable_query()->add_batch_career_rarity_price_rule();
  if (nullptr == request_rule) {
    return;
  }
  request_rule->set_career(get_career(career_rarity_price_key));
  request_rule->set_rarity(get_rarity(career_rarity_price_key));

  group_cache.career_rarity_price_cache[career_rarity_price_key].cache =
      mutable_query_product_cache_career_rarity_price(group_cache.group_id, group_cache.area_code,
                                                      group_cache.trade_market_id, group_cache.order_type,
                                                      career_rarity_price_key);
}

void global_search_cache_manager::unpack_query_product_response_gear_sub_type(
    global_query_product_group_cache& group_cache, atfw::trade::DTradeRecommendProductResult& result) {
  if (group_cache.gear_sub_type_query_rule.empty()) {
    return;
  }

  for (auto& gear_sub_type_result : *result.mutable_rarity_gear_sub_type_result()) {
    query_product_gear_sub_type_map_key gear_sub_type_key = make_product_gear_sub_type_map_key(gear_sub_type_result);
    auto iter_gear_sub_type = group_cache.gear_sub_type_cache.find(gear_sub_type_key);
    if (iter_gear_sub_type == group_cache.gear_sub_type_cache.end()) {
      FWLOGWARNING("gear_sub_type {} not found in pending caches",
                   static_cast<int32_t>(gear_sub_type_result.gear_sub_type()));
      continue;
    }
    if (!iter_gear_sub_type->second.cache) {
      FWLOGWARNING("gear_sub_type {} do not cache in pending caches",
                   static_cast<int32_t>(gear_sub_type_result.gear_sub_type()));
      continue;
    }

    if (!iter_gear_sub_type->second.cache->response) {
      iter_gear_sub_type->second.cache->response =
          atfw::util::memory::make_strong_rc<global_query_product_view_data_gear_sub_type>();
      if (!iter_gear_sub_type->second.cache->response) {
        continue;
      }
    } else {
      iter_gear_sub_type->second.cache->response->index_data.clear();
    }
    iter_gear_sub_type->second.cache->more_data = gear_sub_type_result.more_info();
    iter_gear_sub_type->second.cache->loaded = true;

    for (auto& gear_sub_type_info : *gear_sub_type_result.mutable_info()) {
      atfw::trade_api::product_index_gear_sub_type_key key = atfw::trade_api::product_index_gear_sub_type_key::min();
      assign_query_product_key(key, gear_sub_type_info.extra_info());
      protobuf_copy_message(iter_gear_sub_type->second.cache->response->index_data[key], gear_sub_type_info);
    }
  }
}

atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<
    atfw::trade_api::product_index_search_key, global_query_product_view_data_custom_search>>
global_search_cache_manager::select_query_product_cache_search(
    int32_t group_id, int32_t area_code, int32_t trade_market_id, int32_t order_ticket_type,
    const atfw::trade_api::product_index_search_key& search_bound,
    const atfw::trade_api::area_product_view_key* with_view) const {
  auto iter_group = product_query_group_cache_.find(group_id);
  if (iter_group == product_query_group_cache_.end()) {
    return nullptr;
  }
  if (!iter_group->second) {
    return nullptr;
  }

  if (nullptr == with_view) {
    global_search_cache_manager::area_market_order_type_product_key key{area_code, trade_market_id, order_ticket_type};

    auto iter_key = iter_group->second->custom_search_default.find(key);
    if (iter_key == iter_group->second->custom_search_default.end()) {
      return nullptr;
    }

    return select_query_product_cache(iter_key->second, search_bound);
  } else {
    auto iter_key = iter_group->second->custom_search_view.find(*with_view);
    if (iter_key == iter_group->second->custom_search_view.end()) {
      return nullptr;
    }

    return select_query_product_cache(iter_key->second, search_bound);
  }
}

atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<
    global_search_cache_manager::query_rarity_key, global_search_cache_manager::cache_for_career_rarity_price_result>>
global_search_cache_manager::select_query_product_cache_career_rarity_price(int32_t group_id, int32_t area_code,
                                                                            int32_t trade_market_id,
                                                                            int32_t order_ticket_type,
                                                                            const query_rarity_key& key) const {
  auto iter_group = product_query_group_cache_.find(group_id);
  if (iter_group == product_query_group_cache_.end()) {
    return nullptr;
  }
  if (!iter_group->second) {
    return nullptr;
  }
  // 缓存结构为  area_market_order_type_product_key   query_rarity_key
  // atfw::util::memory::strong_rc_ptr<query_product_view_cache<Key, Value>>
  global_search_cache_manager::area_market_order_type_product_key product_key{area_code, trade_market_id,
                                                                              order_ticket_type};
  auto iter_key = iter_group->second->career_rarity_price_default.find(product_key);
  if (iter_key == iter_group->second->career_rarity_price_default.end()) {
    return nullptr;
  }
  auto& cache_set = iter_key->second;
  if (cache_set.empty()) {
    return nullptr;
  }
  // 直接查询是否存在
  auto iter = cache_set.find(key);
  if (iter == cache_set.end()) {
    return nullptr;
  }
  return iter->second;
}

atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache_search>
global_search_cache_manager::mutable_query_product_cache_search(
    int32_t group_id, int32_t area_code, int32_t trade_market_id, int32_t order_ticket_type,
    const atfw::trade_api::product_index_search_key& search_bound,
    const atfw::trade_api::area_product_view_key* with_view) {
  if (group_id <= 0) {
    return nullptr;
  }
  auto& group_data_ptr = product_query_group_cache_[group_id];
  if (!group_data_ptr) {
    group_data_ptr = atfw::util::memory::make_strong_rc<product_query_group>(group_id);
    if (!group_data_ptr) {
      return nullptr;
    }
    group_data_ptr->group_id = group_id;
  }

  return mutable_query_product_cache<atfw::trade_api::product_index_search_key,
                                     global_query_product_view_data_custom_search>(
      group_data_ptr, stats_query_product_, product_query_expire_list_, area_code, trade_market_id, order_ticket_type,
      search_bound, group_data_ptr->custom_search_view, group_data_ptr->custom_search_default, with_view);
}

void global_search_cache_manager::pack_query_product_request_to_index_search(
    rpc::context& ctx, global_query_product_group_cache& group_cache) {
  if (nullptr == group_cache.custom_search_query_rule) {
    return;
  }

  atfw::trade_api::product_index_search_key search_bound = atfw::trade_api::product_index_search_key::min();

  if (group_cache.custom_search_query_rule->has_filter_rule() &&
      group_cache.custom_search_query_rule->filter_rule().has_bound()) {
    assign_query_product_key(search_bound, group_cache.custom_search_query_rule->filter_rule().bound());
  }

  if (group_cache.index_fetch_request == nullptr) {
    group_cache.index_fetch_request = ctx.create<atfw::trade::SSTradeConditionIndexReq>();
    if (group_cache.index_fetch_request == nullptr) {
      return;
    }
    group_cache.index_fetch_request->mutable_query()->set_area_code(group_cache.area_code);
    group_cache.index_fetch_request->mutable_query()->set_trade_market_id(group_cache.trade_market_id);
    group_cache.index_fetch_request->mutable_query()->set_order_type(group_cache.order_type);
  }

  protobuf_copy_message(*group_cache.index_fetch_request->mutable_query()->mutable_custom_search_rule(),
                        *group_cache.custom_search_query_rule);

  group_cache.custom_search_cache = mutable_query_product_cache_search(
      group_cache.group_id, group_cache.area_code, group_cache.trade_market_id, group_cache.order_type, search_bound,
      group_cache.custom_search_with_view.get());
}

void global_search_cache_manager::pack_query_product_request_to_search_search(
    rpc::context& ctx, global_query_product_group_cache& group_cache, int32_t average_prefect_group_count) {
  if (nullptr == group_cache.custom_search_query_rule) {
    return;
  }

  atfw::trade_api::product_index_search_key search_bound = atfw::trade_api::product_index_search_key::min();

  if (group_cache.custom_search_query_rule->has_filter_rule() &&
      group_cache.custom_search_query_rule->filter_rule().has_bound()) {
    assign_query_product_key(search_bound, group_cache.custom_search_query_rule->filter_rule().bound());
  }

  if (group_cache.search_fetch_request == nullptr) {
    group_cache.search_fetch_request = ctx.create<atfw::trade::SSTradeSearchQueryProductByGroupReq::GroupRule>();
    if (group_cache.search_fetch_request == nullptr) {
      return;
    }
    group_cache.search_fetch_request->set_group_id(group_cache.group_id);
    group_cache.search_fetch_request->mutable_query()->set_area_code(group_cache.area_code);
    group_cache.search_fetch_request->mutable_query()->set_trade_market_id(group_cache.trade_market_id);
    group_cache.search_fetch_request->mutable_query()->set_order_type(group_cache.order_type);
  }

  protobuf_copy_message(*group_cache.search_fetch_request->mutable_query()->mutable_custom_search_rule(),
                        *group_cache.custom_search_query_rule);
  if (average_prefect_group_count > 1) {
    int32_t prefetch_count = group_cache.search_fetch_request->query().custom_search_rule().count();
    prefetch_count = (prefetch_count + average_prefect_group_count - 1) / average_prefect_group_count;
    int32_t recommend_product_max_prefetch_count_per_group =
        logic_config::me()->get_server_cfg().tradesvr().search().recommend_product_max_prefetch_count_per_group();
    if (recommend_product_max_prefetch_count_per_group > 0 &&
        prefetch_count > recommend_product_max_prefetch_count_per_group) {
      prefetch_count = recommend_product_max_prefetch_count_per_group;
    }
    int32_t recommend_product_min_prefetch_count_per_group =
        logic_config::me()->get_server_cfg().tradesvr().search().recommend_product_min_prefetch_count_per_group();
    if (recommend_product_min_prefetch_count_per_group > 0 &&
        prefetch_count < recommend_product_min_prefetch_count_per_group) {
      prefetch_count = recommend_product_min_prefetch_count_per_group;
    }
    group_cache.search_fetch_request->mutable_query()->mutable_custom_search_rule()->set_count(prefetch_count);
  }

  group_cache.custom_search_cache = mutable_query_product_cache_search(
      group_cache.group_id, group_cache.area_code, group_cache.trade_market_id, group_cache.order_type, search_bound,
      group_cache.custom_search_with_view.get());
}

void global_search_cache_manager::unpack_query_product_response_search(
    global_query_product_group_cache& group_cache, atfw::trade::DTradeRecommendProductResult& result) {
  if (nullptr == group_cache.custom_search_query_rule || nullptr == group_cache.custom_search_cache) {
    return;
  }

  atfw::trade_api::product_index_search_key search_bound = atfw::trade_api::product_index_search_key::min();

  if (group_cache.custom_search_query_rule->has_filter_rule() &&
      group_cache.custom_search_query_rule->filter_rule().has_bound()) {
    assign_query_product_key(search_bound, group_cache.custom_search_query_rule->filter_rule().bound());
  }

  if (!group_cache.custom_search_cache->response) {
    group_cache.custom_search_cache->response =
        atfw::util::memory::make_strong_rc<global_query_product_view_data_custom_search>();
    if (!group_cache.custom_search_cache->response) {
      return;
    }
  } else {
    group_cache.custom_search_cache->response->index_data.clear();
  }
  group_cache.custom_search_cache->more_data = result.custom_search_more_info();
  group_cache.custom_search_cache->loaded = true;

  for (auto& custom_search : *result.mutable_custom_search_result()) {
    atfw::trade_api::product_index_search_key key = atfw::trade_api::product_index_search_key::min();
    assign_query_product_key(key, custom_search.info().extra_info());
    protobuf_copy_message(group_cache.custom_search_cache->response->index_data[key], *custom_search.mutable_info());
  }
}

atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_standard_price_view_cache>
global_search_cache_manager::select_query_standard_price_cache(
    int32_t group_id, int32_t area_code, int32_t trade_market_id, int32_t order_ticket_type,
    const atfw::trade_api::area_product_view_key* with_view) const {
  auto iter_group = standard_price_query_group_cache_.find(group_id);
  if (iter_group == standard_price_query_group_cache_.end()) {
    return nullptr;
  }
  if (!iter_group->second) {
    return nullptr;
  }

  if (nullptr == with_view) {
    global_search_cache_manager::area_market_order_type_product_key key{area_code, trade_market_id, order_ticket_type};

    auto iter_key = iter_group->second->standard_price_default.find(key);
    if (iter_key == iter_group->second->standard_price_default.end()) {
      return nullptr;
    }

    return iter_key->second.sort_bound_data;
  } else {
    auto iter_key = iter_group->second->standard_price_view.find(*with_view);
    if (iter_key == iter_group->second->standard_price_view.end()) {
      return nullptr;
    }

    return iter_key->second.sort_bound_data;
  }
}

atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_standard_price_view_cache>
global_search_cache_manager::mutable_query_standard_price_cache(
    int32_t group_id, int32_t area_code, int32_t trade_market_id, int32_t order_ticket_type,
    const atfw::trade_api::area_product_view_key* with_view) {
  if (group_id <= 0) {
    return nullptr;
  }
  auto& group_data_ptr = standard_price_query_group_cache_[group_id];
  if (!group_data_ptr) {
    group_data_ptr = atfw::util::memory::make_strong_rc<standard_price_query_group>(group_id);
    if (!group_data_ptr) {
      return nullptr;
    }
    group_data_ptr->group_id = group_id;
  }

  return mutable_query_standard_price_cache_internal<global_query_standard_price_data>(
      group_data_ptr, stats_standard_price_, standard_price_query_expire_list_, area_code, trade_market_id,
      order_ticket_type, group_data_ptr->standard_price_view, group_data_ptr->standard_price_default, with_view);
}

void global_search_cache_manager::pack_query_standard_price_request_to_index(
    rpc::context& ctx, global_query_standard_price_group_cache& group_cache, int64_t callback_sequence,
    const atfw::trade::DTradeIndexSearchStandardPriceRule* query_rule,
    const atfw::trade_api::area_product_view_key* query_view) {
  if (nullptr == query_rule) {
    return;
  }

  if (nullptr == group_cache.index_query_request) {
    group_cache.index_query_request = ctx.create<atfw::trade::SSTradeIndexQueryStandardPriceReq>();
    if (nullptr == group_cache.index_query_request) {
      FCTXLOGERROR(ctx, "malloc DTradeBatchQueryStandardPriceRule failed");
      return;
    }
    group_cache.index_query_request->mutable_query()->set_area_code(group_cache.area_code);
    group_cache.index_query_request->mutable_query()->set_trade_market_id(group_cache.trade_market_id);
  }

  auto group_request = group_cache.index_query_request->mutable_query()->add_batch_query_standard_price_rule();
  if (nullptr == group_request) {
    FCTXLOGERROR(ctx, "malloc batch_query_standard_price_rule failed");
    return;
  }
  protobuf_copy_message(*group_request, *query_rule);
  group_request->set_callback_sequence(callback_sequence);

  group_cache.standard_price_cache[callback_sequence] = mutable_query_standard_price_cache(
      group_cache.group_id, group_cache.area_code, group_cache.trade_market_id, query_rule->order_type(), query_view);
}

void global_search_cache_manager::pack_query_standard_price_request_to_search(
    rpc::context& ctx, global_query_standard_price_group_cache& group_cache, int64_t callback_sequence,
    const atfw::trade::DTradeIndexSearchStandardPriceRule* query_rule,
    const atfw::trade_api::area_product_view_key* query_view, int32_t average_prefect_group_count) {
  if (nullptr == query_rule) {
    return;
  }

  if (group_cache.search_query_request == nullptr) {
    group_cache.search_query_request = ctx.create<atfw::trade::SSTradeQueryStandardPriceByGroupReq::GroupRule>();
    if (group_cache.search_query_request == nullptr) {
      return;
    }
    group_cache.search_query_request->set_group_id(group_cache.group_id);
    group_cache.search_query_request->mutable_query()->set_area_code(group_cache.area_code);
    group_cache.search_query_request->mutable_query()->set_trade_market_id(group_cache.trade_market_id);
  }

  auto one_rule = group_cache.search_query_request->mutable_query()->add_batch_query_standard_price_rule();
  if (nullptr == one_rule) {
    return;
  }

  protobuf_copy_message(*one_rule, *query_rule);
  one_rule->set_callback_sequence(callback_sequence);

  if (average_prefect_group_count > 1) {
    int32_t prefetch_count = one_rule->count();
    prefetch_count = (prefetch_count + average_prefect_group_count - 1) / average_prefect_group_count;
    int32_t query_standard_price_max_prefetch_count_per_group =
        logic_config::me()->get_server_cfg().tradesvr().search().query_standard_price_max_prefetch_count_per_group();
    if (query_standard_price_max_prefetch_count_per_group > 0 &&
        prefetch_count > query_standard_price_max_prefetch_count_per_group) {
      prefetch_count = query_standard_price_max_prefetch_count_per_group;
    }
    int32_t query_standard_price_min_prefetch_count_per_group =
        logic_config::me()->get_server_cfg().tradesvr().search().query_standard_price_min_prefetch_count_per_group();
    if (query_standard_price_min_prefetch_count_per_group > 0 &&
        prefetch_count < query_standard_price_min_prefetch_count_per_group) {
      prefetch_count = query_standard_price_min_prefetch_count_per_group;
    }
    one_rule->set_count(prefetch_count);
  }

  group_cache.standard_price_cache[callback_sequence] = mutable_query_standard_price_cache(
      group_cache.group_id, group_cache.area_code, group_cache.trade_market_id, query_rule->order_type(), query_view);
}

void global_search_cache_manager::unpack_query_standard_price_response(
    global_query_standard_price_group_cache& group_cache, atfw::trade::DTradeIndexStandardPriceResult& result) {
  auto iter_rule = group_cache.query_standard_price_rule.find(result.callback_sequence());
  if (iter_rule == group_cache.query_standard_price_rule.end()) {
    return;
  }
  if (nullptr == iter_rule->second.rule) {
    return;
  }

  auto iter_cache = group_cache.standard_price_cache.find(result.callback_sequence());
  if (iter_cache == group_cache.standard_price_cache.end()) {
    return;
  }
  if (!iter_cache->second) {
    return;
  }

  if (!iter_cache->second->response) {
    iter_cache->second->response = atfw::util::memory::make_strong_rc<global_query_standard_price_data>();
  } else {
    iter_cache->second->response->index_data.clear();
  }

  // 暂不支持翻页，没有 more_data
  iter_cache->second->loaded = true;
  if (result.has_more()) {
    iter_cache->second->more_data = true;
  }

  for (auto& custom_search : *result.mutable_basic_info()) {
    atfw::trade_api::standard_price_index_key key{*iter_rule->second.rule, custom_search};

    protobuf_copy_message(iter_cache->second->response->index_data[key], custom_search);
  }
}

void global_search_cache_manager::unpack_query_product_response_career_rarity_price(
    global_query_product_group_cache& group_cache, atfw::trade::DTradeRecommendProductResult& result) {
  if (group_cache.career_rarity_price_query_rule.empty()) {
    return;
  }

  for (auto& career_rarity_affix_result : *result.mutable_career_rarity_affix_gear_set_price_result()) {
    query_rarity_key career_rarity_price_key{career_rarity_affix_result.career(), career_rarity_affix_result.rarity()};
    auto iter_career_rarity_price = group_cache.career_rarity_price_cache.find(career_rarity_price_key);
    if (iter_career_rarity_price == group_cache.career_rarity_price_cache.end()) {
      FWLOGWARNING("career_rarity_price {} {} not found in pending caches", career_rarity_affix_result.career(),
                   career_rarity_affix_result.rarity());
      continue;
    }
    if (!iter_career_rarity_price->second.cache) {
      FWLOGWARNING("Wear career_rarity_price {} {} do not cache in pending caches", career_rarity_affix_result.career(),
                   career_rarity_affix_result.rarity());
      continue;
    }

    if (!iter_career_rarity_price->second.cache->response) {
      iter_career_rarity_price->second.cache->response =
          atfw::util::memory::make_strong_rc<cache_for_career_rarity_price_result>();
      if (!iter_career_rarity_price->second.cache->response) {
        continue;
      }
    } else {
      iter_career_rarity_price->second.cache->response->clear();
    }

    for (auto& career_rarity_affix_info : career_rarity_affix_result.affix_gear_set_price_result()) {
      // 多个分组数据取最低价
      auto& response = *(iter_career_rarity_price->second.cache->response);
      auto affix_gear_set = career_rarity_affix_info.affix_gear_set();
      auto gear_sub_type = career_rarity_affix_info.gear_sub_type();
      auto min_price = career_rarity_affix_info.min_price();
      auto has_order = career_rarity_affix_info.has_order();
      auto aiffx_gear_key = std::pair<int32_t, int32_t>(affix_gear_set, gear_sub_type);
      bool new_data = false;
      bool need_update_price = false;
      if (response.find(aiffx_gear_key) == response.end()) {
        need_update_price = true;
      } else {
        auto old_min_price = response[aiffx_gear_key].min_price();
        auto old_has_order = response[aiffx_gear_key].has_order();
        if (atfw::trade_api::trade_order_ticket_recommend_single_price_value::need_update(
                atfw::trade_api::trade_order_ticket_recommend_single_price_value{old_min_price, old_has_order},
                atfw::trade_api::trade_order_ticket_recommend_single_price_value{min_price, has_order})) {
          need_update_price = true;
        }
      }
      if (need_update_price) {
        protobuf_copy_message(response[aiffx_gear_key], career_rarity_affix_info);
        new_data = true;
      }
      if (new_data) {
        LOCAL_DEBUG_LOG(
            "CAREER_RARITY_AFFIX put into cache group_id {} career {} rarity {} affix_gear {} gear_sub_type {} "
            "min_price {} has_order {}",
            group_cache.group_id, career_rarity_affix_result.career(), career_rarity_affix_result.rarity(),
            affix_gear_set, gear_sub_type, response[aiffx_gear_key].min_price(), response[aiffx_gear_key].has_order())
      }
    }
  }
}

void global_search_cache_manager::internal_pack_recommend_rules(
    atfw::trade::DTradeRecommendOrderTicketRule& target, const atfw::trade::DTradeRecommendOrderTicketRule& source,
    const recommend_order_ticket_batch_rule_map& batch_rules, const recommend_order_ticket_view_group& cache_group,
    int32_t count_scale_multi, int32_t count_scale_div) {
  target.set_area_code(source.area_code());
  target.set_trade_market_id(source.trade_market_id());
  target.set_order_ticket_type(source.order_ticket_type());

  // 零页视图模式时，source里的过滤规则和cache_group里的不一样，以实际为准
  if (source.has_sp_score_rule() &&
      cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kRecommendScore)]) {
    protobuf_copy_message(*target.mutable_sp_score_rule(), source.sp_score_rule());
    if (count_scale_multi > 0 && count_scale_div > 0 && count_scale_multi > count_scale_div) {
      target.mutable_sp_score_rule()->set_count(target.sp_score_rule().count() * count_scale_multi / count_scale_div);
    }
    if (cache_group.view_keys[static_cast<uint32_t>(recommend_order_ticket_kind::kRecommendScore)]) {
      protobuf_copy_message(*target.mutable_sp_score_rule()->mutable_filter_rule(),
                            cache_group.view_keys[static_cast<uint32_t>(recommend_order_ticket_kind::kRecommendScore)]
                                ->view_key.get_label_view()
                                .get_search_rule());
    }
  }

  if (source.has_publish_new_rule() &&
      cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kPublishNew)]) {
    protobuf_copy_message(*target.mutable_publish_new_rule(), source.publish_new_rule());
    if (count_scale_multi > 0 && count_scale_div > 0 && count_scale_multi > count_scale_div) {
      target.mutable_publish_new_rule()->set_count(target.publish_new_rule().count() * count_scale_multi /
                                                   count_scale_div);
    }
    if (cache_group.view_keys[static_cast<uint32_t>(recommend_order_ticket_kind::kPublishNew)]) {
      protobuf_copy_message(*target.mutable_publish_new_rule()->mutable_filter_rule(),
                            cache_group.view_keys[static_cast<uint32_t>(recommend_order_ticket_kind::kPublishNew)]
                                ->view_key.get_label_view()
                                .get_search_rule());
    }
  }

  if (source.has_best_selling_amount_rule() &&
      cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kBestSellingAmount)]) {
    protobuf_copy_message(*target.mutable_best_selling_amount_rule(), source.best_selling_amount_rule());
    if (count_scale_multi > 0 && count_scale_div > 0 && count_scale_multi > count_scale_div) {
      target.mutable_best_selling_amount_rule()->set_count(target.best_selling_amount_rule().count() *
                                                           count_scale_multi / count_scale_div);
    }
    if (cache_group.view_keys[static_cast<uint32_t>(recommend_order_ticket_kind::kBestSellingAmount)]) {
      protobuf_copy_message(
          *target.mutable_best_selling_amount_rule()->mutable_filter_rule(),
          cache_group.view_keys[static_cast<uint32_t>(recommend_order_ticket_kind::kBestSellingAmount)]
              ->view_key.get_label_view()
              .get_search_rule());
    }
  }

  if (source.has_best_selling_price_increase_rule() &&
      cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kBestSellingPriceIncrease)]) {
    protobuf_copy_message(*target.mutable_best_selling_price_increase_rule(),
                          source.best_selling_price_increase_rule());
    if (count_scale_multi > 0 && count_scale_div > 0 && count_scale_multi > count_scale_div) {
      target.mutable_best_selling_price_increase_rule()->set_count(target.best_selling_price_increase_rule().count() *
                                                                   count_scale_multi / count_scale_div);
    }
    if (cache_group.view_keys[static_cast<uint32_t>(recommend_order_ticket_kind::kBestSellingPriceIncrease)]) {
      protobuf_copy_message(
          *target.mutable_best_selling_price_increase_rule()->mutable_filter_rule(),
          cache_group.view_keys[static_cast<uint32_t>(recommend_order_ticket_kind::kBestSellingPriceIncrease)]
              ->view_key.get_label_view()
              .get_search_rule());
    }
  }

  if (source.has_rarity_wear_part_rule() &&
      cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kRarityWearPart)]) {
    protobuf_copy_message(*target.mutable_rarity_wear_part_rule(), source.rarity_wear_part_rule());
    if (count_scale_multi > 0 && count_scale_div > 0 && count_scale_multi > count_scale_div) {
      target.mutable_rarity_wear_part_rule()->set_count(target.rarity_wear_part_rule().count() * count_scale_multi /
                                                        count_scale_div);
    }

    // 在拉取二级大类时，我们拉取所有大类的推荐。在返回给客户端前再来摘选rpc请求需要的信息
    target.mutable_rarity_wear_part_rule()->clear_wear_parts();
    int32_t wear_part_available_count = PROJECT_NAMESPACE_ID::EnItemWearPart_descriptor()->value_count();
    if (wear_part_available_count < 128) {
      target.mutable_rarity_wear_part_rule()->mutable_wear_parts()->Reserve(wear_part_available_count);
    } else {
      target.mutable_rarity_wear_part_rule()->mutable_wear_parts()->Reserve(128);
    }
    for (int i = 0; i < PROJECT_NAMESPACE_ID::EnItemWearPart_descriptor()->value_count(); ++i) {
      if (PROJECT_NAMESPACE_ID::EnItemWearPart_descriptor()->value(i)->number() <= 0) {
        continue;
      }

      target.mutable_rarity_wear_part_rule()->add_wear_parts(static_cast<PROJECT_NAMESPACE_ID::EnItemWearPart>(
          PROJECT_NAMESPACE_ID::EnItemWearPart_descriptor()->value(i)->number()));
    }

    if (cache_group.view_keys[static_cast<uint32_t>(recommend_order_ticket_kind::kRarityWearPart)]) {
      protobuf_copy_message(*target.mutable_rarity_wear_part_rule()->mutable_filter_rule(),
                            cache_group.view_keys[static_cast<uint32_t>(recommend_order_ticket_kind::kRarityWearPart)]
                                ->view_key.get_label_view()
                                .get_search_rule());
    }
  }

  // Batch
  for (auto& batch_cache : cache_group.batch) {
    auto batch_rule = target.add_batch_rule();
    if (nullptr == batch_rule) {
      continue;
    }
    auto batch_rule_iter = batch_rules.find(batch_cache.first);
    if (batch_rule_iter == batch_rules.end()) {
      continue;
    }
    if (nullptr == batch_rule_iter->second) {
      continue;
    }

    batch_rule->set_sequence(batch_cache.first);
    protobuf_copy_message(*batch_rule->mutable_rule(), batch_rule_iter->second->rule());
    if (batch_rule_iter->second->has_private_data()) {
      protobuf_copy_message(*batch_rule->mutable_private_data(), batch_rule_iter->second->private_data());
    }

    if (count_scale_multi > 0 && count_scale_div > 0 && count_scale_multi > count_scale_div) {
      batch_rule->mutable_rule()->set_count(batch_rule->rule().count() * count_scale_multi / count_scale_div);
    }
    if (batch_cache.second.view_key) {
      protobuf_copy_message(*target.mutable_sp_score_rule()->mutable_filter_rule(),
                            batch_cache.second.view_key->view_key.get_label_view().get_search_rule());
    }
  }
}

void global_search_cache_manager::internal_unpack_recommend_rules(
    const atfw::trade::DTradeRecommendOrderTicketResult& result, const recommend_order_ticket_view_group& cache_group) {
  if (cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kRecommendScore)]) {
    if (result.has_sp_score_result()) {
      merge_cache_data(*cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kRecommendScore)],
                       result.sp_score_result());
    } else {
      cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kRecommendScore)]->more_data = false;
      cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kRecommendScore)]->loaded = true;
    }
  }

  if (cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kPublishNew)]) {
    if (result.has_publish_new_result()) {
      merge_cache_data(*cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kPublishNew)],
                       result.publish_new_result());
    } else {
      cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kPublishNew)]->more_data = false;
      cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kPublishNew)]->loaded = true;
    }
  }

  if (cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kBestSellingAmount)]) {
    if (result.has_best_selling_amount_result()) {
      merge_cache_data(*cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kBestSellingAmount)],
                       result.best_selling_amount_result());
    } else {
      cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kBestSellingAmount)]->more_data = false;
      cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kBestSellingAmount)]->loaded = true;
    }
  }

  if (cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kBestSellingPriceIncrease)]) {
    if (result.has_best_selling_price_increase_result()) {
      merge_cache_data(
          *cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kBestSellingPriceIncrease)],
          result.best_selling_price_increase_result());
    } else {
      cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kBestSellingPriceIncrease)]->more_data =
          false;
      cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kBestSellingPriceIncrease)]->loaded = true;
    }
  }

  if (cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kRarityWearPart)]) {
    if (!result.rarity_wear_part_result().empty()) {
      merge_cache_data(*cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kRarityWearPart)],
                       result.rarity_wear_part_result());
    } else {
      cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kRarityWearPart)]->more_data = false;
      cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kRarityWearPart)]->loaded = true;
    }
  }

  for (auto& batch_result : result.batch_result()) {
    uint64_t sequence = batch_result.sequence();
    auto iter_batch_cache = cache_group.batch.find(sequence);
    if (iter_batch_cache == cache_group.batch.end()) {
      continue;
    }
    if (!iter_batch_cache->second.caches) {
      continue;
    }

    if (batch_result.has_result()) {
      merge_cache_data(*iter_batch_cache->second.caches, batch_result.result());
    } else {
      iter_batch_cache->second.caches->more_data = false;
      iter_batch_cache->second.caches->loaded = true;
    }
  }
}

rpc::result_code_type global_search_cache_manager::internal_recommend_order_ticket(
    rpc::context& ctx, int32_t slot_id, int32_t ttl, const atfw::trade::DTradeRecommendOrderTicketRule& rules,
    const recommend_order_ticket_batch_rule_map& batch_rules, const recommend_order_ticket_view_group& cache_group,
    uint64_t seed) {
  bool is_main_slot = atfw::trade_api::is_main_search_view_index_slot(slot_id);
  // WAIT io task
  rpc::result_code_type::value_type ret = 0;
  std::vector<task_type_trait::task_type> running_tasks;
  running_tasks.reserve(static_cast<uint32_t>(recommend_order_ticket_kind::kMax) + cache_group.batch.size());
  for (uint32_t i = 0; i < static_cast<uint32_t>(recommend_order_ticket_kind::kMax); ++i) {
    if (!cache_group.caches[i]) {
      continue;
    }

    do {
      if (task_type_trait::empty(cache_group.caches[i]->io_task)) {
        break;
      }
      if (task_type_trait::is_exiting(cache_group.caches[i]->io_task)) {
        task_type_trait::reset_task(cache_group.caches[i]->io_task);
        break;
      }

      // Main slot的IO任务可以抢占
      if (is_main_slot && !cache_group.caches[i]->io_task_main_slot) {
        break;
      }
      running_tasks.push_back(cache_group.caches[i]->io_task);
    } while (false);
  }
  for (auto& batch_cache : cache_group.batch) {
    if (!batch_cache.second.caches) {
      continue;
    }
    if (task_type_trait::empty(batch_cache.second.caches->io_task)) {
      continue;
    }
    if (task_type_trait::is_exiting(batch_cache.second.caches->io_task)) {
      task_type_trait::reset_task(batch_cache.second.caches->io_task);
      continue;
    }

    // Main slot的IO任务可以抢占
    if (is_main_slot && !batch_cache.second.caches->io_task_main_slot) {
      continue;
    }
    running_tasks.push_back(batch_cache.second.caches->io_task);
  }
  if (!running_tasks.empty()) {
    ret = RPC_AWAIT_CODE_RESULT(rpc::wait_tasks(ctx, running_tasks));
    if (ret < 0) {
      RPC_RETURN_CODE(ret);
    }
  }

  // 重算有效缓存，如果正在执行的io task已经完成了拉取，则不需要再次拉取
  bool need_fetch = false;
  recommend_order_ticket_view_group fetch_group{cache_group.group_id};
  for (uint32_t i = 0; i < static_cast<uint32_t>(recommend_order_ticket_kind::kMax); ++i) {
    if (!cache_group.caches[i]) {
      continue;
    }

    if (cache_group.caches[i]->loaded) {
      if (cache_group.caches[i]->more_data) {
        // 对于装备位置缓存，还需要额外检查每个装备位置已经读取
        if (global_recommend_order_ticket_view_data_type::kRarityWearPart ==
            get_order_ticket_data_type(static_cast<recommend_order_ticket_kind>(i))) {
          bool missing_partly = false;
          for (auto& wear_part : rules.rarity_wear_part_rule().wear_parts()) {
            auto one_iter = cache_group.caches[i]->response->rarity_wear_part_orders.find(wear_part);
            if (cache_group.caches[i]->response->rarity_wear_part_orders.end() == one_iter) {
              missing_partly = true;
              LOCAL_DEBUG_LOG("SEARCH_CACHE cache_group.caches missing wear_part {}", wear_part);
              break;
            }
          }

          if (!missing_partly) {
            continue;
          }
        } else {
          continue;
        }
      } else {
        // loaded且非more_data无需再load
        continue;
      }
    }

    fetch_group.caches[i] = cache_group.caches[i];
    fetch_group.view_keys[i] = cache_group.view_keys[i];
    need_fetch = true;
    LOCAL_DEBUG_LOG("SEARCH_CACHE need_fetch true kind {} loaded {} more_data {}", i, cache_group.caches[i]->loaded,
                    cache_group.caches[i]->more_data);
  }
  for (auto& batch_cache : cache_group.batch) {
    if (!batch_cache.second.caches) {
      continue;
    }

    if (batch_cache.second.caches->loaded) {
      continue;
    }

    auto& fetch_batch_cache = fetch_group.batch[batch_cache.first];
    fetch_batch_cache.caches = batch_cache.second.caches;
    fetch_batch_cache.view_key = batch_cache.second.view_key;
    need_fetch = true;
    LOCAL_DEBUG_LOG("SEARCH_CACHE need_fetch true");
  }

  if (!need_fetch) {
    RPC_RETURN_CODE(ret);
  }

  task_type_trait::task_type this_task = task_manager::me()->get_task(ctx.get_task_context().task_id);

  bool need_fetch_rpc = false;
  for (uint32_t i = 0; i < static_cast<uint32_t>(recommend_order_ticket_kind::kMax); ++i) {
    if (!fetch_group.caches[i]) {
      continue;
    }
    need_fetch_rpc = true;
    if (is_main_slot || !fetch_group.caches[i]->io_task_main_slot) {
      fetch_group.caches[i]->io_task = this_task;
      fetch_group.caches[i]->io_task_main_slot = is_main_slot;
    }
  }
  for (auto& fetch_batch_cache : fetch_group.batch) {
    if (!fetch_batch_cache.second.caches) {
      continue;
    }
    need_fetch_rpc = true;
    if (is_main_slot || !fetch_batch_cache.second.caches->io_task_main_slot) {
      fetch_batch_cache.second.caches->io_task = this_task;
      fetch_batch_cache.second.caches->io_task_main_slot = is_main_slot;
    }
  }

  if (!need_fetch_rpc) {
    RPC_RETURN_CODE(ret);
  }

  if (is_main_slot) {
    LOCAL_DEBUG_LOG("SEARCH_CACHE internal_recommend_order_ticket_order");
    ret = RPC_AWAIT_CODE_RESULT(internal_recommend_order_ticket_order(ctx, rules, batch_rules, fetch_group, seed));
  } else {
    LOCAL_DEBUG_LOG("SEARCH_CACHE internal_recommend_order_ticket_main_slot");
    ret = RPC_AWAIT_CODE_RESULT(
        internal_recommend_order_ticket_main_slot(ctx, ttl, rules, batch_rules, fetch_group, seed));
  }

  for (uint32_t i = 0; i < static_cast<uint32_t>(recommend_order_ticket_kind::kMax); ++i) {
    if (!fetch_group.caches[i]) {
      continue;
    }

    if (task_type_trait::get_task_id(fetch_group.caches[i]->io_task) == ctx.get_task_context().task_id) {
      task_type_trait::reset_task(fetch_group.caches[i]->io_task);
      fetch_group.caches[i]->io_task_main_slot = false;
    }
  }
  for (auto& fetch_batch_cache : fetch_group.batch) {
    if (!fetch_batch_cache.second.caches) {
      continue;
    }
    if (task_type_trait::get_task_id(fetch_batch_cache.second.caches->io_task) == ctx.get_task_context().task_id) {
      task_type_trait::reset_task(fetch_batch_cache.second.caches->io_task);
      fetch_batch_cache.second.caches->io_task_main_slot = false;
    }
  }

  RPC_RETURN_CODE(ret);
}

rpc::result_code_type global_search_cache_manager::internal_recommend_order_ticket_main_slot(
    rpc::context& ctx, int32_t ttl, const atfw::trade::DTradeRecommendOrderTicketRule& rules,
    const recommend_order_ticket_batch_rule_map& batch_rules, const recommend_order_ticket_view_group& cache_group,
    uint64_t seed) {
  rpc::context::message_holder<atfw::trade::SSTradeSearchGetRecommendOrderTicketReq> request_body{ctx};
  rpc::context::message_holder<atfw::trade::SSTradeSearchGetRecommendOrderTicketRsp> response_body{ctx};

  internal_pack_recommend_rules(*request_body->mutable_query(), rules, batch_rules, cache_group, 0, 0);
  request_body->set_ttl(ttl + 1);
  request_body->set_slot_id(atfw::trade_api::get_recommend_order_ticket_random_slot(
      rules.trade_market_id(), rules.order_ticket_type(), atfw::trade_api::EnSearchSlotType::kMain));
  // slot请求main_slot数据时，不限制数量，全部返回
  request_body->mutable_query()->set_no_limit_count(true);
  request_body->set_random_seed(seed);
  request_body->set_no_next_seed(true);

  if (request_body->slot_id() <= 0) {
    FCTXLOGERROR(ctx, "recommend order {},{},{} failed, can not find available slot", rules.area_code(),
                 rules.order_ticket_type(), rules.trade_market_id());
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
  }

  auto server_node = atfw::trade_api::get_server_node_of_recommend_slot(rules.area_code(), request_body->slot_id());
  if (!server_node) {
    FCTXLOGERROR(ctx, "recommend order {},{},{} failed, can not find available server for slot {}", rules.area_code(),
                 rules.order_ticket_type(), rules.trade_market_id(), request_body->slot_id());
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
  }

#if TRADE_SEARCH_DEBUG_QUERY_PRODUCT
  FCTXLOGDEBUG(
      ctx, "[OWenT DEBUG]: Recommend order_ticket - area_code: {}, market_id: {}, order_type: {}, search from main: {}",
      rules.area_code(), rules.trade_market_id(), rules.order_ticket_type(), request_body->ShortDebugString());
#endif

  rpc::result_code_type::value_type ret = RPC_AWAIT_CODE_RESULT(
      rpc::trade::unicast::get_recommend_order_ticket(ctx, *server_node, *request_body, *response_body));
  if (ret < 0) {
    RPC_RETURN_CODE(ret);
  }

  internal_unpack_recommend_rules(response_body->result(), cache_group);
  RPC_RETURN_CODE(response_body->result_code());
}

rpc::result_code_type global_search_cache_manager::internal_recommend_order_ticket_order(
    rpc::context& ctx, const atfw::trade::DTradeRecommendOrderTicketRule& rules,
    const recommend_order_ticket_batch_rule_map& batch_rules, const recommend_order_ticket_view_group& cache_group,
    uint64_t seed) {
  size_t group_size = get_recommend_order_ticket_order_group_size(cache_group.group_id);

  auto& search_configure = logic_config::me()->get_server_cfg().tradesvr().search();
  int32_t recommend_count_max_multiplier_percentage = search_configure.recommend_count_max_multiplier_percentage();
  if (recommend_count_max_multiplier_percentage < 100) {
    recommend_count_max_multiplier_percentage = 100;
  }

  int32_t count_scale_multi;
  int32_t count_scale_div;
  if (group_size <= 0) {
    count_scale_multi = static_cast<int32_t>(recommend_count_max_multiplier_percentage + 99) / 100;
    count_scale_div = 1;
  } else {
    count_scale_multi = (recommend_count_max_multiplier_percentage + 99) / 100;
    count_scale_div = static_cast<int32_t>(group_size);
  }

  std::vector<atapp::etcd_discovery_node::ptr_t> server_nodes;
  std::vector<atfw::trade::SSTradeOrderGetRecommendOrderTicketReq*> order_recommend_requests;
  std::vector<atfw::trade::SSTradeOrderGetRecommendOrderTicketRsp*> order_recommend_responses;
  std::unordered_set<dispatcher_await_options> rpc_waiters;
  std::unordered_map<uint64_t, atframework::SSMsg> received_message;

  server_nodes.reserve(group_size);
  order_recommend_requests.reserve(group_size);
  order_recommend_responses.reserve(group_size);
  rpc_waiters.reserve(group_size);

  foreach_recommend_order_ticket_order_group(
      [&ctx, &server_nodes, &order_recommend_requests, &order_recommend_responses, &rules, &cache_group, &batch_rules,
       count_scale_multi, count_scale_div, this](const atapp::etcd_discovery_node::ptr_t& server_node) {
        if (!server_node) {
          return;
        }

        atfw::trade::SSTradeOrderGetRecommendOrderTicketReq* order_recommend_request =
            ctx.create<atfw::trade::SSTradeOrderGetRecommendOrderTicketReq>();
        atfw::trade::SSTradeOrderGetRecommendOrderTicketRsp* order_recommend_response =
            ctx.create<atfw::trade::SSTradeOrderGetRecommendOrderTicketRsp>();
        if (order_recommend_request == nullptr || order_recommend_response == nullptr) {
          return;
        }

        this->internal_pack_recommend_rules(*order_recommend_request->mutable_query(), rules, batch_rules, cache_group,
                                            count_scale_multi, count_scale_div);

        server_nodes.push_back(server_node);
        order_recommend_requests.push_back(order_recommend_request);
        order_recommend_responses.push_back(order_recommend_response);
      },
      cache_group.group_id);

  for (size_t i = 0;
       i < server_nodes.size() && i < order_recommend_requests.size() && i < order_recommend_responses.size(); ++i) {
#if TRADE_SEARCH_DEBUG_QUERY_PRODUCT
    FCTXLOGDEBUG(
        ctx,
        "[OWenT DEBUG]: Recommend order_ticket - area_code: {}, market_id: {}, order_type: {}, search from order: {}",
        rules.area_code(), rules.trade_market_id(), rules.order_ticket_type(),
        order_recommend_requests[i]->ShortDebugString());
#endif

    dispatcher_await_options await_option = dispatcher_make_default<dispatcher_await_options>();
    int32_t res = RPC_AWAIT_CODE_RESULT(rpc::trade::unicast::get_recommend_order_ticket(
        ctx, *server_nodes[i], *order_recommend_requests[i], *order_recommend_responses[i], false, &await_option));
    if (res < 0) {
      FCTXLOGERROR(ctx,
                   "recomend order {},{},{}(group id: {}, seed: {}) failed when call "
                   "rpc::trade::unicast::get_recommend_order_ticket to "
                   "{}({}),result: {}({})",
                   rules.area_code(), rules.order_ticket_type(), rules.trade_market_id(), cache_group.group_id, seed,
                   server_nodes[i]->get_discovery_info().id(), server_nodes[i]->get_discovery_info().name(), res,
                   protobuf_mini_dumper_get_error_msg(res));
    } else {
      rpc_waiters.insert(await_option);
    }
  }

#if defined(PROJECT_TRADE_DEBUG_VERBOSE) && PROJECT_TRADE_DEBUG_VERBOSE
  FCTXLOGINFO(ctx, "recomend order {},{},{}(group id: {}, seed: {}) recommend order tickets from {} tradesvr-order(s)",
              rules.area_code(), rules.order_ticket_type(), rules.trade_market_id(), cache_group.group_id, seed,
              rpc_waiters.size());
#endif

  int32_t ret = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, rpc_waiters, received_message));
  if (ret < 0) {
    RPC_RETURN_CODE(ret);
  }
  rpc::context::message_holder<atfw::trade::SSTradeOrderGetRecommendOrderTicketRsp> shared_response_body{ctx};
  size_t used_response_message_idx = 0;
  for (auto& ss_msg : received_message) {
    if (ss_msg.second.body_bin().empty()) {
      FCTXLOGDEBUG(ctx, "Order search got empty response from {}({:#x}, sequence={}", ss_msg.second.head().node_name(),
                   ss_msg.second.head().node_id(), ss_msg.first);
      continue;
    }
    atfw::trade::SSTradeOrderGetRecommendOrderTicketRsp* response_body;
    if (used_response_message_idx < order_recommend_responses.size()) {
      response_body = order_recommend_responses[used_response_message_idx++];
    } else {
      response_body = &(*shared_response_body);
      response_body->Clear();
    }
    if (rpc::trade::packer::unpack_get_recommend_order_ticket(ss_msg.second.body_bin(), *response_body)) {
      internal_unpack_recommend_rules(response_body->result(), cache_group);
    }
  }

  RPC_RETURN_CODE(ret);
}

rpc::result_code_type global_search_cache_manager::internal_fetch_product_query_cache_hot_sale(
    rpc::context& ctx, global_query_product_group_cache& group_cache,
    const atfw::trade::DTradeIndexHotSaleSearchRule& query_rule, bool from_main_slot,
    atfw::util::memory::strong_rc_ptr<query_product_view_cache_hot_sale> use_cache,
    global_query_product_combine_existed_cache* combine_existed_cache) {
  atfw::trade_api::product_index_hot_sale_key search_bound = atfw::trade_api::product_index_hot_sale_key::min();

  int32_t count_limit = query_rule.count();
  if (query_rule.has_filter_rule() && query_rule.filter_rule().has_bound()) {
    assign_query_product_key(search_bound, query_rule.filter_rule().bound());
  }

  group_cache.hot_sale_query_rule = &query_rule;
  if (!group_cache.hot_sale_with_view && query_rule.has_filter_rule() && query_rule.filter_rule().has_product_rule()) {
    group_cache.hot_sale_with_view = atfw::util::memory::make_strong_rc<atfw::trade_api::area_product_view_key>(
        group_cache.area_code, static_cast<atfw::trade::DTradeOrderTicketMeta::TypeCase>(group_cache.order_type),
        atfw::trade_api::product_label_view_key{group_cache.trade_market_id, query_rule.filter_rule().product_rule()});
  }

  bool ignore_more_data = true;
  if (!use_cache) {
    ignore_more_data = false;
    use_cache =
        select_query_product_cache_hot_sale(group_cache.group_id, group_cache.area_code, group_cache.trade_market_id,
                                            group_cache.order_type, search_bound, group_cache.hot_sale_with_view.get());
  }

  if (!use_cache) {
    RPC_RETURN_CODE(0);
  }

  if (nullptr == combine_existed_cache && !task_type_trait::is_exiting(use_cache->io_task) &&
      (use_cache->io_task_main_slot || !from_main_slot)) {
    if (!use_cache->loaded) {
      auto res = RPC_AWAIT_TYPE_RESULT(rpc::wait_task(ctx, use_cache->io_task));
      if (res < 0) {
        RPC_RETURN_CODE(res);
      }
    }
    // else {
    //   FWLOGWARNING("IO_TASK {} group_id {} hot_sale loaded {} wrong wait {}", ctx.get_task_context().task_id,
    //                group_cache.group_id, use_cache->loaded, task_type_trait::get_task_id(use_cache->io_task));
    // }
  }

  // 仅获取缓存，用于后续计算。不实际填充数据
  if (nullptr != combine_existed_cache) {
    combine_existed_cache->existed_groups[group_cache.group_id].select_cache_hot_sale = use_cache;
    RPC_RETURN_CODE(0);
  }

  if (!use_cache->response) {
#if TRADE_SEARCH_DEBUG_QUERY_PRODUCT
    FCTXLOGDEBUG(ctx,
                 "[OWenT DEBUG]: Hot sale - group {}, area_code {}, market_id {}, search_bound: {},{},{} - no "
                 "response and ignore more data",
                 group_cache.group_id, group_cache.area_code, group_cache.trade_market_id, search_bound.has_order,
                 search_bound.deal_count, search_bound.product_id);
#endif
    RPC_RETURN_CODE(0);
  }

  auto& index_data = use_cache->response->index_data;

  auto iter_begin = index_data.lower_bound(search_bound);

  if (iter_begin == index_data.end()) {
    RPC_RETURN_CODE(0);
  }
  if (iter_begin->first == search_bound) {
    ++iter_begin;
  }

  if (!ignore_more_data) {
    int64_t offset = 0;
    for (auto iter = iter_begin; iter != index_data.begin(); --iter) {
      ++offset;
    }

    if (static_cast<int64_t>(index_data.size()) - offset < count_limit && use_cache->more_data) {
      RPC_RETURN_CODE(0);
    }
  }

  if (!group_cache.search_fetch_response) {
    group_cache.search_fetch_response = ctx.create<atfw::trade::SSTradeSearchQueryProductByGroupRsp::GroupResult>();
  }
  if (nullptr == group_cache.search_fetch_response) {
    RPC_RETURN_CODE(0);
  }

  group_cache.search_fetch_response->set_group_id(group_cache.group_id);
  auto result = group_cache.search_fetch_response->mutable_result();
  if (nullptr == result) {
    RPC_RETURN_CODE(0);
  }

  for (; iter_begin != index_data.end() && result->hot_sale_result_size() < count_limit; ++iter_begin) {
    protobuf_copy_message(*result->add_hot_sale_result()->mutable_info(), iter_begin->second);
  }
  if (use_cache->more_data) {
    result->set_hot_sale_more_info(true);
  }

  RPC_RETURN_CODE(0);
}

rpc::result_code_type global_search_cache_manager::internal_fetch_product_query_cache_custom_index(
    rpc::context& ctx, global_query_product_group_cache& group_cache,
    const atfw::trade::DTradeIndexCustomSearchRule& query_rule, bool from_main_slot,
    atfw::memory::stl::unordered_map<query_product_custom_index_map_key,
                                     atfw::util::memory::strong_rc_ptr<query_product_view_cache_custom_index>,
                                     query_product_custom_index_map_hasher>& use_caches,
    global_query_product_combine_existed_cache* combine_existed_cache) {
  atfw::trade_api::product_index_custom_index_key search_bound = atfw::trade_api::product_index_custom_index_key::min();

  int32_t count_limit = query_rule.count();
  if (query_rule.has_filter_rule() && query_rule.filter_rule().has_bound()) {
    assign_query_product_key(search_bound, query_rule.filter_rule().bound());
  }

  std::vector<task_type_trait::task_type> pending_to_wait_io_tasks;
  atfw::memory::stl::unordered_map<query_product_custom_index_map_key,
                                   atfw::util::memory::strong_rc_ptr<query_product_view_cache_wear_part>,
                                   query_product_wear_part_map_hasher>
      local_caches;

  bool ignore_more_data = true;
  if (combine_existed_cache) {
    // 查询缓存
    query_rarity_key rarity_key = make_product_rarity_map_key(query_rule);
    auto& wear_part_query_rule_map = group_cache.wear_part_query_rule[rarity_key];
    for (auto& wear_part : query_rule.wearing_type()) {
      wear_part_query_rule_map[wear_part] = &query_rule;
    }

    const atfw::trade_api::area_product_view_key* wear_part_view_key = nullptr;
    {
      auto iter_view = group_cache.wear_part_with_view.find(rarity_key);
      if (iter_view != group_cache.wear_part_with_view.end()) {
        wear_part_view_key = iter_view->second.get();
      }
    }
    if (nullptr == wear_part_view_key && query_rule.has_filter_rule() && query_rule.filter_rule().has_product_rule()) {
      auto& new_wear_part_view_key = group_cache.wear_part_with_view[rarity_key];
      new_wear_part_view_key = atfw::util::memory::make_strong_rc<atfw::trade_api::area_product_view_key>(
          group_cache.area_code, static_cast<atfw::trade::DTradeOrderTicketMeta::TypeCase>(group_cache.order_type),
          atfw::trade_api::product_label_view_key{group_cache.trade_market_id,
                                                  query_rule.filter_rule().product_rule()});
      wear_part_view_key = new_wear_part_view_key.get();
    }

    ignore_more_data = false;
    for (auto& wear_part : query_rule.wearing_type()) {
      query_product_custom_index_map_key wear_part_key =
          make_product_wear_part_map_key(static_cast<PROJECT_NAMESPACE_ID::EnItemWearPart>(wear_part), query_rule);
      atfw::util::memory::strong_rc_ptr<query_product_view_cache_wear_part> use_cache =
          select_query_product_cache_wear_part(group_cache.group_id, group_cache.area_code, group_cache.trade_market_id,
                                               group_cache.order_type, wear_part_key, search_bound, wear_part_view_key);
      if (use_cache) {
        local_caches[wear_part_key] = use_cache;
      }
    }
  } else {
    for (auto& use_cache : use_caches) {
      if (!use_cache.second) {
        continue;
      }

      if (!task_type_trait::is_exiting(use_cache.second->io_task) &&
          (use_cache.second->io_task_main_slot || !from_main_slot)) {
        if (!use_cache.second->loaded) {
          pending_to_wait_io_tasks.push_back(use_cache.second->io_task);
          // FWLOGWARNING("IO_TASK {} group_id {} wear_part {} {} {} loaded {} wait {}", ctx.get_task_context().task_id,
          //              group_cache.group_id, std::get<0>(use_cache.first), std::get<1>(use_cache.first),
          //              std::get<2>(use_cache.first), use_cache.second->loaded,
          //              task_type_trait::get_task_id(use_cache.second->io_task));
        }
        // else {
        //   FWLOGWARNING("IO_TASK {} group_id {} wear_part {} {} {} loaded {} wrong wait {}",
        //                ctx.get_task_context().task_id, group_cache.group_id, std::get<0>(use_cache.first),
        //                std::get<1>(use_cache.first), std::get<2>(use_cache.first), use_cache.second->loaded,
        //                task_type_trait::get_task_id(use_cache.second->io_task));
        // }
      }
    }
  }

  if (!pending_to_wait_io_tasks.empty()) {
    auto res = RPC_AWAIT_TYPE_RESULT(rpc::wait_tasks(ctx, pending_to_wait_io_tasks));
    if (res < 0) {
      // FWLOGWARNING("IO_TASK {} wait_tasks failed pending_to_wait_io_tasks size {} real got {} res {} {}",
      //              ctx.get_task_context().task_id, pending_to_wait_io_tasks.size(),
      //              get_ready_task_count(pending_to_wait_io_tasks), res, protobuf_mini_dumper_get_error_msg(res));

      FCTXLOGDEBUG(ctx,
                   "Trade fetch product of wear part task and got response failed, expect {} responses, real got {}, "
                   "result: {}({})",
                   pending_to_wait_io_tasks.size(), get_ready_task_count(pending_to_wait_io_tasks), res,
                   protobuf_mini_dumper_get_error_msg(res));
      RPC_RETURN_CODE(res);
    }
  }

  if (use_caches.empty() && local_caches.empty()) {
    RPC_RETURN_CODE(0);
  }

  atfw::memory::stl::unordered_map<query_product_custom_index_map_key,
                                   atfw::util::memory::strong_rc_ptr<query_product_view_cache_wear_part>,
                                   query_product_wear_part_map_hasher>* use_caches_ptr =
      combine_existed_cache ? &local_caches : &use_caches;
  for (auto& use_cache : *use_caches_ptr) {
    if (!use_cache.second) {
      continue;
    }

    if (!use_cache.second->response) {
      continue;
    }

    // 设置分组最小边界，后续需要用这个计算实际缓存有效边界
    auto& index_data = use_cache.second->response->index_data;
    if (combine_existed_cache && !index_data.empty() && use_cache.second->more_data) {
      auto iter_limit = combine_existed_cache->limit_max_bound_wear_part.find(use_cache.first);
      if (iter_limit == combine_existed_cache->limit_max_bound_wear_part.end()) {
        combine_existed_cache->limit_max_bound_wear_part[use_cache.first] = index_data.rbegin()->first;
      } else {
        if (index_data.rbegin()->first < iter_limit->second) {
          iter_limit->second = index_data.rbegin()->first;
        }
      }
    }

    // 仅获取缓存，用于后续计算。不实际填充数据
    if (combine_existed_cache) {
      combine_existed_cache->existed_groups[group_cache.group_id].select_cache_wear_part[use_cache.first] =
          use_cache.second;
      continue;
    }

    auto iter_begin = index_data.lower_bound(search_bound);

    if (iter_begin == index_data.end()) {
      continue;
    }
    if (iter_begin->first == search_bound) {
      ++iter_begin;
    }

    if (!ignore_more_data) {
      int64_t offset = 0;
      for (auto iter = iter_begin; iter != index_data.begin(); --iter) {
        ++offset;
      }

      if (static_cast<int64_t>(index_data.size()) - offset < count_limit && use_cache.second->more_data) {
        continue;
      }
    }

    if (&use_caches != use_caches_ptr) {
      use_caches[use_cache.first] = use_cache.second;
    }

    if (!group_cache.search_fetch_response) {
      group_cache.search_fetch_response = ctx.create<atfw::trade::SSTradeSearchQueryProductByGroupRsp::GroupResult>();
    }
    if (nullptr == group_cache.search_fetch_response) {
      continue;
    }

    group_cache.search_fetch_response->set_group_id(group_cache.group_id);
    auto result = group_cache.search_fetch_response->mutable_result();
    if (nullptr == result) {
      continue;
    }

    // 每次都从不同的集合中提取，所以一定不交叉这里不用再走 find
    auto wear_part_result = result->add_rarity_wear_part_result();
    if (nullptr == wear_part_result) {
      continue;
    }
    wear_part_result->set_wearing_type(get_wear_part(use_cache.first));
    wear_part_result->set_min_rarity(get_min_rarity(use_cache.first));
    wear_part_result->set_max_rarity(get_max_rarity(use_cache.first));
    // 任何一组有more info则有more data
    if (use_cache.second->more_data) {
      wear_part_result->set_more_info(true);
    }

    for (; iter_begin != index_data.end() && wear_part_result->info_size() < count_limit; ++iter_begin) {
      protobuf_copy_message(*wear_part_result->add_info(), iter_begin->second);
    }
  }

  RPC_RETURN_CODE(0);
}

rpc::result_code_type global_search_cache_manager::internal_fetch_product_query_cache_gear_sub_type(
    rpc::context& ctx, global_query_product_group_cache& group_cache,
    const atfw::trade::DTradeIndexRarityGearSubTypeSearchRule& query_rule, bool from_main_slot,
    atfw::memory::stl::unordered_map<query_product_gear_sub_type_map_key,
                                     atfw::util::memory::strong_rc_ptr<query_product_view_cache_gear_sub_type>,
                                     ::excel::traits::tuple_hasher<query_product_gear_sub_type_map_key>>& use_caches,
    global_query_product_combine_existed_cache* combine_existed_cache) {
  atfw::trade_api::product_index_gear_sub_type_key search_bound =
      atfw::trade_api::product_index_gear_sub_type_key::min();

  int32_t count_limit = query_rule.count();
  if (query_rule.has_filter_rule() && query_rule.filter_rule().has_bound()) {
    assign_query_product_key(search_bound, query_rule.filter_rule().bound());
  }

  std::vector<task_type_trait::task_type> pending_to_wait_io_tasks;
  atfw::memory::stl::unordered_map<query_product_gear_sub_type_map_key,
                                   atfw::util::memory::strong_rc_ptr<query_product_view_cache_gear_sub_type>,
                                   query_product_gear_sub_type_map_hasher>
      local_caches;

  bool ignore_more_data = true;
  if (combine_existed_cache) {
    query_rarity_key rarity_key = make_product_rarity_map_key(query_rule);
    auto& gear_sub_type_query_rule_map = group_cache.gear_sub_type_query_rule[rarity_key];
    for (auto& gear_sub_type : query_rule.gear_sub_type()) {
      gear_sub_type_query_rule_map[gear_sub_type] = &query_rule;
    }

    const atfw::trade_api::area_product_view_key* gear_sub_type_view_key = nullptr;
    {
      auto iter_view = group_cache.gear_sub_type_with_view.find(rarity_key);
      if (iter_view != group_cache.gear_sub_type_with_view.end()) {
        gear_sub_type_view_key = iter_view->second.get();
      }
    }
    if (nullptr == gear_sub_type_view_key && query_rule.has_filter_rule() &&
        query_rule.filter_rule().has_product_rule()) {
      auto& new_gear_sub_type_view_key = group_cache.gear_sub_type_with_view[rarity_key];
      new_gear_sub_type_view_key = atfw::util::memory::make_strong_rc<atfw::trade_api::area_product_view_key>(
          group_cache.area_code, static_cast<atfw::trade::DTradeOrderTicketMeta::TypeCase>(group_cache.order_type),
          atfw::trade_api::product_label_view_key{group_cache.trade_market_id,
                                                  query_rule.filter_rule().product_rule()});
      gear_sub_type_view_key = new_gear_sub_type_view_key.get();
    }

    ignore_more_data = false;
    for (auto& gear_sub_type : query_rule.gear_sub_type()) {
      query_product_gear_sub_type_map_key gear_sub_type_key = make_product_gear_sub_type_map_key(
          static_cast<PROJECT_NAMESPACE_ID::EnGearEquipSubType>(gear_sub_type), query_rule);
      atfw::util::memory::strong_rc_ptr<query_product_view_cache_gear_sub_type> use_cache =
          select_query_product_cache_gear_sub_type(group_cache.group_id, group_cache.area_code,
                                                   group_cache.trade_market_id, group_cache.order_type,
                                                   gear_sub_type_key, search_bound, gear_sub_type_view_key);
      if (use_cache) {
        local_caches[gear_sub_type_key] = use_cache;
      }
    }
  } else {
    for (auto& use_cache : use_caches) {
      if (!use_cache.second) {
        continue;
      }

      if (!task_type_trait::is_exiting(use_cache.second->io_task) &&
          (use_cache.second->io_task_main_slot || !from_main_slot)) {
        if (!use_cache.second->loaded) {
          pending_to_wait_io_tasks.push_back(use_cache.second->io_task);
        }
        // else {
        //   FWLOGWARNING("IO_TASK {} group_id {} gear_sub_type {} {} {} loaded {} wrong wait {}",
        //                ctx.get_task_context().task_id, group_cache.group_id, std::get<0>(use_cache.first),
        //                std::get<1>(use_cache.first), std::get<2>(use_cache.first), use_cache.second->loaded,
        //                task_type_trait::get_task_id(use_cache.second->io_task));
        // }
      }
    }
  }

  if (use_caches.empty() && local_caches.empty()) {
    RPC_RETURN_CODE(0);
  }

  if (!pending_to_wait_io_tasks.empty()) {
    auto res = RPC_AWAIT_TYPE_RESULT(rpc::wait_tasks(ctx, pending_to_wait_io_tasks));
    if (res < 0) {
      FCTXLOGDEBUG(
          ctx,
          "Trade fetch product of gear sub type task and got response failed, expect {} responses, real got {}, "
          "result: {}({})",
          pending_to_wait_io_tasks.size(), get_ready_task_count(pending_to_wait_io_tasks), res,
          protobuf_mini_dumper_get_error_msg(res));
      RPC_RETURN_CODE(res);
    }
  }

  atfw::memory::stl::unordered_map<query_product_gear_sub_type_map_key,
                                   atfw::util::memory::strong_rc_ptr<query_product_view_cache_gear_sub_type>,
                                   query_product_gear_sub_type_map_hasher>* use_caches_ptr =
      combine_existed_cache ? &local_caches : &use_caches;
  for (auto& use_cache : *use_caches_ptr) {
    if (!use_cache.second) {
      continue;
    }

    // 仅获取缓存，用于后续计算。不实际填充数据
    if (combine_existed_cache) {
      combine_existed_cache->existed_groups[group_cache.group_id].select_cache_gear_sub_type[use_cache.first] =
          use_cache.second;
      continue;
    }

    if (!use_cache.second->response) {
      continue;
    }

    // 设置分组最小边界，后续需要用这个计算实际缓存有效边界
    auto& index_data = use_cache.second->response->index_data;
    if (combine_existed_cache && !index_data.empty() && use_cache.second->more_data) {
      auto iter_limit = combine_existed_cache->limit_max_bound_gear_sub_type.find(use_cache.first);
      if (iter_limit == combine_existed_cache->limit_max_bound_gear_sub_type.end()) {
        combine_existed_cache->limit_max_bound_gear_sub_type[use_cache.first] = index_data.rbegin()->first;
      } else {
        if (index_data.rbegin()->first < iter_limit->second) {
          iter_limit->second = index_data.rbegin()->first;
        }
      }
    }

    auto iter_begin = index_data.lower_bound(search_bound);

    if (iter_begin == index_data.end()) {
      continue;
    }
    if (iter_begin->first == search_bound) {
      ++iter_begin;
    }

    if (!ignore_more_data) {
      int64_t offset = 0;
      for (auto iter = iter_begin; iter != index_data.begin(); --iter) {
        ++offset;
      }

      if (static_cast<int64_t>(index_data.size()) - offset < count_limit && use_cache.second->more_data) {
        continue;
      }
    }

    if (&use_caches != use_caches_ptr) {
      use_caches[use_cache.first] = use_cache.second;
    }

    if (!group_cache.search_fetch_response) {
      group_cache.search_fetch_response = ctx.create<atfw::trade::SSTradeSearchQueryProductByGroupRsp::GroupResult>();
    }
    if (nullptr == group_cache.search_fetch_response) {
      continue;
    }

    group_cache.search_fetch_response->set_group_id(group_cache.group_id);
    auto result = group_cache.search_fetch_response->mutable_result();
    if (nullptr == result) {
      continue;
    }

    // 每次都从不同的集合中提取，所以一定不交叉这里不用再走 find
    auto gear_sub_type_result = result->add_rarity_gear_sub_type_result();
    if (nullptr == gear_sub_type_result) {
      continue;
    }
    gear_sub_type_result->set_gear_sub_type(get_gear_sub_type(use_cache.first));
    gear_sub_type_result->set_min_rarity(get_min_rarity(use_cache.first));
    gear_sub_type_result->set_max_rarity(get_max_rarity(use_cache.first));
    // 任何一组有more info则有more data
    if (use_cache.second->more_data) {
      gear_sub_type_result->set_more_info(true);
    }

    for (; iter_begin != index_data.end() && gear_sub_type_result->info_size() < count_limit; ++iter_begin) {
      protobuf_copy_message(*gear_sub_type_result->add_info(), iter_begin->second);
    }
  }

  RPC_RETURN_CODE(0);
}

rpc::result_code_type global_search_cache_manager::internal_fetch_product_query_cache_custom_search(
    rpc::context& ctx, global_query_product_group_cache& group_cache,
    const atfw::trade::DTradeIndexCustomSearchRule& query_rule, bool from_main_slot,
    atfw::util::memory::strong_rc_ptr<query_product_view_cache_search> use_cache,
    global_query_product_combine_existed_cache* combine_existed_cache) {
  atfw::trade_api::product_index_search_key search_bound = atfw::trade_api::product_index_search_key::min();

  int32_t count_limit = query_rule.count();

  if (query_rule.has_filter_rule() && query_rule.filter_rule().has_bound()) {
    assign_query_product_key(search_bound, query_rule.filter_rule().bound());
  }

  group_cache.custom_search_query_rule = &query_rule;
  if (!group_cache.custom_search_with_view && query_rule.has_filter_rule() &&
      query_rule.filter_rule().has_product_rule()) {
    group_cache.custom_search_with_view = atfw::util::memory::make_strong_rc<atfw::trade_api::area_product_view_key>(
        group_cache.area_code, static_cast<atfw::trade::DTradeOrderTicketMeta::TypeCase>(group_cache.order_type),
        atfw::trade_api::product_label_view_key{group_cache.trade_market_id, query_rule.filter_rule().product_rule()});
  }

  bool ignore_more_data = true;
  if (!use_cache) {
    ignore_more_data = false;
    use_cache = select_query_product_cache_search(group_cache.group_id, group_cache.area_code,
                                                  group_cache.trade_market_id, group_cache.order_type, search_bound,
                                                  group_cache.custom_search_with_view.get());

#if TRADE_SEARCH_DEBUG_QUERY_PRODUCT
    if (use_cache) {
      if (use_cache->response && !use_cache->response->index_data.empty()) {
        FCTXLOGDEBUG(
            ctx,
            "[OWenT DEBUG]: Custom search - group {}, area_code {}, market_id {}, search_bound: {},{},{},{},{} - "
            "select cache and found, more_info: {}, first_bound: {},{},{},{},{}, last_bound: {},{},{},{},{}, count: {}",
            group_cache.group_id, group_cache.area_code, group_cache.trade_market_id, search_bound.has_order,
            search_bound.rarity, search_bound.search_order, search_bound.recommend_score, search_bound.product_id,
            use_cache->more_data, use_cache->response->index_data.begin()->first.has_order,
            use_cache->response->index_data.begin()->first.rarity,
            use_cache->response->index_data.begin()->first.search_order,
            use_cache->response->index_data.begin()->first.recommend_score,
            use_cache->response->index_data.begin()->first.product_id,
            use_cache->response->index_data.rbegin()->first.has_order,
            use_cache->response->index_data.rbegin()->first.rarity,
            use_cache->response->index_data.rbegin()->first.search_order,
            use_cache->response->index_data.rbegin()->first.recommend_score,
            use_cache->response->index_data.rbegin()->first.product_id, use_cache->response->index_data.size());
      } else {
        FCTXLOGDEBUG(
            ctx,
            "[OWenT DEBUG]: Custom search - group {}, area_code {}, market_id {}, search_bound: {},{},{},{},{} - "
            "select cache and found, more_info: {}, empty response",
            group_cache.group_id, group_cache.area_code, group_cache.trade_market_id, search_bound.has_order,
            search_bound.rarity, search_bound.search_order, search_bound.recommend_score, search_bound.product_id,
            use_cache->more_data);
      }
    } else {
      FCTXLOGDEBUG(
          ctx,
          "[OWenT DEBUG]: Custom search - group {}, area_code {}, market_id {}, search_bound: {},{},{},{},{} - select "
          "cache but not found",
          group_cache.group_id, group_cache.area_code, group_cache.trade_market_id, search_bound.has_order,
          search_bound.rarity, search_bound.search_order, search_bound.recommend_score, search_bound.product_id);
    }
  } else {
    if (use_cache->response && !use_cache->response->index_data.empty()) {
      FCTXLOGDEBUG(
          ctx,
          "[OWenT DEBUG]: Custom search - group {}, area_code {}, market_id {}, search_bound: {},{},{},{},{} - "
          "use specify cache with more_info: {}, first_bound: {},{},{},{},{}, last_bound: {},{},{},{},{}, count: {}",
          group_cache.group_id, group_cache.area_code, group_cache.trade_market_id, search_bound.has_order,
          search_bound.rarity, search_bound.search_order, search_bound.recommend_score, search_bound.product_id,
          use_cache->more_data, use_cache->response->index_data.begin()->first.has_order,
          use_cache->response->index_data.begin()->first.rarity,
          use_cache->response->index_data.begin()->first.search_order,
          use_cache->response->index_data.begin()->first.recommend_score,
          use_cache->response->index_data.begin()->first.product_id,
          use_cache->response->index_data.rbegin()->first.has_order,
          use_cache->response->index_data.rbegin()->first.rarity,
          use_cache->response->index_data.rbegin()->first.search_order,
          use_cache->response->index_data.rbegin()->first.recommend_score,
          use_cache->response->index_data.rbegin()->first.product_id, use_cache->response->index_data.size());
    } else {
      FCTXLOGDEBUG(
          ctx,
          "[OWenT DEBUG]: Custom search - group {}, area_code {}, market_id {}, search_bound: {},{},{},{},{} - "
          "use specify cache with more_info: {}, empty response",
          group_cache.group_id, group_cache.area_code, group_cache.trade_market_id, search_bound.has_order,
          search_bound.rarity, search_bound.search_order, search_bound.recommend_score, search_bound.product_id,
          use_cache->more_data);
    }
#endif
  }

  if (!use_cache) {
    RPC_RETURN_CODE(0);
  }

  if (nullptr == combine_existed_cache && !task_type_trait::is_exiting(use_cache->io_task) &&
      (use_cache->io_task_main_slot || !from_main_slot)) {
    if (!use_cache->loaded) {
      auto res = RPC_AWAIT_TYPE_RESULT(rpc::wait_task(ctx, use_cache->io_task));
      if (res < 0) {
#if TRADE_SEARCH_DEBUG_QUERY_PRODUCT
        FCTXLOGDEBUG(
            ctx,
            "[OWenT DEBUG]: Custom search - group {}, area_code {}, market_id {}, search_bound: {},{},{},{},{} "
            "- wait failed",
            group_cache.group_id, group_cache.area_code, group_cache.trade_market_id, search_bound.has_order,
            search_bound.rarity, search_bound.search_order, search_bound.recommend_score, search_bound.product_id);
#endif
        RPC_RETURN_CODE(res);
      }
    }
    // else {
    //   FWLOGWARNING("IO_TASK {} group_id {} custom_search loaded {} wrong wait {}", ctx.get_task_context().task_id,
    //                group_cache.group_id, use_cache->loaded, task_type_trait::get_task_id(use_cache->io_task));
    // }
  }

  // 仅获取缓存，用于后续计算。不实际填充数据
  if (nullptr != combine_existed_cache) {
    combine_existed_cache->existed_groups[group_cache.group_id].select_cache_custom_search = use_cache;
    RPC_RETURN_CODE(0);
  }

  if (!use_cache->response) {
#if TRADE_SEARCH_DEBUG_QUERY_PRODUCT
    FCTXLOGDEBUG(
        ctx,
        "[OWenT DEBUG]: Custom search - group {}, area_code {}, market_id {}, search_bound: {},{},{},{},{} - no "
        "response and ignore more data",
        group_cache.group_id, group_cache.area_code, group_cache.trade_market_id, search_bound.has_order,
        search_bound.rarity, search_bound.search_order, search_bound.recommend_score, search_bound.product_id);
#endif
    RPC_RETURN_CODE(0);
  }

  auto& index_data = use_cache->response->index_data;
  auto iter_begin = index_data.lower_bound(search_bound);
  if (iter_begin == index_data.end()) {
#if TRADE_SEARCH_DEBUG_QUERY_PRODUCT
    FCTXLOGDEBUG(ctx,
                 "[OWenT DEBUG]: Custom search - group {}, area_code {}, market_id {}, search_bound: {},{},{},{},{} "
                 "- lower_bound and find nothing, skip",
                 group_cache.group_id, group_cache.area_code, group_cache.trade_market_id, search_bound.has_order,
                 search_bound.rarity, search_bound.search_order, search_bound.recommend_score, search_bound.product_id);
#endif
    RPC_RETURN_CODE(0);
  }
  if (iter_begin->first == search_bound) {
    ++iter_begin;
  }

  if (!ignore_more_data) {
    int64_t offset = 0;
    for (auto iter = iter_begin; iter != index_data.begin(); --iter) {
      ++offset;
    }

    if (static_cast<int64_t>(index_data.size()) - offset < count_limit && use_cache->more_data) {
      RPC_RETURN_CODE(0);
    }
  }

  if (!group_cache.search_fetch_response) {
    group_cache.search_fetch_response = ctx.create<atfw::trade::SSTradeSearchQueryProductByGroupRsp::GroupResult>();
  }
  if (nullptr == group_cache.search_fetch_response) {
    RPC_RETURN_CODE(0);
  }

  group_cache.search_fetch_response->set_group_id(group_cache.group_id);
  auto result = group_cache.search_fetch_response->mutable_result();
  if (nullptr == result) {
    RPC_RETURN_CODE(0);
  }

  for (; iter_begin != index_data.end(); ++iter_begin) {
    protobuf_copy_message(*result->add_custom_search_result()->mutable_info(), iter_begin->second);
  }
  if (use_cache->more_data) {
    result->set_custom_search_more_info(true);
  }

#if TRADE_SEARCH_DEBUG_QUERY_PRODUCT
  FCTXLOGDEBUG(ctx,
               "[OWenT DEBUG]: Custom search - group {}, area_code {}, market_id {}, reset search_bound to: "
               "{},{},{},{},{} - update result with {} records, more_info {}.(source index has {} records)",
               group_cache.group_id, group_cache.area_code, group_cache.trade_market_id, search_bound.has_order,
               search_bound.rarity, search_bound.search_order, search_bound.recommend_score, search_bound.product_id,
               result->custom_search_result_size(), result->custom_search_more_info(), index_data.size());
  if (!result->custom_search_result().empty()) {
    auto& debug_dump = result->custom_search_result(0);
    FCTXLOGDEBUG(ctx, "[OWenT DEBUG]:     - first result record: {},{},{},{},{}",
                 debug_dump.info().extra_info().has_order(), debug_dump.info().extra_info().rarity(),
                 debug_dump.info().extra_info().search_order(), debug_dump.info().extra_info().recommend_score(),
                 debug_dump.info().basic_info().trade_product_key().trade_product_id());
  }
  if (result->custom_search_result_size() > 1) {
    auto& debug_dump = result->custom_search_result(result->custom_search_result_size() - 1);
    FCTXLOGDEBUG(ctx, "[OWenT DEBUG]:     - last result record: {},{},{},{},{}",
                 debug_dump.info().extra_info().has_order(), debug_dump.info().extra_info().rarity(),
                 debug_dump.info().extra_info().search_order(), debug_dump.info().extra_info().recommend_score(),
                 debug_dump.info().basic_info().trade_product_key().trade_product_id());
  }
  if (!index_data.empty()) {
    auto& debug_dump = index_data.rbegin()->second;
    FCTXLOGDEBUG(ctx, "[OWenT DEBUG]:     - last source index record: {},{},{},{},{}",
                 debug_dump.extra_info().has_order(), debug_dump.extra_info().rarity(),
                 debug_dump.extra_info().search_order(), debug_dump.extra_info().recommend_score(),
                 debug_dump.basic_info().trade_product_key().trade_product_id());
  }
#endif

  RPC_RETURN_CODE(0);
}

rpc::result_code_type global_search_cache_manager::internal_fetch_product_query_cache_career_rarity_price(
    rpc::context& ctx, global_query_product_group_cache& group_cache,
    const atfw::trade::DTradeIndexCareerRarityAffixGearsetPriceRule& query_rule, bool from_main_slot,
    atfw::util::memory::strong_rc_ptr<query_product_cache_for_career_rarity_price_result> use_cache,
    global_query_product_combine_existed_cache* combine_existed_cache) {
  query_rarity_key key{query_rule.career(), query_rule.rarity()};

  // 相同career和rarity的rule会覆盖
  group_cache.career_rarity_price_query_rule[key] = &query_rule;

  if (!use_cache) {
    use_cache = select_query_product_cache_career_rarity_price(
        group_cache.group_id, group_cache.area_code, group_cache.trade_market_id, group_cache.order_type, key);
  }

  if (!use_cache) {
    RPC_RETURN_CODE(0);
  }

  if (nullptr == combine_existed_cache && !task_type_trait::is_exiting(use_cache->io_task) &&
      (use_cache->io_task_main_slot || !from_main_slot)) {
    auto res = RPC_AWAIT_TYPE_RESULT(rpc::wait_task(ctx, use_cache->io_task));
    if (res < 0) {
#if TRADE_SEARCH_DEBUG_QUERY_PRODUCT
      FCTXLOGDEBUG(
          ctx,
          "[supercwang DEBUG]: Custom career_rarity_price - group {}, area_code {}, market_id {}, search_bound: {},{} "
          "- wait failed",
          group_cache.group_id, group_cache.area_code, group_cache.trade_market_id, get_career(key), get_rarity(key));
#endif
      RPC_RETURN_CODE(res);
    }
  }

  // 仅获取缓存，用于后续计算。不实际填充数据
  if (nullptr != combine_existed_cache) {
    combine_existed_cache->existed_groups[group_cache.group_id].select_cache_career_rarity_price[key] = use_cache;
    RPC_RETURN_CODE(0);
  }

  if (!use_cache->response) {
#if TRADE_SEARCH_DEBUG_QUERY_PRODUCT
    FCTXLOGDEBUG(ctx,
                 "[supercwang DEBUG]: Custom career_rarity_price - group {}, area_code {}, market_id {}, search_bound: "
                 "{},{} - no "
                 "response and ignore more data",
                 group_cache.group_id, group_cache.area_code, group_cache.trade_market_id, get_career(key),
                 get_rarity(key));
#endif
    RPC_RETURN_CODE(0);
  }

  // 缓存数据
  auto& index_data = *use_cache->response;
  if (index_data.empty()) {
    RPC_RETURN_CODE(0);
  }

  if (!group_cache.search_fetch_response) {
    group_cache.search_fetch_response = ctx.create<atfw::trade::SSTradeSearchQueryProductByGroupRsp::GroupResult>();
  }
  if (nullptr == group_cache.search_fetch_response) {
    RPC_RETURN_CODE(0);
  }

  group_cache.search_fetch_response->set_group_id(group_cache.group_id);
  auto result = group_cache.search_fetch_response->mutable_result();
  if (nullptr == result) {
    FWLOGWARNING("fail to mutable_result");
    RPC_RETURN_CODE(0);
  }

  auto career_rarity_price_result = result->add_career_rarity_affix_gear_set_price_result();
  if (nullptr == career_rarity_price_result) {
    FWLOGWARNING("fail to add_career_rarity_affix_gear_set_price_result");
    RPC_RETURN_CODE(0);
  }
  career_rarity_price_result->set_career(query_rule.career());
  career_rarity_price_result->set_rarity(query_rule.rarity());

  for (auto& data : index_data) {
    protobuf_copy_message(*career_rarity_price_result->add_affix_gear_set_price_result(), data.second);

#if TRADE_SEARCH_DEBUG_QUERY_PRODUCT
    FCTXLOGDEBUG(ctx,
                 "[supercwang DEBUG]: Custom career_rarity_price - group {}, area_code {}, market_id {}, search_bound "
                 "{},{} affix_gear_set_price_result {} {}",
                 group_cache.group_id, group_cache.area_code, group_cache.trade_market_id, get_career(key),
                 get_rarity(key), data.second.affix_gear_set(), data.second.min_price());
#endif
  }

#if TRADE_SEARCH_DEBUG_QUERY_PRODUCT
  FCTXLOGDEBUG(ctx,
               "[supercwang DEBUG]: Custom career_rarity_price - group {}, area_code {}, market_id {}, search_bound "
               "{},{} - update result with {} records, .(source index has {} records)",
               group_cache.group_id, group_cache.area_code, group_cache.trade_market_id, get_career(key),
               get_rarity(key), career_rarity_price_result->affix_gear_set_price_result_size(), index_data.size());

#endif

  RPC_RETURN_CODE(0);
}

rpc::result_code_type global_search_cache_manager::internal_fetch_standard_price_query_cache(
    rpc::context& ctx, global_query_standard_price_group_cache& group_cache,
    const atfw::trade::DTradeIndexSearchStandardPriceRule& query_rule, bool from_main_slot,
    atfw::util::memory::strong_rc_ptr<query_standard_price_view_cache> use_cache,
    global_query_standard_price_combine_existed_cache* combine_existed_cache) {
  // SP搜索请求暂无翻页功能

  int32_t count_limit = query_rule.count();
  global_query_standard_price_one_rule_data& rule_data =
      group_cache.query_standard_price_rule[query_rule.callback_sequence()];
  rule_data.rule = &query_rule;
  if (!rule_data.view && query_rule.has_product_rule()) {
    rule_data.view = atfw::util::memory::make_strong_rc<atfw::trade_api::area_product_view_key>(
        group_cache.area_code, static_cast<atfw::trade::DTradeOrderTicketMeta::TypeCase>(query_rule.order_type()),
        atfw::trade_api::product_label_view_key{group_cache.trade_market_id, query_rule.product_rule()});
  }

  if (!use_cache) {
    use_cache =
        select_query_standard_price_cache(group_cache.group_id, group_cache.area_code, group_cache.trade_market_id,
                                          query_rule.order_type(), rule_data.view.get());
  }

  if (!use_cache) {
    RPC_RETURN_CODE(0);
  }

  if (nullptr == combine_existed_cache && !task_type_trait::is_exiting(use_cache->io_task) &&
      (use_cache->io_task_main_slot || !from_main_slot)) {
    if (!use_cache->loaded) {
      auto res = RPC_AWAIT_TYPE_RESULT(rpc::wait_task(ctx, use_cache->io_task));
      if (res < 0) {
        RPC_RETURN_CODE(res);
      }
    }
  }

  // 仅获取缓存，用于后续计算。不实际填充数据
  if (nullptr != combine_existed_cache) {
    combine_existed_cache->existed_groups[group_cache.group_id]
        .select_cache_standard_price[query_rule.callback_sequence()] = use_cache;
    RPC_RETURN_CODE(0);
  }
  if (!use_cache->response) {
#if TRADE_SEARCH_DEBUG_QUERY_PRODUCT
    FCTXLOGDEBUG(ctx, "[OWenT DEBUG]: Hot sale - group {}, area_code {}, market_id {} - no response",
                 group_cache.group_id, group_cache.area_code, group_cache.trade_market_id);
#endif
    RPC_RETURN_CODE(0);
  }

  if (nullptr == rule_data.result) {
    rule_data.result = ctx.create<atfw::trade::DTradeIndexStandardPriceResult>();
    if (nullptr == rule_data.result) {
      RPC_RETURN_CODE(0);
    }
  }

  rule_data.result->set_order_type(query_rule.order_type());
  rule_data.result->set_sort_by(query_rule.sort_by());
  rule_data.result->set_callback_sequence(query_rule.callback_sequence());

  for (auto iter = use_cache->response->index_data.begin();
       iter != use_cache->response->index_data.end() && rule_data.result->basic_info_size() < count_limit; ++iter) {
    protobuf_copy_message(*rule_data.result->add_basic_info(), iter->second);
  }

  RPC_RETURN_CODE(0);
}

rpc::result_code_type global_search_cache_manager::internal_recommend_product(
    rpc::context& ctx, bool /*is_main_slot*/, const atfw::trade::DTradeRecommendProductRule& query,
    atfw::trade::DTradeRecommendProductResult& response_result) {
  response_result.set_area_code(query.area_code());
  response_result.set_trade_market_id(query.trade_market_id());

  std::pair<int32_t, int32_t> index_group_range = atfw::trade_api::get_index_group_id_range();

  if (index_group_range.second < index_group_range.first) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
  }

  atfw::memory::stl::unordered_map<int32_t, global_query_product_group_cache> group_caches;
  group_caches.reserve(static_cast<size_t>(index_group_range.second - index_group_range.first + 1));
  global_query_product_combine_existed_cache combine_existed_cache;

  int32_t search_slot_id = 0;
  int32_t first_area_code = 0;
  atfw::memory::stl::unordered_map<query_product_custom_index_map_key,
                                   atfw::util::memory::strong_rc_ptr<query_product_view_cache_wear_part>,
                                   global_search_cache_manager::query_product_wear_part_map_hasher>
      wear_part_previous_caches;
  int32_t wear_part_query_count = 0;

  atfw::memory::stl::unordered_map<query_product_gear_sub_type_map_key,
                                   atfw::util::memory::strong_rc_ptr<query_product_view_cache_gear_sub_type>,
                                   global_search_cache_manager::query_product_gear_sub_type_map_hasher>
      gear_sub_type_previous_caches;
  int32_t gear_sub_type_query_count = 0;

  career_rarity_affixgearset_gearsubtype_price_result_type career_rarity_affixgearset_gearsubtype_price_result;

  // 先从缓存拉取
  for (int32_t group_id = index_group_range.first; group_id <= index_group_range.second; ++group_id) {
    global_query_product_group_cache& group_cache = group_caches[group_id];
    group_cache.group_id = group_id;
    group_cache.area_code = query.area_code();
    group_cache.trade_market_id = query.trade_market_id();
    group_cache.order_type = query.order_type();

    // 取第一个分组信息
    if (0 == search_slot_id) {
      first_area_code = group_cache.area_code;
      search_slot_id = atfw::trade_api::get_search_random_slot(group_cache.group_id, group_cache.area_code,
                                                               group_cache.trade_market_id, group_cache.order_type,
                                                               atfw::trade_api::EnSearchSlotType::kMain);
    }

    // 热销缓存
    if (query.has_hot_sale_rule() && query.hot_sale_rule().count() > 0) {
      int result = RPC_AWAIT_CODE_RESULT(internal_fetch_product_query_cache_hot_sale(
          ctx, group_cache, query.hot_sale_rule(), false, nullptr, &combine_existed_cache));
      if (result < 0) {
        FWLOGERROR("SEARCH Fetch query cache of group {} failed, result: {}({})", group_id, result,
                   protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
    }

    // 穿戴位置缓存
    if (query.has_rarity_wear_part_rule() && query.rarity_wear_part_rule().wearing_type_size() > 0 &&
        query.rarity_wear_part_rule().count() > 0) {
      int result = RPC_AWAIT_CODE_RESULT(internal_fetch_product_query_cache_wear_part(
          ctx, group_cache, query.rarity_wear_part_rule(), false, wear_part_previous_caches, &combine_existed_cache));
      if (result < 0) {
        FWLOGERROR("SEARCH Fetch query cache of group {} failed, result: {}({})", group_id, result,
                   protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
      wear_part_query_count = query.rarity_wear_part_rule().count();
    }
    for (auto& rarity_wear_part_rule : query.batch_rarity_wear_part_rule()) {
      if (rarity_wear_part_rule.wearing_type_size() <= 0 || rarity_wear_part_rule.count() <= 0) {
        continue;
      }

      int result = RPC_AWAIT_CODE_RESULT(internal_fetch_product_query_cache_wear_part(
          ctx, group_cache, rarity_wear_part_rule, false, wear_part_previous_caches, &combine_existed_cache));
      if (result < 0) {
        FWLOGERROR("SEARCH Fetch query cache of group {} failed, result: {}({})", group_id, result,
                   protobuf_mini_dumper_get_error_msg(result));
        continue;
      }

      if (rarity_wear_part_rule.count() > wear_part_query_count) {
        wear_part_query_count = rarity_wear_part_rule.count();
      }
    }

    // 装备位置
    for (auto& rarity_gear_sub_type_rule : query.batch_rarity_gear_sub_type_rule()) {
      if (rarity_gear_sub_type_rule.gear_sub_type_size() <= 0 || rarity_gear_sub_type_rule.count() <= 0) {
        continue;
      }
      int result = RPC_AWAIT_CODE_RESULT(internal_fetch_product_query_cache_gear_sub_type(
          ctx, group_cache, rarity_gear_sub_type_rule, false, gear_sub_type_previous_caches, &combine_existed_cache));
      if (result < 0) {
        FWLOGERROR("SEARCH Fetch query cache of group {} failed, result: {}({})", group_id, result,
                   protobuf_mini_dumper_get_error_msg(result));
        continue;
      }

      if (rarity_gear_sub_type_rule.count() > gear_sub_type_query_count) {
        gear_sub_type_query_count = rarity_gear_sub_type_rule.count();
      }
    }

    // 自定义搜索缓存
    if (query.has_custom_search_rule() && query.custom_search_rule().count() > 0) {
      int result = RPC_AWAIT_CODE_RESULT(internal_fetch_product_query_cache_custom_search(
          ctx, group_cache, query.custom_search_rule(), false, nullptr, &combine_existed_cache));
      if (result < 0) {
        FWLOGERROR("SEARCH Fetch query cache of group {} failed, result: {}({})", group_id, result,
                   protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
    }

    // 职业-稀有度-套装最低价缓存
    for (auto& career_rarity_price_rule : query.batch_career_rarity_price_rule()) {
      int result = RPC_AWAIT_CODE_RESULT(internal_fetch_product_query_cache_career_rarity_price(
          ctx, group_cache, career_rarity_price_rule, false, nullptr, &combine_existed_cache));
      if (result < 0) {
        FWLOGERROR("SEARCH Fetch query cache of group {} failed, result: {}({})", group_id, result,
                   protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
    }
  }

  std::vector<task_type_trait::task_type> pending_to_wait_io_tasks;
  collect_io_tasks_in_existed_caches(pending_to_wait_io_tasks, combine_existed_cache, false);
  if (!pending_to_wait_io_tasks.empty()) {
    auto result = RPC_AWAIT_TYPE_RESULT(rpc::wait_tasks(ctx, pending_to_wait_io_tasks));
    if (result < 0) {
      FCTXLOGDEBUG(ctx,
                   "Trade await io_task for product failed, expect {} responses, real got {}, "
                   "result: {}({})",
                   pending_to_wait_io_tasks.size(), get_ready_task_count(pending_to_wait_io_tasks), result,
                   protobuf_mini_dumper_get_error_msg(result));
      RPC_RETURN_CODE(result);
    }
  }

  // FWLOGWARNING("IO_TASK {} collect_io_tasks_in_existed_caches done", ctx.get_task_context().task_id);

  // 准备跨节点请求数据
  if (search_slot_id <= 0) {
    RPC_RETURN_CODE(0);
  }
  auto server_node = atfw::trade_api::get_server_node_of_search_slot(first_area_code, search_slot_id);
  if (!server_node) {
    FWLOGERROR("SEARCH Trade search server node for area_code {}, slot {} not found", first_area_code, search_slot_id);
    RPC_RETURN_CODE(0);
  }
  rpc::context::message_holder<atfw::trade::SSTradeSearchQueryProductByGroupReq> rpc_req_body{ctx};
  rpc::context::message_holder<atfw::trade::SSTradeSearchQueryProductByGroupRsp> rpc_rsp_body{ctx};
  rpc_req_body->set_slot_id(search_slot_id);
  rpc_req_body->set_ttl(0);

  combine_existed_caches(query, combine_existed_cache);

  // 缓存无数据则从index服务拉取
  for (auto& group_cache : group_caches) {
    auto& existed_group_cache = combine_existed_cache.existed_groups[group_cache.first];

    // 热销缓存
    if (group_cache.second.hot_sale_query_rule != nullptr && group_cache.second.hot_sale_query_rule->count() > 0) {
      if (!existed_group_cache.select_cache_hot_sale) {
        pack_query_product_request_to_search_hot_sale(ctx, group_cache.second,
                                                      index_group_range.second - index_group_range.first + 1);
      } else {
        group_cache.second.hot_sale_cache = existed_group_cache.select_cache_hot_sale;
      }
    }

    // 穿戴位置缓存
    for (auto& wear_part_query_rule : group_cache.second.wear_part_query_rule) {
      for (auto& wear_part_query_rule_one : wear_part_query_rule.second) {
        if (wear_part_query_rule_one.second == nullptr) {
          continue;
        }
        if (wear_part_query_rule_one.second->count() <= 0 ||
            wear_part_query_rule_one.second->wearing_type_size() <= 0) {
          continue;
        }

        query_product_custom_index_map_key wear_part_key = make_product_wear_part_map_key(
            static_cast<PROJECT_NAMESPACE_ID::EnItemWearPart>(wear_part_query_rule_one.first),
            *wear_part_query_rule_one.second);

        auto& existed_wear_type_cache = existed_group_cache.select_cache_wear_part[wear_part_key];
        if (!existed_wear_type_cache) {
          pack_query_product_request_to_search_wear_part(ctx, group_cache.second, wear_part_key,
                                                         wear_part_query_rule_one.second,
                                                         index_group_range.second - index_group_range.first + 1);
        } else {
          group_cache.second.wear_part_cache[wear_part_key].cache = existed_wear_type_cache;
        }
      }
    }

    // 装备类型缓存
    for (auto& gear_sub_type_query_rule : group_cache.second.gear_sub_type_query_rule) {
      for (auto& gear_sub_type_query_rule_one : gear_sub_type_query_rule.second) {
        if (gear_sub_type_query_rule_one.second == nullptr) {
          continue;
        }
        if (gear_sub_type_query_rule_one.second->count() <= 0 ||
            gear_sub_type_query_rule_one.second->gear_sub_type_size() <= 0) {
          continue;
        }

        query_product_gear_sub_type_map_key gear_sub_type_key = make_product_gear_sub_type_map_key(
            static_cast<PROJECT_NAMESPACE_ID::EnGearEquipSubType>(gear_sub_type_query_rule_one.first),
            *gear_sub_type_query_rule_one.second);

        auto& existed_gear_sub_type_type_cache = existed_group_cache.select_cache_gear_sub_type[gear_sub_type_key];
        if (!existed_gear_sub_type_type_cache) {
          pack_query_product_request_to_search_gear_sub_type(ctx, group_cache.second, gear_sub_type_key,
                                                             gear_sub_type_query_rule_one.second,
                                                             index_group_range.second - index_group_range.first + 1);
        } else {
          group_cache.second.gear_sub_type_cache[gear_sub_type_key].cache = existed_gear_sub_type_type_cache;
        }
      }
    }

    // 自定义搜索缓存
    if (group_cache.second.custom_search_query_rule != nullptr &&
        group_cache.second.custom_search_query_rule->count() > 0) {
      if (!existed_group_cache.select_cache_custom_search) {
        pack_query_product_request_to_search_search(ctx, group_cache.second,
                                                    index_group_range.second - index_group_range.first + 1);
      } else {
        group_cache.second.custom_search_cache = existed_group_cache.select_cache_custom_search;
      }
    }

    // 职业稀有度低价
    for (auto& career_rarity_price_query_rule : group_cache.second.career_rarity_price_query_rule) {
      if (career_rarity_price_query_rule.second == nullptr) {
        continue;
      }
      auto& existed_career_rarity_price_cache =
          existed_group_cache.select_cache_career_rarity_price[career_rarity_price_query_rule.first];
      if (!existed_career_rarity_price_cache) {
        LOCAL_DEBUG_LOG("CAREER_RARITY_AFFIX pack_query_product_request_to_search_career_rarity_price");
        pack_query_product_request_to_search_career_rarity_price(
            ctx, group_cache.second, career_rarity_price_query_rule.first, career_rarity_price_query_rule.second);
      } else {
        group_cache.second.career_rarity_price_cache[career_rarity_price_query_rule.first].cache =
            existed_career_rarity_price_cache;
        if (existed_career_rarity_price_cache && existed_career_rarity_price_cache->response) {
          for (auto& info : *existed_career_rarity_price_cache->response) {
            LOCAL_DEBUG_LOG(
                "CAREER_RARITY_AFFIX reuse cache career {} rarity {} affix_gear {} gear_sub_type {} min_price {}",
                get_career(career_rarity_price_query_rule.first), get_rarity(career_rarity_price_query_rule.first),
                info.first.first, info.first.second, info.second.min_price());
          }
        }
      }
    }

    // 如果需要发送数据，则分配slot
    if (nullptr == group_cache.second.search_fetch_request) {
      continue;
    }

    int result = initialize_query_product_request_to_search(ctx, *rpc_req_body, *rpc_rsp_body, group_cache.second);
    if (result < 0) {
      FWLOGERROR("SEARCH initialize query product request to index failed, result: {}({})", result,
                 protobuf_mini_dumper_get_error_msg(result));
      continue;
    }
  }

  if (rpc_req_body->group_query_size() > 0) {
    // 设置 io_task
    task_type_trait::task_type task_inst = task_manager::me()->get_task(ctx.get_task_context().task_id);
    if (!task_type_trait::empty(task_inst)) {
      setup_io_task(task_inst, group_caches, false);
      // FWLOGWARNING("IO_TASK {} setup_io_task done", ctx.get_task_context().task_id);
    }

    // FWLOGWARNING("IO_TASK {} rpc::trade::unicast::query_product", ctx.get_task_context().task_id);
    int32_t res =
        RPC_AWAIT_CODE_RESULT(rpc::trade::unicast::query_product(ctx, *server_node, *rpc_req_body, *rpc_rsp_body));

    // 重置 io_task
    if (!task_type_trait::empty(task_inst)) {
      clear_io_task(task_inst, group_caches);
      // FWLOGWARNING("IO_TASK {} clear_io_task", ctx.get_task_context().task_id);
    }
    if (res < 0) {
      FCTXLOGERROR(ctx,
                   "query_product {},{} failed when call rpc::trade::unicast::query_product to {}({}), result: {}({})",
                   first_area_code, search_slot_id, server_node->get_discovery_info().id(),
                   server_node->get_discovery_info().name(), res, protobuf_mini_dumper_get_error_msg(res));
      RPC_RETURN_CODE(res);
    }
  }

  for (auto& group_result : *rpc_rsp_body->mutable_group_result()) {
    if (group_result.group_id() < index_group_range.first || group_result.group_id() > index_group_range.second) {
      continue;
    }

    int32_t group_id = group_result.group_id();
    auto iter_group = group_caches.find(group_id);
    if (iter_group == group_caches.end()) {
      FWLOGERROR("SEARCH Can not find group id {}", group_id);
      continue;
    }

    // 更新热销缓存
    if (group_result.result().hot_sale_result_size() > 0) {
      unpack_query_product_response_hot_sale(iter_group->second, *group_result.mutable_result());
    }

    // 更新穿戴位置缓存
    if (group_result.result().rarity_wear_part_result_size() > 0) {
      unpack_query_product_response_wear_part(iter_group->second, *group_result.mutable_result());
    }

    // 更新装备类型缓存
    if (group_result.result().rarity_gear_sub_type_result_size() > 0) {
      unpack_query_product_response_gear_sub_type(iter_group->second, *group_result.mutable_result());
    }

    // 更新自定义搜索缓存
    if (group_result.result().custom_search_result_size() > 0) {
      unpack_query_product_response_search(iter_group->second, *group_result.mutable_result());
    }

    // 职业稀有度最低价
    if (group_result.result().career_rarity_affix_gear_set_price_result_size() > 0) {
      unpack_query_product_response_career_rarity_price(iter_group->second, *group_result.mutable_result());
    }
  }

  // 数据可能来自老缓存，所以先提取再move
  for (int32_t group_id = index_group_range.first; group_id <= index_group_range.second; ++group_id) {
    auto iter_group = group_caches.find(group_id);
    if (iter_group == group_caches.end()) {
      continue;
    }

    // 提取热销缓存
    if (query.has_hot_sale_rule() && iter_group->second.hot_sale_cache) {
      int result = RPC_AWAIT_CODE_RESULT(internal_fetch_product_query_cache_hot_sale(
          ctx, iter_group->second, query.hot_sale_rule(), false, iter_group->second.hot_sale_cache));
      if (result < 0) {
        FWLOGERROR("Fetch query cache failed, result: {}({})", result, protobuf_mini_dumper_get_error_msg(result));
        continue;
      }

      if (nullptr != iter_group->second.search_fetch_response) {
        for (auto& hot_sale : iter_group->second.search_fetch_response->result().hot_sale_result()) {
          protobuf_copy_message(*response_result.add_hot_sale_result(), hot_sale);
        }
      }
      if (iter_group->second.hot_sale_cache->more_data) {
        response_result.set_hot_sale_more_info(true);
      }
      // 当前请求的loaded为true
      iter_group->second.hot_sale_cache->loaded = true;
    }

    // 穿戴位置缓存
    if (!iter_group->second.wear_part_cache.empty()) {
      RPC_AWAIT_IGNORE_VOID(
          global_search_cache_manager_internal_utility::internal_fetch_product_query_cache_wear_part_response(
              ctx, *this, iter_group->second));

      if (nullptr != iter_group->second.search_fetch_response) {
        for (auto& wear_part : iter_group->second.search_fetch_response->result().rarity_wear_part_result()) {
          auto iter =
              std::find_if(response_result.mutable_rarity_wear_part_result()->begin(),
                           response_result.mutable_rarity_wear_part_result()->end(),
                           [&wear_part](const atfw::trade::DTradeIndexRecommendRarityWearingTypeResult& result_item) {
                             return wear_part.wearing_type() == result_item.wearing_type() &&
                                    wear_part.min_rarity() == result_item.min_rarity() &&
                                    wear_part.max_rarity() == result_item.max_rarity();
                           });
          if (iter == response_result.mutable_rarity_wear_part_result()->end()) {
            auto new_set = response_result.add_rarity_wear_part_result();
            protobuf_copy_message(*new_set, wear_part);
          } else {
            for (auto& item_data : wear_part.info()) {
              protobuf_copy_message(*iter->add_info(), item_data);
            }
            if (wear_part.more_info()) {
              iter->set_more_info(true);
            }
          }
        }
      }
      // 当前请求的loaded为true
      for (auto& cache : iter_group->second.wear_part_cache) {
        if (cache.second.cache) {
          cache.second.cache->loaded = true;
        }
      }
    }

    // 装备类型缓存
    if (!iter_group->second.gear_sub_type_cache.empty()) {
      RPC_AWAIT_IGNORE_VOID(
          global_search_cache_manager_internal_utility::internal_fetch_product_query_cache_gear_sub_type_response(
              ctx, *this, iter_group->second));

      if (nullptr != iter_group->second.search_fetch_response) {
        for (auto& gear_sub_type : iter_group->second.search_fetch_response->result().rarity_gear_sub_type_result()) {
          auto iter = std::find_if(
              response_result.mutable_rarity_gear_sub_type_result()->begin(),
              response_result.mutable_rarity_gear_sub_type_result()->end(),
              [&gear_sub_type](const atfw::trade::DTradeIndexRecommendRarityGearSubTypeResult& result_item) {
                return gear_sub_type.gear_sub_type() == result_item.gear_sub_type() &&
                       gear_sub_type.min_rarity() == result_item.min_rarity() &&
                       gear_sub_type.max_rarity() == result_item.max_rarity();
              });
          if (iter == response_result.mutable_rarity_gear_sub_type_result()->end()) {
            auto new_set = response_result.add_rarity_gear_sub_type_result();
            protobuf_copy_message(*new_set, gear_sub_type);
          } else {
            for (auto& item_data : gear_sub_type.info()) {
              protobuf_copy_message(*iter->add_info(), item_data);
            }
            if (gear_sub_type.more_info()) {
              iter->set_more_info(true);
            }
          }
        }
      }
      // 当前请求的loaded为true
      for (auto& cache : iter_group->second.gear_sub_type_cache) {
        if (cache.second.cache) {
          cache.second.cache->loaded = true;
        }
      }
    }

    // 自定义搜索缓存
    if (query.has_custom_search_rule() && iter_group->second.custom_search_cache) {
      int result = RPC_AWAIT_CODE_RESULT(internal_fetch_product_query_cache_custom_search(
          ctx, iter_group->second, query.custom_search_rule(), false, iter_group->second.custom_search_cache));
      if (result < 0) {
        FWLOGERROR("Fetch query cache failed, result: {}({})", result, protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
      if (nullptr != iter_group->second.search_fetch_response) {
        for (auto& custom_search : iter_group->second.search_fetch_response->result().custom_search_result()) {
          protobuf_copy_message(*response_result.add_custom_search_result(), custom_search);
        }
      }
      if (iter_group->second.custom_search_cache->more_data) {
        response_result.set_custom_search_more_info(true);
      }
      // 当前请求的loaded为true
      iter_group->second.custom_search_cache->loaded = true;
    }

    // 职业稀有度最低价
    if (!iter_group->second.career_rarity_price_cache.empty()) {
      RPC_AWAIT_IGNORE_VOID(
          global_search_cache_manager_internal_utility::internal_fetch_product_query_cache_career_rarity_price_response(
              ctx, *this, iter_group->second));

      // 装备类型后，根据锚定值规则，聚合装备类型维度的数据，并填充到response_result内
      if (nullptr != iter_group->second.search_fetch_response) {
        for (auto& career_rarity_affix :
             iter_group->second.search_fetch_response->result().career_rarity_affix_gear_set_price_result()) {
          auto career = career_rarity_affix.career();
          auto rarity = career_rarity_affix.rarity();
          for (auto& item_data : career_rarity_affix.affix_gear_set_price_result()) {
            auto affix_gear_set = item_data.affix_gear_set();
            auto gear_sub_type = item_data.gear_sub_type();
            auto has_order = item_data.has_order();
            auto min_price = item_data.min_price();
            auto agg_key =
                std::tuple<int32_t, int32_t, int32_t, int32_t>(career, rarity, affix_gear_set, gear_sub_type);
            bool need_update_price = false;
            if (career_rarity_affixgearset_gearsubtype_price_result.find(agg_key) ==
                career_rarity_affixgearset_gearsubtype_price_result.end()) {
              need_update_price = true;
            } else {
              auto old_min_price = career_rarity_affixgearset_gearsubtype_price_result[agg_key].first;
              auto old_has_order = career_rarity_affixgearset_gearsubtype_price_result[agg_key].second;
              if (atfw::trade_api::trade_order_ticket_recommend_single_price_value::need_update(
                      atfw::trade_api::trade_order_ticket_recommend_single_price_value{old_min_price, old_has_order},
                      atfw::trade_api::trade_order_ticket_recommend_single_price_value{min_price, has_order})) {
                need_update_price = true;
              }
            }
            if (need_update_price) {
              career_rarity_affixgearset_gearsubtype_price_result[agg_key] =
                  std::pair<int64_t, bool>(min_price, has_order);
              LOCAL_DEBUG_LOG(
                  "CAREER_RARITY_AFFIX agg update group_id {} career {} rarity {} affix_gear {} gear_sub_type {} "
                  "min_price {} has_order {}",
                  iter_group->second.group_id, career, rarity, affix_gear_set, gear_sub_type, min_price, has_order);
            }
          }
        }
      }

      // 当前请求的loaded为true
      for (auto& cache : iter_group->second.career_rarity_price_cache) {
        if (cache.second.cache) {
          cache.second.cache->loaded = true;
        }
      }
    }
  }

  // 合并多个分组数据后要重排序
  if (query.has_hot_sale_rule() && response_result.hot_sale_result_size() > 0) {
    // 热销采用默认裁剪量，因为涉及补数据到满一页（大于客户端请求量）
    if (sort_query_product_hot_sale(*response_result.mutable_hot_sale_result(), true, 0)) {
      response_result.set_hot_sale_more_info(true);
    }
  }

  if (response_result.rarity_wear_part_result_size() > 0) {
    for (auto& wear_part : *response_result.mutable_rarity_wear_part_result()) {
      if (sort_query_product_wear_part(*wear_part.mutable_info(), true, wear_part_query_count)) {
        wear_part.set_more_info(true);
      }
    }
  }

  if (response_result.rarity_gear_sub_type_result_size() > 0) {
    for (auto& gear_sub_type : *response_result.mutable_rarity_gear_sub_type_result()) {
      if (sort_query_product_gear_sub_type(*gear_sub_type.mutable_info(), true, gear_sub_type_query_count)) {
        gear_sub_type.set_more_info(true);
      }
    }
  }

  if (query.has_custom_search_rule() && response_result.custom_search_result_size() > 0) {
    if (sort_query_product_custom_search(*response_result.mutable_custom_search_result(), true,
                                         query.custom_search_rule().count())) {
      response_result.set_custom_search_more_info(true);
    }

#if TRADE_SEARCH_DEBUG_QUERY_PRODUCT
    FCTXLOGDEBUG(ctx,
                 "[OWenT DEBUG]: Custom search - area_code {}, market_id {} - merge current cache records, size {}",
                 query.area_code(), query.trade_market_id(), response_result.custom_search_result_size());
    for (auto& debug_result : response_result.custom_search_result()) {
      FCTXLOGDEBUG(ctx, "[OWenT DEBUG]: Custom search -     {},{},{},{},{}",
                   debug_result.info().extra_info().has_order(), debug_result.info().extra_info().rarity(),
                   debug_result.info().extra_info().search_order(), debug_result.info().extra_info().recommend_score(),
                   debug_result.info().basic_info().trade_product_key().trade_product_id());
    }
#endif
  }

  // 多分组职业 稀有度 套装最低价需要重新聚合
  agg_career_rarity_affixgearset_anchor_price(query.trade_market_id(), response_result,
                                              career_rarity_affixgearset_gearsubtype_price_result);

  RPC_RETURN_CODE(rpc_rsp_body->result_code());
}

int64_t global_search_cache_manager::get_anchor_rate_by_gear_sub_type(int32_t market_id, int32_t gear_sub_type) {
  auto key = std::pair<int32_t, int32_t>(market_id, gear_sub_type);
  if (market_id_gear_sub_type_anchoring_rate_map_.find(key) != market_id_gear_sub_type_anchoring_rate_map_.end()) {
    return market_id_gear_sub_type_anchoring_rate_map_[key];
  }

  auto market_row = excel::get_ExcelTradeMarket_by_id(market_id);
  if (market_row == nullptr) {
    FWLOGWARNING("failed to get_ExcelTradeMarket_by_id market_id {}", market_id);
    return 0;
  }

  auto recommend_id = market_row->recommend_id();
  if (market_row->market_type() == PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS) {
    // 同质化
    auto recommend_rule = excel::get_ExcelTradeHomogeneousRecommend_by_group_id(recommend_id);
    if (!recommend_rule) {
      FWLOGWARNING("failed to get_ExcelTradeHomogeneousRecommend_by_group_id recommend_id {}", recommend_id);
      return 0;
    }
    auto anchoring_id = recommend_rule->anchoring_id();
    auto anchoring_rule = excel::get_ExcelTradeHomogeneousAnchoring_by_group_id(anchoring_id);
    if (!anchoring_rule) {
      FWLOGWARNING("failed to get_ExcelTradeHomogeneousAnchoring_by_group_id anchoring_id {}", anchoring_id);
      return 0;
    }
    for (const auto& rule_id : anchoring_rule->rule_id()) {
      auto cal_rule = excel::get_ExcelTradeAnchoringCalRule_by_rule_id(rule_id);
      if (!cal_rule) {
        FWLOGWARNING("failed to get_ExcelTradeAnchoringCalRule_by_rule_id rule_id {}", rule_id);
        continue;
      }
      for (const auto& gear_type : cal_rule->equip_type()) {
        if (gear_type == gear_sub_type) {
          market_id_gear_sub_type_anchoring_rate_map_[key] = cal_rule->mult_rate();
          return cal_rule->mult_rate();
        }
      }
    }
  } else {
    // 非同质化，拍卖
    auto recommend_rule = excel::get_ExcelTradeAuctionRecommend_by_group_id(recommend_id);
    if (!recommend_rule) {
      FWLOGWARNING("failed to get_ExcelTradeAuctionRecommend_by_group_id recommend_id {}", recommend_id);
      return 0;
    }
    auto anchoring_id = recommend_rule->anchoring_id();
    auto anchoring_rule = excel::get_ExcelTradeAuctionAnchoring_by_group_id(anchoring_id);
    if (!anchoring_rule) {
      FWLOGWARNING("failed to get_ExcelTradeAuctionAnchoring_by_group_id anchoring_id {}", anchoring_id);
      return 0;
    }
    for (const auto& rule_id : anchoring_rule->rule_id()) {
      auto cal_rule = excel::get_ExcelTradeAnchoringCalRule_by_rule_id(rule_id);
      if (!cal_rule) {
        FWLOGWARNING("failed to get_ExcelTradeAnchoringCalRule_by_rule_id rule_id {}", rule_id);
        continue;
      }
      for (const auto& gear_type : cal_rule->equip_type()) {
        if (gear_type == gear_sub_type) {
          market_id_gear_sub_type_anchoring_rate_map_[key] = cal_rule->mult_rate();
          return cal_rule->mult_rate();
        }
      }
    }
  }
  return 0;
}

int64_t global_search_cache_manager::get_anchor_base_rate_by_market_id(int32_t market_id) {
  if (market_id_anchoring_base_rate_map_.find(market_id) != market_id_anchoring_base_rate_map_.end()) {
    return market_id_anchoring_base_rate_map_[market_id];
  }
  auto market_row = excel::get_ExcelTradeMarket_by_id(market_id);
  if (market_row == nullptr) {
    FWLOGWARNING("failed to get_ExcelTradeMarket_by_id market_id {}", market_id);
    return 0;
  }

  auto recommend_id = market_row->recommend_id();
  if (market_row->market_type() == PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS) {
    // 同质化
    auto recommend_rule = excel::get_ExcelTradeHomogeneousRecommend_by_group_id(recommend_id);
    if (!recommend_rule) {
      FWLOGWARNING("failed to get_ExcelTradeHomogeneousRecommend_by_group_id recommend_id {}", recommend_id);
      return 0;
    }
    auto anchoring_id = recommend_rule->anchoring_id();
    auto anchoring_rule = excel::get_ExcelTradeHomogeneousAnchoring_by_group_id(anchoring_id);
    if (!anchoring_rule) {
      FWLOGWARNING("failed to get_ExcelTradeHomogeneousAnchoring_by_group_id anchoring_id {}", anchoring_id);
      return 0;
    }
    market_id_anchoring_base_rate_map_[market_id] = anchoring_rule->cal_div_rate();
    return anchoring_rule->cal_div_rate();
  } else {
    // 非同质化，拍卖
    auto recommend_rule = excel::get_ExcelTradeAuctionRecommend_by_group_id(recommend_id);
    if (!recommend_rule) {
      FWLOGWARNING("failed to get_ExcelTradeAuctionRecommend_by_group_id recommend_id {}", recommend_id);
      return 0;
    }
    auto anchoring_id = recommend_rule->anchoring_id();
    auto anchoring_rule = excel::get_ExcelTradeAuctionAnchoring_by_group_id(anchoring_id);
    if (!anchoring_rule) {
      FWLOGWARNING("failed to get_ExcelTradeAuctionAnchoring_by_group_id anchoring_id {}", anchoring_id);
      return 0;
    }
    market_id_anchoring_base_rate_map_[market_id] = anchoring_rule->cal_div_rate();
    return anchoring_rule->cal_div_rate();
  }
}

void global_search_cache_manager::agg_career_rarity_affixgearset_anchor_price(
    int32_t market_id, atfw::trade::DTradeRecommendProductResult& response_result,
    const career_rarity_affixgearset_gearsubtype_price_result_type&
        career_rarity_affixgearset_gearsubtype_price_result) {
  auto base_rate = get_anchor_base_rate_by_market_id(market_id);
  if (base_rate == 0) {
    FWLOGWARNING("CAREER_RARITY_AFFIX fail to get_anchor_base_rate_by_market_id for market_id {}", market_id);
    return;
  }

  absl::btree_map<std::pair<int32_t, int32_t>, absl::btree_map<int32_t, int64_t>> career_rarity_affix_anchor_price;
  for (auto& price_info : career_rarity_affixgearset_gearsubtype_price_result) {
    auto career = std::get<0>(price_info.first);
    auto rarity = std::get<1>(price_info.first);
    auto affix_gear_set = std::get<2>(price_info.first);
    auto gear_sub_type = std::get<3>(price_info.first);
    int64_t price = price_info.second.first;
    bool has_order = price_info.second.second;

    LOCAL_DEBUG_LOG(
        "CAREER_RARITY_AFFIX reduce. career {} rarity {} affix_gear {} gear_sub_type {} has_order {} price {}", career,
        rarity, affix_gear_set, gear_sub_type, has_order, price);

    auto gear_sub_type_rate = get_anchor_rate_by_gear_sub_type(market_id, gear_sub_type);
    if (gear_sub_type_rate == 0) {
      FWLOGWARNING(
          "CAREER_RARITY_AFFIX fail to get_anchor_rate_by_gear_sub_type for market_id {} career {} rarity {} "
          "affix_gear {} gear_sub_type {}",
          market_id, career, rarity, affix_gear_set, gear_sub_type);
      continue;
    }
    LOCAL_DEBUG_LOG(
        "CAREER_RARITY_AFFIX career {} rarity {} affix_gear {} gear_sub_type {} has_order {} old_sum {} rate {} price "
        "{} add {}",
        career, rarity, affix_gear_set, gear_sub_type, has_order,
        career_rarity_affix_anchor_price[std::pair<int32_t, int32_t>(career, rarity)][affix_gear_set],
        gear_sub_type_rate, price, gear_sub_type_rate * price);

    career_rarity_affix_anchor_price[std::pair<int32_t, int32_t>(career, rarity)][affix_gear_set] +=
        gear_sub_type_rate * price;
  }
  for (auto& price_info : career_rarity_affix_anchor_price) {
    auto career = price_info.first.first;
    auto rarity = price_info.first.second;
    auto new_set = response_result.add_career_rarity_affix_gear_set_anchor_price_result();
    if (!new_set) {
      continue;
    }
    new_set->set_career(career);
    new_set->set_rarity(rarity);
    for (auto& affix_info : price_info.second) {
      auto affix_gear_set = affix_info.first;
      auto anchor_price_sum = affix_info.second;
      auto affix_gear_set_price_result = new_set->add_affix_gear_set_price_result();
      if (!affix_gear_set_price_result) {
        continue;
      }
      affix_gear_set_price_result->set_affix_gear_set(affix_gear_set);
      affix_gear_set_price_result->set_anchor_price(anchor_price_sum / base_rate);

      LOCAL_DEBUG_LOG(
          "CAREER_RARITY_AFFIX career {} rarity {} affix_gear {} anchor_price_sum {} base_rate {} anchor_price {}",
          career, rarity, affix_gear_set, anchor_price_sum, base_rate, anchor_price_sum / base_rate);
    }
  }
}

ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type global_search_cache_manager::internal_query_product_as_replicate(
    rpc::context& ctx, const atfw::trade::SSTradeSearchQueryProductByGroupReq& request_body,
    atfw::trade::SSTradeSearchQueryProductByGroupRsp& response_body) {
  atfw::memory::stl::unordered_map<int32_t, global_query_product_group_cache> group_caches;
  global_query_product_combine_existed_cache combine_existed_cache;

  group_caches.reserve(static_cast<size_t>(request_body.group_query_size()));

  std::pair<int32_t, int32_t> index_group_range = atfw::trade_api::get_index_group_id_range();
  int32_t search_slot_id = 0;
  int32_t first_area_code = 0;
  atfw::memory::stl::unordered_map<query_product_custom_index_map_key,
                                   atfw::util::memory::strong_rc_ptr<query_product_view_cache_wear_part>,
                                   global_search_cache_manager::query_product_wear_part_map_hasher>
      wear_part_previous_caches;

  atfw::memory::stl::unordered_map<query_product_gear_sub_type_map_key,
                                   atfw::util::memory::strong_rc_ptr<query_product_view_cache_gear_sub_type>,
                                   global_search_cache_manager::query_product_gear_sub_type_map_hasher>
      gear_sub_type_previous_caches;

  // 先从缓存拉取
  for (auto& group_query : request_body.group_query()) {
    if (group_query.group_id() < index_group_range.first || group_query.group_id() > index_group_range.second) {
      continue;
    }
    global_query_product_group_cache& group_cache = group_caches[group_query.group_id()];
    group_cache.group_id = group_query.group_id();
    group_cache.area_code = group_query.query().area_code();
    group_cache.trade_market_id = group_query.query().trade_market_id();
    group_cache.order_type = group_query.query().order_type();

    // 取第一个分组信息
    if (0 == search_slot_id) {
      first_area_code = group_cache.area_code;
      search_slot_id = atfw::trade_api::get_search_random_slot(group_cache.group_id, group_cache.area_code,
                                                               group_cache.trade_market_id, group_cache.order_type,
                                                               atfw::trade_api::EnSearchSlotType::kMain);
    }

    // 热销缓存
    if (group_query.query().has_hot_sale_rule() && group_query.query().hot_sale_rule().count() > 0) {
      int result = RPC_AWAIT_CODE_RESULT(internal_fetch_product_query_cache_hot_sale(
          ctx, group_cache, group_query.query().hot_sale_rule(), false, nullptr, &combine_existed_cache));
      if (result < 0) {
        FWLOGERROR("Fetch query cache failed, result: {}({})", result, protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
    }

    // 穿戴位置缓存
    if (group_query.query().has_rarity_wear_part_rule() && group_query.query().rarity_wear_part_rule().count() > 0 &&
        group_query.query().rarity_wear_part_rule().wearing_type_size() > 0) {
      int result = RPC_AWAIT_CODE_RESULT(
          internal_fetch_product_query_cache_wear_part(ctx, group_cache, group_query.query().rarity_wear_part_rule(),
                                                       false, wear_part_previous_caches, &combine_existed_cache));
      if (result < 0) {
        FWLOGERROR("Fetch query cache failed, result: {}({})", result, protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
    }
    for (auto& rarity_wear_part_rule : group_query.query().batch_rarity_wear_part_rule()) {
      if (rarity_wear_part_rule.wearing_type_size() <= 0 || rarity_wear_part_rule.count() <= 0) {
        continue;
      }

      int result = RPC_AWAIT_CODE_RESULT(internal_fetch_product_query_cache_wear_part(
          ctx, group_cache, rarity_wear_part_rule, false, wear_part_previous_caches, &combine_existed_cache));
      if (result < 0) {
        FWLOGERROR("SEARCH Fetch query cache failed, result: {}({})", result,
                   protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
    }

    // 装备类型缓存
    for (auto& rarity_gear_sub_type_rule : group_query.query().batch_rarity_gear_sub_type_rule()) {
      if (rarity_gear_sub_type_rule.gear_sub_type_size() <= 0 || rarity_gear_sub_type_rule.count() <= 0) {
        continue;
      }
      int result = RPC_AWAIT_CODE_RESULT(internal_fetch_product_query_cache_gear_sub_type(
          ctx, group_cache, rarity_gear_sub_type_rule, false, gear_sub_type_previous_caches, &combine_existed_cache));
      if (result < 0) {
        FWLOGERROR("SEARCH Fetch query cache failed, result: {}({})", result,
                   protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
    }

    // 自定义搜索缓存
    if (group_query.query().has_custom_search_rule() && group_query.query().custom_search_rule().count() > 0) {
      int result = RPC_AWAIT_CODE_RESULT(internal_fetch_product_query_cache_custom_search(
          ctx, group_cache, group_query.query().custom_search_rule(), false, nullptr, &combine_existed_cache));
      if (result < 0) {
        FWLOGERROR("Fetch query cache failed, result: {}({})", result, protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
    }
    // 职业-稀有度-套装最低价缓存
    for (auto& career_rarity_price_rule : group_query.query().batch_career_rarity_price_rule()) {
      int result = RPC_AWAIT_CODE_RESULT(internal_fetch_product_query_cache_career_rarity_price(
          ctx, group_cache, career_rarity_price_rule, false, nullptr, &combine_existed_cache));
      if (result < 0) {
        FWLOGERROR("SEARCH Fetch query cache of group {} failed, result: {}({})", group_cache.group_id, result,
                   protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
    }
  }

  std::vector<task_type_trait::task_type> pending_to_wait_io_tasks;
  collect_io_tasks_in_existed_caches(pending_to_wait_io_tasks, combine_existed_cache, false);
  if (!pending_to_wait_io_tasks.empty()) {
    auto result = RPC_AWAIT_TYPE_RESULT(rpc::wait_tasks(ctx, pending_to_wait_io_tasks));
    if (result < 0) {
      FCTXLOGDEBUG(ctx,
                   "Trade await io_task for product failed, expect {} responses, real got {}, "
                   "result: {}({})",
                   pending_to_wait_io_tasks.size(), get_ready_task_count(pending_to_wait_io_tasks), result,
                   protobuf_mini_dumper_get_error_msg(result));
      RPC_RETURN_CODE(result);
    }
  }

  // 准备跨节点请求数据
  if (search_slot_id <= 0) {
    RPC_RETURN_CODE(0);
  }
  auto server_node = atfw::trade_api::get_server_node_of_search_slot(first_area_code, search_slot_id);
  if (!server_node) {
    FWLOGERROR("Trade search server node for area_code {}, slot {} not found", first_area_code, search_slot_id);
    RPC_RETURN_CODE(0);
  }
  rpc::context::message_holder<atfw::trade::SSTradeSearchQueryProductByGroupReq> rpc_req_body{ctx};
  rpc::context::message_holder<atfw::trade::SSTradeSearchQueryProductByGroupRsp> rpc_rsp_body{ctx};
  rpc_req_body->set_slot_id(search_slot_id);
  rpc_req_body->set_ttl(request_body.ttl() + 1);

  // 每个group的请求是一样的，所以选第一个即可
  if (!request_body.group_query().empty()) {
    combine_existed_caches(request_body.group_query(0).query(), combine_existed_cache);
  }

  // 缓存无数据则从index服务拉取
  for (auto& group_cache : group_caches) {
    auto& existed_group_cache = combine_existed_cache.existed_groups[group_cache.first];

    // 热销缓存
    if (group_cache.second.hot_sale_query_rule != nullptr && group_cache.second.hot_sale_query_rule->count() > 0) {
      if (!existed_group_cache.select_cache_hot_sale) {
        pack_query_product_request_to_search_hot_sale(ctx, group_cache.second, 0);
      } else {
        group_cache.second.hot_sale_cache = existed_group_cache.select_cache_hot_sale;
      }
    }

    // 穿戴位置缓存
    for (auto& wear_part_query_rule : group_cache.second.wear_part_query_rule) {
      for (auto& wear_part_query_rule_one : wear_part_query_rule.second) {
        if (nullptr == wear_part_query_rule_one.second) {
          continue;
        }
        if (wear_part_query_rule_one.second->count() <= 0 ||
            wear_part_query_rule_one.second->wearing_type_size() <= 0) {
          continue;
        }

        query_product_custom_index_map_key wear_part_key = make_product_wear_part_map_key(
            static_cast<PROJECT_NAMESPACE_ID::EnItemWearPart>(wear_part_query_rule_one.first),
            *wear_part_query_rule_one.second);

        auto& existed_wear_type_cache = existed_group_cache.select_cache_wear_part[wear_part_key];
        if (!existed_wear_type_cache) {
          pack_query_product_request_to_search_wear_part(ctx, group_cache.second, wear_part_key,
                                                         wear_part_query_rule_one.second, 0);
        } else {
          group_cache.second.wear_part_cache[wear_part_key].cache = existed_wear_type_cache;
        }
      }
    }

    // 装备类型缓存
    for (auto& gear_sub_type_query_rule : group_cache.second.gear_sub_type_query_rule) {
      for (auto& gear_sub_type_query_rule_one : gear_sub_type_query_rule.second) {
        if (nullptr == gear_sub_type_query_rule_one.second) {
          continue;
        }
        if (gear_sub_type_query_rule_one.second->count() <= 0 ||
            gear_sub_type_query_rule_one.second->gear_sub_type_size() <= 0) {
          continue;
        }

        query_product_gear_sub_type_map_key gear_sub_type_key = make_product_gear_sub_type_map_key(
            static_cast<PROJECT_NAMESPACE_ID::EnGearEquipSubType>(gear_sub_type_query_rule_one.first),
            *gear_sub_type_query_rule_one.second);

        auto& existed_gear_sub_type_type_cache = existed_group_cache.select_cache_gear_sub_type[gear_sub_type_key];
        if (!existed_gear_sub_type_type_cache) {
          pack_query_product_request_to_search_gear_sub_type(ctx, group_cache.second, gear_sub_type_key,
                                                             gear_sub_type_query_rule_one.second, 0);
        } else {
          group_cache.second.gear_sub_type_cache[gear_sub_type_key].cache = existed_gear_sub_type_type_cache;
        }
      }
    }

    // 自定义搜索缓存
    if (group_cache.second.custom_search_query_rule != nullptr &&
        group_cache.second.custom_search_query_rule->count() > 0) {
      if (!existed_group_cache.select_cache_custom_search) {
        pack_query_product_request_to_search_search(ctx, group_cache.second, 0);
      } else {
        group_cache.second.custom_search_cache = existed_group_cache.select_cache_custom_search;
      }
    }

    // 职业稀有度低价
    for (auto& career_rarity_price_query_rule : group_cache.second.career_rarity_price_query_rule) {
      if (career_rarity_price_query_rule.second == nullptr) {
        continue;
      }
      auto& existed_career_rarity_price_cache =
          existed_group_cache.select_cache_career_rarity_price[career_rarity_price_query_rule.first];
      if (!existed_career_rarity_price_cache) {
        pack_query_product_request_to_search_career_rarity_price(
            ctx, group_cache.second, career_rarity_price_query_rule.first, career_rarity_price_query_rule.second);
      } else {
        group_cache.second.career_rarity_price_cache[career_rarity_price_query_rule.first].cache =
            existed_career_rarity_price_cache;
      }
    }

    // 如果需要发送数据，则分配slot
    if (nullptr == group_cache.second.search_fetch_request) {
      continue;
    }
    int result = initialize_query_product_request_to_search(ctx, *rpc_req_body, *rpc_rsp_body, group_cache.second);
    if (result < 0) {
      FWLOGERROR("initialize query product request to index failed, result: {}({})", result,
                 protobuf_mini_dumper_get_error_msg(result));
      continue;
    }
  }

  if (rpc_req_body->group_query_size() > 0) {
    // 设置 io_task
    task_type_trait::task_type task_inst = task_manager::me()->get_task(ctx.get_task_context().task_id);
    if (!task_type_trait::empty(task_inst)) {
      setup_io_task(task_inst, group_caches, false);
    }

    int32_t res =
        RPC_AWAIT_CODE_RESULT(rpc::trade::unicast::query_product(ctx, *server_node, *rpc_req_body, *rpc_rsp_body));

    // 重置 io_task
    if (!task_type_trait::empty(task_inst)) {
      clear_io_task(task_inst, group_caches);
    }
    if (res < 0) {
      FCTXLOGERROR(ctx,
                   "query_product {},{} failed when call rpc::trade::unicast::query_product to {}({}), result: {}({})",
                   first_area_code, search_slot_id, server_node->get_discovery_info().id(),
                   server_node->get_discovery_info().name(), res, protobuf_mini_dumper_get_error_msg(res));
      RPC_RETURN_CODE(res);
    }
  }

  for (auto& group_result : *rpc_rsp_body->mutable_group_result()) {
    if (group_result.group_id() < index_group_range.first || group_result.group_id() > index_group_range.second) {
      continue;
    }

    int32_t group_id = group_result.group_id();
    auto iter_group = group_caches.find(group_id);
    if (iter_group == group_caches.end()) {
      FWLOGERROR("Can not find group id {}", group_id);
      continue;
    }

    // 更新热销缓存
    if (group_result.result().hot_sale_result_size() > 0) {
      unpack_query_product_response_hot_sale(iter_group->second, *group_result.mutable_result());
    }

    // 更新穿戴位置缓存
    if (group_result.result().rarity_wear_part_result_size() > 0) {
      unpack_query_product_response_wear_part(iter_group->second, *group_result.mutable_result());
    }

    // 更新装备类型缓存
    if (group_result.result().rarity_gear_sub_type_result_size() > 0) {
      unpack_query_product_response_gear_sub_type(iter_group->second, *group_result.mutable_result());
    }

    // 更新自定义搜索缓存
    if (group_result.result().custom_search_result_size() > 0) {
      unpack_query_product_response_search(iter_group->second, *group_result.mutable_result());
    }

    // 职业稀有度最低价
    if (group_result.result().career_rarity_affix_gear_set_price_result_size() > 0) {
      unpack_query_product_response_career_rarity_price(iter_group->second, *group_result.mutable_result());
    }
  }

  // 数据可能来自老缓存，所以先提取再move
  for (auto& group_query : request_body.group_query()) {
    if (group_query.group_id() < index_group_range.first || group_query.group_id() > index_group_range.second) {
      continue;
    }

    int32_t group_id = group_query.group_id();
    auto iter_group = group_caches.find(group_id);
    if (iter_group == group_caches.end()) {
      continue;
    }

    auto& group_result = *response_body.add_group_result();
    group_result.set_group_id(group_id);

    // 提取热销缓存
    if (group_query.query().has_hot_sale_rule() && group_query.query().hot_sale_rule().count() > 0 &&
        iter_group->second.hot_sale_cache) {
      int result = RPC_AWAIT_CODE_RESULT(internal_fetch_product_query_cache_hot_sale(
          ctx, iter_group->second, group_query.query().hot_sale_rule(), false, iter_group->second.hot_sale_cache));
      if (result < 0) {
        FWLOGERROR("Fetch query cache failed, result: {}({})", result, protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
    }
    // 当前请求的loaded为true
    if (iter_group->second.hot_sale_cache) {
      iter_group->second.hot_sale_cache->loaded = true;
    }

    // 穿戴位置缓存
    if (!iter_group->second.wear_part_cache.empty()) {
      RPC_AWAIT_IGNORE_VOID(
          global_search_cache_manager_internal_utility::internal_fetch_product_query_cache_wear_part_response(
              ctx, *this, iter_group->second));
      // 当前请求的loaded为true
      for (auto& cache : iter_group->second.wear_part_cache) {
        if (cache.second.cache) {
          cache.second.cache->loaded = true;
        }
      }
    }
    // 装备类型缓存
    if (!iter_group->second.gear_sub_type_cache.empty()) {
      RPC_AWAIT_IGNORE_VOID(
          global_search_cache_manager_internal_utility::internal_fetch_product_query_cache_gear_sub_type_response(
              ctx, *this, iter_group->second));
      // 当前请求的loaded为true
      for (auto& cache : iter_group->second.gear_sub_type_cache) {
        if (cache.second.cache) {
          cache.second.cache->loaded = true;
        }
      }
    }
    // 自定义搜索缓存
    if (group_query.query().has_custom_search_rule() && group_query.query().custom_search_rule().count() > 0 &&
        iter_group->second.custom_search_cache) {
      int result = RPC_AWAIT_CODE_RESULT(internal_fetch_product_query_cache_custom_search(
          ctx, iter_group->second, group_query.query().custom_search_rule(), false,
          iter_group->second.custom_search_cache));
      if (result < 0) {
        FWLOGERROR("Fetch query cache failed, result: {}({})", result, protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
    }
    // 当前请求的loaded为true
    if (iter_group->second.custom_search_cache) {
      iter_group->second.custom_search_cache->loaded = true;
    }

    // 职业稀有度最低价
    if (!iter_group->second.career_rarity_price_cache.empty()) {
      RPC_AWAIT_IGNORE_VOID(
          global_search_cache_manager_internal_utility::internal_fetch_product_query_cache_career_rarity_price_response(
              ctx, *this, iter_group->second));
      // 当前请求的loaded为true
      for (auto& cache : iter_group->second.career_rarity_price_cache) {
        if (cache.second.cache) {
          cache.second.cache->loaded = true;
        }
      }
    }

    if (nullptr != iter_group->second.search_fetch_response) {
      protobuf_move_message(*group_result.mutable_result(),
                            std::move(*iter_group->second.search_fetch_response->mutable_result()));
    }
  }

  RPC_RETURN_CODE(rpc_rsp_body->result_code());
}

ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type global_search_cache_manager::internal_query_product_as_main(
    rpc::context& ctx, const atfw::trade::SSTradeSearchQueryProductByGroupReq& request_body,
    atfw::trade::SSTradeSearchQueryProductByGroupRsp& response_body) {
  atfw::memory::stl::unordered_map<int32_t, global_query_product_group_cache> group_caches;
  global_query_product_combine_existed_cache combine_existed_cache;
  std::unordered_set<dispatcher_await_options> rpc_waiters;
  std::unordered_map<uint64_t, atframework::SSMsg> received_message;

  group_caches.reserve(static_cast<size_t>(request_body.group_query_size()));
  rpc_waiters.reserve(static_cast<size_t>(request_body.group_query_size()));
  received_message.reserve(static_cast<size_t>(request_body.group_query_size()));
  atfw::memory::stl::unordered_map<query_product_custom_index_map_key,
                                   atfw::util::memory::strong_rc_ptr<query_product_view_cache_wear_part>,
                                   global_search_cache_manager::query_product_wear_part_map_hasher>
      wear_part_previous_caches;

  atfw::memory::stl::unordered_map<query_product_gear_sub_type_map_key,
                                   atfw::util::memory::strong_rc_ptr<query_product_view_cache_gear_sub_type>,
                                   global_search_cache_manager::query_product_gear_sub_type_map_hasher>
      gear_sub_type_previous_caches;

  std::pair<int32_t, int32_t> index_group_range = atfw::trade_api::get_index_group_id_range();
  // 先从缓存拉取
  for (auto& group_query : request_body.group_query()) {
    if (group_query.group_id() < index_group_range.first || group_query.group_id() > index_group_range.second) {
      continue;
    }
    global_query_product_group_cache& group_cache = group_caches[group_query.group_id()];
    group_cache.group_id = group_query.group_id();
    group_cache.area_code = group_query.query().area_code();
    group_cache.trade_market_id = group_query.query().trade_market_id();
    group_cache.order_type = group_query.query().order_type();

    // 热销缓存
    if (group_query.query().has_hot_sale_rule() && group_query.query().hot_sale_rule().count() > 0) {
      int result = RPC_AWAIT_CODE_RESULT(internal_fetch_product_query_cache_hot_sale(
          ctx, group_cache, group_query.query().hot_sale_rule(), true, nullptr, &combine_existed_cache));
      if (result < 0) {
        FWLOGERROR("Fetch query cache failed, result: {}({})", result, protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
    }
    // 穿戴位置缓存
    if (group_query.query().has_rarity_wear_part_rule() && group_query.query().rarity_wear_part_rule().count() > 0 &&
        group_query.query().rarity_wear_part_rule().wearing_type_size() > 0) {
      int result = RPC_AWAIT_CODE_RESULT(
          internal_fetch_product_query_cache_wear_part(ctx, group_cache, group_query.query().rarity_wear_part_rule(),
                                                       true, wear_part_previous_caches, &combine_existed_cache));
      if (result < 0) {
        FWLOGERROR("Fetch query cache failed, result: {}({})", result, protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
    }
    for (auto& rarity_wear_part_rule : group_query.query().batch_rarity_wear_part_rule()) {
      if (rarity_wear_part_rule.wearing_type_size() <= 0 || rarity_wear_part_rule.count() <= 0) {
        continue;
      }

      int result = RPC_AWAIT_CODE_RESULT(internal_fetch_product_query_cache_wear_part(
          ctx, group_cache, rarity_wear_part_rule, true, wear_part_previous_caches, &combine_existed_cache));
      if (result < 0) {
        FWLOGERROR("SEARCH Fetch query cache failed, result: {}({})", result,
                   protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
    }

    // 装备类型
    for (auto& rarity_gear_sub_type_rule : group_query.query().batch_rarity_gear_sub_type_rule()) {
      if (rarity_gear_sub_type_rule.gear_sub_type_size() <= 0 || rarity_gear_sub_type_rule.count() <= 0) {
        continue;
      }
      int result = RPC_AWAIT_CODE_RESULT(internal_fetch_product_query_cache_gear_sub_type(
          ctx, group_cache, rarity_gear_sub_type_rule, true, gear_sub_type_previous_caches, &combine_existed_cache));
      if (result < 0) {
        FWLOGERROR("SEARCH Fetch query cache failed, result: {}({})", result,
                   protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
    }

    // 自定义搜索缓存
    if (group_query.query().has_custom_search_rule() && group_query.query().custom_search_rule().count() > 0) {
      int result = RPC_AWAIT_CODE_RESULT(internal_fetch_product_query_cache_custom_search(
          ctx, group_cache, group_query.query().custom_search_rule(), true, nullptr, &combine_existed_cache));
      if (result < 0) {
        FWLOGERROR("Fetch query cache failed, result: {}({})", result, protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
    }

    // 职业-稀有度-套装最低价缓存
    for (auto& career_rarity_price_rule : group_query.query().batch_career_rarity_price_rule()) {
      int result = RPC_AWAIT_CODE_RESULT(internal_fetch_product_query_cache_career_rarity_price(
          ctx, group_cache, career_rarity_price_rule, true, nullptr, &combine_existed_cache));
      if (result < 0) {
        FWLOGERROR("SEARCH Fetch query cache of group {} failed, result: {}({})", group_cache.group_id, result,
                   protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
    }
  }

  std::vector<task_type_trait::task_type> pending_to_wait_io_tasks;
  collect_io_tasks_in_existed_caches(pending_to_wait_io_tasks, combine_existed_cache, true);
  if (!pending_to_wait_io_tasks.empty()) {
    auto result = RPC_AWAIT_TYPE_RESULT(rpc::wait_tasks(ctx, pending_to_wait_io_tasks));
    if (result < 0) {
      FCTXLOGDEBUG(ctx,
                   "Trade await io_task for product failed, expect {} responses, real got {}, "
                   "result: {}({})",
                   pending_to_wait_io_tasks.size(), get_ready_task_count(pending_to_wait_io_tasks), result,
                   protobuf_mini_dumper_get_error_msg(result));
      RPC_RETURN_CODE(result);
    }
  }

  // 每个group的请求是一样的，所以选第一个即可
  if (!request_body.group_query().empty()) {
    combine_existed_caches(request_body.group_query(0).query(), combine_existed_cache);
  }
  // 缓存无数据则从index服务拉取
  for (auto& group_cache : group_caches) {
    auto& existed_group_cache = combine_existed_cache.existed_groups[group_cache.first];

    // 热销缓存
    if (group_cache.second.hot_sale_query_rule != nullptr && group_cache.second.hot_sale_query_rule->count() > 0) {
      if (!existed_group_cache.select_cache_hot_sale) {
        pack_query_product_request_to_index_hot_sale(ctx, group_cache.second);
      } else {
        group_cache.second.hot_sale_cache = existed_group_cache.select_cache_hot_sale;
      }
    }
    // 穿戴位置缓存
    for (auto& wear_part_query_rule : group_cache.second.wear_part_query_rule) {
      for (auto& wear_part_query_rule_one : wear_part_query_rule.second) {
        if (nullptr == wear_part_query_rule_one.second) {
          continue;
        }
        if (wear_part_query_rule_one.second->count() <= 0 ||
            wear_part_query_rule_one.second->wearing_type_size() <= 0) {
          continue;
        }

        query_product_custom_index_map_key wear_part_key = make_product_wear_part_map_key(
            static_cast<PROJECT_NAMESPACE_ID::EnItemWearPart>(wear_part_query_rule_one.first),
            *wear_part_query_rule_one.second);

        auto& existed_wear_type_cache = existed_group_cache.select_cache_wear_part[wear_part_key];
        if (!existed_wear_type_cache) {
          pack_query_product_request_to_index_wear_part(ctx, group_cache.second, wear_part_key,
                                                        wear_part_query_rule_one.second);
        } else {
          group_cache.second.wear_part_cache[wear_part_key].cache = existed_wear_type_cache;
        }
      }
    }
    // 装备类型缓存
    for (auto& gear_sub_type_query_rule : group_cache.second.gear_sub_type_query_rule) {
      for (auto& gear_sub_type_query_rule_one : gear_sub_type_query_rule.second) {
        if (nullptr == gear_sub_type_query_rule_one.second) {
          continue;
        }
        if (gear_sub_type_query_rule_one.second->count() <= 0 ||
            gear_sub_type_query_rule_one.second->gear_sub_type_size() <= 0) {
          continue;
        }

        query_product_gear_sub_type_map_key gear_sub_type_key = make_product_gear_sub_type_map_key(
            static_cast<PROJECT_NAMESPACE_ID::EnGearEquipSubType>(gear_sub_type_query_rule_one.first),
            *gear_sub_type_query_rule_one.second);

        auto& existed_gear_sub_type_type_cache = existed_group_cache.select_cache_gear_sub_type[gear_sub_type_key];
        if (!existed_gear_sub_type_type_cache) {
          pack_query_product_request_to_index_gear_sub_type(ctx, group_cache.second, gear_sub_type_key,
                                                            gear_sub_type_query_rule_one.second);
        } else {
          group_cache.second.gear_sub_type_cache[gear_sub_type_key].cache = existed_gear_sub_type_type_cache;
        }
      }
    }
    // 自定义搜索缓存
    if (group_cache.second.custom_search_query_rule != nullptr &&
        group_cache.second.custom_search_query_rule->count() > 0) {
      if (!existed_group_cache.select_cache_custom_search) {
        pack_query_product_request_to_index_search(ctx, group_cache.second);
      } else {
        group_cache.second.custom_search_cache = existed_group_cache.select_cache_custom_search;
      }
    }

    // 职业稀有度低价
    for (auto& career_rarity_price_query_rule : group_cache.second.career_rarity_price_query_rule) {
      if (career_rarity_price_query_rule.second == nullptr) {
        continue;
      }
      auto& existed_career_rarity_price_cache =
          existed_group_cache.select_cache_career_rarity_price[career_rarity_price_query_rule.first];
      if (!existed_career_rarity_price_cache) {
        pack_query_product_request_to_index_career_rarity_price(
            ctx, group_cache.second, career_rarity_price_query_rule.first, career_rarity_price_query_rule.second);
      } else {
        group_cache.second.career_rarity_price_cache[career_rarity_price_query_rule.first].cache =
            existed_career_rarity_price_cache;
      }
    }

    // 如果需要发送数据，则分配slot
    if (nullptr == group_cache.second.index_fetch_request) {
      continue;
    }
    int result = RPC_AWAIT_CODE_RESULT(initialize_query_product_request_to_index(ctx, rpc_waiters, group_cache.second));
    if (result < 0) {
      FWLOGERROR("initialize query product request to index failed, result: {}({})", result,
                 protobuf_mini_dumper_get_error_msg(result));
      continue;
    }
  }

  int32_t ret = 0;
  if (!rpc_waiters.empty()) {
    // 设置 io_task
    task_type_trait::task_type task_inst = task_manager::me()->get_task(ctx.get_task_context().task_id);
    if (!task_type_trait::empty(task_inst)) {
      setup_io_task(task_inst, group_caches, true);
    }

    ret = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, rpc_waiters, received_message));

    // 重置 io_task
    if (!task_type_trait::empty(task_inst)) {
      clear_io_task(task_inst, group_caches);
    }

    if (ret < 0) {
      FCTXLOGDEBUG(ctx,
                   "Trade query product as main got response failed, expect {} responses, real got {}, result: {}({})",
                   rpc_waiters.size(), received_message.size(), ret, protobuf_mini_dumper_get_error_msg(ret));
      RPC_RETURN_CODE(ret);
    }
  }

  for (auto& ss_msg : received_message) {
    if (ss_msg.second.body_bin().empty()) {
      FCTXLOGDEBUG(ctx, "Trade condition index got empty response from: {:#x}, sequence={}",
                   ss_msg.second.head().node_id(), ss_msg.first);
      continue;
    }

    rpc::context::message_holder<atfw::trade::SSTradeConditionIndexRsp> rpc_response_body{ctx};
    if (!rpc::trade::packer::unpack_condition_index(ss_msg.second.body_bin(), *rpc_response_body)) {
      continue;
    }

    if (rpc_response_body->result_code() < 0 && ret >= 0) {
      ret = rpc_response_body->result_code();
    }

    if (!rpc_response_body->has_search_result()) {
      continue;
    }

    int32_t group_id = atfw::trade_api::get_index_slot_group_id(rpc_response_body->slot_id());
    auto iter_group = group_caches.find(group_id);
    if (iter_group == group_caches.end()) {
      FWLOGERROR("Can not find group id {} from slot id {}", group_id, rpc_response_body->slot_id());
      continue;
    }

    // 更新热销缓存
    if (rpc_response_body->search_result().hot_sale_result_size() > 0) {
      unpack_query_product_response_hot_sale(iter_group->second, *rpc_response_body->mutable_search_result());
    }
    // 更新穿戴位置缓存
    if (rpc_response_body->search_result().rarity_wear_part_result_size() > 0) {
      unpack_query_product_response_wear_part(iter_group->second, *rpc_response_body->mutable_search_result());
    }
    // 更新装备类型缓存
    if (rpc_response_body->search_result().rarity_gear_sub_type_result_size() > 0) {
      unpack_query_product_response_gear_sub_type(iter_group->second, *rpc_response_body->mutable_search_result());
    }
    // 更新自定义搜索缓存
    if (rpc_response_body->search_result().custom_search_result_size() > 0) {
      unpack_query_product_response_search(iter_group->second, *rpc_response_body->mutable_search_result());
    }

    // 职业稀有度最低价
    if (rpc_response_body->search_result().career_rarity_affix_gear_set_price_result_size() > 0) {
      unpack_query_product_response_career_rarity_price(iter_group->second,
                                                        *rpc_response_body->mutable_search_result());
    }
  }

  for (auto& group_query : request_body.group_query()) {
    if (group_query.group_id() < index_group_range.first || group_query.group_id() > index_group_range.second) {
      continue;
    }

    int32_t group_id = group_query.group_id();
    auto iter_group = group_caches.find(group_id);
    if (iter_group == group_caches.end()) {
      continue;
    }

    auto& group_result = *response_body.add_group_result();
    group_result.set_group_id(group_id);

    // 提取热销缓存
    if (group_query.query().has_hot_sale_rule() && group_query.query().hot_sale_rule().count() > 0 &&
        iter_group->second.hot_sale_cache) {
      int result = RPC_AWAIT_CODE_RESULT(internal_fetch_product_query_cache_hot_sale(
          ctx, iter_group->second, group_query.query().hot_sale_rule(), true, iter_group->second.hot_sale_cache));
      if (result < 0) {
        FWLOGERROR("Fetch query cache failed, result: {}({})", result, protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
    }
    // 当前请求的loaded为true
    if (iter_group->second.hot_sale_cache) {
      iter_group->second.hot_sale_cache->loaded = true;
    }

    // 穿戴位置缓存
    if (!iter_group->second.wear_part_cache.empty()) {
      RPC_AWAIT_IGNORE_VOID(
          global_search_cache_manager_internal_utility::internal_fetch_product_query_cache_wear_part_response(
              ctx, *this, iter_group->second));
      // 当前请求的loaded为true
      for (auto& cache : iter_group->second.wear_part_cache) {
        if (cache.second.cache) {
          cache.second.cache->loaded = true;
        }
      }
    }
    // 装备类型缓存
    if (!iter_group->second.gear_sub_type_cache.empty()) {
      RPC_AWAIT_IGNORE_VOID(
          global_search_cache_manager_internal_utility::internal_fetch_product_query_cache_gear_sub_type_response(
              ctx, *this, iter_group->second));
      // 当前请求的loaded为true
      for (auto& cache : iter_group->second.gear_sub_type_cache) {
        if (cache.second.cache) {
          cache.second.cache->loaded = true;
        }
      }
    }
    // 自定义搜索缓存
    if (group_query.query().has_custom_search_rule() && group_query.query().custom_search_rule().count() > 0 &&
        iter_group->second.custom_search_cache) {
      int result = RPC_AWAIT_CODE_RESULT(internal_fetch_product_query_cache_custom_search(
          ctx, iter_group->second, group_query.query().custom_search_rule(), true,
          iter_group->second.custom_search_cache));
      if (result < 0) {
        FWLOGERROR("Fetch query cache failed, result: {}({})", result, protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
    }
    // 当前请求的loaded为true
    if (iter_group->second.custom_search_cache) {
      iter_group->second.custom_search_cache->loaded = true;
    }

    // 职业稀有度最低价
    if (!iter_group->second.career_rarity_price_cache.empty()) {
      RPC_AWAIT_IGNORE_VOID(
          global_search_cache_manager_internal_utility::internal_fetch_product_query_cache_career_rarity_price_response(
              ctx, *this, iter_group->second));
      // 当前请求的loaded为true
      for (auto& cache : iter_group->second.career_rarity_price_cache) {
        if (cache.second.cache) {
          cache.second.cache->loaded = true;
        }
      }
    } else {
      LOCAL_DEBUG_LOG("CAREER_RARITY_AFFIX group_id {} empty career_rarity_price_cache", iter_group->first);
    }

    if (nullptr != iter_group->second.search_fetch_response) {
      protobuf_move_message(*group_result.mutable_result(),
                            std::move(*iter_group->second.search_fetch_response->mutable_result()));
    }
  }

  RPC_RETURN_CODE(0);
}

rpc::result_code_type global_search_cache_manager::internal_query_standard_price_as_replicate(
    rpc::context& ctx, const atfw::trade::SSTradeQueryAggregationStandardPriceReq& request_body,
    atfw::trade::SSTradeQueryAggregationStandardPriceRsp& response_body) {
  response_body.mutable_result()->set_area_code(request_body.query().area_code());
  response_body.mutable_result()->set_trade_market_id(request_body.query().trade_market_id());

  std::pair<int32_t, int32_t> index_group_range = atfw::trade_api::get_index_group_id_range();

  if (index_group_range.second < index_group_range.first) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
  }

  // 无实际请求，则直接返回
  if (request_body.query().batch_query_standard_price_rule().empty()) {
    RPC_RETURN_CODE(0);
  }
  int32_t first_order_type = request_body.query().batch_query_standard_price_rule(0).order_type();
  int32_t search_slot_id = 0;
  int32_t first_area_code = 0;

  atfw::memory::stl::unordered_map<int32_t, global_query_standard_price_group_cache> group_caches;
  group_caches.reserve(static_cast<size_t>(index_group_range.second - index_group_range.first + 1));
  global_query_standard_price_combine_existed_cache combine_existed_cache;

  int32_t standard_price_query_count = 0;

  // 先从缓存拉取
  for (int32_t group_id = index_group_range.first; group_id <= index_group_range.second; ++group_id) {
    global_query_standard_price_group_cache& group_cache = group_caches[group_id];
    group_cache.group_id = group_id;
    group_cache.area_code = request_body.query().area_code();
    group_cache.trade_market_id = request_body.query().trade_market_id();

    // 取第一个分组信息
    if (0 == search_slot_id) {
      first_area_code = group_cache.area_code;
      search_slot_id = atfw::trade_api::get_search_random_slot(group_cache.group_id, group_cache.area_code,
                                                               group_cache.trade_market_id, first_order_type,
                                                               atfw::trade_api::EnSearchSlotType::kMain);
    }

    // SP拉取缓存
    for (auto& standard_price_rule : request_body.query().batch_query_standard_price_rule()) {
      int result = RPC_AWAIT_CODE_RESULT(internal_fetch_standard_price_query_cache(
          ctx, group_cache, standard_price_rule, false, nullptr, &combine_existed_cache));
      if (result < 0) {
        FWLOGERROR("Fetch query cache failed, result: {}({})", result, protobuf_mini_dumper_get_error_msg(result));
        continue;
      }

      if (standard_price_rule.count() > standard_price_query_count) {
        standard_price_query_count = standard_price_rule.count();
      }
    }
  }

  std::vector<task_type_trait::task_type> pending_to_wait_io_tasks;
  collect_io_tasks_in_existed_caches(pending_to_wait_io_tasks, combine_existed_cache, false);
  if (!pending_to_wait_io_tasks.empty()) {
    auto result = RPC_AWAIT_TYPE_RESULT(rpc::wait_tasks(ctx, pending_to_wait_io_tasks));
    if (result < 0) {
      FCTXLOGDEBUG(ctx,
                   "Trade await io_task for standard price failed, expect {} responses, real got {}, "
                   "result: {}({})",
                   pending_to_wait_io_tasks.size(), get_ready_task_count(pending_to_wait_io_tasks), result,
                   protobuf_mini_dumper_get_error_msg(result));
      RPC_RETURN_CODE(result);
    }
  }

  // 准备跨节点请求数据
  if (search_slot_id <= 0) {
    RPC_RETURN_CODE(0);
  }
  auto server_node = atfw::trade_api::get_server_node_of_search_slot(first_area_code, search_slot_id);
  if (!server_node) {
    FWLOGERROR("SEARCH Trade search server node for area_code {}, slot {} not found", first_area_code, search_slot_id);
    RPC_RETURN_CODE(0);
  }
  rpc::context::message_holder<atfw::trade::SSTradeQueryStandardPriceByGroupReq> rpc_req_body{ctx};
  rpc::context::message_holder<atfw::trade::SSTradeQueryStandardPriceByGroupRsp> rpc_rsp_body{ctx};
  rpc_req_body->set_slot_id(search_slot_id);
  rpc_req_body->set_ttl(0);

  combine_existed_caches(request_body.query(), combine_existed_cache);

  // 缓存无数据则从index服务拉取
  for (auto& group_cache : group_caches) {
    auto& existed_group_cache = combine_existed_cache.existed_groups[group_cache.first];

    // SP缓存
    for (auto& standard_price_rule : group_cache.second.query_standard_price_rule) {
      if (nullptr == standard_price_rule.second.rule) {
        continue;
      }
      if (standard_price_rule.second.rule->count() <= 0) {
        continue;
      }

      auto& existed_standard_price_cache = existed_group_cache.select_cache_standard_price[standard_price_rule.first];
      if (!existed_standard_price_cache) {
        pack_query_standard_price_request_to_search(
            ctx, group_cache.second, standard_price_rule.first, standard_price_rule.second.rule,
            standard_price_rule.second.view.get(), index_group_range.second - index_group_range.first + 1);
      } else {
        group_cache.second.standard_price_cache[standard_price_rule.first] = existed_standard_price_cache;
      }
    }

    // 如果需要发送数据，则分配slot
    if (nullptr == group_cache.second.search_query_request) {
      continue;
    }

    int result =
        initialize_query_standard_price_request_to_search(ctx, *rpc_req_body, *rpc_rsp_body, group_cache.second);
    if (result < 0) {
      FWLOGERROR("SEARCH initialize query standard price request to index failed, result: {}({})", result,
                 protobuf_mini_dumper_get_error_msg(result));
      continue;
    }
  }

  if (rpc_req_body->group_query_size() > 0) {
    // 设置 io_task
    task_type_trait::task_type task_inst = task_manager::me()->get_task(ctx.get_task_context().task_id);
    if (!task_type_trait::empty(task_inst)) {
      setup_io_task(task_inst, group_caches, false);
      // FWLOGWARNING("IO_TASK {} setup_io_task done", ctx.get_task_context().task_id);
    }

    int32_t res = RPC_AWAIT_CODE_RESULT(
        rpc::trade::unicast::query_standard_price_by_group(ctx, *server_node, *rpc_req_body, *rpc_rsp_body));

    // 重置 io_task
    if (!task_type_trait::empty(task_inst)) {
      clear_io_task(task_inst, group_caches);
      // FWLOGWARNING("IO_TASK {} clear_io_task", ctx.get_task_context().task_id);
    }
    if (res < 0) {
      FCTXLOGERROR(ctx,
                   "query_product {},{} failed when call rpc::trade::unicast::query_standard_price_by_group to {}({}), "
                   "result: {}({})",
                   first_area_code, search_slot_id, server_node->get_discovery_info().id(),
                   server_node->get_discovery_info().name(), res, protobuf_mini_dumper_get_error_msg(res));
      RPC_RETURN_CODE(res);
    }
  }

  for (auto& group_result : *rpc_rsp_body->mutable_group_result()) {
    if (group_result.group_id() < index_group_range.first || group_result.group_id() > index_group_range.second) {
      continue;
    }

    int32_t group_id = group_result.group_id();
    auto iter_group = group_caches.find(group_id);
    if (iter_group == group_caches.end()) {
      FWLOGERROR("SEARCH Can not find group id {}", group_id);
      continue;
    }

    // SP缓存
    if (group_result.result().query_standard_price_result_size() > 0) {
      for (auto& standard_price_result : *group_result.mutable_result()->mutable_query_standard_price_result()) {
        unpack_query_standard_price_response(iter_group->second, standard_price_result);
      }
    }
  }

  // 数据可能来自老缓存，所以先提取再move
  std::unordered_map<int64_t, atfw::trade::DTradeIndexStandardPriceResult*> response_merge_result;
  for (int32_t group_id = index_group_range.first; group_id <= index_group_range.second; ++group_id) {
    auto iter_group = group_caches.find(group_id);
    if (iter_group == group_caches.end()) {
      continue;
    }

    // SP缓存
    if (!iter_group->second.standard_price_cache.empty()) {
      RPC_AWAIT_IGNORE_VOID(global_search_cache_manager_internal_utility::internal_fetch_standard_price_query_cache(
          ctx, *this, iter_group->second, false));
      // 当前请求的loaded为true
      for (auto& cache : iter_group->second.standard_price_cache) {
        if (cache.second) {
          cache.second->loaded = true;
        }
      }
    }

    // 移入真正的回包
    for (auto& qeury_rule : iter_group->second.query_standard_price_rule) {
      if (nullptr == qeury_rule.second.result) {
        continue;
      }

      auto iter_one_result = response_merge_result.find(qeury_rule.second.result->callback_sequence());
      atfw::trade::DTradeIndexStandardPriceResult* merged_one_result = nullptr;
      if (iter_one_result != response_merge_result.end()) {
        merged_one_result = iter_one_result->second;
      }
      if (nullptr == merged_one_result) {
        merged_one_result = response_body.mutable_result()->add_query_standard_price_result();
        if (nullptr == merged_one_result) {
          FWLOGERROR("malloc query_standard_price_result for group id {}, callback sequence {} failed", group_id,
                     qeury_rule.second.result->callback_sequence());
          continue;
        }
        response_merge_result[qeury_rule.second.result->callback_sequence()] = merged_one_result;
        protobuf_move_message(*merged_one_result, std::move(*qeury_rule.second.result));
      } else {
        for (auto& basic_info : *qeury_rule.second.result->mutable_basic_info()) {
          protobuf_move_message(*merged_one_result->add_basic_info(), std::move(basic_info));
        }
        if (qeury_rule.second.result->has_more()) {
          merged_one_result->set_has_more(true);
        }
      }
    }
  }

  if (response_body.result().query_standard_price_result_size() > 0) {
    sort_query_standard_price(combine_existed_cache, request_body.query().batch_query_standard_price_rule(),
                              *response_body.mutable_result()->mutable_query_standard_price_result(), true);
  }

  RPC_RETURN_CODE(0);
}

rpc::result_code_type global_search_cache_manager::internal_query_standard_price_as_main(
    rpc::context& ctx, const atfw::trade::SSTradeQueryStandardPriceByGroupReq& request_body,
    atfw::trade::SSTradeQueryStandardPriceByGroupRsp& response_body) {
  atfw::memory::stl::unordered_map<int32_t, global_query_standard_price_group_cache> group_caches;
  global_query_standard_price_combine_existed_cache combine_existed_cache;
  std::unordered_set<dispatcher_await_options> rpc_waiters;
  std::unordered_map<uint64_t, atframework::SSMsg> received_message;

  group_caches.reserve(static_cast<size_t>(request_body.group_query_size()));
  rpc_waiters.reserve(static_cast<size_t>(request_body.group_query_size()));
  received_message.reserve(static_cast<size_t>(request_body.group_query_size()));

  std::pair<int32_t, int32_t> index_group_range = atfw::trade_api::get_index_group_id_range();
  // 先从缓存拉取
  for (auto& group_query : request_body.group_query()) {
    if (group_query.group_id() < index_group_range.first || group_query.group_id() > index_group_range.second) {
      continue;
    }

    global_query_standard_price_group_cache& group_cache = group_caches[group_query.group_id()];
    group_cache.group_id = group_query.group_id();
    group_cache.area_code = group_query.query().area_code();
    group_cache.trade_market_id = group_query.query().trade_market_id();

    // SP拉取缓存
    for (auto& standard_price_rule : group_query.query().batch_query_standard_price_rule()) {
      int result = RPC_AWAIT_CODE_RESULT(internal_fetch_standard_price_query_cache(
          ctx, group_cache, standard_price_rule, true, nullptr, &combine_existed_cache));
      if (result < 0) {
        FWLOGERROR("Fetch query cache failed, result: {}({})", result, protobuf_mini_dumper_get_error_msg(result));
        continue;
      }
    }
  }

  std::vector<task_type_trait::task_type> pending_to_wait_io_tasks;
  collect_io_tasks_in_existed_caches(pending_to_wait_io_tasks, combine_existed_cache, true);
  if (!pending_to_wait_io_tasks.empty()) {
    auto result = RPC_AWAIT_TYPE_RESULT(rpc::wait_tasks(ctx, pending_to_wait_io_tasks));
    if (result < 0) {
      FCTXLOGDEBUG(ctx,
                   "Trade await io_task for product failed, expect {} responses, real got {}, "
                   "result: {}({})",
                   pending_to_wait_io_tasks.size(), get_ready_task_count(pending_to_wait_io_tasks), result,
                   protobuf_mini_dumper_get_error_msg(result));
      RPC_RETURN_CODE(result);
    }
  }

  // 每个group的请求是一样的，所以选第一个即可
  if (!request_body.group_query().empty()) {
    combine_existed_caches(request_body.group_query(0).query(), combine_existed_cache);
  }

  // 缓存无数据则从index服务拉取
  for (auto& group_cache : group_caches) {
    auto& existed_group_cache = combine_existed_cache.existed_groups[group_cache.first];

    // SP缓存
    for (auto& standard_price_rule : group_cache.second.query_standard_price_rule) {
      if (nullptr == standard_price_rule.second.rule) {
        continue;
      }
      if (standard_price_rule.second.rule->count() <= 0) {
        continue;
      }

      auto& existed_standard_price_cache = existed_group_cache.select_cache_standard_price[standard_price_rule.first];
      if (!existed_standard_price_cache) {
        pack_query_standard_price_request_to_index(ctx, group_cache.second, standard_price_rule.first,
                                                   standard_price_rule.second.rule,
                                                   standard_price_rule.second.view.get());
      } else {
        group_cache.second.standard_price_cache[standard_price_rule.first] = existed_standard_price_cache;
      }
    }

    // 如果需要发送数据，则分配slot
    if (nullptr == group_cache.second.index_query_request) {
      continue;
    }
    int result =
        RPC_AWAIT_CODE_RESULT(initialize_query_standard_price_request_to_index(ctx, rpc_waiters, group_cache.second));
    if (result < 0) {
      FWLOGERROR("initialize query product request to index failed, result: {}({})", result,
                 protobuf_mini_dumper_get_error_msg(result));
      continue;
    }
  }

  int32_t ret = 0;
  if (!rpc_waiters.empty()) {
    // 设置 io_task
    task_type_trait::task_type task_inst = task_manager::me()->get_task(ctx.get_task_context().task_id);
    if (!task_type_trait::empty(task_inst)) {
      setup_io_task(task_inst, group_caches, true);
    }

    ret = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, rpc_waiters, received_message));

    // 重置 io_task
    if (!task_type_trait::empty(task_inst)) {
      clear_io_task(task_inst, group_caches);
    }

    if (ret < 0) {
      FCTXLOGDEBUG(ctx,
                   "Trade query product as main got response failed, expect {} responses, real got {}, result: {}({})",
                   rpc_waiters.size(), received_message.size(), ret, protobuf_mini_dumper_get_error_msg(ret));
      RPC_RETURN_CODE(ret);
    }
  }

  for (auto& ss_msg : received_message) {
    if (ss_msg.second.body_bin().empty()) {
      FCTXLOGDEBUG(ctx, "Trade condition index got empty response from: {:#x}, sequence={}",
                   ss_msg.second.head().node_id(), ss_msg.first);
      continue;
    }

    rpc::context::message_holder<atfw::trade::SSTradeIndexQueryStandardPriceRsp> rpc_response_body{ctx};
    if (!rpc::trade::packer::unpack_query_standard_price(ss_msg.second.body_bin(), *rpc_response_body)) {
      continue;
    }

    if (rpc_response_body->result_code() < 0 && ret >= 0) {
      ret = rpc_response_body->result_code();
    }

    if (!rpc_response_body->has_result()) {
      continue;
    }

    int32_t group_id = atfw::trade_api::get_index_slot_group_id(rpc_response_body->slot_id());
    auto iter_group = group_caches.find(group_id);
    if (iter_group == group_caches.end()) {
      FWLOGERROR("Can not find group id {} from slot id {}", group_id, rpc_response_body->slot_id());
      continue;
    }

    // SP缓存
    if (rpc_response_body->result().query_standard_price_result_size() > 0) {
      for (auto& standard_price_result : *rpc_response_body->mutable_result()->mutable_query_standard_price_result()) {
        unpack_query_standard_price_response(iter_group->second, standard_price_result);
      }
    }
  }

  // 提取缓存到回包中
  for (auto& group_query : request_body.group_query()) {
    if (group_query.group_id() < index_group_range.first || group_query.group_id() > index_group_range.second) {
      continue;
    }

    int32_t group_id = group_query.group_id();
    auto iter_group = group_caches.find(group_id);
    if (iter_group == group_caches.end()) {
      continue;
    }

    auto& group_result = *response_body.add_group_result();
    group_result.set_group_id(group_id);
    group_result.mutable_result()->set_area_code(iter_group->second.area_code);
    group_result.mutable_result()->set_trade_market_id(iter_group->second.trade_market_id);

    // SP缓存
    if (!iter_group->second.standard_price_cache.empty()) {
      RPC_AWAIT_IGNORE_VOID(global_search_cache_manager_internal_utility::internal_fetch_standard_price_query_cache(
          ctx, *this, iter_group->second, true));
      // 当前请求的loaded为true
      for (auto& cache : iter_group->second.standard_price_cache) {
        if (cache.second) {
          cache.second->loaded = true;
        }
      }
    }

    // 移入真正的回包
    for (auto& qeury_rule : iter_group->second.query_standard_price_rule) {
      if (nullptr == qeury_rule.second.result) {
        continue;
      }

      protobuf_move_message(*group_result.mutable_result()->add_query_standard_price_result(),
                            std::move(*qeury_rule.second.result));
    }
  }

  RPC_RETURN_CODE(0);
}

rpc::result_code_type global_search_cache_manager::internal_search_query(
    rpc::context& ctx, const area_product_view_key_with_group& view_key, int32_t count, int32_t slot_id, int32_t ttl,
    atfw::util::memory::strong_rc_ptr<search_index_view_cache>& index_cache, uint64_t seed, bool readonly) {
  bool is_main_slot = atfw::trade_api::is_main_search_view_index_slot(slot_id);

  index_cache.reset();
  do {
    // 不更新视图索引，超时了要及时清理
    auto cache_iter = lru_cache_search_.find(view_key, false);
    if (cache_iter == lru_cache_search_.end()) {
      break;
    }

    if (!cache_iter->second) {
      // TODO(owent): 一口价支持
      view_key_bound_[view_key].sort_bound_data.erase(
          view_key.view_key.make_price_bound_key(PROJECT_NAMESPACE_ID::EN_TRADE_PRICE_MODE_CURRENT));
      lru_cache_search_.erase(cache_iter);

      lru_cache_search_count_.store(lru_cache_search_.size(), std::memory_order_release);
      break;
    }
    index_cache = cache_iter->second;
  } while (false);

  if (readonly) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
  }

  if (!index_cache) {
    index_cache = atfw::util::memory::make_strong_rc<search_index_view_cache>();
    if (index_cache) {
      // TODO(owent): 一口价支持
      view_key_bound_[view_key].sort_bound_data.insert(
          {view_key.view_key.make_price_bound_key(PROJECT_NAMESPACE_ID::EN_TRADE_PRICE_MODE_CURRENT), view_key});
      lru_cache_search_.insert_key_value(view_key, index_cache);
      index_cache->more_data = false;

      std::chrono::system_clock::time_point cache_timeout = atfw::util::time::time_utility::now();
      cache_timeout += std::chrono::seconds{logic_config::me()->get_logic().trade().search_cache_timeout().seconds()};
      cache_timeout += std::chrono::nanoseconds{logic_config::me()->get_logic().trade().search_cache_timeout().nanos()};
      index_cache->expired_timepoint = cache_timeout;

      ++stats_search_.minute.add_cache_count;
      ++stats_search_.hour.add_cache_count;
      ++stats_search_.day.add_cache_count;
      ++stats_search_.sum.add_cache_count;

      lru_cache_search_count_.store(lru_cache_search_.size(), std::memory_order_release);
    }
  }

  do {
    if (!index_cache) {
      break;
    }

    if (!task_type_trait::empty(index_cache->io_task)) {
      if (task_type_trait::is_exiting(index_cache->io_task)) {
        task_type_trait::reset_task(index_cache->io_task);
      } else {
        // main slot的IO请求可以抢占
        if (is_main_slot && !index_cache->io_task_main_slot) {
          break;
        }

        auto res = RPC_AWAIT_CODE_RESULT(rpc::wait_task(ctx, index_cache->io_task));
        if (res < 0) {
          RPC_RETURN_CODE(res);
        }
      }
    }

    if (!index_cache->response) {
      break;
    }

    auto& cached_response = *index_cache->response;
    if (static_cast<size_t>(cached_response.orders.size()) >= static_cast<size_t>(count) || !index_cache->more_data) {
      ++stats_search_.minute.cache_hit_count;
      ++stats_search_.hour.cache_hit_count;
      ++stats_search_.day.cache_hit_count;
      ++stats_search_.sum.cache_hit_count;
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
    }
  } while (false);
  ++stats_search_.minute.cache_miss_count;
  ++stats_search_.hour.cache_miss_count;
  ++stats_search_.day.cache_miss_count;
  ++stats_search_.sum.cache_miss_count;

  if (slot_id <= 0) {
    slot_id =
        PROJECT_NAMESPACE_ID::trade_search::get_random_slot_id(view_key.view_key.get_label_view().get_search_rule());
  }

  if (slot_id <= 0) {
    FCTXLOGERROR(ctx, "search order {},{}(group id: {}, seed: {}) => {} failed, can not find available slot",
                 view_key.view_key.get_area_code(), static_cast<int32_t>(view_key.view_key.get_order_type()),
                 view_key.group_id, seed,
                 protobuf_mini_dumper_get_readable(view_key.view_key.get_label_view().get_search_rule()));
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
  }

  if (index_cache) {
    index_cache->io_task = task_manager::me()->get_task(ctx.get_task_context().task_id);
    index_cache->io_task_main_slot = is_main_slot;
  }

  rpc::result_code_type::value_type res;
  if (is_main_slot) {
    res = RPC_AWAIT_CODE_RESULT(internal_search_query_order(ctx, index_cache, view_key, count, seed));
  } else {
    res = RPC_AWAIT_CODE_RESULT(internal_search_query_main_slot(ctx, index_cache, view_key, count, ttl, seed));
  }

  if (index_cache) {
    if (index_cache->io_task && task_type_trait::get_task_id(index_cache->io_task) == ctx.get_task_context().task_id) {
      task_type_trait::reset_task(index_cache->io_task);
      index_cache->io_task_main_slot = false;
    }
  }

  RPC_RETURN_CODE(res);
}

rpc::result_code_type global_search_cache_manager::internal_search_query_main_slot(
    rpc::context& ctx, atfw::util::memory::strong_rc_ptr<search_index_view_cache> index_cache,
    const area_product_view_key_with_group& view_key, int32_t count, int32_t ttl, uint64_t seed) {
  if (count <= 0) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
  }

  rpc::context::message_holder<atfw::trade::SSTradeSearchQueryReq> request_body{ctx};
  rpc::context::message_holder<atfw::trade::SSTradeSearchQueryRsp> response_body{ctx};
  protobuf_copy_message(*request_body->mutable_query(), view_key.view_key.get_label_view().get_search_rule());
  request_body->set_ttl(ttl + 1);
  request_body->set_slot_id(
      atfw::trade_api::get_search_random_slot(request_body->query(), atfw::trade_api::EnSearchSlotType::kMain));
  request_body->set_area_code(view_key.view_key.get_area_code());
  request_body->set_order_type(static_cast<int32_t>(view_key.view_key.get_order_type()));
  request_body->set_count(count);
  request_body->set_random_seed(seed);
  // 主从拉取时不能自动扩充分组数据
  request_body->set_no_next_seed(true);

  if (request_body->slot_id() <= 0) {
    FCTXLOGERROR(ctx, "search order {},{}(group id: {}, seed: {}) => {} failed, can not find available slot",
                 view_key.view_key.get_area_code(), static_cast<int32_t>(view_key.view_key.get_order_type()),
                 view_key.group_id, seed,
                 protobuf_mini_dumper_get_readable(view_key.view_key.get_label_view().get_search_rule()));
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
  }

  auto server_node =
      atfw::trade_api::get_server_node_of_search_slot(request_body->area_code(), request_body->slot_id());
  if (!server_node) {
    FCTXLOGERROR(
        ctx, "search order {},{}(group id: {}, seed: {}) => {} failed, can not find available server for slot {}",
        view_key.view_key.get_area_code(), static_cast<int32_t>(view_key.view_key.get_order_type()), view_key.group_id,
        seed, protobuf_mini_dumper_get_readable(view_key.view_key.get_label_view().get_search_rule()),
        request_body->slot_id());
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
  }

  rpc::result_code_type::value_type ret =
      RPC_AWAIT_CODE_RESULT(rpc::trade::unicast::query(ctx, *server_node, *request_body, *response_body));
  if (ret < 0) {
    RPC_RETURN_CODE(ret);
  }

  if (!index_cache->response) {
    index_cache->response = atfw::util::memory::make_strong_rc<global_search_index_view_data>();
  }

  for (auto& order_meta : response_body->orders()) {
    auto price_key =
        get_order_ticket_price_index(view_key.view_key.get_label_view().get_search_rule().price_mode(), order_meta);
    (*index_cache->response).orders.insert_or_assign(price_key, order_meta);
  }

  index_cache->more_data = response_body->query_has_more_data();
  RPC_RETURN_CODE(response_body->result_code());
}

rpc::result_code_type global_search_cache_manager::internal_search_query_order(
    rpc::context& ctx, atfw::util::memory::strong_rc_ptr<search_index_view_cache> index_cache,
    const area_product_view_key_with_group& view_key, int32_t count, uint64_t seed) {
  if (count <= 0) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
  }

  std::vector<atapp::etcd_discovery_node::ptr_t> service_nodes;
  std::vector<atfw::trade::SSTradeOrderSearchReq*> order_search_requests;
  std::vector<atfw::trade::SSTradeOrderSearchRsp*> order_search_responses;
  std::unordered_set<dispatcher_await_options> rpc_waiters;
  std::unordered_map<uint64_t, atframework::SSMsg> received_message;

  size_t group_size = get_search_order_ticket_order_group_size(view_key.group_id);
  service_nodes.reserve(group_size);
  order_search_requests.reserve(group_size);
  order_search_responses.reserve(group_size);
  rpc_waiters.reserve(group_size);

  foreach_search_order_ticket_order_group(
      [&service_nodes, &order_search_requests, &order_search_responses, &ctx, &view_key,
       count](const atapp::etcd_discovery_node::ptr_t& service_node) {
        if (!service_node) {
          return;
        }

        atfw::trade::SSTradeOrderSearchReq* order_search_request = ctx.create<atfw::trade::SSTradeOrderSearchReq>();
        atfw::trade::SSTradeOrderSearchRsp* order_search_response = ctx.create<atfw::trade::SSTradeOrderSearchRsp>();
        if (order_search_request == nullptr || order_search_response == nullptr) {
          return;
        }

        protobuf_copy_message(*order_search_request->mutable_query(),
                              view_key.view_key.get_label_view().get_search_rule());
        order_search_request->set_order_type(static_cast<int32_t>(view_key.view_key.get_order_type()));
        order_search_request->set_area_code(view_key.view_key.get_area_code());
        order_search_request->set_count(count);

        service_nodes.push_back(service_node);
        order_search_requests.push_back(order_search_request);
        order_search_responses.push_back(order_search_response);
      },
      view_key.group_id);

  for (size_t i = 0; i < service_nodes.size() && i < order_search_requests.size() && i < order_search_responses.size();
       ++i) {
    dispatcher_await_options await_option = dispatcher_make_default<dispatcher_await_options>();
    int32_t res = RPC_AWAIT_CODE_RESULT(rpc::trade::unicast::search(ctx, *service_nodes[i], *order_search_requests[i],
                                                                    *order_search_responses[i], false, &await_option));
    if (res < 0) {
      FCTXLOGERROR(ctx,
                   "search order {},{}(group id: {}, seed: {}) => {} failed when call rpc::trade::unicast::search to "
                   "{}({}),result: {}({})",
                   view_key.view_key.get_area_code(), static_cast<int32_t>(view_key.view_key.get_order_type()),
                   view_key.group_id, seed,
                   protobuf_mini_dumper_get_readable(view_key.view_key.get_label_view().get_search_rule()),
                   service_nodes[i]->get_discovery_info().id(), service_nodes[i]->get_discovery_info().name(), res,
                   protobuf_mini_dumper_get_error_msg(res));
    } else {
      rpc_waiters.insert(await_option);
    }
  }

#if defined(PROJECT_TRADE_DEBUG_VERBOSE) && PROJECT_TRADE_DEBUG_VERBOSE
  FCTXLOGINFO(ctx, "search order {},{}(group id: {}, seed: {}) search order tickets from {} tradesvr-order(s)",
              view_key.view_key.get_area_code(), static_cast<int32_t>(view_key.view_key.get_order_type()),
              view_key.group_id, seed, rpc_waiters.size());
#endif

  if (rpc_waiters.empty()) {
    RPC_RETURN_CODE(0);
  }

  int32_t ret = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, rpc_waiters, received_message));
  if (ret < 0) {
    FCTXLOGDEBUG(ctx, "Trade query order got response failed, expect {} responses, real got {}, result: {}({})",
                 rpc_waiters.size(), received_message.size(), ret, protobuf_mini_dumper_get_error_msg(ret));
    RPC_RETURN_CODE(ret);
  }
  rpc::context::message_holder<atfw::trade::SSTradeOrderSearchRsp> shared_response_body{ctx};
  index_cache->more_data = false;

  trade_order_ticket_price_index_key min_last_price_index =
      trade_order_ticket_price_index_key::max(view_key.view_key.get_label_view().get_search_rule().price_mode());

  size_t used_response_message_idx = 0;
  for (auto& ss_msg : received_message) {
    if (ss_msg.second.body_bin().empty()) {
      FCTXLOGDEBUG(ctx, "Order search got empty response from {}({:#x}, sequence={}", ss_msg.second.head().node_name(),
                   ss_msg.second.head().node_id(), ss_msg.first);
      continue;
    }

    atfw::trade::SSTradeOrderSearchRsp* response_body;
    if (used_response_message_idx < order_search_responses.size()) {
      response_body = order_search_responses[used_response_message_idx++];
    } else {
      response_body = &(*shared_response_body);
      response_body->Clear();
    }
    if (rpc::trade::packer::unpack_search(ss_msg.second.body_bin(), *response_body)) {
      if (!index_cache->response) {
        index_cache->response = atfw::util::memory::make_strong_rc<global_search_index_view_data>();
      }

      trade_order_ticket_price_index_key current_last_price_index =
          trade_order_ticket_price_index_key::get_invalid_instance();
      int64_t insert_order_count = 0;
      for (auto& order_meta : response_body->orders()) {
        auto price_key =
            get_order_ticket_price_index(view_key.view_key.get_label_view().get_search_rule().price_mode(), order_meta);
        if (price_key > current_last_price_index) {
          current_last_price_index = price_key;
        }
        if (price_key > min_last_price_index) {
          FWLOGDEBUG("search order {},{}(group id: {}, seed: {}) => {} drop response order {}. min_last_price_index {}",
                     view_key.view_key.get_area_code(), static_cast<int32_t>(view_key.view_key.get_order_type()),
                     view_key.group_id, seed,
                     protobuf_mini_dumper_get_readable(view_key.view_key.get_label_view().get_search_rule()), price_key,
                     min_last_price_index);
          continue;
        }
        (*index_cache->response).orders.insert_or_assign(price_key, order_meta);
        ++insert_order_count;
      }
      if (response_body->query_has_more_data() && current_last_price_index < min_last_price_index) {
        min_last_price_index = current_last_price_index;
      }

#if defined(PROJECT_TRADE_DEBUG_VERBOSE) && PROJECT_TRADE_DEBUG_VERBOSE
      FWLOGINFO(
          "search order {},{}(group id: {}, seed: {}) => {} response from {}({:#x} current_last_price_index order "
          "{}. min_last_price_index {}, receive {} order(s), insert {} order(s), more data {}",
          view_key.view_key.get_area_code(), static_cast<int32_t>(view_key.view_key.get_order_type()),
          view_key.group_id, seed,
          protobuf_mini_dumper_get_readable(view_key.view_key.get_label_view().get_search_rule()),
          ss_msg.second.head().node_name(), ss_msg.second.head().node_id(), current_last_price_index,
          min_last_price_index, response_body->orders().size(), insert_order_count,
          response_body->query_has_more_data());
#else
      FWLOGDEBUG(
          "search order {},{}(group id: {}, seed: {}) => {} response from {}({:#x} current_last_price_index order "
          "{}. min_last_price_index {}, receive {} order(s), insert {} order(s) more data {}",
          view_key.view_key.get_area_code(), static_cast<int32_t>(view_key.view_key.get_order_type()),
          view_key.group_id, seed,
          protobuf_mini_dumper_get_readable(view_key.view_key.get_label_view().get_search_rule()),
          ss_msg.second.head().node_name(), ss_msg.second.head().node_id(), current_last_price_index,
          min_last_price_index, response_body->orders().size(), insert_order_count,
          response_body->query_has_more_data());
#endif

      if (response_body->result_code() < 0 && ret >= 0) {
        ret = response_body->result_code();
      }

      if (response_body->query_has_more_data()) {
        index_cache->more_data = true;
      }
    }
  }
  if (index_cache->response) {
    auto need_remove_iter = index_cache->response->orders.upper_bound(min_last_price_index);
    while (need_remove_iter != index_cache->response->orders.end()) {
      FWLOGDEBUG("search order {},{}(group id: {}, seed: {}) => {} drop response order {}. min_last_price_index {}",
                 view_key.view_key.get_area_code(), static_cast<int32_t>(view_key.view_key.get_order_type()),
                 view_key.group_id, seed,
                 protobuf_mini_dumper_get_readable(view_key.view_key.get_label_view().get_search_rule()),
                 need_remove_iter->first, min_last_price_index);
      need_remove_iter = index_cache->response->orders.erase(need_remove_iter);
    }
  }

  RPC_RETURN_CODE(ret);
}

rpc::result_code_type global_search_cache_manager::internal_get_orders(
    rpc::context& ctx, int32_t slot_id, int32_t ttl,
    std::vector<atfw::util::memory::strong_rc_ptr<order_ticket_cache>> order_caches) {
  std::vector<task_type_trait::task_type> waiting_tasks;
  waiting_tasks.reserve(order_caches.size());

  if (slot_id <= 0) {
    for (auto& order_cache : order_caches) {
      if (!order_cache) {
        continue;
      }

      slot_id = PROJECT_NAMESPACE_ID::trade_search::get_random_slot_id(order_cache->order_ticket_key);
      if (slot_id > 0) {
        break;
      }
    }
  }

  if (slot_id <= 0) {
    FCTXLOGERROR(ctx, "get order {} failed, can not find available slot", collect_order_ticket_id(order_caches));
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
  }

  for (auto& order_cache : order_caches) {
    if (!order_cache) {
      continue;
    }

    if (task_type_trait::empty(order_cache->io_task)) {
      continue;
    }

    if (task_type_trait::is_exiting(order_cache->io_task)) {
      continue;
    }

    waiting_tasks.push_back(order_cache->io_task);
  }

  rpc::result_code_type::value_type ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;
  if (!waiting_tasks.empty()) {
    ret = RPC_AWAIT_CODE_RESULT(rpc::wait_tasks(ctx, waiting_tasks));
    if (ret < 0) {
      FCTXLOGERROR(ctx, "get order {} failed, wait io task failed, expect {}, real got {}, result: {}({})",
                   collect_order_ticket_id(order_caches), waiting_tasks.size(), get_ready_task_count(waiting_tasks),
                   ret, protobuf_mini_dumper_get_error_msg(ret));
      RPC_RETURN_CODE(ret);
    }
  }

  atfw::memory::stl::unordered_map<int64_t, atfw::util::memory::strong_rc_ptr<order_ticket_cache>> pending_pull_caches;
  for (auto& order_cache : order_caches) {
    if (!order_cache) {
      continue;
    }

    if (is_order_cache_valid(order_cache)) {
      ++stats_order_.minute.cache_hit_count;
      ++stats_order_.hour.cache_hit_count;
      ++stats_order_.day.cache_hit_count;
      ++stats_order_.sum.cache_hit_count;
      continue;
    }

    pending_pull_caches[order_cache->order_ticket_key.trade_order_ticket_id()] = order_cache;
    ++stats_order_.minute.cache_miss_count;
    ++stats_order_.hour.cache_miss_count;
    ++stats_order_.day.cache_miss_count;
    ++stats_order_.sum.cache_miss_count;
  }

  if (!pending_pull_caches.empty()) {
    bool is_main_slot = atfw::trade_api::is_main_search_order_cache_slot(slot_id);
    if (is_main_slot) {
      ret = RPC_AWAIT_CODE_RESULT(internal_get_orders_order(ctx, pending_pull_caches));
    } else {
      ret = RPC_AWAIT_CODE_RESULT(internal_get_orders_main_slot(ctx, pending_pull_caches, ttl));
    }
  }

  RPC_RETURN_CODE(ret);
}

rpc::result_code_type global_search_cache_manager::internal_get_orders_main_slot(
    rpc::context& ctx,
    atfw::memory::stl::unordered_map<int64_t, atfw::util::memory::strong_rc_ptr<order_ticket_cache>>& order_caches,
    int32_t ttl) {
  int32_t slot_id = 0;
  int32_t area_code = 0;

  for (auto& order_cache : order_caches) {
    if (!order_cache.second) {
      continue;
    }
    slot_id = atfw::trade_api::get_search_random_slot(order_cache.second->order_ticket_key,
                                                      atfw::trade_api::EnSearchSlotType::kMain);
    if (slot_id > 0) {
      area_code = order_cache.second->order_ticket_key.area_code();
      break;
    }
  }
  if (slot_id <= 0) {
    FCTXLOGERROR(ctx, "get order {} failed, can not find available slot", collect_order_ticket_id(order_caches));
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
  }

  rpc::context::message_holder<atfw::trade::SSTradeSearchGetOrderReq> request_body{ctx};
  rpc::context::message_holder<atfw::trade::SSTradeSearchGetOrderRsp> response_body{ctx};
  request_body->set_ttl(ttl + 1);
  request_body->set_slot_id(slot_id);
  for (auto& order_cache : order_caches) {
    if (!order_cache.second) {
      continue;
    }

    protobuf_copy_message(*request_body->add_ticket_key(), order_cache.second->order_ticket_key);
  }

  auto server_node = atfw::trade_api::get_server_node_of_search_slot(area_code, slot_id);
  if (!server_node) {
    FCTXLOGERROR(ctx, "get order {} failed, can not find available server for slot {}",
                 collect_order_ticket_id(order_caches), slot_id);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
  }

  rpc::result_code_type::value_type ret =
      RPC_AWAIT_CODE_RESULT(rpc::trade::unicast::get_order(ctx, *server_node, *request_body, *response_body));
  if (ret < 0) {
    RPC_RETURN_CODE(ret);
  }

  for (auto& not_found_key : response_body->not_found_ticket_key()) {
    auto iter = order_caches.find(not_found_key.trade_order_ticket_id());
    if (iter == order_caches.end()) {
      continue;
    }
    if (!iter->second) {
      continue;
    }

    iter->second->response_not_found = true;
  }

  for (auto& order_detail : response_body->order_detail()) {
    auto iter = order_caches.find(order_detail.meta().trade_order_ticket_id());
    if (iter == order_caches.end()) {
      continue;
    }
    if (!iter->second) {
      iter->second = atfw::util::memory::make_strong_rc<order_ticket_cache>();
    }

    if (!iter->second) {
      FCTXLOGERROR(ctx, "malloc order_ticket_cache failed");
      continue;
    }

    if (!iter->second->response) {
      iter->second->response = atfw::util::memory::make_strong_rc<global_search_order_data>();
    }

    if (!iter->second->response) {
      FCTXLOGERROR(ctx, "malloc global_search_order_data failed");
      continue;
    }

    // 仅更新
    if (order_detail.data_version() > iter->second->response->detail.data_version()) {
      protobuf_copy_message(iter->second->response->detail, order_detail);
    }
  }

  RPC_RETURN_CODE(response_body->result_code());
}

rpc::result_code_type global_search_cache_manager::internal_get_orders_order(
    rpc::context& ctx,
    atfw::memory::stl::unordered_map<int64_t, atfw::util::memory::strong_rc_ptr<order_ticket_cache>>& order_caches) {
  using rpc_data = std::tuple<atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node>,
                              atfw::trade::SSTradeOrderGetOrderReq*, atfw::trade::SSTradeOrderGetOrderRsp*>;
  atfw::memory::stl::unordered_map<const atapp::etcd_discovery_node*, rpc_data> request_bodys_by_server_node;

  for (auto& order_cache : order_caches) {
    if (!order_cache.second) {
      continue;
    }

    int32_t slot_id = order_cache.second->order_ticket_key.slot_id();
    int32_t area_code = order_cache.second->order_ticket_key.area_code();
    atfw::util::memory::strong_rc_ptr<atapp::etcd_discovery_node> server_node;
    switch (order_cache.second->order_ticket_key.order_type()) {
      case atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder:
        server_node = atfw::trade_api::get_server_node_of_purchase_slot(area_code, slot_id);
        break;
      case atfw::trade::DTradeOrderTicketMeta::kSalesOrder:
        server_node = atfw::trade_api::get_server_node_of_sales_slot(area_code, slot_id);
        break;
      case atfw::trade::DTradeOrderTicketMeta::kAuctionOrder:
        server_node = atfw::trade_api::get_server_node_of_auction_slot(area_code, slot_id);
        break;
      default:
        break;
    }
    if (!server_node) {
      FCTXLOGERROR(ctx,
                   "get order {} failed, can not find available slot for order ticket {}(area_code: {}, slot_id: {})",
                   collect_order_ticket_id(order_caches), order_cache.second->order_ticket_key.trade_order_ticket_id(),
                   area_code, slot_id);
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
    }

    auto iter_request_body = request_bodys_by_server_node.find(server_node.get());
    if (iter_request_body == request_bodys_by_server_node.end() || nullptr == std::get<1>(iter_request_body->second) ||
        nullptr == std::get<2>(iter_request_body->second)) {
      atfw::trade::SSTradeOrderGetOrderReq* req_body = ctx.create<atfw::trade::SSTradeOrderGetOrderReq>();
      atfw::trade::SSTradeOrderGetOrderRsp* rsp_body = ctx.create<atfw::trade::SSTradeOrderGetOrderRsp>();
      if (req_body == nullptr || rsp_body == nullptr) {
        FCTXLOGERROR(
            ctx,
            "get order {} failed, can not create request or response for order ticket {}(area_code: {}, slot_id: {})",
            collect_order_ticket_id(order_caches), order_cache.second->order_ticket_key.trade_order_ticket_id(),
            area_code, slot_id);
        RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
      }
      protobuf_copy_message(*req_body->add_ticket_key(), order_cache.second->order_ticket_key);

      request_bodys_by_server_node[server_node.get()] = rpc_data(server_node, req_body, rsp_body);
    } else {
      protobuf_copy_message(*std::get<1>(iter_request_body->second)->add_ticket_key(),
                            order_cache.second->order_ticket_key);
    }
  }

  std::unordered_set<dispatcher_await_options> rpc_waiters;
  std::unordered_map<uint64_t, atframework::SSMsg> received_message;
  std::vector<atfw::trade::SSTradeOrderGetOrderRsp*> receive_responses;
  rpc_waiters.reserve(request_bodys_by_server_node.size());
  received_message.reserve(request_bodys_by_server_node.size());
  receive_responses.reserve(request_bodys_by_server_node.size());

  for (auto& rpc_data_pair : request_bodys_by_server_node) {
    dispatcher_await_options await_option = dispatcher_make_default<dispatcher_await_options>();
    int32_t res = RPC_AWAIT_CODE_RESULT(
        rpc::trade::unicast::get_order(ctx, *std::get<0>(rpc_data_pair.second), *std::get<1>(rpc_data_pair.second),
                                       *std::get<2>(rpc_data_pair.second), false, &await_option));
    if (res < 0) {
      FCTXLOGERROR(ctx,
                   "get order ticket {} failed when call rpc::trade::unicast::search to "
                   "{}({}),result: {}({})",
                   collect_order_ticket_id(std::get<1>(rpc_data_pair.second)->ticket_key()),
                   std::get<0>(rpc_data_pair.second)->get_discovery_info().id(),
                   std::get<0>(rpc_data_pair.second)->get_discovery_info().name(), res,
                   protobuf_mini_dumper_get_error_msg(res));
    } else {
      rpc_waiters.insert(await_option);
      receive_responses.push_back(std::get<2>(rpc_data_pair.second));
    }
  }

  int32_t ret = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, rpc_waiters, received_message));
  if (ret < 0) {
    FCTXLOGDEBUG(ctx, "Trade get orders and got response failed, expect {} responses, real got {}, result: {}({})",
                 rpc_waiters.size(), received_message.size(), ret, protobuf_mini_dumper_get_error_msg(ret));
  }
  rpc::context::message_holder<atfw::trade::SSTradeOrderGetOrderRsp> shared_response_body{ctx};

  size_t used_response_message_idx = 0;
  for (auto& ss_msg : received_message) {
    if (ss_msg.second.body_bin().empty()) {
      FCTXLOGDEBUG(ctx, "Order search got empty response from: {:#x}, sequence={}", ss_msg.second.head().node_id(),
                   ss_msg.first);
      continue;
    }
    atfw::trade::SSTradeOrderGetOrderRsp* response_body = nullptr;
    if (used_response_message_idx < receive_responses.size()) {
      response_body = receive_responses[used_response_message_idx++];
    }

    if (response_body == nullptr) {
      response_body = &(*shared_response_body);
      response_body->Clear();
    }
    if (rpc::trade::packer::unpack_get_order(ss_msg.second.body_bin(), *response_body)) {
      for (auto& not_found_ticket_key : response_body->not_found_ticket_key()) {
        auto iter = order_caches.find(not_found_ticket_key.trade_order_ticket_id());
        if (iter == order_caches.end()) {
          continue;
        }

        if (!iter->second) {
          iter->second = atfw::util::memory::make_strong_rc<order_ticket_cache>();
        }

        if (!iter->second) {
          FCTXLOGERROR(ctx, "malloc order_ticket_cache failed");
          continue;
        }

        iter->second->response_not_found = true;
      }

      for (auto& order_detail : response_body->order_detail()) {
        auto iter = order_caches.find(order_detail.meta().trade_order_ticket_id());
        if (iter == order_caches.end()) {
          continue;
        }
        if (!iter->second) {
          iter->second = atfw::util::memory::make_strong_rc<order_ticket_cache>();
        }

        if (!iter->second) {
          FCTXLOGERROR(ctx, "malloc order_ticket_cache failed");
          continue;
        }

        if (!iter->second->response) {
          iter->second->response = atfw::util::memory::make_strong_rc<global_search_order_data>();
        }

        if (!iter->second->response) {
          FCTXLOGERROR(ctx, "malloc global_search_order_data failed");
          continue;
        }

        // 仅更新
        if (order_detail.data_version() > iter->second->response->detail.data_version()) {
          protobuf_copy_message(iter->second->response->detail, order_detail);
        }
      }

      if (response_body->result_code() < 0 && ret >= 0) {
        ret = response_body->result_code();
      }
    }
  }

  RPC_RETURN_CODE(ret);
}

bool global_search_cache_manager::is_order_cache_valid(
    const atfw::util::memory::strong_rc_ptr<order_ticket_cache>& order_cache) {
  if (!order_cache) {
    return false;
  }

  if (order_cache->response_not_found) {
    return true;
  }

  if (!order_cache->response) {
    return false;
  }

  if (order_cache->response->detail.meta().ticket_state() <
      PROJECT_NAMESPACE_ID::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION) {
    std::chrono::system_clock::time_point expired_time =
        std::chrono::system_clock::from_time_t(order_cache->response->detail.meta().valid_end_timestamp().seconds());
    expired_time += std::chrono::nanoseconds{order_cache->response->detail.meta().valid_end_timestamp().nanos()};
    if (atfw::util::time::time_utility::now() >= expired_time) {
      return false;
    }
  }

  return true;
}

rpc::result_code_type global_search_cache_manager::internal_batch_get_product_basic(
    rpc::context& ctx, int32_t order_type,
    atfw::memory::stl::unordered_map<
        atfw::trade::DTradeMarketProductKey, atfw::util::memory::strong_rc_ptr<market_product_cache>,
        atfw::trade_api::product_key_hash_type, atfw::trade_api::product_key_equal_type>& product_caches) {
  google::protobuf::RepeatedPtrField<atfw::trade::DTradeMarketProductKey> product_keys;
  rpc::context::message_holder<atfw::trade::SSTradeBatchGetBasicIndexRsp> rpc_response_body{ctx};

  product_keys.Reserve(static_cast<int>(product_caches.size()));
  for (auto& product_cache : product_caches) {
    if (is_product_cache_valid(product_cache.second)) {
      continue;
    }
    protobuf_copy_message(*product_keys.Add(), product_cache.first);
  }

  rpc::result_code_type::value_type result = RPC_AWAIT_CODE_RESULT(
      atfw::trade::index_batch_fetch_product_distribution(ctx, order_type, product_keys, *rpc_response_body));

  for (auto& response_item : rpc_response_body->info()) {
    auto iter = product_caches.find(response_item.trade_product_key());
    if (iter == product_caches.end()) {
      continue;
    }
    if (!iter->second) {
      iter->second = atfw::util::memory::make_strong_rc<market_product_cache>();
    }

    if (!iter->second) {
      FCTXLOGERROR(ctx, "malloc market_product_cache failed");
      continue;
    }

    if (!iter->second->response) {
      iter->second->response = atfw::util::memory::make_strong_rc<global_search_product_data>();
    }

    if (!iter->second->response) {
      FCTXLOGERROR(ctx, "malloc global_search_product_data failed");
      continue;
    }

    // 检查版本号
    if (response_item.next_update_standard_price_time().seconds() >=
        iter->second->response->basic.next_update_standard_price_time().seconds()) {
      protobuf_copy_message(iter->second->response->basic, response_item);
    }
  }

  if (result >= 0) {
    result = rpc_response_body->result_code();
  }

  RPC_RETURN_CODE(result);
}

bool global_search_cache_manager::is_product_cache_valid(
    const atfw::util::memory::strong_rc_ptr<market_product_cache>& product_cache) {
  if (!product_cache) {
    return false;
  }

  if (product_cache->response_not_found) {
    return true;
  }

  if (!product_cache->response) {
    return false;
  }

  if (atfw::util::time::time_utility::now() >= product_cache->expired_timepoint) {
    return false;
  }

  return true;
}

std::size_t global_search_cache_manager::area_market_order_type_key_hash::operator()(
    const area_market_order_type_order_key& key) const noexcept {
  static_assert(sizeof(area_market_order_type_order_key) >= sizeof(int32_t) * 3 + sizeof(uint64_t) &&
                    sizeof(area_market_order_type_order_key) <= sizeof(int32_t) * 4 + sizeof(uint64_t),
                "padding");
  return static_cast<size_t>(XXH64(&key, sizeof(key), static_cast<XXH64_hash_t>(3076079)));
}

std::size_t global_search_cache_manager::area_market_order_type_key_hash::operator()(
    const area_market_order_type_product_key& key) const noexcept {
  static_assert(sizeof(area_market_order_type_product_key) == sizeof(int32_t) * 3, "padding");
  return static_cast<size_t>(XXH64(&key, sizeof(key), static_cast<XXH64_hash_t>(3076079)));
}

bool global_search_cache_manager::area_market_order_type_key_less::operator()(
    const area_market_order_type_order_key& l, const area_market_order_type_order_key& r) const noexcept {
  if (l.area_code != r.area_code) {
    return l.area_code < r.area_code;
  }

  if (l.trade_market_id != r.trade_market_id) {
    return l.trade_market_id < r.trade_market_id;
  }

  if (l.order_ticket_type != r.order_ticket_type) {
    return l.order_ticket_type < r.order_ticket_type;
  }

  return l.group_id < r.group_id;
}

bool global_search_cache_manager::area_market_order_type_key_less::operator()(
    const area_market_order_type_product_key& l, const area_market_order_type_product_key& r) const noexcept {
  if (l.area_code != r.area_code) {
    return l.area_code < r.area_code;
  }

  if (l.trade_market_id != r.trade_market_id) {
    return l.trade_market_id < r.trade_market_id;
  }

  return l.order_ticket_type < r.order_ticket_type;
}

bool global_search_cache_manager::area_market_order_type_key_equal::operator()(
    const area_market_order_type_order_key& l, const area_market_order_type_order_key& r) const noexcept {
  return l.area_code == r.area_code && l.trade_market_id == r.trade_market_id &&
         l.order_ticket_type == r.order_ticket_type && l.group_id == r.group_id;
}

bool global_search_cache_manager::area_market_order_type_key_equal::operator()(
    const area_market_order_type_product_key& l, const area_market_order_type_product_key& r) const noexcept {
  return l.area_code == r.area_code && l.trade_market_id == r.trade_market_id &&
         l.order_ticket_type == r.order_ticket_type;
}

global_search_cache_manager::query_custom_index_key global_search_cache_manager::get_custom_index(
    const query_product_custom_index_map_key& custom_index_key) noexcept {
  return std::get<0>(custom_index_key);
}

int32_t global_search_cache_manager::get_min_rarity(
    const query_product_custom_index_map_key& custom_index_key) noexcept {
  return std::get<0>(std::get<1>(custom_index_key));
}

int32_t global_search_cache_manager::get_max_rarity(
    const query_product_custom_index_map_key& custom_index_key) noexcept {
  return std::get<1>(std::get<1>(custom_index_key));
}

global_search_cache_manager::query_product_custom_index_map_key
global_search_cache_manager::make_product_custom_index_map_key(int32_t index_type, int64_t index_value,
                                                               int32_t min_rarity, int32_t max_rarity) noexcept {
  if (min_rarity < 0) {
    min_rarity = 0;
  }
  if (max_rarity < 0) {
    max_rarity = 0;
  }
  if (index_type == 0) {
    index_value = 0;
  }
  return {{index_type, index_value}, {min_rarity, max_rarity}};
}

global_search_cache_manager::query_product_custom_index_map_key
global_search_cache_manager::make_product_custom_index_map_key(
    const atfw::trade::DTradeIndexCustomSearchRule& rule) noexcept {
  const auto& product_rule = rule.filter_rule().product_rule();
  auto ci = get_custom_index_key(rule);
  return make_product_wear_part_map_key(std::get<0>(ci), std::get<1>(ci), product_rule.min_rarity(),
                                        product_rule.max_rarity());
}

global_search_cache_manager::query_product_gear_sub_type_map_key
global_search_cache_manager::make_product_gear_sub_type_map_key(PROJECT_NAMESPACE_ID::EnGearEquipSubType gear_sub_type,
                                                                int32_t min_rarity, int32_t max_rarity) noexcept {
  if (min_rarity < 0) {
    min_rarity = 0;
  }
  if (max_rarity < 0) {
    max_rarity = 0;
  }
  return query_product_gear_sub_type_map_key{gear_sub_type, min_rarity, max_rarity};
}

global_search_cache_manager::query_product_gear_sub_type_map_key
global_search_cache_manager::make_product_gear_sub_type_map_key(
    PROJECT_NAMESPACE_ID::EnGearEquipSubType gear_sub_type,
    const atfw::trade::DTradeIndexRarityGearSubTypeSearchRule& rule) noexcept {
  return make_product_gear_sub_type_map_key(gear_sub_type, rule.min_rarity(), rule.max_rarity());
}

global_search_cache_manager::query_product_gear_sub_type_map_key
global_search_cache_manager::make_product_gear_sub_type_map_key(
    const atfw::trade::DTradeIndexRecommendRarityGearSubTypeResult& result) noexcept {
  return make_product_gear_sub_type_map_key(
      static_cast<PROJECT_NAMESPACE_ID::EnGearEquipSubType>(result.gear_sub_type()), result.min_rarity(),
      result.max_rarity());
}

PROJECT_NAMESPACE_ID::EnGearEquipSubType global_search_cache_manager::get_gear_sub_type(
    const query_product_gear_sub_type_map_key& gear_sub_type_key) noexcept {
  return static_cast<PROJECT_NAMESPACE_ID::EnGearEquipSubType>(std::get<0>(gear_sub_type_key));
}

int32_t global_search_cache_manager::get_min_rarity(const query_rarity_key& rarity_key) noexcept {
  return std::get<0>(rarity_key);
}

int32_t global_search_cache_manager::get_max_rarity(const query_rarity_key& rarity_key) noexcept {
  return std::get<1>(rarity_key);
}

int32_t global_search_cache_manager::get_career(const query_rarity_key& career_rarity_key) {
  return std::get<0>(career_rarity_key);
}
int32_t global_search_cache_manager::get_rarity(const query_rarity_key& career_rarity_key) {
  return std::get<1>(career_rarity_key);
}

global_search_cache_manager::query_rarity_key global_search_cache_manager::make_product_rarity_map_key(
    int32_t min_rarity, int32_t max_rarity) noexcept {
  if (min_rarity < 0) {
    min_rarity = 0;
  }
  if (max_rarity < 0) {
    max_rarity = 0;
  }
  return query_rarity_key{min_rarity, max_rarity};
}

global_search_cache_manager::query_rarity_key global_search_cache_manager::make_product_rarity_map_key(
    const query_product_custom_index_map_key& custom_index_key) noexcept {
  return make_product_rarity_map_key(get_min_rarity(wear_part_key), get_max_rarity(wear_part_key));
}

global_search_cache_manager::query_rarity_key global_search_cache_manager::make_product_rarity_map_key(
    const atfw::trade::DTradeIndexCustomSearchRule& rule) noexcept {
  const auto& product_rule = rule.filter_rule().product_rule();
  return make_product_rarity_map_key(product_rule.min_rarity(), rule.product_rule());
}

void global_search_cache_manager::cleanup_invalid_index_groups() {
  size_t remove_cache_record_count = 0;
  std::pair<int32_t, int32_t> index_group_range = atfw::trade_api::get_index_group_id_range();
  std::unordered_set<int32_t> invalid_group_ids;

  for (auto& group_cache : product_query_group_cache_) {
    if (group_cache.first >= index_group_range.first && group_cache.first <= index_group_range.second) {
      continue;
    }
    invalid_group_ids.insert(group_cache.first);
    if (!group_cache.second) {
      continue;
    }

    // 热销
    for (auto& hot_sale : group_cache.second->hot_sale_default) {
      for (auto& cache_data : hot_sale.second.sort_bound_data) {
        if (!cache_data.second) {
          continue;
        }

        ++remove_cache_record_count;
      }
    }

    for (auto& hot_sale : group_cache.second->hot_sale_view) {
      for (auto& cache_data : hot_sale.second.sort_bound_data) {
        if (!cache_data.second) {
          continue;
        }

        ++remove_cache_record_count;
      }
    }

    // 装备位置
    for (auto& wear_part : group_cache.second->wear_part_default) {
      for (auto& cache_wear_part : wear_part.second) {
        for (auto& cache_data : cache_wear_part.second.sort_bound_data) {
          if (!cache_data.second) {
            continue;
          }

          ++remove_cache_record_count;
        }
      }
    }

    for (auto& wear_part : group_cache.second->wear_part_view) {
      for (auto& cache_wear_part : wear_part.second) {
        for (auto& cache_data : cache_wear_part.second.sort_bound_data) {
          if (!cache_data.second) {
            continue;
          }

          ++remove_cache_record_count;
        }
      }
    }

    // 搜索
    for (auto& custom_search : group_cache.second->custom_search_default) {
      for (auto& cache_data : custom_search.second.sort_bound_data) {
        if (!cache_data.second) {
          continue;
        }

        ++remove_cache_record_count;
      }
    }

    for (auto& custom_search : group_cache.second->custom_search_view) {
      for (auto& cache_data : custom_search.second.sort_bound_data) {
        if (!cache_data.second) {
          continue;
        }

        ++remove_cache_record_count;
      }
    }
  }

  for (auto& invalid_id : invalid_group_ids) {
    product_query_group_cache_.erase(invalid_id);
  }

  stats_search_.minute.remove_cache_count += remove_cache_record_count;
  stats_search_.hour.remove_cache_count += remove_cache_record_count;
  stats_search_.day.remove_cache_count += remove_cache_record_count;
  stats_search_.sum.remove_cache_count += remove_cache_record_count;
}

void global_search_cache_manager::init_stats_group(stats_group& group) {
  group.minute.timepoint = 0;
  group.minute.add_cache_count = 0;
  group.minute.remove_cache_count = 0;
  group.minute.cache_hit_count.store(0, std::memory_order_release);
  group.minute.cache_miss_count.store(0, std::memory_order_release);
  group.hour.timepoint = 0;
  group.hour.add_cache_count = 0;
  group.hour.remove_cache_count = 0;
  group.hour.cache_hit_count.store(0, std::memory_order_release);
  group.hour.cache_miss_count.store(0, std::memory_order_release);
  group.day.timepoint = 0;
  group.day.add_cache_count = 0;
  group.day.remove_cache_count = 0;
  group.day.cache_hit_count.store(0, std::memory_order_release);
  group.day.cache_miss_count.store(0, std::memory_order_release);
  group.sum.timepoint = 0;
  group.sum.add_cache_count = 0;
  group.sum.remove_cache_count = 0;
  group.sum.cache_hit_count.store(0, std::memory_order_release);
  group.sum.cache_miss_count.store(0, std::memory_order_release);
}

void global_search_cache_manager::update_stats_group(stats_group& group, gsl::string_view group_name) {
  time_t stats_timepoint = atfw::util::time::time_utility::get_now() / atfw::util::time::time_utility::MINITE_SECONDS;

  FWLOGWARNING(
      "[STATISTICS] - ({}):\n\tLast minute: add cache: {}, remove cache: {}, cache hit: {}, cache miss: {}, "
      "rate: "
      "{}(permille)\n\tLast hour: add cache: {}, remove cache: {}, cache hit: {}, cache miss: {}, "
      "rate: "
      "{}(permille)\n\tLast "
      "day: add cache: {}, remove cache: {}, cache hit: {}, cache miss: {}, rate: "
      "{}(permille)\n\tSum: add cache: "
      "{}, remove cache: {}, cache hit: {}, cache miss: {}, rate: {}(permille)",
      group_name, group.minute.add_cache_count, group.minute.remove_cache_count,
      group.minute.cache_hit_count.load(std::memory_order_acquire),
      group.minute.cache_miss_count.load(std::memory_order_acquire),
      calcute_permille(group.minute.cache_hit_count.load(std::memory_order_acquire),
                       (group.minute.cache_hit_count.load(std::memory_order_acquire) +
                        group.minute.cache_miss_count.load(std::memory_order_acquire))),
      group.hour.add_cache_count, group.hour.remove_cache_count,
      group.hour.cache_hit_count.load(std::memory_order_acquire),
      group.hour.cache_miss_count.load(std::memory_order_acquire),
      calcute_permille(group.hour.cache_hit_count.load(std::memory_order_acquire),
                       (group.hour.cache_hit_count.load(std::memory_order_acquire) +
                        group.hour.cache_miss_count.load(std::memory_order_acquire))),
      group.day.add_cache_count, group.day.remove_cache_count,
      group.day.cache_hit_count.load(std::memory_order_acquire),
      group.day.cache_miss_count.load(std::memory_order_acquire),
      calcute_permille(group.day.cache_hit_count.load(std::memory_order_acquire),
                       (group.day.cache_hit_count.load(std::memory_order_acquire) +
                        group.day.cache_miss_count.load(std::memory_order_acquire))),
      group.sum.add_cache_count, group.sum.remove_cache_count,
      group.sum.cache_hit_count.load(std::memory_order_acquire),
      group.sum.cache_miss_count.load(std::memory_order_acquire),
      calcute_permille(group.sum.cache_hit_count.load(std::memory_order_acquire),
                       (group.sum.cache_hit_count.load(std::memory_order_acquire) +
                        group.day.cache_miss_count.load(std::memory_order_acquire))));

  group.minute.timepoint = stats_timepoint;
  group.minute.add_cache_count = 0;
  group.minute.remove_cache_count = 0;
  group.minute.cache_hit_count.store(0, std::memory_order_release);
  group.minute.cache_miss_count.store(0, std::memory_order_release);
  if (stats_timepoint != group.hour.timepoint) {
    group.hour.timepoint = stats_timepoint;
    group.hour.add_cache_count = 0;
    group.hour.remove_cache_count = 0;
    group.hour.cache_hit_count.store(0, std::memory_order_release);
    group.hour.cache_miss_count.store(0, std::memory_order_release);

    stats_timepoint = atfw::util::time::time_utility::get_now() / atfw::util::time::time_utility::DAY_SECONDS;
    if (stats_timepoint != group.day.timepoint) {
      group.day.timepoint = stats_timepoint;
      group.day.add_cache_count = 0;
      group.day.remove_cache_count = 0;
      group.day.cache_hit_count.store(0, std::memory_order_release);
      group.day.cache_miss_count.store(0, std::memory_order_release);
    }
  }
}

void global_search_cache_manager::build_recommend_order_ticket_order_group() const {
  tradesvr_order_recommend_groups_.clear();
  auto mod = tsf4g_migrate_get_tbupp_handle();
  if (mod == nullptr) {
    return;
  }

  const atapp::protocol::atapp_metadata* metadata =
      logic_hpa_discovery_select(PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber,
                                 logic_hpa_discovery_select_mode::kReady);
  auto& service_nodes =
      mod->get_discovery_of_type_sorted_nodes(atframe::component::logic_service_type::EN_LST_TRADESVR_ORDER, metadata);
  if (service_nodes.empty()) {
    return;
  }

  size_t group_max_nodes_count = logic_config::me()->get_server_cfg().tradesvr().search().recommend_order_max_nodes();
  if (group_max_nodes_count <= 0) {
    group_max_nodes_count = 8;
  }

  size_t group_count = ((service_nodes.size() - 1) / group_max_nodes_count) + 1;
  tradesvr_order_recommend_groups_.reserve(group_count);
  size_t node_count_per_group = service_nodes.size() / group_count;
  size_t node_idx = 0;

  for (size_t i = 0; i < group_count; ++i) {
    size_t server_index_end = node_idx + node_count_per_group;

    tradesvr_order_recommend_groups_.push_back(std::vector<atapp::etcd_discovery_node::ptr_t>{});
    std::vector<atapp::etcd_discovery_node::ptr_t>& data = tradesvr_order_recommend_groups_.back();
    data.reserve(group_count);
    for (; node_idx < server_index_end && node_idx < service_nodes.size(); ++node_idx) {
      if (service_nodes[node_idx]) {
        data.push_back(service_nodes[node_idx]);
      }
    }
  }

  for (size_t i = 0; node_idx < service_nodes.size() && !tradesvr_order_recommend_groups_.empty(); ++node_idx) {
    if (service_nodes[node_idx]) {
      tradesvr_order_recommend_groups_[i].push_back(service_nodes[node_idx]);
      ++i;
      if (i >= tradesvr_order_recommend_groups_.size()) {
        i = 0;
      }
    }
  }
}

uint64_t global_search_cache_manager::get_recommend_order_ticket_order_group_id(uint64_t seed) const {
  if (need_rebuild_tradesvr_order_recommend_groups_) {
    build_recommend_order_ticket_order_group();
    need_rebuild_tradesvr_order_recommend_groups_ = false;
  }

  if (tradesvr_order_recommend_groups_.empty()) {
    return 0;
  }

  if (seed > tradesvr_order_recommend_groups_.size()) {
    if (tradesvr_order_recommend_groups_.size() == 1) {
      seed = 0;
    } else {
      seed %= tradesvr_order_recommend_groups_.size();
    }
  }

  return seed + 1;
}

size_t global_search_cache_manager::get_recommend_order_ticket_order_group_count() const {
  if (need_rebuild_tradesvr_order_recommend_groups_) {
    build_recommend_order_ticket_order_group();
    need_rebuild_tradesvr_order_recommend_groups_ = false;
  }

  return tradesvr_order_recommend_groups_.size();
}

size_t global_search_cache_manager::get_recommend_order_ticket_order_group_size(uint64_t group_id) const {
  if (need_rebuild_tradesvr_order_recommend_groups_) {
    build_recommend_order_ticket_order_group();
    need_rebuild_tradesvr_order_recommend_groups_ = false;
  }

  if (tradesvr_order_recommend_groups_.empty()) {
    return 0;
  }

  if (group_id <= 0 || group_id > tradesvr_order_recommend_groups_.size()) {
    return 0;
  }

  return tradesvr_order_recommend_groups_[group_id - 1].size();
}

void global_search_cache_manager::foreach_recommend_order_ticket_order_group(
    atfw::util::nostd::function_ref<void(const atapp::etcd_discovery_node::ptr_t&)> fn, uint64_t group_id) const {
  if (need_rebuild_tradesvr_order_recommend_groups_) {
    build_recommend_order_ticket_order_group();
    need_rebuild_tradesvr_order_recommend_groups_ = false;
  }

  if (tradesvr_order_recommend_groups_.empty()) {
    return;
  }

  if (group_id <= 0 || group_id > tradesvr_order_recommend_groups_.size()) {
    return;
  }

  for (auto& node : tradesvr_order_recommend_groups_[group_id - 1]) {
    fn(node);
  }
}

void global_search_cache_manager::build_search_order_ticket_order_group() const {
  tradesvr_order_search_groups_.clear();
  auto mod = tsf4g_migrate_get_tbupp_handle();
  if (mod == nullptr) {
    return;
  }

  const atapp::protocol::atapp_metadata* metadata =
      logic_hpa_discovery_select(PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber,
                                 logic_hpa_discovery_select_mode::kReady);
  auto& service_nodes =
      mod->get_discovery_of_type_sorted_nodes(atframe::component::logic_service_type::EN_LST_TRADESVR_ORDER, metadata);
  if (service_nodes.empty()) {
    return;
  }

  size_t group_max_nodes_count =
      logic_config::me()->get_server_cfg().tradesvr().search().search_query_order_max_nodes();
  if (group_max_nodes_count <= 0) {
    group_max_nodes_count = 8;
  }

  size_t group_count = ((service_nodes.size() - 1) / group_max_nodes_count) + 1;
  tradesvr_order_search_groups_.reserve(group_count);
  size_t node_count_per_group = service_nodes.size() / group_count;
  size_t node_idx = 0;
  for (size_t i = 0; i < group_count; ++i) {
    size_t server_index_end = node_idx + node_count_per_group;

    tradesvr_order_search_groups_.push_back(std::vector<atapp::etcd_discovery_node::ptr_t>{});
    std::vector<atapp::etcd_discovery_node::ptr_t>& data = tradesvr_order_search_groups_.back();
    data.reserve(group_count);

    for (; node_idx < server_index_end && node_idx < service_nodes.size(); ++node_idx) {
      if (service_nodes[node_idx]) {
        data.push_back(service_nodes[node_idx]);
      }
    }
  }

  for (size_t i = 0; node_idx < service_nodes.size() && !tradesvr_order_search_groups_.empty(); ++node_idx) {
    if (service_nodes[node_idx]) {
      tradesvr_order_search_groups_[i].push_back(service_nodes[node_idx]);
      ++i;
      if (i >= tradesvr_order_search_groups_.size()) {
        i = 0;
      }
    }
  }
}

uint64_t global_search_cache_manager::get_search_order_ticket_order_group_id(uint64_t seed) const {
  if (need_rebuild_tradesvr_order_search_groups_) {
    build_search_order_ticket_order_group();
    need_rebuild_tradesvr_order_search_groups_ = false;
  }

  if (tradesvr_order_search_groups_.empty()) {
    return 0;
  }

  if (seed > tradesvr_order_search_groups_.size()) {
    if (tradesvr_order_search_groups_.size() == 1) {
      seed = 0;
    } else {
      seed %= tradesvr_order_search_groups_.size();
    }
  }

  return seed + 1;
}

size_t global_search_cache_manager::get_search_order_ticket_order_group_count() const {
  if (need_rebuild_tradesvr_order_search_groups_) {
    build_search_order_ticket_order_group();
    need_rebuild_tradesvr_order_search_groups_ = false;
  }

  return tradesvr_order_search_groups_.size();
}

size_t global_search_cache_manager::get_search_order_ticket_order_group_size(uint64_t group_id) const {
  if (need_rebuild_tradesvr_order_search_groups_) {
    build_search_order_ticket_order_group();
    need_rebuild_tradesvr_order_search_groups_ = false;
  }

  if (tradesvr_order_search_groups_.empty()) {
    return 0;
  }

  if (group_id <= 0 || group_id > tradesvr_order_search_groups_.size()) {
    return 0;
  }

  return tradesvr_order_search_groups_[group_id - 1].size();
}

bool global_search_cache_manager::compare_order_ticket_for_search_publish_time(
    const std::pair<global_trade_order_ticket_recommend_score_index_key, const atfw::trade::DTradeOrderTicketMeta*>& l,
    const std::pair<global_trade_order_ticket_recommend_score_index_key, const atfw::trade::DTradeOrderTicketMeta*>&
        r) {
  if (l.second == r.second) {
    return false;
  }

  if (l.second == nullptr) {
    return true;
  }

  if (r.second == nullptr) {
    return false;
  }

  if (l.second->ticket_publish_timestamp().seconds() != r.second->ticket_publish_timestamp().seconds()) {
    return l.second->ticket_publish_timestamp().seconds() > r.second->ticket_publish_timestamp().seconds();
  }

  return l.first < r.first;
}

void global_search_cache_manager::foreach_search_order_ticket_order_group(
    atfw::util::nostd::function_ref<void(const atapp::etcd_discovery_node::ptr_t&)> fn, uint64_t group_id) const {
  if (need_rebuild_tradesvr_order_search_groups_) {
    build_search_order_ticket_order_group();
    need_rebuild_tradesvr_order_search_groups_ = false;
  }

  if (tradesvr_order_search_groups_.empty()) {
    return;
  }

  if (group_id <= 0 || group_id > tradesvr_order_search_groups_.size()) {
    return;
  }

  for (auto& node : tradesvr_order_search_groups_[group_id - 1]) {
    fn(node);
  }
}

void global_search_cache_manager::setup_metrics() {
  // 视图索引缓存
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_search", {"trade_search_index_view_cache_count", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_search_cache_manager::is_instance_destroyed()) {
          return;
        }
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(
            result, static_cast<int64_t>(
                        global_search_cache_manager::me()->lru_cache_search_count_.load(std::memory_order_acquire)));
      });

  // 订单缓存秒级最大值
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_search",
      {"trade_search_order_cache_second_count", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_search_cache_manager::is_instance_destroyed()) {
          return;
        }

        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(
            result,
            static_cast<int64_t>(global_search_cache_manager::me()->lru_cache_order_detail_count_second_count_.load(
                std::memory_order_acquire)));
      });

  // 订单缓存分钟最大值
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_search",
      {"trade_search_order_cache_minute_count", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_search_cache_manager::is_instance_destroyed()) {
          return;
        }

        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(
            result,
            static_cast<int64_t>(global_search_cache_manager::me()->lru_cache_order_detail_count_minute_count_.load(
                std::memory_order_acquire)));
      });

  // 商品缓存
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_search", {"trade_search_product_cache_count", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_search_cache_manager::is_instance_destroyed()) {
          return;
        }
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(
            result, static_cast<int64_t>(global_search_cache_manager::me()->lru_cache_product_detail_count_.load(
                        std::memory_order_acquire)));
      });

  // 视图索引缓存命中数
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kCounter, "trade_search", {"trade_search_index_view_cache_hit", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_search_cache_manager::is_instance_destroyed()) {
          return;
        }
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(
            result, static_cast<int64_t>(global_search_cache_manager::me()->stats_search_.sum.cache_hit_count.load(
                        std::memory_order_acquire)));
      });

  // 视图索引缓存Miss数
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kCounter, "trade_search", {"trade_search_index_view_cache_miss", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_search_cache_manager::is_instance_destroyed()) {
          return;
        }
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(
            result, static_cast<int64_t>(global_search_cache_manager::me()->stats_search_.sum.cache_miss_count.load(
                        std::memory_order_acquire)));
      });

  // 视图索引零页缓存命中数
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kCounter, "trade_search",
      {"trade_search_index_view_zero_page_cache_hit_sum", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_search_cache_manager::is_instance_destroyed()) {
          return;
        }
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(
            result, static_cast<int64_t>(global_search_cache_manager::me()->stats_page_zero_cache_hit_count_sum_.load(
                        std::memory_order_acquire)));
      });

  // 视图索引零页缓存Miss数
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kCounter, "trade_search",
      {"trade_search_index_view_zero_page_cache_miss_sum", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_search_cache_manager::is_instance_destroyed()) {
          return;
        }
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(
            result, static_cast<int64_t>(global_search_cache_manager::me()->stats_page_zero_cache_miss_count_sum_.load(
                        std::memory_order_acquire)));
      });

  // 订单缓存命中数
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kCounter, "trade_search", {"trade_search_order_cache_hit", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_search_cache_manager::is_instance_destroyed()) {
          return;
        }
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(
            result, static_cast<int64_t>(global_search_cache_manager::me()->stats_order_.sum.cache_hit_count.load(
                        std::memory_order_acquire)));
      });

  // 订单缓存Miss数
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kCounter, "trade_search", {"trade_search_order_cache_miss", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_search_cache_manager::is_instance_destroyed()) {
          return;
        }
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(
            result, static_cast<int64_t>(global_search_cache_manager::me()->stats_order_.sum.cache_miss_count.load(
                        std::memory_order_acquire)));
      });

  // 商品缓存命中数
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kCounter, "trade_search", {"trade_search_product_cache_hit", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_search_cache_manager::is_instance_destroyed()) {
          return;
        }
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(
            result, static_cast<int64_t>(global_search_cache_manager::me()->stats_product_.sum.cache_hit_count.load(
                        std::memory_order_acquire)));
      });

  // 商品缓存Miss数
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kCounter, "trade_search", {"trade_search_product_cache_miss", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_search_cache_manager::is_instance_destroyed()) {
          return;
        }
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(
            result, static_cast<int64_t>(global_search_cache_manager::me()->stats_product_.sum.cache_miss_count.load(
                        std::memory_order_acquire)));
      });
}
