// Copyright 2026 atframework
// Create by owent on 2026-12-07

#pragma once

#include <std/explicit_declare.h>

#include <design_pattern/singleton.h>

#include <nostd/function_ref.h>

#include <gsl/select-gsl.h>
#include <mem_pool/lru_map.h>

#include <absl/container/btree_map.h>

#include <memory/object_allocator.h>

#include <config/excel/config_traits.h>
#include <config/server_frame_build_feature.h>

#include <atframe/etcdcli/etcd_discovery.h>
#include <memory/object_stl_unordered_map.h>

#include <dispatcher/task_type_traits.h>
#include <rpc/rpc_common_types.h>
#include <rpc/trade/index_algorithm.h>

#include <trade/trade_algorithm.h>
#include <trade/trade_index_ulility.h>

#include <chrono>
#include <cstdint>
#include <ctime>
#include <functional>

namespace rpc {
class context;
};

namespace atframework {
namespace trade {
class DTradeOrderTicketMeta;
class SSTradeSearchQueryReq;
class SSTradeSearchQueryRsp;
class SSTradeSearchGetOrderReq;
class SSTradeSearchGetOrderRsp;
class SSTradeSearchBatchGetSalesBasicIndexReq;
class SSTradeSearchBatchGetSalesBasicIndexRsp;
class DTradeRecommendOrderTicketRule;
class SSTradeSearchGetRecommendOrderTicketRsp;
class SSTradeSearchGetRecommendProductReq;
class SSTradeSearchGetRecommendProductRsp;
class SSTradeSearchQueryProductByGroupReq;
class SSTradeSearchQueryProductByGroupRsp;
class SSTradeQueryAggregationStandardPriceReq;
class SSTradeQueryAggregationStandardPriceRsp;
class SSTradeQueryStandardPriceByGroupReq;
class SSTradeQueryStandardPriceByGroupRsp;
}  // namespace trade
}  // namespace atframework

struct global_search_index_view_data;
struct global_search_order_data;
struct global_search_product_data;
struct global_recommend_order_ticket_view_data;
struct global_query_product_view_data_hot_sale;
struct global_query_product_view_data_custom_index;
struct global_query_product_group_cache;
struct global_query_product_combine_existed_cache;
struct global_query_standard_price_data;
struct global_query_standard_price_group_cache;
struct global_query_standard_price_combine_existed_cache;

using global_trade_order_ticket_price_index_key = atfw::trade_api::trade_order_ticket_price_index_key;
using global_trade_order_ticket_recommend_score_index_key =
    atfw::trade_api::trade_order_ticket_recommend_score_index_key;

template <class Value>
using global_order_ticket_price_map =
    absl::btree_map<global_trade_order_ticket_price_index_key, Value,
                    std::less<global_trade_order_ticket_price_index_key>,
                    atfw::memory::object_allocator::map_allocator<global_trade_order_ticket_price_index_key, Value>>;

template <class Value>
using global_order_ticket_recommend_score_map = absl::btree_map<
    global_trade_order_ticket_recommend_score_index_key, Value,
    std::less<global_trade_order_ticket_recommend_score_index_key>,
    atfw::memory::object_allocator::map_allocator<global_trade_order_ticket_recommend_score_index_key, Value>>;

struct global_order_ticket_search_result_data {
  // Key为 (价格, 订单ID)
  global_order_ticket_price_map<atfw::trade::DTradeOrderTicketMeta> orders;
  bool more_data = false;
  int32_t result_code = 0;

  inline global_order_ticket_search_result_data() noexcept {}
};

struct global_order_ticket_recommend_result_group {
  global_order_ticket_recommend_score_map<atfw::trade::DTradeOrderTicketMeta> orders;
  bool more_data = false;

  inline global_order_ticket_recommend_result_group() noexcept {}
};

struct global_order_ticket_recommend_batch_result {
  int32_t count_limit = 0;
  global_order_ticket_recommend_result_group result;

  inline global_order_ticket_recommend_batch_result() noexcept {}
};

struct global_order_ticket_recommend_result_data {
  int32_t recommend_score_count_limit = 0;
  int32_t publish_new_count_limit = 0;
  int32_t best_selling_amount_count_limit = 0;
  int32_t best_selling_price_increase_count_limit = 0;
  int32_t rarity_custom_index_count_limit = 0;

  global_order_ticket_recommend_result_group recommend_score_result;
  global_order_ticket_recommend_result_group publish_new_result;
  global_order_ticket_recommend_result_group best_selling_amount_result;
  global_order_ticket_recommend_result_group best_selling_price_increase_result;
  atfw::memory::stl::unordered_map<int32_t, global_order_ticket_recommend_result_group> rarity_custom_index_result;

  atfw::memory::stl::unordered_map<uint64_t, global_order_ticket_recommend_batch_result> batch_result;

  inline global_order_ticket_recommend_result_data() noexcept {}
};

struct global_search_cache_manager_internal_utility;

class global_search_cache_manager : public atfw::util::design_pattern::local_singleton<global_search_cache_manager> {
 public:
  struct area_product_view_key_with_group {
    uint64_t group_id;
    atfw::trade_api::area_product_view_key view_key;

