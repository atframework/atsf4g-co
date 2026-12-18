// Copyright 2024 Tencent
// Create by owent on 2023-08-07

#include "logic/global_search_cache_manager.h"

#include <xxhash.h>

#include <log/log_wrapper.h>
#include <time/time_utility.h>

#include <gsl/select-gsl.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/common/svr.trade.common.pb.h>
#include <protocol/config/svr.protocol.config.pb.h>
#include <protocol/config/trade_search.config.pb.h>
#include <protocol/pbdesc/com.const.pb.h>
#include <protocol/pbdesc/trade_index_service.pb.h>
#include <protocol/pbdesc/trade_order_service.pb.h>
#include <protocol/pbdesc/trade_search_service.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <algorithm>
#include <array>
#include <chrono>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <list>
#include <memory>
#include <sstream>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "config/logic_config.h"

#include "absl/container/btree_map.h"
#include "atframe/modules/service_discovery_module.h"

#include "trade/search_algorithm.h"
#include "trade/sharding.h"

#include "dispatcher/task_manager.h"
#include "logic/hpa/logic_hpa_easy_api.h"
#include "logic/logic_server_setup.h"
#include "rpc/rpc_async_invoke.h"
#include "rpc/rpc_common_types.h"
#include "rpc/rpc_utils.h"
#include "rpc/trade/indexing.h"
#include "rpc/trade_index/tradeindexservice.atfw.gen.h"
#include "rpc/trade_order/tradeorderservice.atfw.gen.h"
#include "rpc/trade_search/tradesearchservice.atfw.gen.h"
#include "utility/protobuf_mini_dumper.h"

#include "dispatcher/task_type_traits.h"
#include "rpc/telemetry/opentelemetry_utility.h"

#if defined(PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS) && PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS
#  include "testing/unit_test_case_cleanup.h"
#  include "testing/unit_test_global_register.h"
#endif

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

constexpr const char* kOrderSearchIndexTelemetryCheckLeakEventName = "tradesvr-search-leak";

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

struct global_recommend_order_ticket_view_data {
  // Key: (推荐分, 订单ID)
  order_ticket_recommend_score_map<atfw::trade::DTradeOrderTicketMeta> basic_orders;

  size_t order_count = 0;

  global_recommend_order_ticket_view_data() {}
};

struct global_query_product_view_data_hot_sale {
  absl::btree_map<atfw::trade_api::product_index_hot_sale_key, atfw::trade::DTradeIndexRecommendIndexInfo> index_data;
};

struct global_query_product_view_data_custom_index {
  absl::btree_map<atfw::trade_api::product_index_custom_index_key, atfw::trade::DTradeIndexRecommendIndexInfo>
      index_data;
};

struct global_query_product_group_cache_custom_index {
  const atfw::trade::DTradeIndexCustomSearchRule* rule = nullptr;
  atfw::trade_api::product_index_custom_index_key bound;
  atfw::util::memory::strong_rc_ptr<atfw::trade_api::area_product_view_key> view;
  atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache_custom_index> cache;
  bool pending = false;
};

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

  std::vector<global_query_product_group_cache_custom_index> custom_index_rules;

  inline global_query_product_group_cache() noexcept {}
};

struct global_query_product_combine_existed_group {
  atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache_hot_sale>
      select_cache_hot_sale;
  inline global_query_product_combine_existed_group() noexcept {}
};

struct global_query_product_combine_existed_cache {
  atfw::trade_api::product_index_hot_sale_key limit_max_bound_hot_sale =
      atfw::trade_api::product_index_hot_sale_key::max();

  atfw::memory::stl::unordered_map<int32_t, global_query_product_combine_existed_group> existed_groups;
};

struct global_query_standard_price_data {
  // <搜索/推荐 Bound Key, 缓存数据集>
  absl::btree_map<atfw::trade_api::standard_price_index_key, atfw::trade::DTradeMarketProductBasicIndexInfo> index_data;
  global_query_standard_price_data() {}
};

struct global_query_standard_price_group_cache {
  struct one_rule_data {
    const atfw::trade::DTradeIndexSearchStandardPriceRule* rule = nullptr;
    atfw::util::memory::strong_rc_ptr<atfw::trade_api::area_product_view_key> view;
    atfw::trade::DTradeIndexStandardPriceResult* result = nullptr;
  };

  int32_t group_id = 0;
  int32_t area_code = 0;
  int32_t trade_market_id = 0;

  atfw::trade::SSTradeIndexQueryStandardPriceReq* index_query_request = nullptr;
  atfw::trade::SSTradeIndexQueryStandardPriceRsp* index_query_response = nullptr;

  atfw::trade::SSTradeQueryStandardPriceByGroupReq::GroupRule* search_query_request = nullptr;
  atfw::trade::SSTradeQueryStandardPriceByGroupRsp::GroupResult* search_query_response = nullptr;

  std::unordered_map<int64_t, one_rule_data> query_standard_price_rule;
  atfw::memory::stl::unordered_map<
      int64_t,  // 使用callback_sequence关联Batch的请求和回包
      atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_standard_price_view_cache>>
      standard_price_cache;
};

struct global_query_standard_price_combine_existed_group {
  atfw::memory::stl::unordered_map<
      int64_t,  // 使用callback_sequence关联Batch的请求和回包
      atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_standard_price_view_cache>>
      select_cache_standard_price;
};

struct global_query_standard_price_combine_existed_cache {
  atfw::memory::stl::unordered_map<int64_t,  // 使用callback_sequence关联Batch的请求和回包
                                   atfw::trade_api::standard_price_index_key>
      limit_max_bound_standard_price;

  atfw::memory::stl::unordered_map<int32_t, global_query_standard_price_combine_existed_group> existed_groups;
};

