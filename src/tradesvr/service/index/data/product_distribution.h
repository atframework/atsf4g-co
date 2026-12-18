// Copyright 2026 atframework
// Create by owent on 2026-12-09

#pragma once

#include <config/excel_config_trade_market_index.h>
#include <config/server_frame_build_feature.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/common/svr.trade.common.pb.h>
#include <protocol/pbdesc/com.struct.trade.pb.h>
#include <protocol/pbdesc/svr.struct.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <absl/container/btree_map.h>

#include <log/log_wrapper.h>

#include <gsl/select-gsl.h>
#include <memory/rc_ptr.h>

#include <dispatcher/task_type_traits.h>

#include <rpc/rpc_common_types.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "data/index_algorithm.h"
#include "trade/trade_algorithm.h"

namespace rpc {
class context;
}

class product_price_pool;
class product_histogram;

class product_distribution : public atfw::util::memory::enable_shared_rc_from_this<product_distribution> {
 public:
  using ptr_type = atfw::util::memory::strong_rc_ptr<product_distribution>;

  using price_buckets_type = absl::btree_map<int64_t, atfw::trade::DTradeMarketProductOnSaleDistribution>;
  using price_percent_distribution_type = absl::btree_map<int64_t, atfw::trade::trade_product_percentage_info>;

  static constexpr const char* kProcessSourceTimer = "timer";

  enum class cycle_mode : uint8_t {
    kCurrent = 0,
    kLatest = 1,
  };

  enum class reload_mode : uint8_t {
    kSlotsOnly,
    kSearchOrder,
    kLabelsAndCustomIndex,
  };

 public:
  explicit product_distribution(atfw::trade::DTradeOrderTicketMeta::TypeCase order_type,
                                atfw::trade::DTradeMarketProductKey product_key);
  ~product_distribution();

  void init(int64_t order_distribution_version);

  void process(gsl::string_view source);

  void reload(reload_mode mode = reload_mode::kLabelsAndCustomIndex, bool price_rules_changed = false);

  bool reset_order_slot_cache();

  void dump(atfw::trade::trade_product_distribution_summary& output, bool with_summary, bool with_price_pool,
            int64_t cycle_id);

  void dump_index_key(atfw::trade::trade_product_index_key& output, bool need_summary = true,
                      bool need_price_pool = false);

  void dump_order_key(atfw::trade::trade_product_distribution_order_key& output, int64_t cycle_id,
                      int32_t order_slot_id, bool need_price_pool = false);

  void dump(atfw::trade::DTradeMarketProductBasicIndexInfo& output);
  void dump(atfw::trade::DTradeIndexRecommendIndexInfo& output);

  void on_index_slot_move_inout(const std::unordered_set<int32_t>& main_slot_ids, bool has_replicate);
  void on_order_slot_update(int64_t version);

  inline atfw::trade::DTradeOrderTicketMeta::TypeCase get_order_type() const noexcept { return order_type_; }

  bool has_price_stat() const noexcept;

  bool has_deal_stat() const noexcept;

  bool has_single_price_stat() const noexcept;

  inline const atfw::trade::DTradeMarketProductKey& get_product_key() const noexcept { return product_key_; }

  bool is_io_task_running() const noexcept;

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type await_io_task(rpc::context& ctx);

  inline bool with_main_index_slot() const noexcept { return slot_set_.runtime_with_main_slot; }

  inline bool with_replicate_index_slot() const noexcept { return slot_set_.runtime_with_replicate_slot; }

  const atfw::util::memory::strong_rc_ptr<product_price_pool>& get_price_pool() const noexcept {
    return slot_set_.price_pool;
  }

  int64_t get_cycle_id(cycle_mode mode) const noexcept;

  int64_t get_lowest_price(cycle_mode mode) const noexcept { return get_lowest_price(get_cycle_data(mode)); }

  const price_buckets_type* get_summary_price_stat_by_price(cycle_mode mode) const noexcept;

  const price_percent_distribution_type* get_summary_price_percentage(cycle_mode mode) const noexcept;

  const atfw::trade::trade_product_deal_statistics_data* get_summary_deal_stat(cycle_mode mode) const noexcept;