    area_product_view_key_with_group(uint64_t gid, const atfw::trade_api::area_product_view_key& input);
    area_product_view_key_with_group(uint64_t gid, atfw::trade_api::area_product_view_key&& input);

    struct hash_type {
      size_t operator()(const area_product_view_key_with_group&) const noexcept;
    };

    struct ignore_bound_hash_type {
      size_t operator()(const area_product_view_key_with_group&) const noexcept;
    };

    struct equal_type {
      size_t operator()(const area_product_view_key_with_group& l,
                        const area_product_view_key_with_group& r) const noexcept;
    };

    struct ignore_bound_equal_type {
      size_t operator()(const area_product_view_key_with_group& l,
                        const area_product_view_key_with_group& r) const noexcept;
    };

    const atfw::trade::DTradeOrderTicketSearchBound& get_bound_exclude() const noexcept;
    bool has_bound_exclude() const noexcept { return view_key.has_bound_exclude(); };
  };

  struct search_index_view_cache {
    std::chrono::system_clock::time_point expired_timepoint;
    // TODO(owent): 多个price_mode
    atfw::util::memory::strong_rc_ptr<global_search_index_view_data> response;
    task_type_trait::task_type io_task;
    bool io_task_main_slot = false;
    bool more_data = true;

    inline search_index_view_cache() noexcept {}
  };

  struct search_index_view_bound_group {
    // TODO(owent): 多个price_mode
    absl::btree_map<atfw::trade_api::trade_order_ticket_price_index_key, area_product_view_key_with_group>
        sort_bound_data;
    inline search_index_view_bound_group() noexcept {}
  };

  struct recommend_order_ticket_view_cache {
    std::chrono::system_clock::time_point expired_timepoint;
    atfw::util::memory::strong_rc_ptr<global_recommend_order_ticket_view_data> response;
    task_type_trait::task_type io_task;
    bool io_task_main_slot = false;
    bool more_data = false;
    bool loaded = false;
    bool is_zero_page_cache = false;

    inline recommend_order_ticket_view_cache() noexcept {}
  };

  enum class recommend_order_ticket_kind : uint32_t {
    kPublishNew = 1,
    kBestSellingAmount = 2,
    kBestSellingPriceIncrease = 3,
    kBatchRecommendScore = 4,
    kMax = 5,
  };

  struct recommend_order_ticket_view_batch_cache {
    int32_t count = 0;
    atfw::util::memory::strong_rc_ptr<area_product_view_key_with_group> view_key;
    atfw::util::memory::strong_rc_ptr<recommend_order_ticket_view_cache> caches;

    inline recommend_order_ticket_view_batch_cache() noexcept {}
  };
  using recommend_order_ticket_batch_rule_map =
      atfw::memory::stl::unordered_map<uint64_t, const atfw::trade::DTradeRecommendOrderTicketBatchRule*>;

  struct recommend_order_ticket_view_group {
    uint64_t group_id;
    atfw::util::memory::strong_rc_ptr<area_product_view_key_with_group>
        view_keys[static_cast<size_t>(recommend_order_ticket_kind::kMax)];
    atfw::util::memory::strong_rc_ptr<recommend_order_ticket_view_cache>
        caches[static_cast<size_t>(recommend_order_ticket_kind::kMax)];

    atfw::memory::stl::unordered_map<uint64_t, recommend_order_ticket_view_batch_cache> batch;

    inline explicit recommend_order_ticket_view_group(uint64_t gid) noexcept : group_id(gid) {}
  };

  template <class Key, class Value>
  struct query_product_view_cache;

  template <class Value>
  struct query_product_view_cache<void, Value> {
    std::chrono::system_clock::time_point expired_timepoint;
    atfw::util::memory::strong_rc_ptr<Value> response;
    task_type_trait::task_type io_task;
    bool io_task_main_slot = false;
    bool loaded = false;
    bool more_data = false;

    inline query_product_view_cache() noexcept {}
  };

  template <class Key, class Value>
  struct query_product_view_cache {
    Key bound_key;
    std::chrono::system_clock::time_point expired_timepoint;
    atfw::util::memory::strong_rc_ptr<Value> response;
    task_type_trait::task_type io_task;
    bool io_task_main_slot = false;
    bool more_data = false;
    bool loaded = false;

    inline query_product_view_cache() noexcept {}
  };

  template <class Key, class Value>
  struct query_product_view_bound_group;

  template <class Value>
  struct query_product_view_bound_group<void, Value> {
    atfw::util::memory::strong_rc_ptr<query_product_view_cache<void, Value>> sort_bound_data;
  };

  template <class Key, class Value>
  struct query_product_view_bound_group {
    // <搜索/推荐 Bound Key, 缓存数据集>
    absl::btree_map<Key, atfw::util::memory::strong_rc_ptr<query_product_view_cache<Key, Value>>> sort_bound_data;

    inline query_product_view_bound_group() {}
  };

  struct area_market_order_type_order_key {
    int32_t area_code = 0;
    int32_t trade_market_id = 0;
    int32_t order_ticket_type = 0;
    uint64_t group_id = 0;

    inline explicit area_market_order_type_order_key(int32_t ac, int32_t tmid, int32_t ott, uint64_t gid) noexcept
        : area_code(ac), trade_market_id(tmid), order_ticket_type(ott), group_id(gid) {}
  };

