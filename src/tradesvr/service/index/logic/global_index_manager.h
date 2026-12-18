// Copyright 2026 atframework
// Create by owent on 2026-12-09

#pragma once

#include <design_pattern/singleton.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <google/protobuf/timestamp.pb.h>
#include <protocol/config/com.struct.trade.config.pb.h>
#include <protocol/pbdesc/com.struct.trade.pb.h>
#include <protocol/pbdesc/svr.const.err.pb.h>
#include <protocol/pbdesc/svr.local.table.pb.h>
#include <protocol/pbdesc/trade_index_service.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <absl/container/btree_map.h>
#include <absl/container/flat_hash_map.h>

#include <rpc/db/local_db_interface.atfw.gen.h>

#include <config/excel_config_trade_market_index.h>
#include <config/logic_config.h>
#include <log/log_wrapper.h>
#include <memory/lru_map.h>
#include <memory/rc_ptr.h>
#include <rpc/rpc_common_types.h>
#include <time/time_utility.h>

#include <utility/protobuf_mini_dumper.h>

#include <config/server_frame_build_feature.h>

#include <trade/sharding.h>
#include <trade/trade_algorithm.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "data/index_algorithm.h"
#include "data/product_distribution.h"
#include "data/product_histogram.h"
#include "data/product_price_pool.h"

namespace rpc {
class context;
};

struct IndexSlotKey {
  int32_t area_code{0};
  int32_t slot_id{0};
  atfw::trade_api::index_cycle_id_type cycle_id{0};
  atfw::trade::DTradeMarketProductKey product_key;

  IndexSlotKey() = default;

  IndexSlotKey(int32_t area_code_, int32_t slot_id_, atfw::trade_api::index_cycle_id_type cycle_id_ = 0)
      : area_code(area_code_), slot_id(slot_id_), cycle_id(cycle_id_) {}

  IndexSlotKey(int32_t area_code_, int32_t slot_id_, atfw::trade_api::index_cycle_id_type cycle_id_,
               const atfw::trade::DTradeMarketProductKey& product_key_)
      : IndexSlotKey(area_code_, slot_id_, cycle_id_) {
    set_product_key(product_key_);
  }

  inline void set_area_code(int32_t area) noexcept { area_code = area; }

  inline void set_slot_id(int32_t slot_id_) noexcept { slot_id = slot_id_; }

  inline void set_cycle_id(const atfw::trade_api::index_cycle_id_type& cycle) noexcept { cycle_id = cycle; }

  inline void set_product_key(const atfw::trade::DTradeMarketProductKey& key) noexcept {
    protobuf_copy_message(product_key, key);
    set_area_code(key.area_code());
  }

  void Debug() {
    FWLOGDEBUG("IndexSlotKey area_code {}, slot_id {}, cycle_id {}, product_key (market_id {}, product_id {})",
               area_code, slot_id, cycle_id, product_key.trade_market_id(), product_key.trade_product_id());
  }
};