  int64_t get_summary_version(cycle_mode mode) const noexcept;

  int64_t get_price_pool_cycle_id(cycle_mode mode) const noexcept;

  const atfw::trade::trade_product_standard_price_info* get_price_pool_standard_price_info(
      cycle_mode mode) const noexcept;

  void merge_order_slot(const atfw::trade::trade_product_distribution_order_detail& sync_data,
                        bool update_timer_when_need = false);
  void merge_order_slot_price_deal_standard_price(const atfw::trade::trade_product_distribution_order_detail& sync_data,
                                                  bool update_timer_when_need = false);

  void merge_order_slot_price_deal_standard_price(const atfw::trade::trade_product_distribution_summary& sync_data,
                                                  bool update_timer_when_need = false);
  void merge_order_slot(const atfw::trade::trade_product_distribution_summary& sync_data,
                        bool update_timer_when_need = false);

  void dump_order_heartbeat(
      std::unordered_map<uint64_t,
                         ::google::protobuf::RepeatedPtrField<atfw::trade::trade_product_distribution_order_heartbeat>>&
          output);

  const product_index_hot_sale_key& get_current_index_hot_sale() const noexcept { return current_index_hot_sale_; }
  const product_index_hot_sale_key& get_stored_index_hot_sale() const noexcept { return stored_index_hot_sale_; }
  const product_index_custom_index_store_key& get_current_index_custom_index() const noexcept {
    return current_index_custom_index_;
  }
  const product_index_custom_index_store_key& get_stored_index_custom_index() const noexcept {
    return stored_index_custom_index_;
  }

  const product_index_search_key& get_current_index_search() const noexcept { return current_index_search_; }
  const product_index_search_key& get_stored_index_search() const noexcept { return stored_index_search_; }

  const product_index_single_price_key& get_current_index_single_price() const noexcept {
    return current_index_single_price_;
  }
  const product_index_single_price_key& get_stored_index_single_price() const noexcept {
    return stored_index_single_price_;
  }

  inline int32_t get_configure_index_main_slot_id() const noexcept { return slot_set_.configure_index_main_slot_id; }

  const atfw::trade::DTradeOrderTicketLabel& get_query_label() const noexcept { return label_; }

  bool match(const atfw::trade_api::product_label_view_key& label_view) const;

  /**
   * @brief 泄露检查
   *
   * @param group_id 传入分组ID
   * @return 如果整个商品泄露则返回true
   */
  bool run_leak_checking(int32_t group_id, int32_t order_type);

  bool match_rarity(int32_t rarity);

 private:
  using order_slot_stats_type = atfw::trade::trade_product_deal_statistics_data;

  struct order_slot_data_type {
    int32_t order_slot_id;
    int64_t version;

    std::chrono::system_clock::time_point next_io_timepoint;

    // 按价格下限保存完整区间。nullptr 表示还未收到快照，空表表示没有挂单。
    std::unique_ptr<price_buckets_type> price_stat;

    // 成交统计数据, nullptr表示未拉取成功过
    std::unique_ptr<order_slot_stats_type> deal_stat;

    std::unique_ptr<atfw::trade::trade_product_single_price_info> single_price_stat;

    explicit order_slot_data_type(int32_t sid);
  };

  struct order_slot_cycle {
    int64_t cycle_id;

    // 是否所有的数据都可用
    bool ready;
    // 就绪的历史周期冻结在售档位，成交统计仍可更新。
    bool price_ranges_frozen = false;
    // 换表时尚未收齐的历史快照继续使用同一份旧规则。
    excel::valid_price_rules_ptr pending_history_rules;

    std::chrono::system_clock::time_point next_heartbeat_timepoint;
    ::google::protobuf::Timestamp begin_time;
    ::google::protobuf::Timestamp end_time;

    // <order服slot_id, 对应order服slot数据>

    std::unordered_map<int32_t, atfw::util::memory::strong_rc_ptr<order_slot_data_type>> order_slots;
    std::unordered_set<atfw::util::memory::strong_rc_ptr<order_slot_data_type>> heartbeat_order_slots;