  struct area_market_order_type_product_key {
    int32_t area_code = 0;
    int32_t trade_market_id = 0;
    int32_t order_ticket_type = 0;

    inline explicit area_market_order_type_product_key(int32_t ac, int32_t tmid, int32_t ott) noexcept
        : area_code(ac), trade_market_id(tmid), order_ticket_type(ott) {}
  };

  struct area_market_order_type_key_hash {
    std::size_t operator()(const area_market_order_type_order_key& key) const noexcept;
    std::size_t operator()(const area_market_order_type_product_key& key) const noexcept;
  };
  struct area_market_order_type_key_less {
    bool operator()(const area_market_order_type_order_key& l,
                    const area_market_order_type_order_key& r) const noexcept;
    bool operator()(const area_market_order_type_product_key& l,
                    const area_market_order_type_product_key& r) const noexcept;
  };
  struct area_market_order_type_key_equal {
    bool operator()(const area_market_order_type_order_key& l,
                    const area_market_order_type_order_key& r) const noexcept;
    bool operator()(const area_market_order_type_product_key& l,
                    const area_market_order_type_product_key& r) const noexcept;
  };

  // 用于自定义索引的Key: (index_type, index_value) 。
  // 如果检索条件只带一个自定义索引，且值唯一，可以用更小范围的缓存来提高命中率。
  // 为了统一数据结构 (0, 0) 表示无自定义索引或者有多个自定义索引，不采用自定义索引来缩小筛选范围
  using query_custom_index_key = std::tuple<int32_t, int64_t>;
  using query_custom_index_hash = ::excel::traits::tuple_hasher<query_custom_index_key>;

  // 用于稀有度索引的Key: (min_rarity, max_rarity)
  using query_rarity_key = std::tuple<int32_t, int32_t>;
  using query_rarity_hash = ::excel::traits::tuple_hasher<query_rarity_key>;

  // 推荐的自定义索引+稀有度的key结构, Key = (index_type, index_value), (min_rarity, max_rarity)
  using query_product_custom_index_map_key = std::tuple<query_custom_index_key, query_rarity_key>;
  using query_product_custom_index_map_hasher = ::excel::traits::tuple_hasher<query_product_custom_index_map_key>;

  template <class Key, class Value>
  struct query_product_view_type_traits {
    using view_type = atfw::memory::stl::unordered_map<atfw::trade_api::area_product_view_key,
                                                       query_product_view_bound_group<Key, Value>,
                                                       atfw::trade_api::area_product_view_key::ignore_bound_hash_type,
                                                       atfw::trade_api::area_product_view_key::ignore_bound_equal_type>;

    using default_type =
        atfw::memory::stl::unordered_map<area_market_order_type_product_key, query_product_view_bound_group<Key, Value>,
                                         area_market_order_type_key_hash, area_market_order_type_key_equal>;

    using custom_index_map_type = atfw::memory::stl::unordered_map<query_product_custom_index_map_key,
                                                                   // Value = GROUP DATA
                                                                   query_product_view_bound_group<Key, Value>,
                                                                   query_product_custom_index_map_hasher>;
    using custom_index_view_type =
        atfw::memory::stl::unordered_map<atfw::trade_api::area_product_view_key, custom_index_map_type,
                                         atfw::trade_api::area_product_view_key::ignore_bound_hash_type,
                                         atfw::trade_api::area_product_view_key::ignore_bound_equal_type>;

    using custom_index_default_type =
        atfw::memory::stl::unordered_map<area_market_order_type_product_key, custom_index_map_type,
                                         area_market_order_type_key_hash, area_market_order_type_key_equal>;
  };

  struct product_query_group {
    int32_t group_id;

    query_product_view_type_traits<atfw::trade_api::product_index_hot_sale_key,
                                   global_query_product_view_data_hot_sale>::view_type hot_sale_view;
    query_product_view_type_traits<atfw::trade_api::product_index_hot_sale_key,
                                   global_query_product_view_data_hot_sale>::default_type hot_sale_default;

    query_product_view_type_traits<atfw::trade_api::product_index_custom_index_key,
                                   global_query_product_view_data_custom_index>::custom_index_view_type
        custom_index_view;
    query_product_view_type_traits<atfw::trade_api::product_index_custom_index_key,
                                   global_query_product_view_data_custom_index>::custom_index_default_type
        custom_index_default;

    inline explicit product_query_group(int32_t gid) : group_id(gid) {}
  };

  template <class Key, class Value>
  struct query_standard_price_view_type_traits {
    using view_type = atfw::memory::stl::unordered_map<
        atfw::trade_api::area_product_view_key, query_product_view_bound_group<Key, Value>,
        atfw::trade_api::area_product_view_key::hash_type, atfw::trade_api::area_product_view_key::equal_type>;

    using default_type =
        atfw::memory::stl::unordered_map<area_market_order_type_product_key, query_product_view_bound_group<Key, Value>,
                                         area_market_order_type_key_hash, area_market_order_type_key_equal>;
  };

  struct standard_price_query_group {
    int32_t group_id;