namespace {

constexpr int32_t kPermilleBase = 1000;

static const atfw::trade::config::tradesvr_search_cfg& get_search_config() {
  return logic_config::me()->get_server_instance_config<atfw::trade::config::tradesvr_search_cfg>();
}

static int64_t scale_search_count(int64_t count, int32_t multiplier, int32_t divisor, bool round_up) {
  if (count <= 0 || multiplier <= 0 || divisor <= 0) {
    return 0;
  }

  // 先拆分商和余数，避免在最终结果可表示时因中间的乘法溢出而丢失精度。
  const int64_t whole = count / divisor;
  const int64_t scaled_remainder = (count % divisor) * multiplier;
  const int64_t fraction = (scaled_remainder / divisor) + (round_up && scaled_remainder % divisor != 0 ? 1 : 0);
  constexpr int64_t kMaxCount = std::numeric_limits<int64_t>::max();
  if (whole > (kMaxCount - fraction) / multiplier) {
    return kMaxCount;
  }
  return (whole * multiplier) + fraction;
}

static int64_t scale_recommend_order_count(int64_t count, int32_t multiplier_permille) {
  return scale_search_count(count, multiplier_permille, kPermilleBase, true);
}

static size_t get_ready_task_count(const std::vector<task_type_trait::task_type>& tasks) {
  size_t ret = 0;
  for (const auto& t : tasks) {
    if (task_type_trait::is_exiting(t)) {
      ++ret;
    }
  }

  return ret;
}

template <typename T>
ATFW_UTIL_FORCEINLINE static void combine_hash_value(size_t& seed, const T& value) noexcept {
  seed ^= std::hash<T>()(value) + 0x9e3779b9u + (seed << 6u) + (seed >> 2u);
}

template <typename... Types>
ATFW_UTIL_FORCEINLINE static size_t hash_combine(const Types&... args) noexcept {
  size_t seed = 0;
  // List initialization sequences the writes to seed in C++14.
  static_cast<void>(std::initializer_list<int>{(combine_hash_value(seed, args), 0)...});
  return seed;
}

static bool has_single_custom_index(const atfw::trade::DTradeIndexCustomSearchRule& rule) noexcept {
  const auto& product_rule = rule.filter_rule().product_rule();
  if (product_rule.custom_index_type_size() != 1) {
    return false;
  }

  const auto& custom_index = product_rule.custom_index_type(0);
  return custom_index.type_id() != 0 && custom_index.type_value_size() == 1;
}

static void assign_query_product_key(atfw::trade_api::product_index_hot_sale_key& search_bound,
                                     const atfw::trade::DTradeIndexSearchBound& source) {
  search_bound.has_order = source.has_order();
  search_bound.deal_count = source.sale_count();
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

static atfw::trade_api::product_index_custom_index_key make_product_custom_index_bound(
    const atfw::trade::DTradeIndexSearchBound& source, bool has_single_index) {
  atfw::trade_api::product_index_custom_index_key key;
  assign_query_product_key(key, source);
  // 普通搜索仍按稀有度升序。共用降序缓存键时反转稀有度，不修改返回的翻页边界。
  if (!has_single_index) {
    key.rarity = static_cast<int32_t>(-1 - static_cast<int64_t>(key.rarity));
  }
  return key;
}

static bool sort_query_product_hot_sale(
    ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeIndexRecommendIndexInfo>& result, bool truncate_data,
    int64_t truncate_count) {
  std::sort(
      result.begin(), result.end(),
      [](const atfw::trade::DTradeIndexRecommendIndexInfo& l, const atfw::trade::DTradeIndexRecommendIndexInfo& r) {
        const auto& ls = l.extra_info();
        const auto& rs = r.extra_info();

        // 注意以下几个位置算法保持一致
        //   index_algorithm.cpp(sdk)中operator<(const product_index_hot_sale_key& l, const
        //   product_index_hot_sale_key& r)

        if (ls.has_order() != rs.has_order()) {
          return ls.has_order();
        }
        if (ls.sale_count() != rs.sale_count()) {
          return ls.sale_count() > rs.sale_count();
        }
        if (ls.lowest_price() != rs.lowest_price()) {
          return ls.lowest_price() < rs.lowest_price();
        }
        return ls.trade_product_id() < rs.trade_product_id();
      });

  bool has_truncate_data = false;
  if (truncate_data) {
    int64_t recommend_product_max_count = get_search_config().recommend_product_max_count();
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
  int64_t standard_price_max_count = get_search_config().standard_price_max_count();
  if (standard_price_max_count <= 0) {
    standard_price_max_count = 1024;
  }

  std::unordered_map<int64_t, int64_t> query_limit_count;
  if (truncate_data) {
    query_limit_count.reserve(static_cast<size_t>(query.size()));
    for (const auto& one_query : query) {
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
      int64_t truncate_count = standard_price_max_count;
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

static int64_t get_standard_price_prefetch_count(int64_t count) {
  const auto groups = atfw::trade_api::get_index_group_id_range();
  const auto group_count = groups.second - groups.first + 1;
  if (count <= 0 || group_count <= 1) {
    return count;
  }

  auto prefetch_count = scale_search_count(count, 1, group_count, true);
  const auto& config = get_search_config();
  if (config.query_standard_price_max_prefetch_count_per_group() > 0) {
    prefetch_count = std::min(prefetch_count, config.query_standard_price_max_prefetch_count_per_group());
  }
  if (config.query_standard_price_min_prefetch_count_per_group() > 0) {
    prefetch_count = std::max(prefetch_count, config.query_standard_price_min_prefetch_count_per_group());
  }
  return prefetch_count;
}

static gsl::string_view get_recommend_order_ticket_kind_name(
    global_search_cache_manager::recommend_order_ticket_kind kind) {
  switch (kind) {
    case global_search_cache_manager::recommend_order_ticket_kind::kBatchRecommendScore: {
      return "batch_recommend_score";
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
    default:
      return "unknown";
  }
}

static int64_t get_custom_index_count(const atfw::trade::DTradeIndexCustomSearchRule& rule) {
  int64_t max_count = get_search_config().search_product_max_count();
  if (max_count <= 0) {
    max_count = 32;
  }
  return std::min(rule.count(), max_count);
}

static bool sort_query_product_custom_search(atfw::trade::DTradeIndexCustomSearchResult& result, int64_t count,
                                             bool has_single_index) {
  auto& info = *result.mutable_info();
  std::sort(info.begin(), info.end(),
            [has_single_index](const atfw::trade::DTradeIndexRecommendIndexInfo& left,
                               const atfw::trade::DTradeIndexRecommendIndexInfo& right) {
              return make_product_custom_index_bound(left.extra_info(), has_single_index) <
                     make_product_custom_index_bound(right.extra_info(), has_single_index);
            });
  if (info.size() <= count) {
    return false;
  }

  // Protobuf 的下标为 int，先确认要保留的数量小于实际元素数。
  const auto limit = static_cast<int>(std::max<int64_t>(0, count));
  info.DeleteSubrange(limit, info.size() - limit);
  return true;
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
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
  }

  auto server_node = atfw::trade_api::get_server_node_of_index_slot(cache.area_code, index_slot_id,
                                                                    logic_hpa_discovery_select_mode::kReady);
  if (!server_node) {
    FWLOGERROR("Trade index server node for area_code {}, slot {} not found", cache.area_code, index_slot_id);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
  }

  if (cache.index_fetch_response == nullptr) {
    cache.index_fetch_response = ctx.create<atfw::trade::SSTradeConditionIndexRsp>();
  }

  if (nullptr == cache.index_fetch_response) {
    FWLOGERROR("Trade index create request/response object for area_code {}, slot {} failed", cache.area_code,
               index_slot_id);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_MALLOC);
  }

  cache.index_fetch_request->set_slot_id(index_slot_id);
  dispatcher_await_options await_option = dispatcher_make_default<dispatcher_await_options>();
  int32_t res = RPC_AWAIT_CODE_RESULT(rpc::trade_index::unicast::condition_index(
      ctx, *server_node, *cache.index_fetch_request, *cache.index_fetch_response, false, &await_option));
  if (res < 0) {
    FCTXLOGERROR(
        ctx,
        "condition index {},{} failed when call rpc::trade_index::unicast::condition_index to {}({}), result: {}({})",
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
    return PROJECT_NAMESPACE_ID::err::EN_SYS_MALLOC;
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
  for (auto& rule : group_cache.custom_index_rules) {
    if (rule.pending && rule.cache && (!rule.cache->io_task_main_slot || io_task_main_slot)) {
      rule.cache->io_task = task_inst;
      rule.cache->io_task_main_slot = io_task_main_slot;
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
  for (auto& rule : group_cache.custom_index_rules) {
    if (rule.pending && rule.cache && task_type_trait::get_task_id(rule.cache->io_task) == task_id) {
      task_type_trait::reset_task(rule.cache->io_task);
      rule.cache->io_task_main_slot = false;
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
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
  }

  auto server_node = atfw::trade_api::get_server_node_of_index_slot(cache.area_code, index_slot_id,
                                                                    logic_hpa_discovery_select_mode::kReady);
  if (!server_node) {
    FWLOGERROR("Trade index server node for area_code {}, slot {} not found", cache.area_code, index_slot_id);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
  }

  if (cache.index_query_response == nullptr) {
    cache.index_query_response = ctx.create<atfw::trade::SSTradeIndexQueryStandardPriceRsp>();
  }

  if (nullptr == cache.index_query_response) {
    FWLOGERROR("Trade index create request/response object for area_code {}, slot {} failed", cache.area_code,
               index_slot_id);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_MALLOC);
  }

  cache.index_query_request->set_slot_id(index_slot_id);
  dispatcher_await_options await_option = dispatcher_make_default<dispatcher_await_options>();
  int32_t res = RPC_AWAIT_CODE_RESULT(rpc::trade_index::unicast::query_standard_price(
      ctx, *server_node, *cache.index_query_request, *cache.index_query_response, false, &await_option));
  if (res < 0) {
    FCTXLOGERROR(
        ctx,
        "condition index {},{} failed when call rpc::trade_index::unicast::condition_index to {}({}), result: {}({})",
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
    return PROJECT_NAMESPACE_ID::err::EN_SYS_MALLOC;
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
  constexpr auto kScale = static_cast<size_t>(kPermilleBase);
  if (b == 0) {
    return kScale;
  }

  return a * kScale / b;
}

static trade_order_ticket_price_index_key make_search_view_price_bound_key(
    const global_search_cache_manager::area_product_view_key_with_group& view_key) noexcept {
  return view_key.view_key.make_price_bound_key(view_key.view_key.get_label_view().get_search_rule().price_mode());
}

static global_search_cache_manager::area_product_view_key_with_group make_search_view_group_key(
    const global_search_cache_manager::area_product_view_key_with_group& view_key) {
  // 一级键只移除分页游标，保留 price_mode、价格范围和其他过滤条件。
  auto search_rule = view_key.view_key.get_label_view().get_search_rule();
  search_rule.clear_bound_exclude();
  return global_search_cache_manager::area_product_view_key_with_group{
      view_key.group_id, atfw::trade_api::area_product_view_key{view_key.view_key.get_area_code(),
                                                                view_key.view_key.get_order_type(), search_rule}};
}

template <class ViewKeyBoundMap>
static void erase_search_view_bound(ViewKeyBoundMap& view_key_bound,
                                    const global_search_cache_manager::area_product_view_key_with_group& view_key,
                                    const trade_order_ticket_price_index_key& bound_key) {
  auto view_iter = view_key_bound.find(view_key);
  if (view_iter == view_key_bound.end()) {
    return;
  }

  view_iter->second.sort_bound_data.erase(bound_key);
  if (view_iter->second.sort_bound_data.empty()) {
    view_key_bound.erase(view_iter);
  }
}

template <class ViewKeyBoundMap>
static void erase_search_view_price_bound(
    ViewKeyBoundMap& view_key_bound, const global_search_cache_manager::area_product_view_key_with_group& view_key) {
  erase_search_view_bound(view_key_bound, view_key, make_search_view_price_bound_key(view_key));
}

static trade_order_ticket_price_index_key get_order_ticket_price_index(atfw::trade::EnTradePriceMode price_mode,
                                                                       const atfw::trade::DTradeOrderTicketMeta& meta) {
  return trade_order_ticket_price_index_key{price_mode, meta};
}

static trade_order_ticket_recommend_score_index_key get_order_ticket_recommend_score_index_key(
    const atfw::trade::DTradeOrderTicketMeta& meta) {
  return trade_order_ticket_recommend_score_index_key{meta.recommend_price_mode(), meta};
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

static std::string collect_order_ticket_id(const global_search_cache_manager::order_ticket_cache_map& order_caches) {
  std::stringstream ss;
  ss << "[";
  bool is_first = true;
  for (const auto& order_cache : order_caches) {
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
    const google::protobuf::RepeatedPtrField<atfw::trade::trade_order_ticket_key>& order_keys) {
  std::stringstream ss;
  ss << "[";
  bool is_first = true;
  for (const auto& order_key : order_keys) {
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

  for (const auto& order_ticket_meta : results.order_ticket()) {
    trade_order_ticket_recommend_score_index_key key = get_order_ticket_recommend_score_index_key(order_ticket_meta);
    protobuf_copy_message(target.response->basic_orders[key], order_ticket_meta);
  }

  if (results.has_more()) {
    target.more_data = true;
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
      const atfw::trade::DTradeOrderTicketMeta& meta, atfw::trade::EnTradePriceMode /*price_mode*/) {
    return get_order_ticket_recommend_score_index_key(meta);
  }
};

template <class Key>
static bool check_order_ticket_match(std::chrono::system_clock::time_point now,
                                     atfw::trade::EnTradePriceMode price_mode,
                                     const atfw::trade::DTradeOrderTicketMeta& meta,
                                     const atfw::trade::DTradeOrderTicketSearchRule* rule) {
  int64_t price = atfw::trade_api::get_order_ticket_price(price_mode, meta);
  if (atfw::trade::EN_TRADE_PRICE_MODE_FIXED == price_mode && meta.has_auction_order() && price <= 0) {
    return false;
  }
  if (nullptr != rule) {
    if (rule->min_price() >= 0 && price < rule->min_price()) {
      return false;
    }
    if (rule->max_price() >= 0 && price > rule->max_price()) {
      return false;
    }

    if ((rule->min_rarity() > 0 && meta.label_cache_rarity() < rule->min_rarity()) ||
        (rule->max_rarity() > 0 && meta.label_cache_rarity() > rule->max_rarity())) {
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

  const auto expires_at = protobuf_to_system_clock(meta.valid_end_timestamp());
  if (expires_at.time_since_epoch().count() > 0 && now >= expires_at) {
    return false;
  }

  return true;
}

template <class Key, class Less, class Compare>
static bool internal_append_recommend_response(
    rpc::context& ctx, global_order_ticket_recommend_result_group& output, atfw::trade::EnTradePriceMode price_mode,
    const absl::btree_map<Key, atfw::trade::DTradeOrderTicketMeta, Less, Compare>& source, int64_t count,
    const global_search_cache_manager::area_product_view_key_with_group* with_view, internal_recommend_reorder reorder,
    bool is_source_cache = true) {
  bool more_data = false;
  auto iter = source.begin();
  if (nullptr != with_view && with_view->view_key.get_label_view().get_search_rule().has_bound_exclude()) {
    iter =
        source.upper_bound(order_ticket_map_key_getter<atfw::util::nostd::remove_cvref_t<Key>>::get_bound_exclude_key(
            with_view->view_key.get_label_view().get_search_rule().bound_exclude(), price_mode));
  }

  auto now = ctx.logical_now();

  // 缓存按推荐分排序。新上架结果需要截断时，先按发布时间选出最新的订单。
  if (reorder == internal_recommend_reorder::kPublishTime && source.size() > static_cast<uint64_t>(count)) {
    std::vector<std::pair<Key, const atfw::trade::DTradeOrderTicketMeta*>> orders;
    orders.reserve(source.size());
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

      if (output.orders.size() >= static_cast<uint64_t>(count)) {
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

      if (output.orders.size() >= static_cast<uint64_t>(count)) {
        more_data = true;
        break;
      }

      output.orders.insert_or_assign(iter->first, iter->second);
    }
  }

  return more_data;
}

static void internal_select_basic_recommend_response(
    rpc::context& ctx, ATFW_EXPLICIT_UNUSED_ATTR uint64_t group_id,
    ATFW_EXPLICIT_UNUSED_ATTR const atfw::trade::DTradeRecommendOrderTicketRule& rules,
    global_order_ticket_recommend_result_group& output,
    const atfw::util::memory::strong_rc_ptr<global_search_cache_manager::recommend_order_ticket_view_cache>&
        current_cache,
    const atfw::util::memory::strong_rc_ptr<global_search_cache_manager::recommend_order_ticket_view_cache>&
        zero_page_cache,
    int64_t count, const global_search_cache_manager::area_product_view_key_with_group* with_view,
    ATFW_EXPLICIT_UNUSED_ATTR gsl::string_view group_name,
    internal_recommend_reorder reorder = internal_recommend_reorder::kNone) {
  if (count <= 0) {
    return;
  }

  if (current_cache && current_cache->loaded) {
    atfw::trade::EnTradePriceMode price_mode = atfw::trade::EN_TRADE_PRICE_MODE_CURRENT;
    if (nullptr != with_view) {
      price_mode = with_view->view_key.get_label_view().get_search_rule().price_mode();
    }

    bool trancate_data = false;
    if (current_cache->response) {
      trancate_data = internal_append_recommend_response(ctx, output, price_mode, current_cache->response->basic_orders,
                                                         count, with_view, reorder);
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

  if (current_cache && current_cache->is_zero_page_cache) {
    // 上方的current_cache就是zero_page_cache，跳过下方的zero_page_cache判断
    return;
  }

  if (zero_page_cache && zero_page_cache->loaded) {
    atfw::trade::EnTradePriceMode price_mode = atfw::trade::EN_TRADE_PRICE_MODE_CURRENT;
    if (nullptr != with_view) {
      price_mode = with_view->view_key.get_label_view().get_search_rule().price_mode();
    }

    bool trancate_data = false;
    if (zero_page_cache->response) {
      trancate_data =
          internal_append_recommend_response(ctx, output, price_mode, zero_page_cache->response->basic_orders, count,
                                             // 过滤规则要用非零页规则
                                             with_view, reorder, false);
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
static void combine_existed_caches_hot_sale(rpc::context& ctx, const atfw::trade::DTradeRecommendProductRule& query,
                                            global_query_product_combine_existed_cache& existed_cache,
                                            bool allow_short_prefetch = false) {
  const auto now = ctx.logical_now();
  for (auto& group : existed_cache.existed_groups) {
    auto& cache = group.second.select_cache_hot_sale;
    // 其他分组即使已凑够一页，加载失败的分组也必须重新查询。
    if (cache && (!cache->loaded || cache->expired_timepoint <= now)) {
      cache.reset();
    } else if (cache && cache->more_data && cache->response && !cache->response->index_data.empty()) {
      existed_cache.limit_max_bound_hot_sale = cache->response->index_data.rbegin()->first;
    }
  }

  if (!query.has_hot_sale_rule() || query.hot_sale_rule().count() <= 0) {
    return;
  }

  int64_t cache_count = 0;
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

  // 有效数据不足时重新拉取，按分组预取的请求允许复用同一游标的结果。
  if (cache_count < query.hot_sale_rule().count()) {
    for (auto& group_cache : existed_cache.existed_groups) {
      if (!group_cache.second.select_cache_hot_sale) {
        continue;
      }

      if (group_cache.second.select_cache_hot_sale->more_data &&
          (!allow_short_prefetch || group_cache.second.select_cache_hot_sale->bound_key != search_bound)) {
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

template <class Key, class Value>
static void collect_io_tasks_in_existed_cache(
    std::vector<task_type_trait::task_type>& pending_to_wait_io_tasks,
    const global_search_cache_manager::query_product_view_cache<Key, Value>& cache, bool from_main_slot) {
  if (!task_type_trait::is_exiting(cache.io_task) && (cache.io_task_main_slot || !from_main_slot)) {
    const auto task_id = task_type_trait::get_task_id(cache.io_task);
    if (std::none_of(pending_to_wait_io_tasks.begin(), pending_to_wait_io_tasks.end(),
                     [task_id](const task_type_trait::task_type& task) {
                       return task_type_trait::get_task_id(task) == task_id;
                     })) {
      pending_to_wait_io_tasks.push_back(cache.io_task);
    }
  }
}

static void collect_io_tasks_in_existed_caches(std::vector<task_type_trait::task_type>& pending_to_wait_io_tasks,
                                               const global_query_product_combine_existed_cache& existed_cache,
                                               bool from_main_slot) {
  pending_to_wait_io_tasks.reserve(64);

  for (const auto& group_data : existed_cache.existed_groups) {
    // 热销
    if (group_data.second.select_cache_hot_sale) {
      collect_io_tasks_in_existed_cache(pending_to_wait_io_tasks, *group_data.second.select_cache_hot_sale,
                                        from_main_slot);
    }
  }
}

static bool can_reuse_standard_price_cache(
    const atfw::util::memory::strong_rc_ptr<
        global_search_cache_manager::query_product_view_cache<void, global_query_standard_price_data>>& cache,
    int64_t count) {
  return cache && cache->loaded && cache->response &&
         cache->expired_timepoint > logic_server_get_current_tick_context().logical_now() &&
         (!cache->more_data || cache->response->index_data.size() >= static_cast<uint64_t>(count));
}

static void collect_io_tasks_in_existed_caches(std::vector<task_type_trait::task_type>& pending_to_wait_io_tasks,
                                               const global_query_standard_price_combine_existed_cache& existed_cache,
                                               bool from_main_slot) {
  pending_to_wait_io_tasks.reserve(64);

  for (const auto& group_data : existed_cache.existed_groups) {
    for (const auto& cache : group_data.second.select_cache_standard_price) {
      if (!cache.second) {
        continue;
      }
      if (!task_type_trait::is_exiting(cache.second->io_task) && (cache.second->io_task_main_slot || !from_main_slot)) {
        pending_to_wait_io_tasks.push_back(cache.second->io_task);
      }
    }
  }
}

}  // namespace

template <class Key, class Hash, class Equal>
size_t global_search_cache_manager::standard_price_cache_key<Key, Hash, Equal>::hash_type::operator()(
    const standard_price_cache_key& key) const noexcept {
  return hash_combine(Hash{}(key.filter), static_cast<int32_t>(key.sort_by));
}

struct global_search_cache_manager_internal_utility {
  static void select_custom_index_caches(rpc::context& ctx, global_search_cache_manager& manager,
                                         global_query_product_group_cache& group,
                                         const atfw::trade::DTradeRecommendProductRule& query, bool from_main_slot,
                                         std::vector<task_type_trait::task_type>& pending_tasks) {
    group.custom_index_rules.resize(static_cast<size_t>(query.custom_search_rule_size()));
    for (int index = 0; index < query.custom_search_rule_size(); ++index) {
      const auto& rule = query.custom_search_rule(index);
      if (rule.count() <= 0) {
        continue;
      }

      auto& entry = group.custom_index_rules[static_cast<size_t>(index)];
      entry.rule = &rule;
      entry.bound = atfw::trade_api::product_index_custom_index_key::min();
      if (rule.filter_rule().has_bound()) {
        entry.bound = make_product_custom_index_bound(rule.filter_rule().bound(), has_single_custom_index(rule));
      }
      if (rule.filter_rule().has_product_rule()) {
        entry.view = atfw::util::memory::make_strong_rc<atfw::trade_api::area_product_view_key>(
            group.area_code, static_cast<atfw::trade::DTradeOrderTicketMeta::TypeCase>(group.order_type),
            atfw::trade_api::product_label_view_key{group.trade_market_id, rule.filter_rule().product_rule()});
        if (!entry.view) {
          continue;
        }
      }
      entry.cache = manager.select_query_product_cache_custom_index(
          group.group_id, group.area_code, group.trade_market_id, group.order_type, entry.bound, entry.view.get());
      if (entry.cache && entry.cache->expired_timepoint <= ctx.logical_now()) {
        entry.cache.reset();
      }
      if (entry.cache && !entry.cache->loaded) {
        collect_io_tasks_in_existed_cache(pending_tasks, *entry.cache, from_main_slot);
      }
    }
  }

  static void pack_custom_index_requests(rpc::context& ctx, global_search_cache_manager& manager,
                                         global_query_product_group_cache& group, bool to_index) {
    for (size_t index = 0; index < group.custom_index_rules.size(); ++index) {
      auto& entry = group.custom_index_rules[index];
      if (entry.rule == nullptr || (entry.rule->filter_rule().has_product_rule() && !entry.view)) {
        continue;
      }

      if (entry.cache && entry.cache->loaded && entry.cache->response &&
          entry.cache->expired_timepoint > ctx.logical_now()) {
        auto& data = entry.cache->response->index_data;
        if (!entry.cache->more_data ||
            std::distance(data.upper_bound(entry.bound), data.end()) >= get_custom_index_count(*entry.rule)) {
          continue;
        }
      }

      atfw::trade::DTradeRecommendProductRule* query = nullptr;
      if (to_index) {
        if (group.index_fetch_request == nullptr) {
          group.index_fetch_request = ctx.create<atfw::trade::SSTradeConditionIndexReq>();
        }
        if (group.index_fetch_request != nullptr) {
          query = group.index_fetch_request->mutable_query();
        }
      } else {
        if (group.search_fetch_request == nullptr) {
          group.search_fetch_request = ctx.create<atfw::trade::SSTradeSearchQueryProductByGroupReq::GroupRule>();
        }
        if (group.search_fetch_request != nullptr) {
          group.search_fetch_request->set_group_id(group.group_id);
          query = group.search_fetch_request->mutable_query();
        }
      }
      if (query == nullptr) {
        continue;
      }
      query->set_area_code(group.area_code);
      query->set_trade_market_id(group.trade_market_id);
      query->set_order_type(group.order_type);
      auto* outbound = query->add_custom_search_rule();
      protobuf_copy_message(*outbound, *entry.rule);
      // 内部按位置关联，同一批允许外部 sequence 相同或为 0。
      outbound->set_sequence(static_cast<uint64_t>(index) + 1);
      outbound->set_count(get_custom_index_count(*entry.rule));
      entry.cache = manager.mutable_query_product_cache_custom_index(
          group.group_id, group.area_code, group.trade_market_id, group.order_type, entry.bound, entry.view.get());
      entry.pending = true;
    }
  }

  static void append_custom_index_page(const global_query_product_group_cache_custom_index& entry,
                                       atfw::trade::DTradeIndexCustomSearchResult& page) {
    if (!entry.cache || !entry.cache->loaded || !entry.cache->response) {
      return;
    }
    const auto& data = entry.cache->response->index_data;
    auto iter = data.upper_bound(entry.bound);
    int64_t copied = 0;
    const int64_t count = get_custom_index_count(*entry.rule);
    for (; iter != data.end() && copied < count; ++iter, ++copied) {
      protobuf_copy_message(*page.add_info(), iter->second);
    }
    page.set_more_info(page.more_info() || iter != data.end() || entry.cache->more_data);
  }

  static void append_group_custom_index_response(const global_query_product_group_cache& group,
                                                 atfw::trade::DTradeRecommendProductResult& response) {
    for (const auto& entry : group.custom_index_rules) {
      if (entry.rule == nullptr || !entry.cache || !entry.cache->loaded || !entry.cache->response) {
        continue;
      }
      auto& page = *response.add_custom_search_result();
      page.set_sequence(entry.rule->sequence());
      if (entry.rule->has_private_data()) {
        protobuf_copy_message(*page.mutable_private_data(), entry.rule->private_data());
      }
      append_custom_index_page(entry, page);
    }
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

#if defined(PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS) && PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS
  static void reset_for_unit_test(global_search_cache_manager& manager) {
    manager.need_cleanup_index_groups_ = false;
    manager.next_leak_checking_timepoint_ = std::chrono::system_clock::from_time_t(0);
    manager.need_rebuild_tradesvr_order_recommend_groups_ = true;
    manager.need_rebuild_tradesvr_order_search_groups_ = true;
    manager.tradesvr_order_recommend_groups_.clear();
    manager.tradesvr_order_search_groups_.clear();

    manager.lru_cache_search_.clear();
    manager.view_key_bound_.clear();
    manager.lru_cache_search_count_.store(0, std::memory_order_release);

    manager.lru_cache_order_detail_.clear();
    manager.lru_cache_order_detail_count_second_count_.store(0, std::memory_order_release);
    manager.lru_cache_order_detail_count_minute_count_.store(0, std::memory_order_release);
    manager.last_second_clear_timepoint_ = 0;
    manager.last_minute_clear_timepoint_ = 0;

    manager.lru_cache_product_detail_.clear();
    manager.lru_cache_product_detail_count_.store(0, std::memory_order_release);

    for (size_t i = 0; i < static_cast<size_t>(global_search_cache_manager::recommend_order_ticket_kind::kMax); ++i) {
      manager.lru_cache_recomend_order_ticket_default_[i].clear();
      manager.lru_cache_recomend_order_ticket_view_[i].clear();
      manager.recommend_order_ticket_lower_bound_view_[i].clear();
    }

    manager.product_query_expire_list_.clear();
    manager.product_query_group_cache_.clear();
    manager.standard_price_query_expire_list_.clear();
    manager.standard_price_query_group_cache_.clear();

    global_search_cache_manager::init_stats_group(manager.stats_search_);
    global_search_cache_manager::init_stats_group(manager.stats_recommend_order_ticket_);
    global_search_cache_manager::init_stats_group(manager.stats_query_product_);
    global_search_cache_manager::init_stats_group(manager.stats_order_);
    global_search_cache_manager::init_stats_group(manager.stats_product_);
    global_search_cache_manager::init_stats_group(manager.stats_standard_price_);
    manager.stats_page_zero_cache_hit_count_sum_.store(0, std::memory_order_release);
    manager.stats_page_zero_cache_miss_count_sum_.store(0, std::memory_order_release);
    manager.market_id_anchoring_base_rate_map_.clear();
  }
#endif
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
    return 0u;
  }

  return static_cast<size_t>(atfw::trade_api::area_product_view_key::equal_type()(l.view_key, r.view_key));
}

size_t global_search_cache_manager::area_product_view_key_with_group::ignore_bound_equal_type::operator()(
    const area_product_view_key_with_group& l, const area_product_view_key_with_group& r) const noexcept {
  if (l.group_id != r.group_id) {
    return 0u;
  }

  return static_cast<size_t>(atfw::trade_api::area_product_view_key::ignore_bound_equal_type()(l.view_key, r.view_key));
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

  auto* common_module = logic_server_last_common_module();
  if (common_module == nullptr) {
    FWLOGERROR("logic_server_common_module not found");
    return;
  }

  auto discovery_module = common_module->get_service_discovery_module();
  if (!discovery_module) {
    FWLOGERROR("service_discovery module not found");
    return;
  }

  discovery_module->add_on_node_discovery_event(
      [](atapp::service_discovery_module::node_action_t, const atapp::etcd_discovery_node::ptr_t& discovery) {
        if (!discovery || global_search_cache_manager::is_instance_destroyed()) {
          return;
        }
        if (discovery->get_discovery_info().type_id() ==
            atfw::shared::config::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber) {
          auto manager = global_search_cache_manager::me();
          manager->need_rebuild_tradesvr_order_recommend_groups_ = true;
          manager->need_rebuild_tradesvr_order_search_groups_ = true;
        }
      });
}

int global_search_cache_manager::reload() {
  need_cleanup_index_groups_ = true;
  need_rebuild_tradesvr_order_recommend_groups_ = true;
  need_rebuild_tradesvr_order_search_groups_ = true;
  return 0;
}

namespace {

static void send_index_leak_notification(rpc::context& ctx, const int32_t area_code, const int32_t market_id,
                                         const int32_t group_id, const int32_t order_type,
                                         const std::string& index_name) {
  // TODO(any): OSSLOG
  rpc::telemetry::opentelemetry_utility::attribute_pair_type attributes[] = {
      {"area_code", area_code},
      {"market_id", market_id},
      {"group_id", group_id},
      {"order_type", order_type},
  };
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

template <class Value>
static void clear_invalid_bound(rpc::context& ctx, Value& view_cache, int32_t group_id, const std::string& index_name) {
  for (auto iter = view_cache.begin(); iter != view_cache.end();) {
    for (auto bound_iter = iter->second.sort_bound_data.begin(); bound_iter != iter->second.sort_bound_data.end();) {
      if (!bound_iter->second || bound_iter->second->expired_timepoint < ctx.logical_now()) {
        const auto view_key = get_area_market_order_type_key(iter->first);
        send_index_leak_notification(ctx, view_key.area_code, view_key.trade_market_id, group_id,
                                     view_key.order_ticket_type, index_name);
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
static void clear_invalid_standard_price_bound(rpc::context& ctx, Value& view_cache, int32_t group_id,
                                               const std::string& index_name) {
  for (auto iter_standard_price = view_cache.begin(); iter_standard_price != view_cache.end();) {
    if (!iter_standard_price->second.sort_bound_data ||
        iter_standard_price->second.sort_bound_data->expired_timepoint < ctx.logical_now()) {
      global_search_cache_manager::area_market_order_type_product_key key =
          get_area_market_order_type_key(iter_standard_price->first.filter);
      send_index_leak_notification(ctx, key.area_code, key.trade_market_id, group_id, key.order_ticket_type,
                                   index_name);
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

}  // namespace

int global_search_cache_manager::tick() {
  int ret = 0;
  auto& ctx = logic_server_get_current_tick_context();
  auto now = ctx.logical_now();
  bool update_count = false;
  while (!lru_cache_search_.empty()) {
    if (!lru_cache_search_.front().second) {
      erase_search_view_price_bound(view_key_bound_, lru_cache_search_.front().first);
      lru_cache_search_.pop_front();
      ++stats_search_.minute.remove_cache_count;
      ++stats_search_.hour.remove_cache_count;
      ++stats_search_.day.remove_cache_count;
      ++stats_search_.sum.remove_cache_count;
      ++ret;
      update_count = true;
      continue;
    }

    if (lru_cache_search_.front().second->expired_timepoint <= now) {
      erase_search_view_price_bound(view_key_bound_, lru_cache_search_.front().first);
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
              bound.recommend_score, bound.rarity, bound.price, bound.order_ticket_id, first_cache.first.group_id,
              first_cache.first.view_key.get_label_view().get_search_rule().ShortDebugString());
          break;
        }

        LOCAL_DEBUG_LOG("SEARCH_CACHE kind {}, group_id {}, view_key {} remove bound ({}, {}, {}, {})", i,
                        first_cache.first.group_id,
                        first_cache.first.view_key.get_label_view().get_search_rule().ShortDebugString(),
                        bound.recommend_score, bound.rarity, bound.price, bound.order_ticket_id);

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

  while (!lru_cache_order_detail_.empty()) {
    if (!lru_cache_order_detail_.front().second) {
      lru_cache_order_detail_.pop_front();
      ++stats_order_.minute.remove_cache_count;
      ++stats_order_.hour.remove_cache_count;
      ++stats_order_.day.remove_cache_count;
      ++stats_order_.sum.remove_cache_count;
      ++ret;
      continue;
    }

    if (lru_cache_order_detail_.front().second->expired_timepoint < now) {
      lru_cache_order_detail_.pop_front();
      ++stats_order_.minute.remove_cache_count;
      ++stats_order_.hour.remove_cache_count;
      ++stats_order_.day.remove_cache_count;
      ++stats_order_.sum.remove_cache_count;
      ++ret;
    } else {
      break;
    }
  }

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

  time_t stats_timepoint = std::chrono::system_clock::to_time_t(now) / atfw::util::time::time_utility::MINITE_SECONDS;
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
        protobuf_to_system_clock(get_search_config().index_leak_check_interval());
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
  auto now = ctx.logical_now();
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
      view_iter->second.erase(make_search_view_price_bound_key(view_key.first));
    }
  }

  for (auto& invalid_view_key : price_view_bound_set) {
    for (const auto& invalid_view_bound : invalid_view_key.second) {
      erase_search_view_bound(view_key_bound_, invalid_view_key.first, invalid_view_bound);

      send_index_leak_notification(ctx, invalid_view_key.first.view_key.get_area_code(),
                                   invalid_view_key.first.view_key.get_label_view().get_search_rule().trade_market_id(),
                                   static_cast<int32_t>(invalid_view_key.first.group_id),
                                   invalid_view_key.first.view_key.get_order_type(),
                                   "global_search_cache_manager::view_key_bound_");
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
      for (const auto& view_bound : view_key.second) {
        recommend_view_bound_set[view_key.first].insert(view_bound.first);
      }
    }
    for (const auto& view_key : lru_cache_recomend_order_ticket_view_[i]) {
      auto view_iter = recommend_view_bound_set.find(view_key.first);
      if (view_iter != recommend_view_bound_set.end()) {
        if (view_key.first.has_bound_exclude()) {
          view_iter->second.erase(
              global_trade_order_ticket_recommend_score_index_key{view_key.first.get_bound_exclude()});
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
      for (const auto& invalid_view_bound : invalid_view_key.second) {
        recommend_order_ticket_lower_bound_view_[i][invalid_view_key.first].erase(invalid_view_bound);

        send_index_leak_notification(
            ctx, invalid_view_key.first.view_key.get_area_code(),
            invalid_view_key.first.view_key.get_label_view().get_search_rule().trade_market_id(),
            static_cast<int32_t>(invalid_view_key.first.group_id), invalid_view_key.first.view_key.get_order_type(),
            "global_search_cache_manager::recommend_order_ticket_lower_bound_view_");
        if (recommend_order_ticket_lower_bound_view_[i][invalid_view_key.first].empty()) {
          recommend_order_ticket_lower_bound_view_[i].erase(invalid_view_key.first);
        }
      }
    }
  }

  // 如果最晚插入的定时器过大，直接清理掉，让后续定时器正常释放
  const auto view_leak_timeout = protobuf_to_system_clock(get_search_config().market_product_view_leak_timeout());
  while (!product_query_expire_list_.empty() && product_query_expire_list_.front().first > now + view_leak_timeout) {
    auto& top = product_query_expire_list_.front();
    if (!top.second) {
      product_query_expire_list_.pop_front();
      continue;
    }
    top.second();
    product_query_expire_list_.pop_front();
  }

  while (!standard_price_query_expire_list_.empty() &&
         standard_price_query_expire_list_.front().first > now + view_leak_timeout) {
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
    stat_view_index_bound(group.second->custom_index_default, view_count);
    stat_view_index_bound(group.second->custom_index_view, view_count);
  }

  // 如果view数量比timer多，说明有索引泄露了
  if (view_count > product_query_expire_list_.size()) {
    for (auto iter_group = product_query_group_cache_.begin(); iter_group != product_query_group_cache_.end();) {
      if (!iter_group->second) {
        iter_group = product_query_group_cache_.erase(iter_group);
        continue;
      }
      clear_invalid_bound(ctx, iter_group->second->hot_sale_view, iter_group->second->group_id,
                          "global_search_cache_manager::hot_sale_view");
      clear_invalid_bound(ctx, iter_group->second->hot_sale_default, iter_group->second->group_id,
                          "global_search_cache_manager::hot_sale_default");
      clear_invalid_bound(ctx, iter_group->second->custom_index_view, iter_group->second->group_id,
                          "global_search_cache_manager::custom_index_view");
      clear_invalid_bound(ctx, iter_group->second->custom_index_default, iter_group->second->group_id,
                          "global_search_cache_manager::custom_index_default");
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
  const auto& search_configure = get_search_config();
  if (request_ttl > search_configure.search_max_ttl()) {
    FCTXLOGERROR(ctx, "search order ttl {}, slot_id {}, query {} failed, max ttl", request_ttl, request_slot,
                 protobuf_mini_dumper_get_readable(request_query));
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SEARCH_SYSTEM_BUSY);
  }

  const int32_t recommend_count_max_multiplier_permille =
      std::max(kPermilleBase, search_configure.recommend_count_max_multiplier_permille());
  time_t now = std::chrono::system_clock::to_time_t(ctx.logical_now());

  const atfw::trade::DTradeRecommendOrderTicketRule& rules = request_query;
  recommend_order_ticket_view_group cache_group{get_recommend_order_ticket_order_group_id(seed)};
  auto& kind_count = cache_group.kind_count;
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
      kind_count[index] = scale_recommend_order_count(rules.publish_new_rule().count(), kPermilleBase);
    } else if (request_query.no_limit_count()) {
      // slot请求main_slot，不进行数量裁剪
      kind_count[index] = search_configure.recommend_order_max_count();
    } else {
      // 正常请求，count乘以翻倍系数（可配置），多返回数据给客户端
      kind_count[index] =
          scale_recommend_order_count(rules.publish_new_rule().count(), recommend_count_max_multiplier_permille);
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
      kind_count[index] = scale_recommend_order_count(rules.best_selling_amount_rule().count(), kPermilleBase);
    } else if (request_query.no_limit_count()) {
      // slot请求main_slot，不进行数量裁剪
      kind_count[index] = search_configure.recommend_order_max_count();
    } else {
      // 正常请求，count乘以翻倍系数（可配置），多返回数据给客户端
      kind_count[index] = scale_recommend_order_count(rules.best_selling_amount_rule().count(),
                                                      recommend_count_max_multiplier_permille);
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
      kind_count[index] = scale_recommend_order_count(rules.best_selling_price_increase_rule().count(), kPermilleBase);
    } else if (request_query.no_limit_count()) {
      // slot请求main_slot，不进行数量裁剪
      kind_count[index] = search_configure.recommend_order_max_count();
    } else {
      // 正常请求，count乘以翻倍系数（可配置），多返回数据给客户端
      kind_count[index] = scale_recommend_order_count(rules.best_selling_price_increase_rule().count(),
                                                      recommend_count_max_multiplier_permille);
    }
    response.best_selling_price_increase_count_limit = kind_count[index];
  }

  if (batch_rules.empty() && rules.batch_recommend_score_rule().size() > 0) {
    batch_rules.reserve(static_cast<size_t>(rules.batch_recommend_score_rule().size()));
    uint64_t max_sequence = 0;
    for (const auto& batch_rule : rules.batch_recommend_score_rule()) {
      if (batch_rule.sequence() > max_sequence) {
        max_sequence = batch_rule.sequence();
      }
    }
    ++max_sequence;

    for (const auto& batch_rule : rules.batch_recommend_score_rule()) {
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
        batch_cache.count = scale_recommend_order_count(batch_rule_pair.second->rule().count(), kPermilleBase);
      } else if (request_query.no_limit_count()) {
        // slot请求main_slot，不进行数量裁剪
        batch_cache.count = search_configure.recommend_order_max_count();
      } else {
        // 正常请求，count乘以翻倍系数（可配置），多返回数据给客户端
        batch_cache.count = scale_recommend_order_count(batch_rule_pair.second->rule().count(),
                                                        recommend_count_max_multiplier_permille);
      }
      response.batch_result[batch_sequence].count_limit = batch_cache.count;
    }
  }

  LOCAL_DEBUG_LOG("@@@@@@@@@ SEARCH_CACHE recommend_order_ticket is_main_slot {} slot_id {} seed {}",
                  atfw::trade_api::is_main_recommend_order_ticket_slot(request_slot), request_slot, seed);

  // 带view_key的缓存都会放入recomend_order_ticket_lower_bound_view_
  // 零页也是特殊的带view_key的缓存
  // recomend_order_ticket_lower_bound_view_存储顺序是： zero_page_view， view1， view2... 递增
  // 查询分两个步骤
  // 先尝试判断零页索引是否需要拉取
  // 再尝试从view_key中的bound，查找历史其他view_key的缓存是否可以复用，不能复用在进行当前rules的数据拉取

  rpc::result_code_type::value_type ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;
  recommend_order_ticket_view_group zero_page_cache_group{cache_group.group_id};
  zero_page_cache_group.kind_count = kind_count;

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
        // 批量推荐分查询共享同类缓存
        zero_batch_cache.caches = mutable_recommend_order_ticket_cache(
            recommend_order_ticket_kind::kBatchRecommendScore, cache_group.group_id, rules.area_code(),
            rules.trade_market_id(), rules.order_ticket_type(), zero_batch_cache.view_key.get());

#if TRADE_SEARCH_DEBUG_QUERY_PRODUCT
        FCTXLOGDEBUG(ctx,
                     "[OWenT DEBUG]: Recommend order_ticket - group_id: {}, area_code: {}, market_id: {}, order_type: "
                     "{}, kind: {}, "
                     "query: {} - search from zero page",
                     zero_page_cache_group.group_id, rules.area_code(), rules.trade_market_id(),
                     rules.order_ticket_type(), static_cast<int32_t>(recommend_order_ticket_kind::kBatchRecommendScore),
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
        atfw::trade::EnTradePriceMode price_mode = atfw::trade::EN_TRADE_PRICE_MODE_CURRENT;
        if (cache_group.view_keys[i]) {
          search_rule = &cache_group.view_keys[i]->view_key.get_label_view().get_search_rule();
          price_mode = search_rule->price_mode();
        }
        global_trade_order_ticket_recommend_score_index_key search_bound =
            search_rule != nullptr && search_rule->has_bound_exclude()
                ? global_trade_order_ticket_recommend_score_index_key{search_rule->bound_exclude()}
                : global_trade_order_ticket_recommend_score_index_key::min(price_mode);

        // 2.1，判断缓存bound对应orders是否满足（包含零页索引）
        auto check_res = check_reuse_recommend_order_tickets_bound_view_cache(
            i, cache_group.view_keys[i].get(), kind_count[i], search_bound, now, price_mode, search_rule, {});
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
        atfw::trade::EnTradePriceMode price_mode = atfw::trade::EN_TRADE_PRICE_MODE_CURRENT;
        if (batch_cache.second.view_key) {
          search_rule = &batch_cache.second.view_key->view_key.get_label_view().get_search_rule();
          price_mode = search_rule->price_mode();
        }
        global_trade_order_ticket_recommend_score_index_key search_bound =
            search_rule != nullptr && search_rule->has_bound_exclude()
                ? global_trade_order_ticket_recommend_score_index_key{search_rule->bound_exclude()}
                : global_trade_order_ticket_recommend_score_index_key::min(price_mode);

        // 2.1，判断缓存bound对应orders是否满足（包含零页索引）
        auto check_res = check_reuse_recommend_order_tickets_bound_view_cache(
            static_cast<uint32_t>(recommend_order_ticket_kind::kBatchRecommendScore), batch_cache.second.view_key.get(),
            batch_cache.second.count, search_bound, now, price_mode, search_rule, {});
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
        // 批量推荐分查询共享同类缓存
        batch_cache.second.caches = mutable_recommend_order_ticket_cache(
            recommend_order_ticket_kind::kBatchRecommendScore, cache_group.group_id, rules.area_code(),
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
    auto current_kind = recommend_order_ticket_kind::kPublishNew;
    auto index = static_cast<size_t>(current_kind);
    if (kind_count[index] <= 0) {
      break;
    }
    internal_select_basic_recommend_response(
        ctx, cache_group.group_id, rules, response.publish_new_result, cache_group.caches[index],
        zero_page_cache_group.caches[index], kind_count[index], cache_group.view_keys[index].get(),
        get_recommend_order_ticket_kind_name(current_kind), internal_recommend_reorder::kPublishTime);
  } while (false);

  do {
    auto current_kind = recommend_order_ticket_kind::kBestSellingAmount;
    auto index = static_cast<size_t>(current_kind);
    if (kind_count[index] <= 0) {
      break;
    }
    internal_select_basic_recommend_response(ctx, cache_group.group_id, rules, response.best_selling_amount_result,
                                             cache_group.caches[index], zero_page_cache_group.caches[index],
                                             kind_count[index], cache_group.view_keys[index].get(),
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
        zero_page_cache_group.caches[index], kind_count[index], cache_group.view_keys[index].get(),
        get_recommend_order_ticket_kind_name(current_kind));
  } while (false);

  // Batch
  for (auto& batch_cache : cache_group.batch) {
    if (batch_cache.second.count <= 0) {
      continue;
    }
    auto& response_result = response.batch_result[batch_cache.first];
    auto& zero_page_cache = zero_page_cache_group.batch[batch_cache.first];

    internal_select_basic_recommend_response(ctx, cache_group.group_id, rules, response_result.result,
                                             batch_cache.second.caches, zero_page_cache.caches,
                                             batch_cache.second.count, batch_cache.second.view_key.get(), "batch");
  }
  RPC_RETURN_CODE(ret);
}

rpc::result_code_type global_search_cache_manager::recommend_product(
    rpc::context& ctx, const atfw::trade::SSTradeSearchGetRecommendProductReq& request_body,
    atfw::trade::SSTradeSearchGetRecommendProductRsp& response) {
  const auto& search_configure = get_search_config();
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
  const auto& search_configure = get_search_config();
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
  const auto& search_configure = get_search_config();
  if (request_body.ttl() > search_configure.search_max_ttl()) {
    FCTXLOGERROR(ctx, "recommend order {} failed, max ttl", protobuf_mini_dumper_get_readable(request_body));
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SEARCH_SYSTEM_BUSY);
  }

  // 同质化交易行推荐,索引服务每个分组可以平行扩容，暂时不需要缓存
  bool is_main_slot = atfw::trade_api::is_main_search_view_index_slot(request_body.slot_id());

  rpc::result_code_type::value_type ret = 0;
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
  const auto& search_configure = get_search_config();
  if (request_body.ttl() > search_configure.search_max_ttl()) {
    FCTXLOGERROR(ctx, "search order {} failed, max ttl", protobuf_mini_dumper_get_readable(request_body));
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SEARCH_SYSTEM_BUSY);
  }

  if (request_body.count() <= 0) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
  }

  const int64_t fetch_count = search_configure.search_max_count() > 0
                                  ? std::min(request_body.count(), search_configure.search_max_count())
                                  : request_body.count();
  int64_t prefetch_count = search_configure.search_prefetch_count();
  if (prefetch_count <= 0) {
    prefetch_count = 20;
  }
  if (fetch_count > prefetch_count) {
    prefetch_count = fetch_count;
  }
  rpc::result_code_type::value_type ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;
  area_product_view_key_with_group view_key{
      get_search_order_ticket_order_group_id(seed),
      atfw::trade_api::area_product_view_key{
          request_body.area_code(),
          static_cast<atfw::trade::DTradeOrderTicketMeta::TypeCase>(request_body.order_type()), request_body.query()}};
  const auto& query = view_key.view_key.get_label_view().get_search_rule();
  const auto price_mode = query.price_mode();
  const auto max_price = query.max_price();
  const auto merge_page = [&](const search_index_view_cache& cache, auto first) {
    int64_t copied = 0;
    for (; first != cache.response->orders.end(); ++first) {
      if (max_price >= 0 && first->first.price > max_price) {
        return;
      }
      if (copied == fetch_count) {
        result.more_data = true;
        return;
      }
      result.orders.insert_or_assign(first->first, first->second);
      if (result.orders.size() > static_cast<uint64_t>(fetch_count)) {
        result.orders.erase(std::prev(result.orders.end()));
        result.more_data = true;
      }
      ++copied;
    }
    result.more_data = result.more_data || cache.more_data;
  };

  // 从视图索引本地缓存读取
  atfw::util::memory::strong_rc_ptr<search_index_view_cache> index_cache;

  do {
    if (view_key.view_key.is_page_start()) {
      // 如果是第一页,直接拉取
      break;
    }

    // 通过Bound查询最接近的区块，不在只读查找时创建空分组
    area_product_view_key_with_group product_view_key{view_key.group_id, view_key.view_key.make_page_start()};
    bool page_zero = true;
    auto view_bound_iter = view_key_bound_.find(view_key);
    if (view_bound_iter == view_key_bound_.end() || view_bound_iter->second.sort_bound_data.empty()) {
      // 为空 直接从第一页开始找 make_page_start
    } else {
      // 非空 找最接近
      const auto& bound_data = view_bound_iter->second.sort_bound_data;
      auto bound_iter = bound_data.upper_bound(make_search_view_price_bound_key(view_key));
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

    const trade_order_ticket_price_index_key excluded{price_mode, query.bound_exclude()};
    const trade_order_ticket_price_index_key minimum{price_mode, query.min_price(), 0};
    auto page_start_iter = excluded >= minimum ? index_cache->response->orders.upper_bound(excluded)
                                               : index_cache->response->orders.lower_bound(minimum);
    if (page_start_iter == index_cache->response->orders.end()) {
      if (page_zero) {
        ++stats_page_zero_cache_miss_count_sum_;
      }
      break;
    }

    // 如果存量不足，不能复用缓存
    bool price_extend = false;
    {
      int64_t copy_count = 0;
      auto copy_iter = page_start_iter;
      while (copy_count < fetch_count && copy_iter != index_cache->response->orders.end()) {
        if (max_price >= 0 && copy_iter->first.price > max_price) {
          price_extend = true;
          break;
        }
        ++copy_iter;
        ++copy_count;
      }

      // 如果触达价格上限中断或者视图包含全部数据了，则可以直接返回
      if (!price_extend && copy_count < fetch_count && index_cache->more_data) {
        if (page_zero) {
          ++stats_page_zero_cache_miss_count_sum_;
        }
        break;
      }
    }

    merge_page(*index_cache, page_start_iter);

    if (page_zero) {
      ++stats_page_zero_cache_hit_count_sum_;
    }
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
  } while (false);

  ret = RPC_AWAIT_CODE_RESULT(
      internal_search_query(ctx, view_key, view_key.view_key.is_page_start() ? prefetch_count : fetch_count,
                            request_body.slot_id(), request_body.ttl(), index_cache, seed, false));

  if (!index_cache || !index_cache->response) {
    RPC_RETURN_CODE(ret);
  }

  result.result_code = ret;
  merge_page(*index_cache, index_cache->response->orders.begin());
  RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
}

rpc::result_code_type global_search_cache_manager::get_orders(rpc::context& ctx,
                                                              const atfw::trade::SSTradeSearchGetOrderReq& request_body,
                                                              atfw::trade::SSTradeSearchGetOrderRsp& response) {
  const auto& search_configure = get_search_config();
  if (request_body.ttl() > search_configure.order_max_ttl()) {
    FCTXLOGERROR(ctx, "get order {} failed, max ttl", protobuf_mini_dumper_get_readable(request_body));
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SEARCH_SYSTEM_BUSY);
  }
  const auto max_count = search_configure.order_max_count();
  if (max_count > 0 && request_body.ticket_key_size() > max_count) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM);
  }

  const auto now = ctx.logical_now();
  const auto cache_timeout =
      now + protobuf_to_system_clock(logic_config::me()->get_logic_cfg().trade().order_ticket_cache_timeout());

  std::vector<atfw::util::memory::strong_rc_ptr<order_ticket_cache>> order_caches;
  order_caches.reserve(static_cast<size_t>(request_body.ticket_key_size()));

  for (const auto& order_ticket_key : request_body.ticket_key()) {
    auto iter = lru_cache_order_detail_.find(order_ticket_key, false);
    if (iter != lru_cache_order_detail_.end() && (!iter->second || iter->second->expired_timepoint <= now)) {
      lru_cache_order_detail_.erase(iter);
      iter = lru_cache_order_detail_.end();
      ++stats_order_.minute.remove_cache_count;
      ++stats_order_.hour.remove_cache_count;
      ++stats_order_.day.remove_cache_count;
      ++stats_order_.sum.remove_cache_count;
    }
    if (iter != lru_cache_order_detail_.end() && iter->second) {
      order_caches.push_back(iter->second);
    } else {
      atfw::util::memory::strong_rc_ptr<order_ticket_cache> new_cache =
          atfw::util::memory::make_strong_rc<order_ticket_cache>();
      new_cache->order_ticket_key = order_ticket_key;
      new_cache->expired_timepoint = cache_timeout;
      new_cache->io_task_main_slot = false;
      new_cache->response_not_found = false;

      lru_cache_order_detail_.insert_key_value(order_ticket_key, new_cache);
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
  response.set_order_type(request_body.order_type());
  const auto max_count = get_search_config().product_max_count();
  if (max_count > 0 && request_body.trade_product_key_size() > max_count) {
    response.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
  }

  const auto now = ctx.logical_now();
  const auto cache_timeout =
      now + protobuf_to_system_clock(logic_config::me()->get_logic_cfg().trade().market_product_cache_timeout());

  atfw::memory::stl::unordered_map<atfw::trade::DTradeMarketProductKey,
                                   atfw::util::memory::strong_rc_ptr<market_product_cache>,
                                   atfw::trade_api::product_key_hash_type, atfw::trade_api::product_key_equal_type>
      product_caches;
  product_caches.reserve(static_cast<size_t>(request_body.trade_product_key_size()));

  const int32_t order_type =
      request_body.order_type() == 0 ? atfw::trade::DTradeOrderTicketMeta::kSalesOrder : request_body.order_type();
  for (const auto& product_key : request_body.trade_product_key()) {
    product_detail_cache_key cache_key{order_type, product_key};
    auto iter = lru_cache_product_detail_.find(cache_key, false);
    if (iter != lru_cache_product_detail_.end() && (!iter->second || iter->second->expired_timepoint <= now)) {
      lru_cache_product_detail_.erase(iter);
      iter = lru_cache_product_detail_.end();
      ++stats_product_.minute.remove_cache_count;
      ++stats_product_.hour.remove_cache_count;
      ++stats_product_.day.remove_cache_count;
      ++stats_product_.sum.remove_cache_count;
    }
    if (iter != lru_cache_product_detail_.end() && iter->second) {
      product_caches[product_key] = iter->second;
    } else {
      atfw::util::memory::strong_rc_ptr<market_product_cache> new_cache =
          atfw::util::memory::make_strong_rc<market_product_cache>();
      protobuf_copy_message(new_cache->product_key, product_key);
      new_cache->expired_timepoint = cache_timeout;
      new_cache->response_not_found = false;

      lru_cache_product_detail_.insert_key_value(std::move(cache_key), new_cache);
      product_caches[product_key] = std::move(new_cache);

      ++stats_product_.minute.add_cache_count;
      ++stats_product_.hour.add_cache_count;
      ++stats_product_.day.add_cache_count;
      ++stats_product_.sum.add_cache_count;

      lru_cache_product_detail_count_.store(lru_cache_product_detail_.size(), std::memory_order_release);
    }
  }

  rpc::result_code_type::value_type ret =
      RPC_AWAIT_CODE_RESULT(internal_batch_get_product_basic(ctx, order_type, product_caches));

  response.set_result_code(ret);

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

namespace {

static bool is_recommend_order_ticket_view_cache_valid(
    const atfw::util::memory::strong_rc_ptr<global_search_cache_manager::recommend_order_ticket_view_cache>&
        cache_ptr) {
  if (!cache_ptr) {
    return false;
  }
  if (!cache_ptr->loaded) {
    return false;
  }
  if (!cache_ptr->response) {
    return false;
  }
  if (cache_ptr->expired_timepoint > logic_server_get_current_tick_context().logical_now()) {
    return true;
  }
  return false;
}

}  // namespace

atfw::util::memory::strong_rc_ptr<global_search_cache_manager::recommend_order_ticket_view_cache>
global_search_cache_manager::lower_bound_recommend_order_ticket_cache(
    uint32_t kind, const area_product_view_key_with_group* with_view) {
  if (kind >= static_cast<uint32_t>(recommend_order_ticket_kind::kMax)) {
    return nullptr;
  }

  if (with_view == nullptr) {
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
    }
    LOCAL_DEBUG_LOG("SEARCH_CACHE kind {} group_id {} return nullptr", kind, with_view->group_id);
    return nullptr;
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
    ATFW_EXPLICIT_UNUSED_ATTR uint32_t kind,
    order_ticket_recommend_score_map<atfw::trade::DTradeOrderTicketMeta>& basic_orders, int64_t count,
    global_trade_order_ticket_recommend_score_index_key& search_bound, time_t now,
    atfw::trade::EnTradePriceMode price_mode, const atfw::trade::DTradeOrderTicketSearchRule* search_rule,
    ATFW_EXPLICIT_UNUSED_ATTR const std::string& info, bool more_data) {
  if (!more_data) {
    LOCAL_DEBUG_LOG("SEARCH_CACHE !more_data. return");
    return true;
  }

  auto iter = basic_orders.lower_bound(search_bound);
  LOCAL_DEBUG_LOG("SEARCH_CACHE iter==end {}", iter == basic_orders.end());
  if (iter != basic_orders.end()) {
    LOCAL_DEBUG_LOG(
        "SEARCH_CACHE {}. lower_bound iter recommend_score {} rarity {} price {} order_id "
        "{}",
        info, iter->first.recommend_score, iter->first.rarity, iter->first.price, iter->first.order_ticket_id);
  }

#if defined(PROJECT_TRADE_DEBUG_VERBOSE) && PROJECT_TRADE_DEBUG_VERBOSE
  // TODO(supercwang) delete debug code
  if (!basic_orders.empty()) {
    auto begin_key = basic_orders.begin()->first;
    LOCAL_DEBUG_LOG("SEARCH_CACHE {}. begin recommend_score {} rarity {} price {} order_id {}", info,
                    begin_key.recommend_score, begin_key.rarity, begin_key.price, begin_key.order_ticket_id);

    auto rbegin_key = basic_orders.rbegin()->first;
    LOCAL_DEBUG_LOG("SEARCH_CACHE {}. rbegin recommend_score {} rarity {} price {} order_id {}", info,
                    rbegin_key.recommend_score, rbegin_key.rarity, rbegin_key.price, rbegin_key.order_ticket_id);
  }
#endif

  int64_t valid_count = 0;
  ATFW_EXPLICIT_UNUSED_ATTR int64_t order_index = 0;
  for (; iter != basic_orders.end(); ++iter) {
    if (valid_count >= count) {
      break;
    }
    ++order_index;
    LOCAL_DEBUG_LOG("SEARCH_CACHE {}. check {} / {} recommend_score {} rarity {} price {} order_id {}", info,
                    order_index, basic_orders.size(), iter->first.recommend_score, iter->first.rarity,
                    iter->first.price, iter->first.order_ticket_id);
    if (check_order_ticket_match<atfw::util::nostd::remove_cvref_t<decltype(iter->first)>>(
            std::chrono::system_clock::from_time_t(now), price_mode, iter->second, search_rule)) {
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
    uint32_t kind, const area_product_view_key_with_group* with_view, int64_t count,
    global_trade_order_ticket_recommend_score_index_key& search_bound, time_t now,
    atfw::trade::EnTradePriceMode price_mode, const atfw::trade::DTradeOrderTicketSearchRule* search_rule,
    const std::vector<query_custom_index_key>& /*custom_index*/) {
  if (with_view == nullptr) {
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
  if (orders.size() < static_cast<uint64_t>(count) && bound_cache_ptr->more_data) {
    LOCAL_DEBUG_LOG("SEARCH_CACHE orders.size {} < count {}. return false", orders.size(), count);
    return {false, nullptr};
  }

  LOCAL_DEBUG_LOG("SEARCH_CACHE kind {} BOUND_CACHE. search_bound recommend_score {} rarity {} price {} order_id {}",
                  kind, search_bound.recommend_score, search_bound.rarity, search_bound.price,
                  search_bound.order_ticket_id);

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
      if (iter->second && iter->second->expired_timepoint > logic_server_get_current_tick_context().logical_now()) {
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
      new_cache->expired_timepoint = logic_server_get_current_tick_context().logical_now();
      new_cache->expired_timepoint +=
          protobuf_to_system_clock(logic_config::me()->get_logic_cfg().trade().order_ticket_recommend_timeout());
      new_cache->more_data = false;
      new_cache->is_zero_page_cache = false;

      lru_cache_recomend_order_ticket_default_[int_kind].insert_key_value(key, new_cache);
      ++stats_recommend_order_ticket_.minute.add_cache_count;
      ++stats_recommend_order_ticket_.hour.add_cache_count;
      ++stats_recommend_order_ticket_.day.add_cache_count;
      ++stats_recommend_order_ticket_.sum.add_cache_count;
    }

    return new_cache;
  }
  // 零页索引为了兼容bound查找，赋值最小bound
  auto bound_exclude = atfw::trade_api::trade_order_ticket_recommend_score_index_key::get_invalid_instance();
  if (with_view->view_key.has_bound_exclude()) {
    bound_exclude = atfw::trade_api::trade_order_ticket_recommend_score_index_key{with_view->get_bound_exclude()};
  }

  LOCAL_DEBUG_LOG("SEARCH_CACHE kind {}, group_id {} view {} bound ({}, {}, {}, {})", int_kind, with_view->group_id,
                  area_product_view_key_with_group::ignore_bound_hash_type()(*with_view), bound_exclude.recommend_score,
                  bound_exclude.rarity, bound_exclude.price, bound_exclude.order_ticket_id);

  auto& lru_cache = lru_cache_recomend_order_ticket_view_[int_kind];
  auto& kind_all_cache = recommend_order_ticket_lower_bound_view_[int_kind];
  auto iter_lru = lru_cache.find(*with_view);
  if (iter_lru != lru_cache.end()) {
    if (iter_lru->second &&
        iter_lru->second->expired_timepoint > logic_server_get_current_tick_context().logical_now()) {
      LOCAL_DEBUG_LOG("SEARCH_CACHE kind {} group_id {} bound ({}, {}, {}, {}) found cache {}", int_kind,
                      with_view->group_id, bound_exclude.recommend_score, bound_exclude.rarity, bound_exclude.price,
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
            bound_exclude.recommend_score, bound_exclude.rarity, bound_exclude.price, bound_exclude.order_ticket_id,
            int_kind, with_view->group_id, with_view->view_key.get_label_view().get_search_rule().ShortDebugString());
      }
    } else {
      FWLOGWARNING(
          "SEARCH_CACHE can not find kind {}, group {}, view_key {} in "
          "lru_cache_recomend_order_ticket_lower_bound_view, "
          "index mismatch",
          int_kind, with_view->group_id, with_view->view_key.get_label_view().get_search_rule().ShortDebugString());
    }

    LOCAL_DEBUG_LOG("SEARCH_CACHE kind {}, group_id {}, view_key {} remove bound ({}, {}, {}, {})", int_kind,
                    with_view->group_id, iter_lru->first.view_key.get_label_view().get_search_rule().ShortDebugString(),
                    bound_exclude.recommend_score, bound_exclude.rarity, bound_exclude.price,
                    bound_exclude.order_ticket_id);

    ++stats_recommend_order_ticket_.minute.remove_cache_count;
    ++stats_recommend_order_ticket_.hour.remove_cache_count;
    ++stats_recommend_order_ticket_.day.remove_cache_count;
    ++stats_recommend_order_ticket_.sum.remove_cache_count;
    lru_cache.erase(iter_lru);
  }

  atfw::util::memory::strong_rc_ptr<recommend_order_ticket_view_cache> new_cache =
      atfw::util::memory::make_strong_rc<recommend_order_ticket_view_cache>();
  if (new_cache) {
    new_cache->expired_timepoint = logic_server_get_current_tick_context().logical_now();
    new_cache->expired_timepoint +=
        protobuf_to_system_clock(logic_config::me()->get_logic_cfg().trade().order_ticket_recommend_timeout());
    new_cache->more_data = false;
    new_cache->is_zero_page_cache = with_view->view_key.is_page_start();

    lru_cache.insert_key_value(*with_view, new_cache);
    kind_all_cache[*with_view][bound_exclude] = new_cache;
    LOCAL_DEBUG_LOG(
        "SEARCH_CACHE kind {} group_id {} put into cache. view {} bound "
        "({}, {}, {}, {}) cache {} size {}",
        int_kind, with_view->group_id, area_product_view_key_with_group::ignore_bound_hash_type()(*with_view),
        bound_exclude.recommend_score, bound_exclude.rarity, bound_exclude.price, bound_exclude.order_ticket_id,
        reinterpret_cast<const void*>(&kind_all_cache), kind_all_cache.size());
    ++stats_recommend_order_ticket_.minute.add_cache_count;
    ++stats_recommend_order_ticket_.hour.add_cache_count;
    ++stats_recommend_order_ticket_.day.add_cache_count;
    ++stats_recommend_order_ticket_.sum.add_cache_count;
  }

  return new_cache;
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

    if (iter_bound->second->expired_timepoint > logic_server_get_current_tick_context().logical_now()) {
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
    new_cache->expired_timepoint = logic_server_get_current_tick_context().logical_now();
    new_cache->expired_timepoint +=
        protobuf_to_system_clock(logic_config::me()->get_logic_cfg().trade().market_product_recommend_timeout());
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

    timer_list.push_back({
        new_cache->expired_timepoint,
        // 这里的owner是个指针，生命周期跟随 lifetime
        [lifetime, watcher, owner, key, search_bound] {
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
            FWLOGDEBUG("group {} query product remove normal default cache {}:{}:{} @{}", inner_group_id, key.area_code,
                       key.order_ticket_type, key.trade_market_id, reinterpret_cast<const void*>(ptr.get()));
          }
          return ret;
        },
    });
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

    if (iter_bound->second->expired_timepoint > logic_server_get_current_tick_context().logical_now()) {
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
    new_cache->expired_timepoint = logic_server_get_current_tick_context().logical_now();
    new_cache->expired_timepoint +=
        protobuf_to_system_clock(logic_config::me()->get_logic_cfg().trade().market_product_recommend_timeout());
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

    timer_list.push_back({
        new_cache->expired_timepoint,
        // 这里的owner是个指针，生命周期跟随 lifetime
        [lifetime, watcher, owner, with_view, search_bound] {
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
        },
    });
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
  }
  return mutable_query_product_cache_from_view_set<Key, Value>(lifetime, stats, timer_list, *with_view, search_bound,
                                                               view_cache);
}

template <class Key, class Value>
static atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<Key, Value>>
select_query_product_cache(const global_search_cache_manager::query_product_view_bound_group<Key, Value>& cache_set,
                           const Key& search_bound) {
  const auto& pages = cache_set.sort_bound_data;
  const auto upper = pages.upper_bound(search_bound);
  if (upper == pages.begin()) {
    return nullptr;
  }

  return std::prev(upper)->second;
}

template <class Value>
static atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<void, Value>>
mutable_query_standard_price_cache_from_default_set(
    const atfw::util::memory::strong_rc_ptr<global_search_cache_manager::standard_price_query_group>& lifetime,
    global_search_cache_manager::stats_group& stats,
    std::list<std::pair<std::chrono::system_clock::time_point, std::function<bool()>>>& timer_list,
    global_search_cache_manager::standard_price_default_key key,
    typename global_search_cache_manager::query_standard_price_view_type_traits<void, Value>::default_type&
        default_cache) {
  auto iter_key = default_cache.find(key);
  int32_t group_id = lifetime ? lifetime->group_id : 0;

  do {
    if (iter_key == default_cache.end()) {
      break;
    }

    if (iter_key->second.sort_bound_data &&
        iter_key->second.sort_bound_data->expired_timepoint > logic_server_get_current_tick_context().logical_now()) {
      FWLOGDEBUG("group {} query standard price use normal default cache {}:{}:{} @{}", group_id, key.filter.area_code,
                 key.filter.order_ticket_type, key.filter.trade_market_id,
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
    new_cache->expired_timepoint = logic_server_get_current_tick_context().logical_now();
    new_cache->expired_timepoint +=
        protobuf_to_system_clock(logic_config::me()->get_logic_cfg().trade().market_product_recommend_timeout());

    default_cache[key].sort_bound_data = new_cache;
    ++stats.minute.add_cache_count;
    ++stats.hour.add_cache_count;
    ++stats.day.add_cache_count;
    ++stats.sum.add_cache_count;

    // 定时器删除
    atfw::util::memory::weak_rc_ptr<global_search_cache_manager::query_product_view_cache<void, Value>> watcher =
        new_cache;
    auto owner = &default_cache;
    FWLOGDEBUG("group {} query standard price add normal default cache {}:{}:{} @{}", group_id, key.filter.area_code,
               key.filter.order_ticket_type, key.filter.trade_market_id,
               reinterpret_cast<const void*>(new_cache.get()));

    timer_list.push_back({
        new_cache->expired_timepoint,
        // 这里的owner是个指针，生命周期跟随 lifetime
        [lifetime, watcher, owner, key] {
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

          FWLOGDEBUG("group {} query standard price remove normal default cache {}:{}:{} @{}", inner_group_id,
                     key.filter.area_code, key.filter.order_ticket_type, key.filter.trade_market_id,
                     reinterpret_cast<const void*>(ptr.get()));
          return true;
        },
    });
  }

  return new_cache;
}

template <class Value>
static atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<void, Value>>
mutable_query_standard_price_cache_from_view_set(
    const atfw::util::memory::strong_rc_ptr<global_search_cache_manager::standard_price_query_group>& lifetime,
    global_search_cache_manager::stats_group& stats,
    std::list<std::pair<std::chrono::system_clock::time_point, std::function<bool()>>>& timer_list,
    const global_search_cache_manager::standard_price_view_key& key,
    typename global_search_cache_manager::query_standard_price_view_type_traits<void, Value>::view_type& view_cache) {
  auto iter_key = view_cache.find(key);
  const auto& with_view = key.filter;

  int32_t group_id = lifetime ? lifetime->group_id : 0;
  do {
    if (iter_key == view_cache.end()) {
      break;
    }

    if (!iter_key->second.sort_bound_data) {
      break;
    }

    if (iter_key->second.sort_bound_data->expired_timepoint > logic_server_get_current_tick_context().logical_now()) {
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
    new_cache->expired_timepoint = logic_server_get_current_tick_context().logical_now();
    new_cache->expired_timepoint +=
        protobuf_to_system_clock(logic_config::me()->get_logic_cfg().trade().market_product_recommend_timeout());

    view_cache[key].sort_bound_data = new_cache;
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

    timer_list.push_back({
        new_cache->expired_timepoint,
        // 这里的owner是个指针，生命周期跟随 lifetime
        [lifetime, watcher, owner, key] {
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

          const auto& with_view = key.filter;
          FWLOGDEBUG("group {} query standard price remove view cache {}:{}:{} @{}", inner_group_id,
                     with_view.get_area_code(), static_cast<int32_t>(with_view.get_order_type()),
                     with_view.get_label_view().get_search_rule().trade_market_id(),
                     reinterpret_cast<const void*>(ptr.get()));
          return true;
        },
    });
  }

  return new_cache;
}

template <class Value>
static atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<void, Value>>
mutable_query_standard_price_cache_internal(
    const atfw::util::memory::strong_rc_ptr<global_search_cache_manager::standard_price_query_group>& lifetime,
    global_search_cache_manager::stats_group& stats,
    std::list<std::pair<std::chrono::system_clock::time_point, std::function<bool()>>>& timer_list, int32_t area_code,
    int32_t trade_market_id, int32_t order_ticket_type, atfw::trade::EnTradeStandardPriceSortBy sort_by,
    typename global_search_cache_manager::query_standard_price_view_type_traits<void, Value>::view_type& view_cache,
    typename global_search_cache_manager::query_standard_price_view_type_traits<void, Value>::default_type&
        default_cache,
    const atfw::trade_api::area_product_view_key* with_view) {
  if (nullptr == with_view) {
    global_search_cache_manager::standard_price_default_key key{
        global_search_cache_manager::area_market_order_type_product_key{area_code, trade_market_id, order_ticket_type},
        sort_by};

    return mutable_query_standard_price_cache_from_default_set<Value>(lifetime, stats, timer_list, key, default_cache);
  }
  return mutable_query_standard_price_cache_from_view_set<Value>(lifetime, stats, timer_list, {*with_view, sort_by},
                                                                 view_cache);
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
  }
  auto iter_key = iter_group->second->hot_sale_view.find(*with_view);
  if (iter_key == iter_group->second->hot_sale_view.end()) {
    return nullptr;
  }

  return select_query_product_cache(iter_key->second, search_bound);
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
    int64_t prefetch_count = group_cache.search_fetch_request->query().hot_sale_rule().count();
    prefetch_count = scale_search_count(prefetch_count, 1, average_prefect_group_count, true);
    int64_t recommend_product_max_prefetch_count_per_group =
        get_search_config().recommend_product_max_prefetch_count_per_group();
    if (recommend_product_max_prefetch_count_per_group > 0 &&
        prefetch_count > recommend_product_max_prefetch_count_per_group) {
      prefetch_count = recommend_product_max_prefetch_count_per_group;
    }
    int64_t recommend_product_min_prefetch_count_per_group =
        get_search_config().recommend_product_min_prefetch_count_per_group();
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
  group_cache.hot_sale_cache->more_data = result.hot_sale_result().more_info();
  group_cache.hot_sale_cache->loaded = true;

  for (auto& hot_sale : *result.mutable_hot_sale_result()->mutable_info()) {
    atfw::trade_api::product_index_hot_sale_key key = atfw::trade_api::product_index_hot_sale_key::min();
    assign_query_product_key(key, hot_sale.extra_info());

    protobuf_copy_message(group_cache.hot_sale_cache->response->index_data[key], hot_sale);
  }
}

atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache<
    atfw::trade_api::product_index_custom_index_key, global_query_product_view_data_custom_index>>
global_search_cache_manager::select_query_product_cache_custom_index(
    int32_t group_id, int32_t area_code, int32_t trade_market_id, int32_t order_ticket_type,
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

    auto iter_key = iter_group->second->custom_index_default.find(key);
    if (iter_key == iter_group->second->custom_index_default.end()) {
      return nullptr;
    }

    return select_query_product_cache(iter_key->second, search_bound);
  }
  auto iter_key = iter_group->second->custom_index_view.find(*with_view);
  if (iter_key == iter_group->second->custom_index_view.end()) {
    return nullptr;
  }
  return select_query_product_cache(iter_key->second, search_bound);
}

atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_product_view_cache_custom_index>
global_search_cache_manager::mutable_query_product_cache_custom_index(
    int32_t group_id, int32_t area_code, int32_t trade_market_id, int32_t order_ticket_type,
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
      search_bound, group_data_ptr->custom_index_view, group_data_ptr->custom_index_default, with_view);
}

void global_search_cache_manager::unpack_query_product_response_custom_index(
    global_query_product_group_cache& group_cache, atfw::trade::DTradeRecommendProductResult& result) {
  for (const auto& page : result.custom_search_result()) {
    if (page.sequence() == 0 || page.sequence() > group_cache.custom_index_rules.size()) {
      continue;
    }
    auto& entry = group_cache.custom_index_rules[static_cast<size_t>(page.sequence() - 1)];
    if (!entry.pending || !entry.cache) {
      continue;
    }

    if (entry.cache->loaded && entry.cache->response && page.more_info() &&
        entry.cache->response->index_data.size() > static_cast<size_t>(page.info_size())) {
      continue;
    }

    if (!entry.cache->response) {
      entry.cache->response = atfw::util::memory::make_strong_rc<global_query_product_view_data_custom_index>();
      if (!entry.cache->response) {
        continue;
      }
    }
    auto& index_data = entry.cache->response->index_data;
    index_data.clear();
    const bool has_single_index = has_single_custom_index(*entry.rule);
    for (const auto& info : page.info()) {
      protobuf_copy_message(index_data[make_product_custom_index_bound(info.extra_info(), has_single_index)], info);
    }
    entry.cache->loaded = true;
    entry.cache->more_data = page.more_info();
  }
}

atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_standard_price_view_cache>
global_search_cache_manager::select_query_standard_price_cache(
    int32_t group_id, int32_t area_code, int32_t trade_market_id, int32_t order_ticket_type,
    atfw::trade::EnTradeStandardPriceSortBy sort_by, const atfw::trade_api::area_product_view_key* with_view) const {
  auto iter_group = standard_price_query_group_cache_.find(group_id);
  if (iter_group == standard_price_query_group_cache_.end()) {
    return nullptr;
  }
  if (!iter_group->second) {
    return nullptr;
  }

  if (nullptr == with_view) {
    const standard_price_default_key key{
        area_market_order_type_product_key{area_code, trade_market_id, order_ticket_type}, sort_by};

    auto iter_key = iter_group->second->standard_price_default.find(key);
    if (iter_key == iter_group->second->standard_price_default.end()) {
      return nullptr;
    }

    return iter_key->second.sort_bound_data;
  }
  auto iter_key = iter_group->second->standard_price_view.find({*with_view, sort_by});
  if (iter_key == iter_group->second->standard_price_view.end()) {
    return nullptr;
  }

  return iter_key->second.sort_bound_data;
}

atfw::util::memory::strong_rc_ptr<global_search_cache_manager::query_standard_price_view_cache>
global_search_cache_manager::mutable_query_standard_price_cache(
    int32_t group_id, int32_t area_code, int32_t trade_market_id, int32_t order_ticket_type,
    atfw::trade::EnTradeStandardPriceSortBy sort_by, const atfw::trade_api::area_product_view_key* with_view) {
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
      order_ticket_type, sort_by, group_data_ptr->standard_price_view, group_data_ptr->standard_price_default,
      with_view);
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

  auto* group_request = group_cache.index_query_request->mutable_query()->add_batch_query_standard_price_rule();
  if (nullptr == group_request) {
    FCTXLOGERROR(ctx, "malloc batch_query_standard_price_rule failed");
    return;
  }
  protobuf_copy_message(*group_request, *query_rule);
  group_request->set_callback_sequence(callback_sequence);

  group_cache.standard_price_cache[callback_sequence] =
      mutable_query_standard_price_cache(group_cache.group_id, group_cache.area_code, group_cache.trade_market_id,
                                         query_rule->order_type(), query_rule->sort_by(), query_view);
}

void global_search_cache_manager::pack_query_standard_price_request_to_search(
    rpc::context& ctx, global_query_standard_price_group_cache& group_cache, int64_t callback_sequence,
    const atfw::trade::DTradeIndexSearchStandardPriceRule* query_rule,
    const atfw::trade_api::area_product_view_key* query_view, int64_t fetch_count) {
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

  auto* one_rule = group_cache.search_query_request->mutable_query()->add_batch_query_standard_price_rule();
  if (nullptr == one_rule) {
    return;
  }

  protobuf_copy_message(*one_rule, *query_rule);
  one_rule->set_callback_sequence(callback_sequence);

  one_rule->set_count(fetch_count);

  group_cache.standard_price_cache[callback_sequence] =
      mutable_query_standard_price_cache(group_cache.group_id, group_cache.area_code, group_cache.trade_market_id,
                                         query_rule->order_type(), query_rule->sort_by(), query_view);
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
    if (!iter_cache->second->response) {
      return;
    }
  } else {
    if (result.has_more() &&
        iter_cache->second->response->index_data.size() > static_cast<size_t>(result.basic_info_size())) {
      return;
    }
    iter_cache->second->response->index_data.clear();
  }

  iter_cache->second->loaded = true;
  iter_cache->second->more_data = result.has_more();

  for (auto& custom_search : *result.mutable_basic_info()) {
    atfw::trade_api::standard_price_index_key key{*iter_rule->second.rule, custom_search};

    protobuf_copy_message(iter_cache->second->response->index_data[key], custom_search);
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

  if (source.has_publish_new_rule() &&
      cache_group.caches[static_cast<uint32_t>(recommend_order_ticket_kind::kPublishNew)]) {
    protobuf_copy_message(*target.mutable_publish_new_rule(), source.publish_new_rule());
    if (count_scale_multi > 0 && count_scale_div > 0 && count_scale_multi > count_scale_div) {
      target.mutable_publish_new_rule()->set_count(
          scale_search_count(target.publish_new_rule().count(), count_scale_multi, count_scale_div, false));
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
      target.mutable_best_selling_amount_rule()->set_count(
          scale_search_count(target.best_selling_amount_rule().count(), count_scale_multi, count_scale_div, false));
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
      target.mutable_best_selling_price_increase_rule()->set_count(scale_search_count(
          target.best_selling_price_increase_rule().count(), count_scale_multi, count_scale_div, false));
    }
    if (cache_group.view_keys[static_cast<uint32_t>(recommend_order_ticket_kind::kBestSellingPriceIncrease)]) {
      protobuf_copy_message(
          *target.mutable_best_selling_price_increase_rule()->mutable_filter_rule(),
          cache_group.view_keys[static_cast<uint32_t>(recommend_order_ticket_kind::kBestSellingPriceIncrease)]
              ->view_key.get_label_view()
              .get_search_rule());
    }
  }

  // Batch
  for (const auto& batch_cache : cache_group.batch) {
    auto* batch_rule = target.add_batch_recommend_score_rule();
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
      batch_rule->mutable_rule()->set_count(
          scale_search_count(batch_rule->rule().count(), count_scale_multi, count_scale_div, false));
    }
    if (batch_cache.second.view_key) {
      protobuf_copy_message(*batch_rule->mutable_rule()->mutable_filter_rule(),
                            batch_cache.second.view_key->view_key.get_label_view().get_search_rule());
    }
  }
}

void global_search_cache_manager::internal_unpack_recommend_rules(
    const atfw::trade::DTradeRecommendOrderTicketResult& result, const recommend_order_ticket_view_group& cache_group) {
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

  for (const auto& batch_result : result.batch_recommend_score_result()) {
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
    const recommend_order_ticket_batch_rule_map& batch_rules, recommend_order_ticket_view_group& cache_group,
    uint64_t seed) {
  bool is_main_slot = atfw::trade_api::is_main_recommend_order_ticket_slot(slot_id);
  // WAIT io task
  rpc::result_code_type::value_type ret = 0;
  std::vector<task_type_trait::task_type> running_tasks;
  running_tasks.reserve(static_cast<uint32_t>(recommend_order_ticket_kind::kMax) + cache_group.batch.size());
  for (const auto& cache : cache_group.caches) {
    if (!cache) {
      continue;
    }

    do {
      if (task_type_trait::empty(cache->io_task)) {
        break;
      }
      if (task_type_trait::is_exiting(cache->io_task)) {
        task_type_trait::reset_task(cache->io_task);
        break;
      }

      // Main slot的IO任务可以抢占
      if (is_main_slot && !cache->io_task_main_slot) {
        break;
      }
      running_tasks.push_back(cache->io_task);
    } while (false);
  }
  for (const auto& batch_cache : cache_group.batch) {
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
  recommend_order_ticket_view_group fetch_group{cache_group.group_id};
  // 同一视图的批量规则共享临时结果，完整回包才写入共享缓存。
  std::unordered_map<recommend_order_ticket_view_cache*,
                     atfw::util::memory::strong_rc_ptr<recommend_order_ticket_view_cache>>
      fetched_caches;
  // 同一请求可能因分组或预取上限拿到短页。只在请求量增大且实际结果不足时补拉。
  const auto can_reuse = [](const recommend_order_ticket_view_cache& cache, int64_t requested, int64_t limit) {
    return cache.loaded && (!cache.more_data || requested <= cache.requested_count ||
                            (cache.response && cache.response->basic_orders.size() >= static_cast<uint64_t>(limit)));
  };
  const auto stage_cache = [&](recommend_order_ticket_view_cache& cache, int64_t requested) {
    auto& fetched = fetched_caches[&cache];
    if (!fetched) {
      fetched = atfw::util::memory::make_strong_rc<recommend_order_ticket_view_cache>();
      if (fetched) {
        fetched->is_zero_page_cache = cache.is_zero_page_cache;
      }
    }
    if (fetched) {
      fetched->requested_count = std::max(fetched->requested_count, requested);
    }
    return fetched;
  };
  std::array<int64_t, static_cast<size_t>(recommend_order_ticket_kind::kMax)> requested_counts{};
  requested_counts[static_cast<size_t>(recommend_order_ticket_kind::kPublishNew)] = rules.publish_new_rule().count();
  requested_counts[static_cast<size_t>(recommend_order_ticket_kind::kBestSellingAmount)] =
      rules.best_selling_amount_rule().count();
  requested_counts[static_cast<size_t>(recommend_order_ticket_kind::kBestSellingPriceIncrease)] =
      rules.best_selling_price_increase_rule().count();
  for (uint32_t i = 0; i < static_cast<uint32_t>(recommend_order_ticket_kind::kMax); ++i) {
    if (!cache_group.caches[i]) {
      continue;
    }

    if (can_reuse(*cache_group.caches[i], requested_counts[i], cache_group.kind_count[i])) {
      continue;
    }
    fetch_group.caches[i] = stage_cache(*cache_group.caches[i], requested_counts[i]);
    if (!fetch_group.caches[i]) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_MALLOC);
    }
    fetch_group.view_keys[i] = cache_group.view_keys[i];
    LOCAL_DEBUG_LOG("SEARCH_CACHE need_fetch true kind {} loaded {} more_data {}", i, cache_group.caches[i]->loaded,
                    cache_group.caches[i]->more_data);
  }
  for (const auto& batch_cache : cache_group.batch) {
    if (!batch_cache.second.caches) {
      continue;
    }

    const auto requested = batch_rules.at(batch_cache.first)->rule().count();
    if (can_reuse(*batch_cache.second.caches, requested, batch_cache.second.count)) {
      continue;
    }

    auto& fetch_batch_cache = fetch_group.batch[batch_cache.first];
    fetch_batch_cache.caches = stage_cache(*batch_cache.second.caches, requested);
    if (!fetch_batch_cache.caches) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_MALLOC);
    }
    fetch_batch_cache.view_key = batch_cache.second.view_key;
    LOCAL_DEBUG_LOG("SEARCH_CACHE need_fetch true");
  }

  if (fetched_caches.empty()) {
    RPC_RETURN_CODE(ret);
  }

  task_type_trait::task_type this_task = task_manager::me()->get_task(ctx.get_task_context().task_id);

  for (const auto& entry : fetched_caches) {
    auto& cache = *entry.first;
    if (is_main_slot || !cache.io_task_main_slot) {
      cache.io_task = this_task;
      cache.io_task_main_slot = is_main_slot;
    }
  }

  if (is_main_slot) {
    LOCAL_DEBUG_LOG("SEARCH_CACHE internal_recommend_order_ticket_order");
    ret = RPC_AWAIT_CODE_RESULT(internal_recommend_order_ticket_order(ctx, rules, batch_rules, fetch_group, seed));
  } else {
    LOCAL_DEBUG_LOG("SEARCH_CACHE internal_recommend_order_ticket_main_slot");
    ret = RPC_AWAIT_CODE_RESULT(
        internal_recommend_order_ticket_main_slot(ctx, ttl, rules, batch_rules, fetch_group, seed));
  }

  const auto finish_fetch = [&](auto& cache, const auto& fetched) {
    if (task_type_trait::get_task_id(cache->io_task) == ctx.get_task_context().task_id) {
      task_type_trait::reset_task(cache->io_task);
      cache->io_task_main_slot = false;
      if (ret >= 0) {
        cache->response = fetched->response;
        cache->requested_count = fetched->requested_count;
        cache->loaded = fetched->loaded;
        cache->more_data = fetched->more_data;
        return;
      }
    }
    cache = fetched;
  };
  for (uint32_t i = 0; i < static_cast<uint32_t>(recommend_order_ticket_kind::kMax); ++i) {
    if (fetch_group.caches[i]) {
      finish_fetch(cache_group.caches[i], fetch_group.caches[i]);
    }
  }
  for (const auto& batch : fetch_group.batch) {
    finish_fetch(cache_group.batch.at(batch.first).caches, batch.second.caches);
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
      rpc::trade_search::unicast::get_recommend_order_ticket(ctx, *server_node, *request_body, *response_body));
  if (ret < 0) {
    RPC_RETURN_CODE(ret);
  }

  if (!response_body->has_result()) {
    RPC_RETURN_CODE(response_body->result_code() < 0 ? response_body->result_code()
                                                     : PROJECT_NAMESPACE_ID::err::EN_SYS_PACK);
  }
  internal_unpack_recommend_rules(response_body->result(), cache_group);
  RPC_RETURN_CODE(response_body->result_code());
}

rpc::result_code_type global_search_cache_manager::internal_recommend_order_ticket_order(
    rpc::context& ctx, const atfw::trade::DTradeRecommendOrderTicketRule& rules,
    const recommend_order_ticket_batch_rule_map& batch_rules, const recommend_order_ticket_view_group& cache_group,
    uint64_t seed) {
  size_t group_size = get_recommend_order_ticket_order_group_size(cache_group.group_id);

  const auto& search_configure = get_search_config();
  const int32_t recommend_count_max_multiplier_permille =
      std::max(kPermilleBase, search_configure.recommend_count_max_multiplier_permille());
  const int32_t count_scale_multi = (recommend_count_max_multiplier_permille / kPermilleBase) +
                                    (recommend_count_max_multiplier_permille % kPermilleBase != 0 ? 1 : 0);
  const int32_t count_scale_div = group_size > 0 ? static_cast<int32_t>(group_size) : 1;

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

  int32_t ret = server_nodes.empty() || server_nodes.size() != group_size
                    ? PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE
                    : 0;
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
    int32_t res = RPC_AWAIT_CODE_RESULT(rpc::trade_order::unicast::get_recommend_order_ticket(
        ctx, *server_nodes[i], *order_recommend_requests[i], *order_recommend_responses[i], false, &await_option));
    if (res < 0) {
      FCTXLOGERROR(ctx,
                   "recomend order {},{},{}(group id: {}, seed: {}) failed when call "
                   "rpc::trade_order::unicast::get_recommend_order_ticket to "
                   "{}({}),result: {}({})",
                   rules.area_code(), rules.order_ticket_type(), rules.trade_market_id(), cache_group.group_id, seed,
                   server_nodes[i]->get_discovery_info().id(), server_nodes[i]->get_discovery_info().name(), res,
                   protobuf_mini_dumper_get_error_msg(res));
      if (ret >= 0) {
        ret = res;
      }
    } else {
      rpc_waiters.insert(await_option);
    }
  }

#if defined(PROJECT_TRADE_DEBUG_VERBOSE) && PROJECT_TRADE_DEBUG_VERBOSE
  FCTXLOGINFO(ctx, "recomend order {},{},{}(group id: {}, seed: {}) recommend order tickets from {} tradesvr-order(s)",
              rules.area_code(), rules.order_ticket_type(), rules.trade_market_id(), cache_group.group_id, seed,
              rpc_waiters.size());
#endif

  if (rpc_waiters.empty()) {
    RPC_RETURN_CODE(ret);
  }
  const auto wait_result = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, rpc_waiters, received_message));
  if (ret >= 0 && wait_result < 0) {
    ret = wait_result;
  }
  rpc::context::message_holder<atfw::trade::SSTradeOrderGetRecommendOrderTicketRsp> shared_response_body{ctx};
  size_t used_response_message_idx = 0;
  for (auto& ss_msg : received_message) {
    if (ss_msg.second.head().error_code() < 0) {
      if (ret >= 0) {
        ret = ss_msg.second.head().error_code();
      }
      continue;
    }
    atfw::trade::SSTradeOrderGetRecommendOrderTicketRsp* response_body = nullptr;
    if (used_response_message_idx < order_recommend_responses.size()) {
      response_body = order_recommend_responses[used_response_message_idx++];
    } else {
      response_body = &(*shared_response_body);
      response_body->Clear();
    }
    if (rpc::trade_order::packer::unpack_get_recommend_order_ticket(ss_msg.second.body_bin(), *response_body) &&
        response_body->has_result()) {
      internal_unpack_recommend_rules(response_body->result(), cache_group);
    } else {
      FCTXLOGDEBUG(ctx, "Order recommendation got invalid response from {}({:#x}), sequence={}",
                   ss_msg.second.head().node_name(), ss_msg.second.head().node_id(), ss_msg.first);
      if (ret >= 0) {
        ret = PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
      }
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

  int64_t count_limit = query_rule.count();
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
    combine_existed_cache->existed_groups[group_cache.group_id].select_cache_hot_sale = std::move(use_cache);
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

  auto iter_begin = index_data.upper_bound(search_bound);

  if (!ignore_more_data) {
    int64_t offset = 0;
    for (auto iter = iter_begin; iter != index_data.begin(); --iter) {
      ++offset;
    }

    if (static_cast<int64_t>(index_data.size()) - offset < count_limit && use_cache->more_data) {
      RPC_RETURN_CODE(0);
    }
  }

  if (group_cache.search_fetch_response == nullptr) {
    group_cache.search_fetch_response = ctx.create<atfw::trade::SSTradeSearchQueryProductByGroupRsp::GroupResult>();
  }
  if (nullptr == group_cache.search_fetch_response) {
    RPC_RETURN_CODE(0);
  }

  group_cache.search_fetch_response->set_group_id(group_cache.group_id);
  auto* result = group_cache.search_fetch_response->mutable_result();
  if (nullptr == result) {
    RPC_RETURN_CODE(0);
  }

  // 保留成功加载的空末页，便于上游区分空结果与未加载的分组。
  auto& page = *result->mutable_hot_sale_result();
  for (; iter_begin != index_data.end() && page.info_size() < count_limit; ++iter_begin) {
    protobuf_copy_message(*page.add_info(), iter_begin->second);
  }
  if (iter_begin != index_data.end() || use_cache->more_data) {
    page.set_more_info(true);
  }

  RPC_RETURN_CODE(0);
}

rpc::result_code_type global_search_cache_manager::internal_fetch_standard_price_query_cache(
    rpc::context& ctx, global_query_standard_price_group_cache& group_cache,
    const atfw::trade::DTradeIndexSearchStandardPriceRule& query_rule, bool from_main_slot,
    atfw::util::memory::strong_rc_ptr<query_standard_price_view_cache> use_cache,
    global_query_standard_price_combine_existed_cache* combine_existed_cache) {
  // 标准价搜索请求暂无翻页功能

  int64_t count_limit = query_rule.count();
  global_query_standard_price_group_cache::one_rule_data& rule_data =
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
                                          query_rule.order_type(), query_rule.sort_by(), rule_data.view.get());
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

  const auto& prices = use_cache->response->index_data;
  auto iter = prices.begin();
  for (; iter != prices.end() && rule_data.result->basic_info_size() < count_limit; ++iter) {
    protobuf_copy_message(*rule_data.result->add_basic_info(), iter->second);
  }
  rule_data.result->set_has_more(use_cache->more_data || iter != prices.end());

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
  std::vector<task_type_trait::task_type> pending_to_wait_io_tasks;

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
    global_search_cache_manager_internal_utility::select_custom_index_caches(ctx, *this, group_cache, query, false,
                                                                             pending_to_wait_io_tasks);
  }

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
  rpc::context::message_holder<atfw::trade::SSTradeSearchQueryProductByGroupReq> rpc_req_body{ctx};
  rpc::context::message_holder<atfw::trade::SSTradeSearchQueryProductByGroupRsp> rpc_rsp_body{ctx};
  rpc_req_body->set_slot_id(search_slot_id);
  rpc_req_body->set_ttl(0);

  const auto group_count = index_group_range.second - index_group_range.first + 1;
  combine_existed_caches_hot_sale(ctx, query, combine_existed_cache, /*allow_short_prefetch=*/true);

  // 缓存无数据则从index服务拉取
  for (auto& group_cache : group_caches) {
    auto& existed_group_cache = combine_existed_cache.existed_groups[group_cache.first];

    // 热销缓存
    if (group_cache.second.hot_sale_query_rule != nullptr && group_cache.second.hot_sale_query_rule->count() > 0) {
      if (!existed_group_cache.select_cache_hot_sale) {
        pack_query_product_request_to_search_hot_sale(ctx, group_cache.second, group_count);
      } else {
        group_cache.second.hot_sale_cache = existed_group_cache.select_cache_hot_sale;
      }
    }
    global_search_cache_manager_internal_utility::pack_custom_index_requests(ctx, *this, group_cache.second, false);

    if (nullptr == group_cache.second.search_fetch_request) {
      continue;
    }

    int result = initialize_query_product_request_to_search(ctx, *rpc_req_body, *rpc_rsp_body, group_cache.second);
    if (result < 0) {
      FWLOGERROR("SEARCH initialize query product request to index failed, result: {}({})", result,
                 protobuf_mini_dumper_get_error_msg(result));
      RPC_RETURN_CODE(result);
    }
  }

  if (rpc_req_body->group_query_size() > 0) {
    if (search_slot_id <= 0) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
    }
    auto server_node = atfw::trade_api::get_server_node_of_search_slot(first_area_code, search_slot_id);
    if (!server_node) {
      FCTXLOGERROR(ctx, "Trade search server node for area_code {}, slot {} not found", first_area_code,
                   search_slot_id);
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
    }
    // 设置 io_task
    task_type_trait::task_type task_inst = task_manager::me()->get_task(ctx.get_task_context().task_id);
    if (!task_type_trait::empty(task_inst)) {
      setup_io_task(task_inst, group_caches, false);
      // FWLOGWARNING("IO_TASK {} setup_io_task done", ctx.get_task_context().task_id);
    }

    // FWLOGWARNING("IO_TASK {} rpc::trade_search::unicast::query_product", ctx.get_task_context().task_id);
    int32_t res = RPC_AWAIT_CODE_RESULT(
        rpc::trade_search::unicast::query_product(ctx, *server_node, *rpc_req_body, *rpc_rsp_body));

    // 重置 io_task
    if (!task_type_trait::empty(task_inst)) {
      clear_io_task(task_inst, group_caches);
      // FWLOGWARNING("IO_TASK {} clear_io_task", ctx.get_task_context().task_id);
    }
    if (res < 0) {
      FCTXLOGERROR(
          ctx,
          "query_product {},{} failed when call rpc::trade_search::unicast::query_product to {}({}), result: {}({})",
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

    if (group_result.result().has_hot_sale_result()) {
      unpack_query_product_response_hot_sale(iter_group->second, *group_result.mutable_result());
    }
    unpack_query_product_response_custom_index(iter_group->second, *group_result.mutable_result());
  }

  for (auto& group : group_caches) {
    if (!group.second.hot_sale_cache) {
      continue;
    }
    int result = RPC_AWAIT_CODE_RESULT(internal_fetch_product_query_cache_hot_sale(
        ctx, group.second, query.hot_sale_rule(), false, group.second.hot_sale_cache));
    if (result < 0) {
      FCTXLOGERROR(ctx, "Fetch hot sale cache failed, result: {}({})", result,
                   protobuf_mini_dumper_get_error_msg(result));
      continue;
    }
    if (group.second.search_fetch_response != nullptr &&
        group.second.search_fetch_response->result().has_hot_sale_result()) {
      const auto& page = group.second.search_fetch_response->result().hot_sale_result();
      auto& merged = *response_result.mutable_hot_sale_result();
      for (const auto& info : page.info()) {
        protobuf_copy_message(*merged.add_info(), info);
      }
      merged.set_more_info(merged.more_info() || page.more_info());
    }
  }
  if (response_result.has_hot_sale_result()) {
    auto& page = *response_result.mutable_hot_sale_result();
    if (sort_query_product_hot_sale(*page.mutable_info(), true, 0)) {
      page.set_more_info(true);
    }
  }

  for (int index = 0; index < query.custom_search_rule_size(); ++index) {
    const auto& rule = query.custom_search_rule(index);
    if (rule.count() <= 0) {
      continue;
    }
    auto& page = *response_result.add_custom_search_result();
    page.set_sequence(rule.sequence());
    if (rule.has_private_data()) {
      protobuf_copy_message(*page.mutable_private_data(), rule.private_data());
    }
    for (const auto& group : group_caches) {
      if (static_cast<size_t>(index) < group.second.custom_index_rules.size()) {
        global_search_cache_manager_internal_utility::append_custom_index_page(
            group.second.custom_index_rules[static_cast<size_t>(index)], page);
      }
    }
    if (sort_query_product_custom_search(page, get_custom_index_count(rule), has_single_custom_index(rule))) {
      page.set_more_info(true);
    }
  }

  RPC_RETURN_CODE(rpc_rsp_body->result_code());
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
  std::vector<task_type_trait::task_type> pending_to_wait_io_tasks;

  // 先从缓存拉取
  for (const auto& group_query : request_body.group_query()) {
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
    global_search_cache_manager_internal_utility::select_custom_index_caches(
        ctx, *this, group_cache, group_query.query(), false, pending_to_wait_io_tasks);
  }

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
  rpc::context::message_holder<atfw::trade::SSTradeSearchQueryProductByGroupReq> rpc_req_body{ctx};
  rpc::context::message_holder<atfw::trade::SSTradeSearchQueryProductByGroupRsp> rpc_rsp_body{ctx};
  rpc_req_body->set_slot_id(search_slot_id);
  rpc_req_body->set_ttl(request_body.ttl() + 1);

  // 每个group的请求是一样的，所以选第一个即可
  if (!request_body.group_query().empty()) {
    combine_existed_caches_hot_sale(ctx, request_body.group_query(0).query(), combine_existed_cache);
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
    global_search_cache_manager_internal_utility::pack_custom_index_requests(ctx, *this, group_cache.second, false);

    // 如果需要发送数据，则分配slot
    if (nullptr == group_cache.second.search_fetch_request) {
      continue;
    }
    int result = initialize_query_product_request_to_search(ctx, *rpc_req_body, *rpc_rsp_body, group_cache.second);
    if (result < 0) {
      FWLOGERROR("initialize query product request to index failed, result: {}({})", result,
                 protobuf_mini_dumper_get_error_msg(result));
      RPC_RETURN_CODE(result);
    }
  }

  if (rpc_req_body->group_query_size() > 0) {
    if (search_slot_id <= 0) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
    }
    auto server_node = atfw::trade_api::get_server_node_of_search_slot(first_area_code, search_slot_id);
    if (!server_node) {
      FCTXLOGERROR(ctx, "Trade search server node for area_code {}, slot {} not found", first_area_code,
                   search_slot_id);
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
    }
    // 设置 io_task
    task_type_trait::task_type task_inst = task_manager::me()->get_task(ctx.get_task_context().task_id);
    if (!task_type_trait::empty(task_inst)) {
      setup_io_task(task_inst, group_caches, false);
    }

    int32_t res = RPC_AWAIT_CODE_RESULT(
        rpc::trade_search::unicast::query_product(ctx, *server_node, *rpc_req_body, *rpc_rsp_body));

    // 重置 io_task
    if (!task_type_trait::empty(task_inst)) {
      clear_io_task(task_inst, group_caches);
    }
    if (res < 0) {
      FCTXLOGERROR(
          ctx,
          "query_product {},{} failed when call rpc::trade_search::unicast::query_product to {}({}), result: {}({})",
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

    if (group_result.result().has_hot_sale_result()) {
      unpack_query_product_response_hot_sale(iter_group->second, *group_result.mutable_result());
    }
    unpack_query_product_response_custom_index(iter_group->second, *group_result.mutable_result());
  }

  // 数据可能来自老缓存，所以先提取再move
  for (const auto& group_query : request_body.group_query()) {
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

    if (iter_group->second.search_fetch_response != nullptr) {
      protobuf_move_message(*group_result.mutable_result(),
                            std::move(*iter_group->second.search_fetch_response->mutable_result()));
    }
    global_search_cache_manager_internal_utility::append_group_custom_index_response(iter_group->second,
                                                                                     *group_result.mutable_result());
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
  std::vector<task_type_trait::task_type> pending_to_wait_io_tasks;
  std::pair<int32_t, int32_t> index_group_range = atfw::trade_api::get_index_group_id_range();
  // 先从缓存拉取
  for (const auto& group_query : request_body.group_query()) {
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
    global_search_cache_manager_internal_utility::select_custom_index_caches(
        ctx, *this, group_cache, group_query.query(), true, pending_to_wait_io_tasks);
  }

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
    combine_existed_caches_hot_sale(ctx, request_body.group_query(0).query(), combine_existed_cache);
  }
  // 缓存无数据则从index服务拉取
  int32_t ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;
  for (auto& group_cache : group_caches) {
    auto& existed_group_cache = combine_existed_cache.existed_groups[group_cache.first];

    if (group_cache.second.hot_sale_query_rule != nullptr && group_cache.second.hot_sale_query_rule->count() > 0) {
      if (!existed_group_cache.select_cache_hot_sale) {
        pack_query_product_request_to_index_hot_sale(ctx, group_cache.second);
      } else {
        group_cache.second.hot_sale_cache = existed_group_cache.select_cache_hot_sale;
      }
    }
    global_search_cache_manager_internal_utility::pack_custom_index_requests(ctx, *this, group_cache.second, true);

    // 如果需要发送数据，则分配slot
    if (nullptr == group_cache.second.index_fetch_request) {
      continue;
    }
    int result = RPC_AWAIT_CODE_RESULT(initialize_query_product_request_to_index(ctx, rpc_waiters, group_cache.second));
    if (result < 0) {
      FWLOGERROR("initialize query product request to index failed, result: {}({})", result,
                 protobuf_mini_dumper_get_error_msg(result));
      if (ret >= 0) {
        ret = result;
      }
    }
  }

  if (!rpc_waiters.empty()) {
    // 设置 io_task
    task_type_trait::task_type task_inst = task_manager::me()->get_task(ctx.get_task_context().task_id);
    if (!task_type_trait::empty(task_inst)) {
      setup_io_task(task_inst, group_caches, true);
    }

    const auto wait_result = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, rpc_waiters, received_message));

    // 重置 io_task
    if (!task_type_trait::empty(task_inst)) {
      clear_io_task(task_inst, group_caches);
    }

    if (wait_result < 0) {
      FCTXLOGDEBUG(
          ctx, "Trade query product as main got response failed, expect {} responses, real got {}, result: {}({})",
          rpc_waiters.size(), received_message.size(), wait_result, protobuf_mini_dumper_get_error_msg(wait_result));
      if (ret >= 0) {
        ret = wait_result;
      }
    }
  }

  for (auto& ss_msg : received_message) {
    if (ss_msg.second.head().error_code() < 0) {
      if (ret >= 0) {
        ret = ss_msg.second.head().error_code();
      }
      continue;
    }

    rpc::context::message_holder<atfw::trade::SSTradeConditionIndexRsp> rpc_response_body{ctx};
    if (ss_msg.second.body_bin().empty() ||
        !rpc::trade_index::packer::unpack_condition_index(ss_msg.second.body_bin(), *rpc_response_body)) {
      FCTXLOGDEBUG(ctx, "Trade condition index got invalid response from: {:#x}, sequence={}",
                   ss_msg.second.head().node_id(), ss_msg.first);
      if (ret >= 0) {
        ret = PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
      }
      continue;
    }

    if (rpc_response_body->result_code() < 0) {
      if (ret >= 0) {
        ret = rpc_response_body->result_code();
      }
      continue;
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

    if (rpc_response_body->search_result().has_hot_sale_result()) {
      unpack_query_product_response_hot_sale(iter_group->second, *rpc_response_body->mutable_search_result());
    }
    unpack_query_product_response_custom_index(iter_group->second, *rpc_response_body->mutable_search_result());
  }

  for (const auto& group_query : request_body.group_query()) {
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

    if (iter_group->second.search_fetch_response != nullptr) {
      protobuf_move_message(*group_result.mutable_result(),
                            std::move(*iter_group->second.search_fetch_response->mutable_result()));
    }
    global_search_cache_manager_internal_utility::append_group_custom_index_response(iter_group->second,
                                                                                     *group_result.mutable_result());
  }

  RPC_RETURN_CODE(ret);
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

    // 拉取标准价缓存
    for (const auto& standard_price_rule : request_body.query().batch_query_standard_price_rule()) {
      int result = RPC_AWAIT_CODE_RESULT(internal_fetch_standard_price_query_cache(
          ctx, group_cache, standard_price_rule, false, nullptr, &combine_existed_cache));
      if (result < 0) {
        FWLOGERROR("Fetch query cache failed, result: {}({})", result, protobuf_mini_dumper_get_error_msg(result));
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
                   "Trade await io_task for standard price failed, expect {} responses, real got {}, "
                   "result: {}({})",
                   pending_to_wait_io_tasks.size(), get_ready_task_count(pending_to_wait_io_tasks), result,
                   protobuf_mini_dumper_get_error_msg(result));
      RPC_RETURN_CODE(result);
    }
  }

  // 准备跨节点请求数据
  rpc::context::message_holder<atfw::trade::SSTradeQueryStandardPriceByGroupReq> rpc_req_body{ctx};
  rpc::context::message_holder<atfw::trade::SSTradeQueryStandardPriceByGroupRsp> rpc_rsp_body{ctx};
  rpc_req_body->set_slot_id(search_slot_id);
  rpc_req_body->set_ttl(0);

  // 缓存无数据则从index服务拉取
  for (auto& group_cache : group_caches) {
    auto& existed_group_cache = combine_existed_cache.existed_groups[group_cache.first];

    // 标准价缓存
    for (auto& standard_price_rule : group_cache.second.query_standard_price_rule) {
      if (nullptr == standard_price_rule.second.rule) {
        continue;
      }
      if (standard_price_rule.second.rule->count() <= 0) {
        continue;
      }

      auto& existed_standard_price_cache = existed_group_cache.select_cache_standard_price[standard_price_rule.first];
      const auto fetch_count = get_standard_price_prefetch_count(standard_price_rule.second.rule->count());
      if (!can_reuse_standard_price_cache(existed_standard_price_cache, fetch_count)) {
        pack_query_standard_price_request_to_search(ctx, group_cache.second, standard_price_rule.first,
                                                    standard_price_rule.second.rule,
                                                    standard_price_rule.second.view.get(), fetch_count);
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
      RPC_RETURN_CODE(result);
    }
  }

  if (rpc_req_body->group_query_size() > 0) {
    if (search_slot_id <= 0) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
    }
    auto server_node = atfw::trade_api::get_server_node_of_search_slot(first_area_code, search_slot_id);
    if (!server_node) {
      FWLOGERROR("SEARCH Trade search server node for area_code {}, slot {} not found", first_area_code,
                 search_slot_id);
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
    }
    // 设置 io_task
    task_type_trait::task_type task_inst = task_manager::me()->get_task(ctx.get_task_context().task_id);
    if (!task_type_trait::empty(task_inst)) {
      setup_io_task(task_inst, group_caches, false);
      // FWLOGWARNING("IO_TASK {} setup_io_task done", ctx.get_task_context().task_id);
    }

    int32_t res = RPC_AWAIT_CODE_RESULT(
        rpc::trade_search::unicast::query_standard_price_by_group(ctx, *server_node, *rpc_req_body, *rpc_rsp_body));

    // 重置 io_task
    if (!task_type_trait::empty(task_inst)) {
      clear_io_task(task_inst, group_caches);
      // FWLOGWARNING("IO_TASK {} clear_io_task", ctx.get_task_context().task_id);
    }
    if (res < 0) {
      FCTXLOGERROR(
          ctx,
          "query_product {},{} failed when call rpc::trade_search::unicast::query_standard_price_by_group to {}({}), "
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

    // 标准价缓存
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

    // 标准价缓存
    if (!iter_group->second.standard_price_cache.empty()) {
      RPC_AWAIT_IGNORE_VOID(global_search_cache_manager_internal_utility::internal_fetch_standard_price_query_cache(
          ctx, *this, iter_group->second, false));
    }

    // 移入真正的回包
    for (auto& qeury_rule : iter_group->second.query_standard_price_rule) {
      if (nullptr == qeury_rule.second.result) {
        continue;
      }

      const auto& page = *qeury_rule.second.result;
      if (page.has_more() && !page.basic_info().empty()) {
        const atfw::trade_api::standard_price_index_key bound{page, page.basic_info(page.basic_info_size() - 1)};
        auto inserted = combine_existed_cache.limit_max_bound_standard_price.emplace(page.callback_sequence(), bound);
        if (!inserted.second && bound < inserted.first->second) {
          inserted.first->second = bound;
        }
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

  RPC_RETURN_CODE(rpc_rsp_body->result_code());
}

rpc::result_code_type global_search_cache_manager::internal_query_standard_price_as_main(
    rpc::context& ctx, const atfw::trade::SSTradeQueryStandardPriceByGroupReq& request_body,
    atfw::trade::SSTradeQueryStandardPriceByGroupRsp& response_body) {
  int32_t ret = 0;
  atfw::memory::stl::unordered_map<int32_t, global_query_standard_price_group_cache> group_caches;
  global_query_standard_price_combine_existed_cache combine_existed_cache;
  std::unordered_set<dispatcher_await_options> rpc_waiters;
  std::unordered_map<uint64_t, atframework::SSMsg> received_message;

  group_caches.reserve(static_cast<size_t>(request_body.group_query_size()));
  rpc_waiters.reserve(static_cast<size_t>(request_body.group_query_size()));
  received_message.reserve(static_cast<size_t>(request_body.group_query_size()));

  std::pair<int32_t, int32_t> index_group_range = atfw::trade_api::get_index_group_id_range();
  // 先从缓存拉取
  for (const auto& group_query : request_body.group_query()) {
    if (group_query.group_id() < index_group_range.first || group_query.group_id() > index_group_range.second) {
      continue;
    }

    global_query_standard_price_group_cache& group_cache = group_caches[group_query.group_id()];
    group_cache.group_id = group_query.group_id();
    group_cache.area_code = group_query.query().area_code();
    group_cache.trade_market_id = group_query.query().trade_market_id();

    // 拉取标准价缓存
    for (const auto& standard_price_rule : group_query.query().batch_query_standard_price_rule()) {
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

  // 缓存无数据则从index服务拉取
  for (auto& group_cache : group_caches) {
    auto& existed_group_cache = combine_existed_cache.existed_groups[group_cache.first];

    // 标准价缓存
    for (auto& standard_price_rule : group_cache.second.query_standard_price_rule) {
      if (nullptr == standard_price_rule.second.rule) {
        continue;
      }
      if (standard_price_rule.second.rule->count() <= 0) {
        continue;
      }

      auto& existed_standard_price_cache = existed_group_cache.select_cache_standard_price[standard_price_rule.first];
      if (!can_reuse_standard_price_cache(existed_standard_price_cache, standard_price_rule.second.rule->count())) {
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
      FWLOGERROR("initialize query standard price request to index failed, result: {}({})", result,
                 protobuf_mini_dumper_get_error_msg(result));
      if (ret >= 0) {
        ret = result;
      }
    }
  }

  if (!rpc_waiters.empty()) {
    // 设置 io_task
    task_type_trait::task_type task_inst = task_manager::me()->get_task(ctx.get_task_context().task_id);
    if (!task_type_trait::empty(task_inst)) {
      setup_io_task(task_inst, group_caches, true);
    }

    const auto wait_result = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, rpc_waiters, received_message));

    // 重置 io_task
    if (!task_type_trait::empty(task_inst)) {
      clear_io_task(task_inst, group_caches);
    }

    if (wait_result < 0) {
      FCTXLOGDEBUG(
          ctx, "Trade query standard price got response failed, expect {} responses, real got {}, result: {}({})",
          rpc_waiters.size(), received_message.size(), wait_result, protobuf_mini_dumper_get_error_msg(wait_result));
      RPC_RETURN_CODE(ret < 0 ? ret : wait_result);
    }
  }

  for (auto& ss_msg : received_message) {
    if (ss_msg.second.head().error_code() < 0) {
      if (ret >= 0) {
        ret = ss_msg.second.head().error_code();
      }
      continue;
    }
    rpc::context::message_holder<atfw::trade::SSTradeIndexQueryStandardPriceRsp> rpc_response_body{ctx};
    if (ss_msg.second.body_bin().empty() ||
        !rpc::trade_index::packer::unpack_query_standard_price(ss_msg.second.body_bin(), *rpc_response_body)) {
      FCTXLOGDEBUG(ctx, "Trade standard price got invalid response from: {:#x}, sequence={}",
                   ss_msg.second.head().node_id(), ss_msg.first);
      if (ret >= 0) {
        ret = PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
      }
      continue;
    }

    if (rpc_response_body->result_code() < 0) {
      if (ret >= 0) {
        ret = rpc_response_body->result_code();
      }
      continue;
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

    // 标准价缓存
    if (rpc_response_body->result().query_standard_price_result_size() > 0) {
      for (auto& standard_price_result : *rpc_response_body->mutable_result()->mutable_query_standard_price_result()) {
        unpack_query_standard_price_response(iter_group->second, standard_price_result);
      }
    }
  }

  // 提取缓存到回包中
  for (const auto& group_query : request_body.group_query()) {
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

    // 标准价缓存
    if (!iter_group->second.standard_price_cache.empty()) {
      RPC_AWAIT_IGNORE_VOID(global_search_cache_manager_internal_utility::internal_fetch_standard_price_query_cache(
          ctx, *this, iter_group->second, true));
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

  RPC_RETURN_CODE(ret);
}

rpc::result_code_type global_search_cache_manager::internal_search_query(
    rpc::context& ctx, const area_product_view_key_with_group& view_key, int64_t count, int32_t slot_id, int32_t ttl,
    atfw::util::memory::strong_rc_ptr<search_index_view_cache>& index_cache, uint64_t seed, bool readonly) {
  const bool is_main_slot = atfw::trade_api::is_main_search_view_index_slot(slot_id);
  const auto max_count = get_search_config().search_max_count();
  // 主分片按单页上限回包，副本用相同上限判断缓存数量。
  if (!is_main_slot && max_count > 0) {
    count = std::min(count, max_count);
  }

  index_cache.reset();
  do {
    // 不更新视图索引，超时了要及时清理
    auto cache_iter = lru_cache_search_.find(view_key, false);
    if (cache_iter == lru_cache_search_.end()) {
      break;
    }

    if (!cache_iter->second || cache_iter->second->expired_timepoint <= ctx.logical_now()) {
      erase_search_view_price_bound(view_key_bound_, view_key);
      lru_cache_search_.erase(cache_iter);
      ++stats_search_.minute.remove_cache_count;
      ++stats_search_.hour.remove_cache_count;
      ++stats_search_.day.remove_cache_count;
      ++stats_search_.sum.remove_cache_count;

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
      view_key_bound_[make_search_view_group_key(view_key)].sort_bound_data.insert(
          {make_search_view_price_bound_key(view_key), view_key});
      lru_cache_search_.insert_key_value(view_key, index_cache);
      index_cache->more_data = false;

      std::chrono::system_clock::time_point cache_timeout = ctx.logical_now();
      cache_timeout += protobuf_to_system_clock(logic_config::me()->get_logic_cfg().trade().search_cache_timeout());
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
    if (cached_response.orders.size() >= static_cast<uint64_t>(count) || !index_cache->more_data) {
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
    slot_id = atfw::trade_search::get_random_slot_id(view_key.view_key.get_label_view().get_search_rule());
  }

  if (slot_id <= 0) {
    FCTXLOGERROR(ctx, "search order {},{}(group id: {}, seed: {}) => {} failed, can not find available slot",
                 view_key.view_key.get_area_code(), static_cast<int32_t>(view_key.view_key.get_order_type()),
                 view_key.group_id, seed,
                 protobuf_mini_dumper_get_readable(view_key.view_key.get_label_view().get_search_rule()));
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
  }

  auto fetched_page = atfw::util::memory::make_strong_rc<search_index_view_cache>();
  if (!fetched_page) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_MALLOC);
  }
  if (index_cache) {
    index_cache->io_task = task_manager::me()->get_task(ctx.get_task_context().task_id);
    index_cache->io_task_main_slot = is_main_slot;
  }

  rpc::result_code_type::value_type res = 0;
  if (is_main_slot) {
    res = RPC_AWAIT_CODE_RESULT(internal_search_query_order(ctx, fetched_page, view_key, count, seed));
  } else {
    res = RPC_AWAIT_CODE_RESULT(internal_search_query_main_slot(ctx, fetched_page, view_key, count, ttl, seed));
  }

  // 只有完整结果才能供后续请求复用。被主槽抢占的回包只交给当前请求。
  if (index_cache && task_type_trait::get_task_id(index_cache->io_task) == ctx.get_task_context().task_id) {
    task_type_trait::reset_task(index_cache->io_task);
    index_cache->io_task_main_slot = false;
    if (res >= 0) {
      index_cache->response = std::move(fetched_page->response);
      index_cache->more_data = fetched_page->more_data;
      RPC_RETURN_CODE(res);
    }
  }

  index_cache = std::move(fetched_page);
  RPC_RETURN_CODE(res);
}

rpc::result_code_type global_search_cache_manager::internal_search_query_main_slot(
    rpc::context& ctx, atfw::util::memory::strong_rc_ptr<search_index_view_cache> index_cache,
    const area_product_view_key_with_group& view_key, int64_t count, int32_t ttl, uint64_t seed) {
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
  request_body->set_sort_by(atfw::trade::EN_TRADE_SEARCH_SORT_BY_PRICE);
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
      RPC_AWAIT_CODE_RESULT(rpc::trade_search::unicast::query(ctx, *server_node, *request_body, *response_body));
  if (ret < 0) {
    RPC_RETURN_CODE(ret);
  }

  if (!index_cache->response) {
    index_cache->response = atfw::util::memory::make_strong_rc<global_search_index_view_data>();
  }

  for (const auto& order_meta : response_body->orders()) {
    auto price_key =
        get_order_ticket_price_index(view_key.view_key.get_label_view().get_search_rule().price_mode(), order_meta);
    (*index_cache->response).orders.insert_or_assign(price_key, order_meta);
  }

  index_cache->more_data = response_body->query_has_more_data();
  RPC_RETURN_CODE(response_body->result_code());
}

rpc::result_code_type global_search_cache_manager::internal_search_query_order(
    rpc::context& ctx, atfw::util::memory::strong_rc_ptr<search_index_view_cache> index_cache,
    const area_product_view_key_with_group& view_key, int64_t count, uint64_t seed) {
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

  int32_t ret = (service_nodes.empty() || service_nodes.size() != group_size)
                    ? PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE
                    : 0;
  for (size_t i = 0; i < service_nodes.size() && i < order_search_requests.size() && i < order_search_responses.size();
       ++i) {
    dispatcher_await_options await_option = dispatcher_make_default<dispatcher_await_options>();
    int32_t res = RPC_AWAIT_CODE_RESULT(rpc::trade_order::unicast::search(
        ctx, *service_nodes[i], *order_search_requests[i], *order_search_responses[i], false, &await_option));
    if (res < 0) {
      FCTXLOGERROR(
          ctx,
          "search order {},{}(group id: {}, seed: {}) => {} failed when call rpc::trade_order::unicast::search to "
          "{}({}),result: {}({})",
          view_key.view_key.get_area_code(), static_cast<int32_t>(view_key.view_key.get_order_type()),
          view_key.group_id, seed,
          protobuf_mini_dumper_get_readable(view_key.view_key.get_label_view().get_search_rule()),
          service_nodes[i]->get_discovery_info().id(), service_nodes[i]->get_discovery_info().name(), res,
          protobuf_mini_dumper_get_error_msg(res));
      if (ret >= 0) {
        ret = res;
      }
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
    RPC_RETURN_CODE(ret);
  }

  const auto wait_result = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, rpc_waiters, received_message));
  if (wait_result < 0) {
    FCTXLOGDEBUG(ctx, "Trade query order got response failed, expect {} responses, real got {}, result: {}({})",
                 rpc_waiters.size(), received_message.size(), wait_result,
                 protobuf_mini_dumper_get_error_msg(wait_result));
    if (ret >= 0) {
      ret = wait_result;
    }
  }
  rpc::context::message_holder<atfw::trade::SSTradeOrderSearchRsp> shared_response_body{ctx};
  index_cache->more_data = false;

  trade_order_ticket_price_index_key min_last_price_index =
      trade_order_ticket_price_index_key::max(view_key.view_key.get_label_view().get_search_rule().price_mode());

  size_t used_response_message_idx = 0;
  for (auto& ss_msg : received_message) {
    if (ss_msg.second.head().error_code() < 0) {
      if (ret >= 0) {
        ret = ss_msg.second.head().error_code();
      }
      continue;
    }

    atfw::trade::SSTradeOrderSearchRsp* response_body = nullptr;
    if (used_response_message_idx < order_search_responses.size()) {
      response_body = order_search_responses[used_response_message_idx++];
    } else {
      response_body = &(*shared_response_body);
      response_body->Clear();
    }
    if (rpc::trade_order::packer::unpack_search(ss_msg.second.body_bin(), *response_body)) {
      if (response_body->result_code() < 0) {
        if (ret >= 0) {
          ret = response_body->result_code();
        }
        continue;
      }
      if (!index_cache->response) {
        index_cache->response = atfw::util::memory::make_strong_rc<global_search_index_view_data>();
      }

      trade_order_ticket_price_index_key current_last_price_index =
          trade_order_ticket_price_index_key::get_invalid_instance();
      int64_t insert_order_count = 0;
      for (const auto& order_meta : response_body->orders()) {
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
      if (response_body->query_has_more_data() && current_last_price_index.is_valid() &&
          current_last_price_index < min_last_price_index) {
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

      if (response_body->query_has_more_data()) {
        index_cache->more_data = true;
      }
    } else if (ret >= 0) {
      ret = PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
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

      slot_id = atfw::trade_search::get_random_slot_id(order_cache->order_ticket_key);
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

  order_ticket_cache_map pending_pull_caches;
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

    pending_pull_caches[order_cache->order_ticket_key] = order_cache;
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

rpc::result_code_type global_search_cache_manager::internal_get_orders_main_slot(rpc::context& ctx,
                                                                                 order_ticket_cache_map& order_caches,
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
      RPC_AWAIT_CODE_RESULT(rpc::trade_search::unicast::get_order(ctx, *server_node, *request_body, *response_body));
  if (ret < 0) {
    RPC_RETURN_CODE(ret);
  }

  for (const auto& not_found_key : response_body->not_found_ticket_key()) {
    auto iter = order_caches.find(not_found_key);
    if (iter == order_caches.end()) {
      continue;
    }
    if (!iter->second) {
      continue;
    }

    iter->second->response_not_found = true;
  }

  for (const auto& order_detail : response_body->order_detail()) {
    auto iter = order_caches.find(atfw::trade_api::trade_ticket_meta_to_key(order_detail.meta()));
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

    if (!iter->second->response->detail.has_meta() ||
        order_detail.data_version() > iter->second->response->detail.data_version()) {
      protobuf_copy_message(iter->second->response->detail, order_detail);
    }
  }

  RPC_RETURN_CODE(response_body->result_code());
}

rpc::result_code_type global_search_cache_manager::internal_get_orders_order(rpc::context& ctx,
                                                                             order_ticket_cache_map& order_caches) {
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

  int32_t ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;
  for (auto& rpc_data_pair : request_bodys_by_server_node) {
    dispatcher_await_options await_option = dispatcher_make_default<dispatcher_await_options>();
    int32_t res = RPC_AWAIT_CODE_RESULT(rpc::trade_order::unicast::get_order(
        ctx, *std::get<0>(rpc_data_pair.second), *std::get<1>(rpc_data_pair.second), *std::get<2>(rpc_data_pair.second),
        false, &await_option));
    if (res < 0) {
      FCTXLOGERROR(ctx,
                   "get order ticket {} failed when call rpc::trade_order::unicast::get_order to "
                   "{}({}),result: {}({})",
                   collect_order_ticket_id(std::get<1>(rpc_data_pair.second)->ticket_key()),
                   std::get<0>(rpc_data_pair.second)->get_discovery_info().id(),
                   std::get<0>(rpc_data_pair.second)->get_discovery_info().name(), res,
                   protobuf_mini_dumper_get_error_msg(res));
      if (ret >= 0) {
        ret = res;
      }
    } else {
      rpc_waiters.insert(await_option);
      receive_responses.push_back(std::get<2>(rpc_data_pair.second));
    }
  }

  const auto wait_result = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, rpc_waiters, received_message));
  if (wait_result < 0) {
    FCTXLOGDEBUG(ctx, "Trade get orders and got response failed, expect {} responses, real got {}, result: {}({})",
                 rpc_waiters.size(), received_message.size(), wait_result,
                 protobuf_mini_dumper_get_error_msg(wait_result));
    if (ret >= 0) {
      ret = wait_result;
    }
  }
  rpc::context::message_holder<atfw::trade::SSTradeOrderGetOrderRsp> shared_response_body{ctx};

  size_t used_response_message_idx = 0;
  for (auto& ss_msg : received_message) {
    if (ret >= 0 && ss_msg.second.head().error_code() < 0) {
      ret = ss_msg.second.head().error_code();
    }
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
    if (rpc::trade_order::packer::unpack_get_order(ss_msg.second.body_bin(), *response_body)) {
      for (const auto& not_found_ticket_key : response_body->not_found_ticket_key()) {
        auto iter = order_caches.find(not_found_ticket_key);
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

      for (const auto& order_detail : response_body->order_detail()) {
        auto iter = order_caches.find(atfw::trade_api::trade_ticket_meta_to_key(order_detail.meta()));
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

        if (!iter->second->response->detail.has_meta() ||
            order_detail.data_version() > iter->second->response->detail.data_version()) {
          protobuf_copy_message(iter->second->response->detail, order_detail);
        }
      }

      if (response_body->result_code() < 0 && ret >= 0) {
        ret = response_body->result_code();
      }
    } else if (ret >= 0) {
      ret = PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
    }
  }

  RPC_RETURN_CODE(ret);
}

size_t global_search_cache_manager::order_ticket_key_hash::operator()(
    const atfw::trade::trade_order_ticket_key& key) const noexcept {
  return hash_combine(key.trade_order_ticket_id(), key.area_code(), key.slot_id(), key.order_type());
}

bool global_search_cache_manager::order_ticket_key_equal::operator()(
    const atfw::trade::trade_order_ticket_key& left, const atfw::trade::trade_order_ticket_key& right) const noexcept {
  return left.trade_order_ticket_id() == right.trade_order_ticket_id() && left.area_code() == right.area_code() &&
         left.slot_id() == right.slot_id() && left.order_type() == right.order_type();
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

  if (order_cache->response->detail.meta().ticket_state() < atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION) {
    std::chrono::system_clock::time_point expired_time =
        protobuf_to_system_clock(order_cache->response->detail.meta().valid_end_timestamp());
    if (logic_server_get_current_tick_context().logical_now() >= expired_time) {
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

  for (const auto& response_item : rpc_response_body->info()) {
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
    if (protobuf_to_system_clock(response_item.next_update_standard_price_time()) >=
        protobuf_to_system_clock(iter->second->response->basic.next_update_standard_price_time())) {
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

  if (logic_server_get_current_tick_context().logical_now() >= product_cache->expired_timepoint) {
    return false;
  }

  return true;
}

std::size_t global_search_cache_manager::area_market_order_type_key_hash::operator()(
    const area_market_order_type_order_key& key) const noexcept {
  return hash_combine(key.area_code, key.trade_market_id, key.order_ticket_type, key.group_id);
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

    // 自定义索引
    for (auto& custom_index : group_cache.second->custom_index_default) {
      for (auto& cache_data : custom_index.second.sort_bound_data) {
        if (!cache_data.second) {
          continue;
        }

        ++remove_cache_record_count;
      }
    }

    for (auto& custom_index : group_cache.second->custom_index_view) {
      for (auto& cache_data : custom_index.second.sort_bound_data) {
        if (!cache_data.second) {
          continue;
        }

        ++remove_cache_record_count;
      }
    }
  }

  for (const auto& invalid_id : invalid_group_ids) {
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

size_t global_search_cache_manager::update_stats_group(stats_group& group, gsl::string_view group_name) {
  time_t stats_timepoint = std::chrono::system_clock::to_time_t(logic_server_get_current_tick_context().logical_now()) /
                           atfw::util::time::time_utility::MINITE_SECONDS;
  const size_t sum_hit_rate = calcute_permille(group.sum.cache_hit_count.load(std::memory_order_acquire),
                                               group.sum.cache_hit_count.load(std::memory_order_acquire) +
                                                   group.sum.cache_miss_count.load(std::memory_order_acquire));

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
      group.sum.cache_miss_count.load(std::memory_order_acquire), sum_hit_rate);

  group.minute.timepoint = stats_timepoint;
  group.minute.add_cache_count = 0;
  group.minute.remove_cache_count = 0;
  group.minute.cache_hit_count.store(0, std::memory_order_release);
  group.minute.cache_miss_count.store(0, std::memory_order_release);
  const time_t hour_timepoint =
      stats_timepoint / (atfw::util::time::time_utility::HOUR_SECONDS / atfw::util::time::time_utility::MINITE_SECONDS);
  if (hour_timepoint != group.hour.timepoint) {
    group.hour.timepoint = hour_timepoint;
    group.hour.add_cache_count = 0;
    group.hour.remove_cache_count = 0;
    group.hour.cache_hit_count.store(0, std::memory_order_release);
    group.hour.cache_miss_count.store(0, std::memory_order_release);

    stats_timepoint = std::chrono::system_clock::to_time_t(logic_server_get_current_tick_context().logical_now()) /
                      atfw::util::time::time_utility::DAY_SECONDS;
    if (stats_timepoint != group.day.timepoint) {
      group.day.timepoint = stats_timepoint;
      group.day.add_cache_count = 0;
      group.day.remove_cache_count = 0;
      group.day.cache_hit_count.store(0, std::memory_order_release);
      group.day.cache_miss_count.store(0, std::memory_order_release);
    }
  }

  return sum_hit_rate;
}

void global_search_cache_manager::build_recommend_order_ticket_order_group() const {
  tradesvr_order_recommend_groups_.clear();
  auto* mod = logic_server_last_common_module();
  if (mod == nullptr) {
    return;
  }

  const atapp::protocol::atapp_metadata* metadata =
      logic_hpa_discovery_select(atfw::shared::config::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber,
                                 logic_hpa_discovery_select_mode::kReady);
  auto discovery =
      mod->get_discovery_index_by_type(atfw::shared::config::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber);
  if (!discovery) {
    return;
  }
  const auto& service_nodes = discovery->get_sorted_nodes(metadata);
  if (service_nodes.empty()) {
    return;
  }

  size_t group_max_nodes_count = get_search_config().recommend_order_max_nodes();
  if (group_max_nodes_count <= 0) {
    group_max_nodes_count = 8;
  }

  size_t group_count = ((service_nodes.size() - 1) / group_max_nodes_count) + 1;
  tradesvr_order_recommend_groups_.reserve(group_count);
  size_t node_count_per_group = service_nodes.size() / group_count;
  size_t node_idx = 0;

  for (size_t i = 0; i < group_count; ++i) {
    size_t server_index_end = node_idx + node_count_per_group;

    tradesvr_order_recommend_groups_.emplace_back();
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

  return (seed % tradesvr_order_recommend_groups_.size()) + 1;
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
  auto* mod = logic_server_last_common_module();
  if (mod == nullptr) {
    return;
  }

  const atapp::protocol::atapp_metadata* metadata =
      logic_hpa_discovery_select(atfw::shared::config::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber,
                                 logic_hpa_discovery_select_mode::kReady);
  auto discovery =
      mod->get_discovery_index_by_type(atfw::shared::config::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber);
  if (!discovery) {
    return;
  }
  const auto& service_nodes = discovery->get_sorted_nodes(metadata);
  if (service_nodes.empty()) {
    return;
  }

  size_t group_max_nodes_count = get_search_config().search_query_order_max_nodes();
  if (group_max_nodes_count <= 0) {
    group_max_nodes_count = 8;
  }

  size_t group_count = ((service_nodes.size() - 1) / group_max_nodes_count) + 1;
  tradesvr_order_search_groups_.reserve(group_count);
  size_t node_count_per_group = service_nodes.size() / group_count;
  size_t node_idx = 0;
  for (size_t i = 0; i < group_count; ++i) {
    size_t server_index_end = node_idx + node_count_per_group;

    tradesvr_order_search_groups_.emplace_back();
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

  return (seed % tradesvr_order_search_groups_.size()) + 1;
}

uint64_t global_search_cache_manager::next_order_ticket_group_seed(uint64_t seed, size_t group_count) noexcept {
  if (group_count > 0 && seed == std::numeric_limits<uint64_t>::max()) {
    seed %= group_count;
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

  auto left_publish_time = protobuf_to_system_clock(l.second->ticket_publish_timestamp());
  auto right_publish_time = protobuf_to_system_clock(r.second->ticket_publish_timestamp());
  if (left_publish_time != right_publish_time) {
    return left_publish_time > right_publish_time;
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

#if defined(PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS) && PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS
namespace {
ATFW_SERVER_FRAME_TESTING_SETUP(tradesvr_search_global_cache_cleanup_registered) {
  server_frame_unit_test_register_case_cleanup(
      "tradesvr-search.global_search_cache_manager", kUnitTestCaseCleanupLevelServiceCache, [] {
        if (!global_search_cache_manager::is_instance_destroyed()) {
          global_search_cache_manager_internal_utility::reset_for_unit_test(*global_search_cache_manager::me());
        }
      });
}
}  // namespace
#endif