    uint64_t summary_order_ticket_count = 0;
    price_buckets_type summary_price_stat_by_price;
    price_percent_distribution_type summary_price_percentage;
    atfw::trade::trade_product_deal_statistics_data summary_deal_stat;
    int64_t summary_version;

    atfw::trade::trade_product_single_price_info summary_single_price_stat;

    order_slot_cycle(int64_t cid, int64_t initialize_version);
  };

  struct order_slot_set {
    // 只影响最新的cycle
    int64_t current_order_distribution_version;
    std::chrono::system_clock::time_point next_pull_latest_timepoint;
    std::chrono::system_clock::time_point unready_replicate_protect_timepoint;

    // 依据配置计算出的order服务slot id集合
    int32_t configure_index_main_slot_id;
    std::size_t configure_order_slot_count = 0;
    std::unordered_set<int32_t> configure_order_slot_ids;

    // 当前运行时配置
    bool runtime_with_main_slot;
    bool runtime_with_replicate_slot;

    // 引用的价格池
    atfw::util::memory::strong_rc_ptr<product_price_pool> price_pool;

    // 通常只需要记录3个版本，一个后备周期，一个就绪周期，和一个最新周期（可能为完成所有数据的同步）
    std::list<order_slot_cycle> cycle;
    std::unique_ptr<order_slot_cycle> backup_replicate_cycle;

    order_slot_set();
  };

 private:
  order_slot_cycle* get_cycle_data(int64_t cycle_id) noexcept;
  const order_slot_cycle* get_cycle_data(cycle_mode mode) const noexcept;
  int64_t get_lowest_price(const order_slot_cycle* cycle_data) const noexcept;

  bool is_order_slot_ready(const order_slot_data_type& order_slot_data) const noexcept;
  void make_replicate_cycle_backup(order_slot_cycle& cycle);

  void update_next_heartbeat_timepoint();
  void update_next_pull_latest_timepoint();
  bool is_latest_cycle_expired() const noexcept;
  void process_internal();
  void process_in_task(rpc::context& ctx, int64_t cycle_id, bool pull_latest, bool pull_price_pool,
                       std::vector<atfw::util::memory::strong_rc_ptr<order_slot_data_type>>&& pull_order_slots);
  void update_timer(bool check_previous = true);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type pull_product_distribution_from_index_main(rpc::context& ctx,
                                                                                               bool need_summary,
                                                                                               bool need_price_pool);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type pull_product_distribution_from_order(rpc::context& ctx,
                                                                                          bool need_price_pool);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type pull_product_distribution_from_order(
      rpc::context& ctx, int64_t cycle_id,
      const std::vector<atfw::util::memory::strong_rc_ptr<order_slot_data_type>>& target_slots, bool need_price_pool);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type pull_price_pool_only(rpc::context& ctx);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type pull_latest_cycle(rpc::context& ctx);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type pull_latest_cycle_from_order(rpc::context& ctx);

  void check_slot_cycle_ready(order_slot_cycle& cycle_data);
  void set_slot_cycle_ready(order_slot_cycle& cycle_data);
  void set_slot_cycle_unready(order_slot_cycle& cycle_data, bool reset_order_slot_version);
  void setup_slot_cycle(order_slot_cycle& cycle_data, const order_slot_cycle* previous_cycle);
  struct price_summary_change;
  void remove_slot(order_slot_cycle& cycle_data, int32_t slot_id, price_summary_change& change);
  atfw::util::memory::strong_rc_ptr<order_slot_data_type> add_slot(order_slot_cycle& cycle_data, int32_t slot_id,
                                                                   const order_slot_cycle* previous_cycle,
                                                                   price_summary_change& change);

  void internal_add_to_summary(order_slot_cycle& cycle_data,
                               const atfw::trade::DTradeMarketProductOnSaleDistribution& source_onsale,
                               price_summary_change& change);
  void internal_remove_from_summary(order_slot_cycle& cycle_data, price_buckets_type::iterator iter,
                                    const atfw::trade::DTradeMarketProductOnSaleDistribution& source_onsale,
                                    int32_t order_slot_id, price_summary_change& change);
  void internal_update_summary(order_slot_cycle& cycle_data,
                               const atfw::trade::DTradeMarketProductOnSaleDistribution* from,
                               const atfw::trade::DTradeMarketProductOnSaleDistribution* to, int32_t order_slot_id,
                               price_summary_change& change);
  void internal_update_summary_percentage(order_slot_cycle& cycle_data, const price_summary_change& change);