    query_standard_price_view_type_traits<void, global_query_standard_price_data>::view_type standard_price_view;
    query_standard_price_view_type_traits<void, global_query_standard_price_data>::default_type standard_price_default;

    inline explicit standard_price_query_group(int32_t gid) : group_id(gid) {}
  };

  struct order_ticket_cache {
    std::chrono::system_clock::time_point expired_timepoint;
    atfw::trade::trade_order_ticket_key order_ticket_key;
    atfw::util::memory::strong_rc_ptr<global_search_order_data> response;
    task_type_trait::task_type io_task;
    bool io_task_main_slot = false;
    bool response_not_found = false;
  };

  struct market_product_cache {
    std::chrono::system_clock::time_point expired_timepoint;
    atfw::trade::DTradeMarketProductKey product_key;
    atfw::util::memory::strong_rc_ptr<global_search_product_data> response;
    task_type_trait::task_type io_task;
    bool response_not_found = false;
  };

  struct stats_data {
    time_t timepoint;
    size_t add_cache_count;
    size_t remove_cache_count;
    std::atomic<size_t> cache_hit_count;
    std::atomic<size_t> cache_miss_count;
  };
  struct stats_group {
    stats_data minute;
    stats_data hour;
    stats_data day;
    stats_data sum;
  };

 protected:
  global_search_cache_manager();

 public:
  ~global_search_cache_manager();

  void ready();

  int reload();

  int tick();

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type recommend_order_ticket(
      rpc::context& ctx, int32_t request_slot, int32_t request_ttl,
      const atfw::trade::DTradeRecommendOrderTicketRule& request_query,
      global_order_ticket_recommend_result_data& response, recommend_order_ticket_batch_rule_map& batch_rules,
      uint64_t seed, bool allow_count_multiplier);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type recommend_product(
      rpc::context& ctx, const atfw::trade::SSTradeSearchGetRecommendProductReq& request_body,
      atfw::trade::SSTradeSearchGetRecommendProductRsp& response);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type query_aggregation_standard_price(
      rpc::context& ctx, const atfw::trade::SSTradeQueryAggregationStandardPriceReq& request_body,
      atfw::trade::SSTradeQueryAggregationStandardPriceRsp& response);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type query_standard_price_by_group(
      rpc::context& ctx, const atfw::trade::SSTradeQueryStandardPriceByGroupReq& request_body,
      atfw::trade::SSTradeQueryStandardPriceByGroupRsp& response);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type query_product(
      rpc::context& ctx, const atfw::trade::SSTradeSearchQueryProductByGroupReq& request_body,
      atfw::trade::SSTradeSearchQueryProductByGroupRsp& response);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type search_query(
      rpc::context& ctx, const atfw::trade::SSTradeSearchQueryReq& request_body,
      global_order_ticket_search_result_data& result, uint64_t seed);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type get_orders(
      rpc::context& ctx, const atfw::trade::SSTradeSearchGetOrderReq& request_body,
      atfw::trade::SSTradeSearchGetOrderRsp& response);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type batch_get_product_basic(
      rpc::context& ctx, const atfw::trade::SSTradeSearchBatchGetSalesBasicIndexReq& request_body,
      atfw::trade::SSTradeSearchBatchGetSalesBasicIndexRsp& response);

  uint64_t get_recommend_order_ticket_order_group_id(uint64_t seed) const;
  size_t get_recommend_order_ticket_order_group_count() const;
  size_t get_recommend_order_ticket_order_group_size(uint64_t group_id) const;

  uint64_t get_search_order_ticket_order_group_id(uint64_t seed) const;
  size_t get_search_order_ticket_order_group_count() const;
  size_t get_search_order_ticket_order_group_size(uint64_t group_id) const;

  static bool compare_order_ticket_for_search_publish_time(
      const std::pair<global_trade_order_ticket_recommend_score_index_key, const atfw::trade::DTradeOrderTicketMeta*>&
          l,
      const std::pair<global_trade_order_ticket_recommend_score_index_key, const atfw::trade::DTradeOrderTicketMeta*>&
          r);

  static query_custom_index_key get_custom_index(const query_product_custom_index_map_key& custom_index_key) noexcept;
  static int32_t get_min_rarity(const query_product_custom_index_map_key& custom_index_key) noexcept;
  static int32_t get_max_rarity(const query_product_custom_index_map_key& custom_index_key) noexcept;

  static query_product_custom_index_map_key make_product_custom_index_map_key(int32_t index_type, int64_t index_value,
                                                                              int32_t min_rarity,
                                                                              int32_t max_rarity) noexcept;
  static query_product_custom_index_map_key make_product_custom_index_map_key(
      const atfw::trade::DTradeIndexCustomSearchRule& rule) noexcept;

  static int32_t get_min_rarity(const query_rarity_key& rarity_key) noexcept;
  static int32_t get_max_rarity(const query_rarity_key& rarity_key) noexcept;

  int32_t get_rarity(const query_rarity_key& rarity_key);

  static query_rarity_key make_product_rarity_map_key(int32_t min_rarity, int32_t max_rarity) noexcept;
  static query_rarity_key make_product_rarity_map_key(
      const query_product_custom_index_map_key& custom_index_key) noexcept;
  static query_rarity_key make_product_rarity_map_key(const atfw::trade::DTradeIndexCustomSearchRule& rule) noexcept;