// NOLINTNEXTLINE(misc-multiple-inheritance)
class global_index_manager : public atfw::util::design_pattern::singleton<global_index_manager>,
                             public std::enable_shared_from_this<global_index_manager> {
 public:
  using cycle_id_type = atfw::trade_api::index_cycle_id_type;

 protected:
  global_index_manager();

 public:
  ~global_index_manager() = default;

  const excel::valid_price_rules& get_onsale_price_rules(int32_t market_id);
  excel::valid_price_rules_ptr get_previous_price_rules(int32_t market_id,
                                                        std::chrono::system_clock::time_point cycle_end) const;

  int init();
  void ready();
  void tick();
  void reload();
  void stop();
  bool is_stopped();

  // hpa回调
  bool is_hpa_ready();
  bool is_hpa_stateful();

  void force_trigger_leak_checking();

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type condition_index(rpc::context& ctx,
                                                                     const atfw::trade::SSTradeConditionIndexReq& req,
                                                                     atfw::trade::SSTradeConditionIndexRsp& rsp);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type query_standard_price(
      rpc::context& ctx, const atfw::trade::SSTradeIndexQueryStandardPriceReq& req,
      atfw::trade::SSTradeIndexQueryStandardPriceRsp& rsp);

  std::string cmd_show_product_distribution(int32_t area_code, int32_t market_id, int32_t product_id,
                                            int32_t order_type);

 private:
  bool timer_tick();

 public:
  // product standard price update cycle
  static cycle_id_type get_cycle_id(time_t time_sec) { return time_sec; }
  static cycle_id_type get_cycle_id(const ::google::protobuf::Timestamp& timestamp);

  void update_index_etcd_revision(int64_t discovery_version);
  int64_t get_loaded_index_etcd_revision() const noexcept;

  void update_order_etcd_revision(int64_t discovery_version);
  int64_t get_loaded_order_etcd_revision() const noexcept;

  static bool compare_timer_less_equal(const trade_index_timer_type::timer_t& timer_inst,
                                       std::chrono::system_clock::time_point timepoint);
  trade_index_timer_type::timer_wptr_t insert_timer(std::chrono::system_clock::time_point timeout,
                                                    const product_distribution::ptr_type&, gsl::string_view timer_type);

  product_price_pool::ptr_type mutable_price_pool(const atfw::trade::DTradeMarketProductKey& product_key);
  product_price_pool::ptr_type mutable_price_pool(const atfw::trade::DTradeStandardPriceKey& product_price_key,
                                                  int32_t group_id);
  product_price_pool::ptr_type get_price_pool(const atfw::trade::DTradeStandardPriceKey& product_price_key,
                                              int32_t group_id) const;

  product_distribution::ptr_type get_product_distribution(int32_t order_type,
                                                          const atfw::trade::DTradeMarketProductKey& product_key) const;

  product_histogram::ptr_type get_product_histogram(const atfw::trade::DTradeMarketProductKey& product_key);

  void schedule_reload();
  void schedule_index_distribution_change();
  void schedule_order_distribution_change();

  std::chrono::system_clock::time_point get_order_distribution_stable_timepoint() const noexcept;

  bool update_index(const product_distribution::ptr_type::weak_type& watcher);
  void remove_index(product_distribution& pd);

 private:
#if defined(PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS) && PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS
  friend class trade_index_action_test_access;
#endif

  // 交易行聚合数据
  using product_distribution_map_type =
      std::unordered_map<atfw::trade::DTradeMarketProductKey, product_distribution::ptr_type,
                         atfw::trade_api::product_key_hash_type, atfw::trade_api::product_key_equal_type>;

  struct group_market_index_set {
    // 热销推荐排序(有上架->销量->商品ID)
    using hot_sale_index_type = absl::btree_map<product_index_hot_sale_key, product_distribution::ptr_type>;
    hot_sale_index_type hot_sale;

    // 自定义索引推荐排序((索引类型, 索引值)->(有上架->稀有度(高到低)->推荐分->商品ID))
    // 由于稀有度是限定范围，有上架优先混排。所以实际提取需要分别拉取有上架和无上价再组合
    using custom_index_one_index_type = absl::btree_map<product_index_custom_index_key, product_distribution::ptr_type>;
    struct custom_index_pair_hash {
      std::size_t operator()(const product_index_custom_index_pair& key) const noexcept;
    };
    using custom_index_by_index_type =
        std::unordered_map<product_index_custom_index_pair, custom_index_one_index_type, custom_index_pair_hash>;
    custom_index_by_index_type custom_index;

    // 返回 false 表示某个必要条件没有候选。返回 true 且 selected 为空时走普通搜索索引。
    bool select_custom_index(const atfw::trade::DTradeProductSearchRule& rule,
                             const custom_index_one_index_type*& selected) const;
    std::size_t erase_custom_index(const product_index_custom_index_store_key& stored);

    // 搜索排序(有上架->稀有度(低到高)->类型(武器>饰品>防具)->价格(低到高)->商品ID)
    using search_index_type = absl::btree_map<product_index_search_key, product_distribution::ptr_type>;
    search_index_type search_index;

    using product_min_price_index_type =
        absl::btree_map<atfw::trade_api::trade_order_ticket_recommend_single_price_value,
                        std::unordered_set<product_distribution::ptr_type>>;
  };

  struct group_market_data_type {
    // 商品指标管理<atfw::trade::DTradeOrderTicketMeta::TypeCase, product_distribution_map_type>
    std::unordered_map<int32_t, product_distribution_map_type> product_data;

    // <atfw::trade::DTradeOrderTicketMeta::TypeCase, group_market_index_set>
    std::unordered_map<int32_t, group_market_index_set> query_index;

    product_distribution::ptr_type find_product(int32_t order_type,
                                                const atfw::trade::DTradeMarketProductKey& key) const;
    void remove_index(const product_distribution& product);
  };

  struct group_data_type {
    int32_t area_code = 0;
    int32_t group_id = 0;
    bool initialized = false;
    // 当前托管 Slot ID
    bool slot_distribution_ready = false;
    bool previously_had_slots = false;
    std::unordered_set<int32_t> current_main_slot_ids;
    std::unordered_set<int32_t> current_replicate_slot_ids;
    std::unordered_set<atapp::etcd_discovery_node::ptr_t> current_group_service_server_ids;

    // 商品历史指标
    std::unordered_map<atfw::trade::DTradeMarketProductKey, product_histogram::ptr_type,
                       atfw::trade_api::product_key_hash_type, atfw::trade_api::product_key_equal_type>
        product_histogram_data;

    // 交易行数据
    absl::flat_hash_map<int32_t, std::unique_ptr<group_market_data_type>> market_data;

    // 价格池数据
    std::unordered_map<atfw::trade::DTradeStandardPriceKey, product_price_pool::ptr_type,
                       atfw::trade_api::standard_price_key_hash_type, atfw::trade_api::standard_price_key_equal_type>
        price_pool_data;

    bool has_slots() const { return !current_main_slot_ids.empty() || !current_replicate_slot_ids.empty(); }
    bool has_product(const atfw::trade::DTradeMarketProductKey& key) const;

    inline group_data_type() {}
  };

  // <group_id, group_data>
  using group_map_type = absl::flat_hash_map<int32_t, std::unique_ptr<group_data_type>>;

  // <area_code, <group_id, ...>>
  using area_group_data_type = absl::flat_hash_map<int32_t, std::unique_ptr<group_map_type>>;

 private:
  void leak_checking_global_index();
  void leak_checking_group(int32_t area_code, int32_t group_id, group_data_type& group);

  group_data_type* get_global_index(int32_t area_code, int32_t slot_id) const;
  group_data_type* get_global_index(const atfw::trade::DTradeMarketProductKey& product_key) const;
  group_market_data_type* get_market_data(int32_t area_code, int32_t slot_id, int32_t market_id) const;
  group_market_data_type* get_market_data(const atfw::trade::DTradeMarketProductKey& product_key) const;

  int32_t search_custom_search_combined_index(rpc::context& ctx, int32_t slot_id,
                                              const atfw::trade::DTradeRecommendProductRule& search_rule,
                                              const atfw::trade::DTradeIndexCustomSearchRule& custom_query,
                                              atfw::trade::DTradeRecommendProductResult& data);
  int32_t search_global_by_custom_search(const atfw::trade::DTradeIndexCustomSearchRule& search_rule,
                                         const group_market_index_set::custom_index_one_index_type& index_data,
                                         const atfw::trade_api::product_label_view_key* query_label,
                                         atfw::trade::DTradeIndexCustomSearchResult& output);

  // 抽离的公共操作
  group_market_index_set* get_global_index_order_type_data(rpc::context& ctx, int32_t area_code, int32_t slot_id,
                                                           int32_t market_id, int32_t order_type);

  int32_t search_hot_product(rpc::context& ctx, int32_t slot_id,
                             const atfw::trade::DTradeRecommendProductRule& search_rule,
                             atfw::trade::DTradeRecommendProductResult& output);

  int32_t custom_search_product(rpc::context& ctx, int32_t slot_id,
                                const atfw::trade::DTradeRecommendProductRule& input_rule,
                                atfw::trade::DTradeRecommendProductResult& output);

  void reload_slot_configure();
  product_distribution::reload_mode update_product_index_versions();
  void update_index_slot_distribution(bool reload_configure = false);
  void rebuild_local_slot_distribution();
  void reload_area_products(int32_t area_code, group_map_type& area_groups);
  void update_order_slot_distribution();
  void initialize_group(int32_t area_code, int32_t group_id, group_data_type& group_data);
  void cleanup_invalid_area_codes();
  void cleanup_invalid_groups();
  void cleanup_group_data(int32_t area_code, group_data_type& group_data);
  void cleanup_by_configure();
  void setup_delay_cleaup();
  void remove_product_from_group(group_data_type& group_data, group_market_data_type& market_data,
                                 atfw::trade::DTradeOrderTicketMeta::TypeCase order_type,
                                 const atfw::trade::DTradeMarketProductKey& product_key);
  void remove_price_pool_from_group(group_data_type& group_data, const atfw::trade::DTradeStandardPriceKey& price_key);

  product_histogram::ptr_type mutable_product_histogram(const atfw::trade::DTradeMarketProductKey& product_key,
                                                        bool& is_main_node);
  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type fetch_product_histogram(
      rpc::context& ctx, const atfw::trade::DTradeMarketProductKey& product_key, int64_t cycle,
      atfw::trade::SSTradeProductHistogramPullRsp& rsp);

 public:
  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type pull_main_product_histogram(
      rpc::context& ctx, const atfw::trade::DTradeMarketProductKey& product_key, int32_t ttl,
      atfw::trade::SSTradeProductHistogramPullRsp& rsp);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type fetch_product_histogram_distribution(
      rpc::context& ctx, const atfw::trade::SSTradeIndexGetReq& req, atfw::trade::SSTradeIndexGetRsp& rsp);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type batch_fetch_product_distribution(
      rpc::context& ctx, const atfw::trade::SSTradeBatchGetBasicIndexReq& req,
      atfw::trade::SSTradeBatchGetBasicIndexRsp& rsp);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type fetch_product_price_percentage(
      rpc::context& ctx, const atfw::trade::SSTradeGetProductPermilleReq& req,
      atfw::trade::SSTradeGetProductPermilleRsp& rsp);

  void schedule_product_distribution_heartbeat(const atfw::util::memory::weak_rc_ptr<product_distribution>& watcher);
  void schedule_product_distribution_sync(const atfw::util::memory::weak_rc_ptr<product_distribution>& watcher,
                                          bool with_price_pool);
  void do_product_distribution_heartbeat(rpc::context& ctx);
  void do_product_distribution_sync(rpc::context& ctx);
  void do_product_distribution_sync_one(rpc::context& ctx, const atapp::etcd_discovery_node& node,
                                        atfw::trade::SSTradeProductDistributionReplicateChangeSync& sync_body);
  void do_product_distribution_sync_one(rpc::context& ctx, uint64_t server_id,
                                        atfw::trade::SSTradeProductDistributionReplicateChangeSync& sync_body);

  void mark_product_histogram_db_new_data(const atfw::trade::DTradeMarketProductKey& product_key);

 private:
  constexpr static const int32_t kIndexMarkeType =
      static_cast<int32_t>(PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS);

  struct product_index_versions {
    std::size_t commodity = 0;
    std::size_t item_type = 0;
    std::size_t search_order = 0;
    bool initialized = false;
  };

  product_index_versions product_index_versions_;
  excel::valid_price_cache market_onsale_price_rules_;
  struct price_rule_change {
    std::chrono::system_clock::time_point changed_at;
    excel::valid_price_rules_ptr previous;
  };
  std::unordered_map<int32_t, price_rule_change> market_price_rule_changes_;
  area_group_data_type global_index_;
  trade_index_timer_type::timer_wptr_t global_index_cleanup_timer_handle_;
  std::pair<bool, std::chrono::system_clock::time_point> schedule_reload_action_;
  std::pair<bool, std::chrono::system_clock::time_point> schedule_index_distribution_action_;
  std::pair<bool, std::chrono::system_clock::time_point> schedule_order_distribution_action_;

  trade_index_timer_type timers_;

  time_t last_process_slot_timepoint_;
  std::chrono::system_clock::time_point next_leak_checking_timepoint_;

  int64_t index_distribute_etcd_revision_;
  int64_t index_loaded_etcd_revision_;
  int64_t order_distribute_etcd_revision_;
  int64_t order_loaded_etcd_revision_;

  int32_t last_process_slot_index_;

  // ============================ Lazy-sync ============================
  std::unordered_set<product_distribution::ptr_type> pending_hearbeat_product_distribution_;
  std::unordered_map<product_distribution::ptr_type, bool> pending_sync_product_distribution_;

  // hpa
  time_t hpa_need_ready_timepoint_;
  time_t hpa_stop_timepoint_;
};

namespace LOG_WRAPPER_FWAPI_NAMESPACE_ID {
template <typename Char>
struct formatter<IndexSlotKey, Char> : formatter<std::string> {
  template <class FormatContext>
  auto format(const IndexSlotKey& key, FormatContext& ctx) const {
    return LOG_WRAPPER_FWAPI_FORMAT_TO(
        ctx.out(), "IndexSlotKey (area_code {}, slot_id {}, cycle_id {}, trade_market_id {}, trade_product_id {})",
        key.area_code, key.slot_id, key.cycle_id, key.product_key.trade_market_id(),
        key.product_key.trade_product_id());
  }
};
}  // namespace LOG_WRAPPER_FWAPI_NAMESPACE_ID

namespace atframework {
namespace trade {
namespace config {
class tradesvr_index_cfg;
}
}  // namespace trade
}  // namespace atframework

const atfw::trade::config::tradesvr_index_cfg& tradesvr_index_get_service_cfg();