  bool internal_update_summary_deal_stat(order_slot_cycle& cycle_data,
                                         const atfw::trade::trade_product_deal_statistics_data* from,
                                         const atfw::trade::trade_product_deal_statistics_data* to);
  bool internal_rebuild_summary_deal_stat(order_slot_cycle& cycle_data, const order_slot_stats_type* previous_slot_stat,
                                          const order_slot_stats_type* next_slot_stat);

  bool internal_update_summary_single_price_stat(order_slot_cycle& cycle_data,
                                                 atfw::trade::trade_product_single_price_info* from,
                                                 const atfw::trade::trade_product_single_price_info* to,
                                                 int32_t slot_id);

  bool internal_rebuild_summary_single_price_stat(order_slot_cycle& cycle_data, int32_t skip_slot_id);

  bool need_update_summary_single_price_stat(const atfw::trade::trade_product_single_price_info& single,
                                             const atfw::trade::trade_product_single_price_info& summary,
                                             bool is_remove_op);

  bool reset_current_index_single_price(
      const atfw::trade_api::trade_order_ticket_recommend_single_price_value& min_price);

  void increase_summary_version(order_slot_cycle& cycle_data);

  void on_price_pool_changed();

  void on_histogram_changed(const atfw::util::memory::strong_rc_ptr<product_histogram>& hist);

  // 按 cycle_id 获取或创建周期数据，如果cycle_id过老则返回0
  std::pair<order_slot_cycle*, bool> mutable_cycle_data(int64_t cycle_id, const google::protobuf::Timestamp& end_time,
                                                        int32_t order_slot_id = 0);

  void normalize_custom_index();
  void update_index();

 private:
#if defined(PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS) && PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS
  friend class trade_index_action_test_access;
#endif
  friend class product_price_pool_access;
  friend class product_histogram;

  atfw::trade::DTradeOrderTicketMeta::TypeCase order_type_;
  atfw::trade::DTradeMarketProductKey product_key_;
  std::chrono::system_clock::time_point last_leak_check_valid_timepoint_;

  order_slot_set slot_set_;

  mutable task_type_trait::task_type io_task_;

  // 存储的索引Key
  atfw::trade::DTradeOrderTicketLabel label_;
  std::unordered_map<int32_t, std::vector<int64_t>> custom_index_;

  trade_index_timer_type::timer_wptr_t timer_handle_;
  bool process_timer_callback_;

  bool need_update_index_;
  std::chrono::system_clock::time_point next_retry_update_index_timepoint_;

  product_index_hot_sale_key current_index_hot_sale_;
  product_index_hot_sale_key stored_index_hot_sale_;
  product_index_custom_index_store_key current_index_custom_index_;
  product_index_custom_index_store_key stored_index_custom_index_;
  product_index_search_key current_index_search_;
  product_index_search_key stored_index_search_;

  product_index_single_price_key current_index_single_price_;
  product_index_single_price_key stored_index_single_price_;
};

namespace LOG_WRAPPER_FWAPI_NAMESPACE_ID {
template <class CharT>
struct formatter<product_distribution, CharT> : formatter<std::string, CharT> {
  template <class FormatContext>
  auto format(const product_distribution& pd, FormatContext& ctx) const {
    return LOG_WRAPPER_FWAPI_FORMAT_TO(ctx.out(), "product_distribution {}:{}:{}(type={})@{}",
                                       pd.get_product_key().area_code(), pd.get_product_key().trade_market_id(),
                                       pd.get_product_key().trade_product_id(),
                                       static_cast<int32_t>(pd.get_order_type()), reinterpret_cast<const void*>(&pd));
  }
};
}  // namespace LOG_WRAPPER_FWAPI_NAMESPACE_ID