 private:
  atfw::util::memory::strong_rc_ptr<recommend_order_ticket_view_cache> mutable_recommend_order_ticket_cache(
      recommend_order_ticket_kind kind, uint64_t group_id, int32_t area_code, int32_t trade_market_id,
      int32_t order_ticket_type, const area_product_view_key_with_group* with_view = nullptr);

  atfw::util::memory::strong_rc_ptr<recommend_order_ticket_view_cache> lower_bound_recommend_order_ticket_cache(
      uint32_t kind, const area_product_view_key_with_group* with_view);

  bool check_recommend_order_tickets_cache_valid_count(
      uint32_t kind, global_order_ticket_recommend_score_map<atfw::trade::DTradeOrderTicketMeta>& basic_orders,
      size_t count, global_trade_order_ticket_recommend_score_index_key& search_bound, time_t now,
      atfw::trade::EnTradePriceMode price_mode, const atfw::trade::DTradeOrderTicketSearchRule* search_rule,
      std::string info, bool more_data);

  std::pair<bool, atfw::util::memory::strong_rc_ptr<recommend_order_ticket_view_cache>>
  check_reuse_recommend_order_tickets_bound_view_cache(
      uint32_t kind, const area_product_view_key_with_group* with_view, size_t count,
      global_trade_order_ticket_recommend_score_index_key& search_bound, time_t now,
      atfw::trade::EnTradePriceMode price_mode, const atfw::trade::DTradeOrderTicketSearchRule* search_rule,
      const std::vector<query_custom_index_key>& custom_index);

  using query_product_view_cache_hot_sale =
      query_product_view_cache<atfw::trade_api::product_index_hot_sale_key, global_query_product_view_data_hot_sale>;
  using query_product_view_cache_custom_index =
      query_product_view_cache<atfw::trade_api::product_index_custom_index_key,
                               global_query_product_view_data_custom_index>;

  using query_product_view_cache_search =
      query_product_view_cache<atfw::trade_api::product_index_search_key, global_query_product_view_data_custom_index>;

  using query_standard_price_view_cache = query_product_view_cache<void, global_query_standard_price_data>;

  atfw::util::memory::strong_rc_ptr<
      query_product_view_cache<atfw::trade_api::product_index_hot_sale_key, global_query_product_view_data_hot_sale>>
  select_query_product_cache_hot_sale(int32_t group_id, int32_t area_code, int32_t trade_market_id,
                                      int32_t order_ticket_type,
                                      const atfw::trade_api::product_index_hot_sale_key& search_bound,
                                      const atfw::trade_api::area_product_view_key* with_view = nullptr) const;

  atfw::util::memory::strong_rc_ptr<query_product_view_cache_hot_sale> mutable_query_product_cache_hot_sale(
      int32_t group_id, int32_t area_code, int32_t trade_market_id, int32_t order_ticket_type,
      const atfw::trade_api::product_index_hot_sale_key& search_bound,
      const atfw::trade_api::area_product_view_key* with_view = nullptr);
  void pack_query_product_request_to_index_hot_sale(rpc::context& ctx, global_query_product_group_cache& cache);
  void pack_query_product_request_to_search_hot_sale(rpc::context& ctx, global_query_product_group_cache& cache,
                                                     int32_t average_prefect_group_count);
  void unpack_query_product_response_hot_sale(global_query_product_group_cache& group_cache,
                                              atfw::trade::DTradeRecommendProductResult& result);

  atfw::util::memory::strong_rc_ptr<query_product_view_cache<atfw::trade_api::product_index_custom_index_key,
                                                             global_query_product_view_data_custom_index>>
  select_query_product_cache_custom_index(int32_t group_id, int32_t area_code, int32_t trade_market_id,
                                          int32_t order_ticket_type,
                                          query_product_custom_index_map_key custom_index_key,
                                          const atfw::trade_api::product_index_custom_index_key& search_bound,
                                          const atfw::trade_api::area_product_view_key* with_view = nullptr) const;

  atfw::util::memory::strong_rc_ptr<query_product_view_cache_custom_index> mutable_query_product_cache_custom_index(
      int32_t group_id, int32_t area_code, int32_t trade_market_id, int32_t order_ticket_type,
      query_product_custom_index_map_key custom_index_key,
      const atfw::trade_api::product_index_custom_index_key& search_bound,
      const atfw::trade_api::area_product_view_key* with_view = nullptr);
  void pack_query_product_request_to_index_custom_index(
      rpc::context& ctx, global_query_product_group_cache& cache, query_product_custom_index_map_key custom_index_key,
      const atfw::trade::DTradeIndexCustomSearchRule* custom_index_query_rule);
  void pack_query_product_request_to_search_custom_index(
      rpc::context& ctx, global_query_product_group_cache& cache, query_product_custom_index_map_key custom_index_key,
      const atfw::trade::DTradeIndexCustomSearchRule* custom_index_query_rule, int32_t average_prefect_group_count);
  void unpack_query_product_response_custom_index(global_query_product_group_cache& group_cache,
                                                  atfw::trade::DTradeRecommendProductResult& result);

  atfw::util::memory::strong_rc_ptr<
      query_product_view_cache<atfw::trade_api::product_index_search_key, global_query_product_view_data_custom_index>>
  select_query_product_cache_search(int32_t group_id, int32_t area_code, int32_t trade_market_id,
                                    int32_t order_ticket_type,
                                    const atfw::trade_api::product_index_search_key& search_bound,
                                    const atfw::trade_api::area_product_view_key* with_view = nullptr) const;

  atfw::util::memory::strong_rc_ptr<query_product_view_cache_search> mutable_query_product_cache_search(
      int32_t group_id, int32_t area_code, int32_t trade_market_id, int32_t order_ticket_type,
      const atfw::trade_api::product_index_search_key& search_bound,
      const atfw::trade_api::area_product_view_key* with_view = nullptr);
  void pack_query_product_request_to_index_search(rpc::context& ctx, global_query_product_group_cache& cache);
  void pack_query_product_request_to_search_search(rpc::context& ctx, global_query_product_group_cache& cache,
                                                   int32_t average_prefect_group_count);
  void unpack_query_product_response_search(global_query_product_group_cache& group_cache,
                                            atfw::trade::DTradeRecommendProductResult& result);

  atfw::util::memory::strong_rc_ptr<query_standard_price_view_cache> select_query_standard_price_cache(
      int32_t group_id, int32_t area_code, int32_t trade_market_id, int32_t order_ticket_type,
      const atfw::trade_api::area_product_view_key* with_view = nullptr) const;

  atfw::util::memory::strong_rc_ptr<query_standard_price_view_cache> mutable_query_standard_price_cache(
      int32_t group_id, int32_t area_code, int32_t trade_market_id, int32_t order_ticket_type,
      const atfw::trade_api::area_product_view_key* with_view = nullptr);

  void pack_query_standard_price_request_to_index(rpc::context& ctx, global_query_standard_price_group_cache& cache,
                                                  int64_t callback_sequence,
                                                  const atfw::trade::DTradeIndexSearchStandardPriceRule* query_rule,
                                                  const atfw::trade_api::area_product_view_key* query_view);
  void pack_query_standard_price_request_to_search(rpc::context& ctx, global_query_standard_price_group_cache& cache,
                                                   int64_t callback_sequence,
                                                   const atfw::trade::DTradeIndexSearchStandardPriceRule* query_rule,
                                                   const atfw::trade_api::area_product_view_key* query_view,
                                                   int32_t average_prefect_group_count);
  void unpack_query_standard_price_response(global_query_standard_price_group_cache& group_cache,
                                            atfw::trade::DTradeIndexStandardPriceResult& result);

  void internal_pack_recommend_rules(atfw::trade::DTradeRecommendOrderTicketRule& target,
                                     const atfw::trade::DTradeRecommendOrderTicketRule& source,
                                     const recommend_order_ticket_batch_rule_map& batch_rules,
                                     const recommend_order_ticket_view_group& cache_group, int32_t count_scale_multi,
                                     int32_t count_scale_div);
  void internal_unpack_recommend_rules(const atfw::trade::DTradeRecommendOrderTicketResult& result,
                                       const recommend_order_ticket_view_group& cache_group);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type internal_recommend_order_ticket(
      rpc::context& ctx, int32_t slot_id, int32_t ttl, const atfw::trade::DTradeRecommendOrderTicketRule& rules,
      const recommend_order_ticket_batch_rule_map& batch_rules, const recommend_order_ticket_view_group& cache_group,
      uint64_t seed);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type internal_recommend_order_ticket_main_slot(
      rpc::context& ctx, int32_t ttl, const atfw::trade::DTradeRecommendOrderTicketRule& rules,
      const recommend_order_ticket_batch_rule_map& batch_rules, const recommend_order_ticket_view_group& cache_group,
      uint64_t seed);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type internal_recommend_order_ticket_order(
      rpc::context& ctx, const atfw::trade::DTradeRecommendOrderTicketRule& rules,
      const recommend_order_ticket_batch_rule_map& batch_rules, const recommend_order_ticket_view_group& cache_group,
      uint64_t seed);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type internal_fetch_product_query_cache_hot_sale(
      rpc::context& ctx, global_query_product_group_cache& group_cache,
      const atfw::trade::DTradeIndexHotSaleSearchRule& query_rule, bool from_main_slot,
      atfw::util::memory::strong_rc_ptr<query_product_view_cache_hot_sale> use_cache,
      global_query_product_combine_existed_cache* combine_existed_cache = nullptr);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type internal_fetch_product_query_cache_custom_index(
      rpc::context& ctx, global_query_product_group_cache& group_cache,
      const atfw::trade::DTradeIndexCustomSearchRule& query_rule, bool from_main_slot,
      atfw::memory::stl::unordered_map<query_product_custom_index_map_key,
                                       atfw::util::memory::strong_rc_ptr<query_product_view_cache_custom_index>,
                                       query_product_custom_index_map_hasher>& use_caches,
      global_query_product_combine_existed_cache* combine_existed_cache);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type internal_fetch_product_query_cache_custom_search(
      rpc::context& ctx, global_query_product_group_cache& group_cache,
      const atfw::trade::DTradeIndexCustomSearchRule& query_rule, bool from_main_slot,
      atfw::util::memory::strong_rc_ptr<query_product_view_cache_search> use_cache,
      global_query_product_combine_existed_cache* combine_existed_cache = nullptr);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type internal_fetch_standard_price_query_cache(
      rpc::context& ctx, global_query_standard_price_group_cache& group_cache,
      const atfw::trade::DTradeIndexSearchStandardPriceRule& query_rule, bool from_main_slot,
      atfw::util::memory::strong_rc_ptr<query_standard_price_view_cache> use_cache,
      global_query_standard_price_combine_existed_cache* combine_existed_cache = nullptr);

  int64_t get_anchor_base_rate_by_market_id(int32_t market_id);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type internal_recommend_product(
      rpc::context& ctx, bool is_main_slot, const atfw::trade::DTradeRecommendProductRule& query,
      atfw::trade::DTradeRecommendProductResult& result);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type internal_query_product_as_replicate(
      rpc::context& ctx, const atfw::trade::SSTradeSearchQueryProductByGroupReq& req_body,
      atfw::trade::SSTradeSearchQueryProductByGroupRsp& rsp_body);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type internal_query_product_as_main(
      rpc::context& ctx, const atfw::trade::SSTradeSearchQueryProductByGroupReq& req_body,
      atfw::trade::SSTradeSearchQueryProductByGroupRsp& rsp_body);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type internal_query_standard_price_as_replicate(
      rpc::context& ctx, const atfw::trade::SSTradeQueryAggregationStandardPriceReq& req_body,
      atfw::trade::SSTradeQueryAggregationStandardPriceRsp& rsp_body);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type internal_query_standard_price_as_main(
      rpc::context& ctx, const atfw::trade::SSTradeQueryStandardPriceByGroupReq& req_body,
      atfw::trade::SSTradeQueryStandardPriceByGroupRsp& rsp_body);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type internal_search_query(
      rpc::context& ctx, const area_product_view_key_with_group& view_key, int32_t count, int32_t slot_id, int32_t ttl,
      atfw::util::memory::strong_rc_ptr<search_index_view_cache>& index_cache, uint64_t seed, bool readonly);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type internal_search_query_main_slot(
      rpc::context& ctx, atfw::util::memory::strong_rc_ptr<search_index_view_cache> index_cache,
      const area_product_view_key_with_group& view_key, int32_t count, int32_t ttl, uint64_t seed);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type internal_search_query_order(
      rpc::context& ctx, atfw::util::memory::strong_rc_ptr<search_index_view_cache> index_cache,
      const area_product_view_key_with_group& view_key, int32_t count, uint64_t seed);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type internal_get_orders(
      rpc::context& ctx, int32_t slot_id, int32_t ttl,
      std::vector<atfw::util::memory::strong_rc_ptr<order_ticket_cache>> order_caches);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type internal_get_orders_main_slot(
      rpc::context& ctx,
      atfw::memory::stl::unordered_map<int64_t, atfw::util::memory::strong_rc_ptr<order_ticket_cache>>& order_caches,
      int32_t ttl);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type internal_get_orders_order(
      rpc::context& ctx,
      atfw::memory::stl::unordered_map<int64_t, atfw::util::memory::strong_rc_ptr<order_ticket_cache>>& order_caches);

  static bool is_order_cache_valid(const atfw::util::memory::strong_rc_ptr<order_ticket_cache>& order_cache);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type internal_batch_get_product_basic(
      rpc::context& ctx, int32_t order_type,
      atfw::memory::stl::unordered_map<
          atfw::trade::DTradeMarketProductKey, atfw::util::memory::strong_rc_ptr<market_product_cache>,
          atfw::trade_api::product_key_hash_type, atfw::trade_api::product_key_equal_type>& product_caches);

  static bool is_product_cache_valid(const atfw::util::memory::strong_rc_ptr<market_product_cache>& product_cache);

 private:
  void leak_checking_global_index(rpc::context& ctx);
  void cleanup_invalid_index_groups();
  static void init_stats_group(stats_group& group);
  static void update_stats_group(stats_group& group, gsl::string_view group_name);

  void build_recommend_order_ticket_order_group() const;
  void foreach_recommend_order_ticket_order_group(
      atfw::util::nostd::function_ref<void(const atapp::etcd_discovery_node::ptr_t&)>, uint64_t group_id) const;

  void build_search_order_ticket_order_group() const;
  void foreach_search_order_ticket_order_group(
      atfw::util::nostd::function_ref<void(const atapp::etcd_discovery_node::ptr_t&)>, uint64_t group_id) const;

  void setup_metrics();

 private:
  friend struct global_query_product_group_cache_custom_index;
  friend struct global_query_product_group_cache;
  friend struct global_query_product_combine_existed_cache;
  friend struct global_query_product_combine_existed_group;
  friend struct global_query_standard_price_group_cache;
  friend struct global_query_standard_price_combine_existed_cache;
  friend struct global_query_standard_price_combine_existed_group;
  friend struct global_search_cache_manager_internal_utility;

  bool need_cleanup_index_groups_;
  std::chrono::system_clock::time_point next_leak_checking_timepoint_;

  mutable bool need_rebuild_tradesvr_order_recommend_groups_;
  mutable bool need_rebuild_tradesvr_order_search_groups_;
  mutable std::vector<std::vector<atapp::etcd_discovery_node::ptr_t>> tradesvr_order_recommend_groups_;
  mutable std::vector<std::vector<atapp::etcd_discovery_node::ptr_t>> tradesvr_order_search_groups_;

  // area_product_view_key_with_group 里已经带了 custom_index , 所以不用再包一层
  atfw::util::memory::lru_map<area_product_view_key_with_group, search_index_view_cache,
                              area_product_view_key_with_group::hash_type, area_product_view_key_with_group::equal_type,
                              atfw::util::memory::lru_map_option<atfw::util::memory::compat_strong_ptr_mode::kStrongRc>>
      lru_cache_search_;  // 价格搜索缓存

  // area_product_view_key_with_group 里已经带了 custom_index , 所以不用再包一层
  atfw::memory::stl::unordered_map<area_product_view_key_with_group, search_index_view_bound_group,
                                   area_product_view_key_with_group::ignore_bound_hash_type,
                                   area_product_view_key_with_group::ignore_bound_equal_type>
      view_key_bound_;  // 价格搜索缓存
  std::atomic<size_t> lru_cache_search_count_;

  atfw::util::memory::lru_map<int64_t, order_ticket_cache, std::hash<int64_t>, std::equal_to<int64_t>,
                              atfw::util::memory::lru_map_option<atfw::util::memory::compat_strong_ptr_mode::kStrongRc>>
      lru_cache_order_detail_;
  // std::atomic<size_t> lru_cache_order_detail_count_;
  std::atomic<int64_t> lru_cache_order_detail_count_second_count_;
  std::atomic<int64_t> lru_cache_order_detail_count_minute_count_;
  time_t last_second_clear_timepoint_;
  time_t last_minute_clear_timepoint_;

  // 商品信息缓存，非搜索或推荐索引，不需要包custom_index
  atfw::util::memory::lru_map<atfw::trade::DTradeMarketProductKey, market_product_cache,
                              atfw::trade_api::product_key_hash_type, atfw::trade_api::product_key_equal_type,
                              atfw::util::memory::lru_map_option<atfw::util::memory::compat_strong_ptr_mode::kStrongRc>>
      lru_cache_product_detail_;
  std::atomic<size_t> lru_cache_product_detail_count_;

  // 这个是默认的无条件搜索缓存，也不需要 custom_index
  atfw::util::memory::lru_map<area_market_order_type_order_key, recommend_order_ticket_view_cache,
                              area_market_order_type_key_hash, area_market_order_type_key_equal,
                              atfw::util::memory::lru_map_option<atfw::util::memory::compat_strong_ptr_mode::kStrongRc>>
      lru_cache_recomend_order_ticket_default_[static_cast<size_t>(recommend_order_ticket_kind::kMax)];

  // area_product_view_key_with_group 里已经带了 custom_index , 所以不用再包一层
  atfw::util::memory::lru_map<area_product_view_key_with_group, recommend_order_ticket_view_cache,
                              area_product_view_key_with_group::hash_type, area_product_view_key_with_group::equal_type,
                              atfw::util::memory::lru_map_option<atfw::util::memory::compat_strong_ptr_mode::kStrongRc>>
      lru_cache_recomend_order_ticket_view_[static_cast<size_t>(recommend_order_ticket_kind::kMax)];
  // ignore_bound_hash_type ignore_bound_equal_type 忽略bound的hash和equal
  // area_product_view_key_with_group 里已经带了 custom_index , 所以不用再包一层
  atfw::memory::stl::unordered_map<
      area_product_view_key_with_group,
      absl::btree_map<global_trade_order_ticket_recommend_score_index_key,
                      atfw::util::memory::strong_rc_ptr<recommend_order_ticket_view_cache>>,
      area_product_view_key_with_group::ignore_bound_hash_type,
      area_product_view_key_with_group::ignore_bound_equal_type>
      recommend_order_ticket_lower_bound_view_[static_cast<size_t>(recommend_order_ticket_kind::kMax)];

  std::list<std::pair<std::chrono::system_clock::time_point, std::function<bool()>>> product_query_expire_list_;
  // product_query_group 里有带 custom_index 的索引
  atfw::memory::stl::unordered_map<int32_t, atfw::util::memory::strong_rc_ptr<product_query_group>>
      product_query_group_cache_;

  std::list<std::pair<std::chrono::system_clock::time_point, std::function<bool()>>> standard_price_query_expire_list_;
  atfw::memory::stl::unordered_map<int32_t, atfw::util::memory::strong_rc_ptr<standard_price_query_group>>
      standard_price_query_group_cache_;

  stats_group stats_search_;
  stats_group stats_recommend_order_ticket_;
  stats_group stats_query_product_;
  stats_group stats_order_;
  stats_group stats_product_;
  stats_group stats_standard_price_;
  std::atomic<size_t> stats_page_zero_cache_hit_count_sum_;
  std::atomic<size_t> stats_page_zero_cache_miss_count_sum_;

  std::unordered_map<int32_t, int64_t> market_id_anchoring_base_rate_map_;
};
