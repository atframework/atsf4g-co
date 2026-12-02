// Copyright 2026 atframework
// Created by owent on 2026-11-30

#pragma once

#include <design_pattern/singleton.h>

#include <gsl/select-gsl.h>
#include <nostd/function_ref.h>

#include <atframe/etcdcli/etcd_discovery.h>

//clang-format off
#include <config/compiler/protobuf_prefix.h>
//clang-format on

#include <protocol/common/svr.trade.common.pb.h>
#include <protocol/pbdesc/com.struct.trade.pb.h>
#include <protocol/pbdesc/svr.struct.trade.pb.h>
#include <protocol/pbdesc/trade_order_service.pb.h>

//clang-format off
#include <config/compiler/protobuf_suffix.h>
//clang-format on

#include <memory/object_stl_unordered_map.h>

#include <config/server_frame_build_feature.h>

#include <absl/container/btree_map.h>
#include <absl/container/btree_set.h>
#include <absl/container/node_hash_map.h>

#include <lock/lock_holder.h>
#include <mem_pool/lru_map.h>
#include <time/jiffies_timer.h>

#include <memory/object_allocator.h>

#include <dispatcher/task_type_traits.h>
#include <rpc/rpc_common_types.h>

#include <trade/trade_algorithm.h>
#include <trade/trade_index_ulility.h>

#include <chrono>
#include <list>
#include <map>
#include <memory>
#include <queue>
#include <tuple>
#include <unordered_map>
#include <utility>

#include "data/order_ticket.h"

namespace PROJECT_NAMESPACE_ID {
namespace config {
class ExcelTradeCommodity;
};
};  // namespace PROJECT_NAMESPACE_ID

namespace rpc {
class context;
};

namespace atframework {
namespace trade {
class trade_order_ticket_key;
class table_trade_product_metric_blob_data;
class table_trade_product_calculate_pool_blob_data;
class SSTradePoolCycleHeartBeatRsp;
}  // namespace trade
}  // namespace atframework

class order_ticket;

enum class EnProductOnSaleUpdateType : int8_t {
  kAdd = 0,
  kDel,
  kUpdate,
};

class internal_algorithm_for_order_ticket_common;
class internal_algorithm_for_order_ticket_price;
class internal_algorithm_for_order_ticket_recommend_score;
class internal_algorithm_for_leak_checking;

class ATFW_UTIL_SYMBOL_LOCAL global_order_manager
    : public atfw::util::design_pattern::local_singleton<global_order_manager> {
 private:
  friend class internal_algorithm_for_order_ticket_common;
  friend class internal_algorithm_for_order_ticket_price;
  friend class internal_algorithm_for_order_ticket_recommend_score;
  friend class internal_algorithm_for_leak_checking;

  using slot_timer_type = atfw::util::time::jiffies_timer<>;
  // 拍卖行sp结算周期历史
  struct ATFW_UTIL_SYMBOL_LOCAL calculate_pool_cycle_cache {
    std::set<time_t> calculate_cycle_idx_list;  // 结算周期历史
    std::set<int32_t> unfinish_product_ids;     // 当前结算周期未完成结算商品id
  };

  using trade_market_sp_calculate_cycle_history_map_type =
      atfw::memory::stl::unordered_map<std::pair<int32_t, int32_t>, calculate_pool_cycle_cache,
                                       atfw::trade_api::trade_pair_hash_type, atfw::trade_api::trade_pair_equal_type>;

  struct ATFW_UTIL_SYMBOL_LOCAL distribution_order_idx {
    int32_t order_type;
    bool need_sp_info;
    atfw::trade::DTradeMarketProductKey key;

    distribution_order_idx(int32_t type, bool need_sp, const atfw::trade::DTradeMarketProductKey& product_key);
  };

  struct ATFW_UTIL_SYMBOL_LOCAL product_sp_sync_key {
    int32_t slot_id;
    int32_t order_type;
    atfw::trade::DTradeMarketProductKey key;
    product_sp_sync_key() : slot_id(0), order_type(0) {}
    product_sp_sync_key(int32_t slot_idx, int32_t type, const atfw::trade::DTradeMarketProductKey& product_key);
  };
  // 拍卖行挂单数据待同步
  using global_pending_sync_product_list_type =
      atfw::memory::stl::unordered_map<std::pair<int32_t, int32_t>, std::vector<distribution_order_idx>,
                                       atfw::trade_api::trade_pair_hash_type, atfw::trade_api::trade_pair_equal_type>;

  struct ATFW_UTIL_SYMBOL_LOCAL pending_calculate_product_info {
    int32_t calculate_pool_id;
    int32_t calculate_sp_cycle_idx;
    std::queue<int32_t> product_ids;

    pending_calculate_product_info() : calculate_pool_id(0), calculate_sp_cycle_idx(0) {}
    void clear() {
      calculate_pool_id = 0;
      calculate_sp_cycle_idx = 0;
      std::queue<int32_t> empty = {};
      product_ids.swap(empty);
    }
  };

  using global_pending_calculate_product_list_type =
      std::map<int32_t, atfw::memory::stl::unordered_map<std::pair<int32_t, int32_t>, pending_calculate_product_info,
                                                         atfw::trade_api::trade_pair_hash_type,
                                                         atfw::trade_api::trade_pair_equal_type>>;

 public:
  using trade_order_ticket_price_index_key = atfw::trade_api::trade_order_ticket_price_index_key;
  using trade_order_ticket_recommend_score_index_key = atfw::trade_api::trade_order_ticket_recommend_score_index_key;

 protected:
  global_order_manager();

 public:
  ~global_order_manager();

  int tick();
  int init();
  int reload();
  void ready();
  void stop();
  void cleanup();
  bool is_closing();
  bool is_closed();

  void refresh_order_index(rpc::context& ctx);
  void schedule_update_order_index(const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr);

  std::string cmd_show_order_lock_status(int32_t product_id, int32_t order_type);
  void force_trigger_leak_checking();
  std::string show_non_ticket_memory_count_info();

 public:
  /**
   * @brief 确保数据可读（已拉取Meta数据）
   *
   * @param ctx RPC上下文
   * @param key 委托单key
   * @param output 输出的数据
   *
   * @return 错误码或0
   */
  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type mutable_readable_order_ticket(
      rpc::context& ctx, const atfw::trade::trade_order_ticket_key& key,
      atfw::util::memory::strong_rc_ptr<order_ticket>& output);

  /**
   * @brief 确保数据可写（已拉取详细数据）
   *
   * @param ctx RPC上下文
   * @param key 委托单key
   * @param output 输出的数据
   *
   * @return 错误码或0
   */
  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type mutable_writeable_order_ticket(
      rpc::context& ctx, const atfw::trade::trade_order_ticket_key& key,
      atfw::util::memory::strong_rc_ptr<order_ticket>& output);

  bool is_forbidden_mutable_writeable_order_ticket();

  int32_t async_mutable_writeable_order_ticket(rpc::context& ctx,
                                               atfw::util::memory::strong_rc_ptr<order_ticket> order_ticket_ptr);
  int32_t async_save_order_ticket(rpc::context& ctx, atfw::util::memory::strong_rc_ptr<order_ticket> order_ticket_ptr);
  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type publish_order(
      rpc::context& ctx, const atfw::trade::DTradeOrderTicketMeta& meta, uint64_t operator_server_id,
      const PROJECT_NAMESPACE_ID::DUserIDKey& operator_user_key);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type cancel_order(
      rpc::context& ctx, const atfw::trade::SSTradeOrderCancelOrderReq& req,
      atfw::trade::SSTradeOrderCancelOrderRsp& rsp, uint64_t operator_server_id,
      const PROJECT_NAMESPACE_ID::DUserIDKey* operator_user_key, int64_t acknowledge_event_id);

  void remove_order(rpc::context& ctx, const atfw::trade::trade_order_ticket_key& key,
                    atfw::util::memory::strong_rc_ptr<order_ticket>* output = nullptr);

  void fetch_sales_order(rpc::context& ctx, const atfw::trade::SSTradeOrderFetchSalesOrderReq& req,
                         atfw::trade::SSTradeOrderFetchSalesOrderRsp& rsp);

  void fetch_purchase_order(rpc::context& ctx, const atfw::trade::SSTradeOrderFetchPurchaseOrderReq& req,
                            atfw::trade::SSTradeOrderFetchPurchaseOrderRsp& rsp);

  int32_t fetch_lock(rpc::context& ctx, const atfw::trade::SSTradeOrderFetchLockOrderReq& req,
                     atfw::trade::SSTradeOrderFetchLockOrderRsp& rsp);

  int32_t fetch_unlock(rpc::context& ctx, const atfw::trade::SSTradeOrderFetchUnlockOrderReq& req,
                       atfw::trade::SSTradeOrderFetchUnlockOrderRsp& rsp);

  bool is_valid_area_code(int32_t area_code) const noexcept;

  int32_t search(rpc::context& ctx, int32_t area_code, atfw::trade::DTradeOrderTicketMeta::TypeCase order_type,
                 const atfw::trade::DTradeOrderTicketSearchRule& query, int32_t count,
                 ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeOrderTicketMeta>& output,
                 bool& query_has_more_data);

  int32_t recommend(rpc::context& ctx, const atfw::trade::DTradeRecommendOrderTicketRule& query,
                    atfw::trade::DTradeRecommendOrderTicketResult& output);

  void force_trigger_order_ticket_timer(rpc::context& ctx,
                                        atfw::util::memory::strong_rc_ptr<order_ticket> order_ticket_ptr);

  gsl::string_view mark_order_ticket_slot_order_type_dirty(rpc::context& ctx, int32_t area_code, int32_t slot_id,
                                                           atfw::trade::DTradeOrderTicketMeta::TypeCase order_type,
                                                           bool debug_order_ticket_dirty = false);

  void trade_slot_transfer_notify(
      rpc::context& ctx,
      const ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeOrderSlotTransferSync>& transfer_data);

  void fetch_product_by_index(rpc::context& ctx, const atfw::trade::SSTradeOrderProductLoadReq& req,
                              atfw::trade::SSTradeOrderProductLoadRsp& rsp);

  int32_t fetch_hot_sale(rpc::context& ctx, const atfw::trade::SSTradeOrderFetchProductHotSaleReq& req,
                         atfw::trade::SSTradeOrderFetchProductHotSaleRsp& rsp);

  atfw::util::memory::strong_rc_ptr<atfw::trade::trade_product_standard_price_summary>
  get_current_product_sp_info_by_price_key(const atfw::trade::DTradeStandardPriceKey& price_key) {
    return const_cast<global_order_manager*>(this)->get_mutable_current_product_sp_info_by_price_key(price_key);
  }

  atfw::util::memory::strong_rc_ptr<atfw::trade::trade_product_standard_price_summary>
  get_mutable_current_product_sp_info_by_price_key(const atfw::trade::DTradeStandardPriceKey& product_key);

  atfw::util::memory::strong_rc_ptr<atfw::trade::trade_product_standard_price_summary>
  get_current_product_sp_info_by_product_key(const atfw::trade::DTradeMarketProductKey& product_key);

  // 查询热销的top n 商品 和 溢价率 的 top n商品
  int32_t get_top_sale_and_top_premium_product_by_last_calculate_cycle(
      rpc::context& ctx, int32_t area_code, int32_t market_id, atfw::trade::DTradeOrderTicketMeta::TypeCase order_type,
      size_t sale_top_n, size_t premium_top_n,
      ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeMarketProductKey>* sale_out_ptr,
      ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeMarketProductKey>* premium_out_ptr) const;

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type get_current_calculate_cycle_from_db_by_market_id(
      rpc::context& ctx, int32_t area_code, int32_t market_id, int32_t* out_cycle) const;

  void add_io_event_busy() noexcept;

  void resume_io_event_busy() noexcept;

  using slot_product_sales_order_count_map_type =
      std::map<int32_t,
               absl::node_hash_map<atfw::trade::DTradeMarketProductKey, size_t, atfw::trade_api::product_key_hash_type,
                                   atfw::trade_api::product_key_equal_type,
                                   // allocator begin
                                   atfw::memory::object_allocator::allocator<
                                       std::pair<const atfw::trade::DTradeMarketProductKey, size_t>>
                                   // allocator end
                                   >>;

  slot_product_sales_order_count_map_type get_current_slot_product_sales_count();

  void global_metrics_increase_order_ticket_db_read_retry_counter();

  void global_metrics_increase_product_onsale_ticket_counter();

  void global_metrics_decrease_product_onsale_ticket_counter();

  void global_metrics_increase_order_ticket_db_save_retry_counter();

  void global_metrics_increase_order_ticket_fetch_meta_counter(int64_t offset = 1);

  void global_metrics_increase_order_ticket_fetch_details_counter(int64_t offset = 1);

  void global_metrics_increase_order_ticket_dump_wal_snapshot_counter(int64_t offset = 1);

  void global_metrics_increase_order_ticket_constructor_counter(
      atfw::trade::DTradeOrderTicketMeta::TypeCase order_type);

  void global_metrics_increase_order_ticket_destructor_counter(atfw::trade::DTradeOrderTicketMeta::TypeCase order_type);

 private:
  void merge_order_price_stat_brief(const atfw::trade::trade_product_order_price_statistics_info& in_stat_info,
                                    atfw::trade::trade_product_order_price_statistics_info& out_stat_info);

  rpc::result_code_type::value_type mutable_order_ticket(rpc::context& ctx,
                                                         const atfw::trade::trade_order_ticket_key& key,
                                                         atfw::util::memory::strong_rc_ptr<order_ticket>& output,
                                                         bool& from_recycle_bin);
  void mark_need_broadcast(const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr);

 public:
  // 委托单 - ID 索引
  using order_ticket_id_map_type = absl::node_hash_map<int64_t, atfw::util::memory::strong_rc_ptr<order_ticket>>;

  struct ATFW_UTIL_SYMBOL_LOCAL order_ticket_type_product_map_type {
    order_ticket_id_map_type id_index;
    absl::node_hash_map<atfw::trade::DTradeMarketProductKey, order_ticket_id_map_type,
                        atfw::trade_api::product_key_hash_type, atfw::trade_api::product_key_equal_type>
        product_index;
  };

 private:
  // 委托单 - (价格, ID) 索引
  using order_ticket_price_map_type =
      absl::btree_map<atfw::trade_api::trade_order_ticket_price_index_key,
                      atfw::util::memory::strong_rc_ptr<order_ticket>,
                      std::less<atfw::trade_api::trade_order_ticket_price_index_key>,
                      atfw::memory::object_allocator::map_allocator<atfw::trade_api::trade_order_ticket_price_index_key,
                                                                    atfw::util::memory::strong_rc_ptr<order_ticket>>>;
  using order_ticket_recommend_score_map_type = absl::btree_map<
      atfw::trade_api::trade_order_ticket_recommend_score_index_key, atfw::util::memory::strong_rc_ptr<order_ticket>,
      std::less<atfw::trade_api::trade_order_ticket_recommend_score_index_key>,
      atfw::memory::object_allocator::map_allocator<atfw::trade_api::trade_order_ticket_recommend_score_index_key,
                                                    atfw::util::memory::strong_rc_ptr<order_ticket>>>;

  // 委托单 - Recycle 索引
  using order_ticket_recycle_timer_key = std::pair<time_t, int64_t>;
  using order_ticket_recycle_data_type =
      std::pair<order_ticket_recycle_timer_key, atfw::util::memory::strong_rc_ptr<order_ticket>>;
  using order_ticket_recycle_id_map_type = absl::node_hash_map<int64_t, order_ticket_recycle_data_type>;

  // 委托单 - (商品Key) -> (价格, ID) 索引
  using order_ticket_product_price_map_type =
      absl::node_hash_map<atfw::trade::DTradeMarketProductKey,
                          atfw::util::memory::strong_rc_ptr<order_ticket_price_map_type>,
                          atfw::trade_api::product_key_hash_type, atfw::trade_api::product_key_equal_type>;

  // 价格索引 - 一层类型
  using order_ticket_label_one_type_price_map_type =
      absl::node_hash_map<int32_t, atfw::util::memory::strong_rc_ptr<order_ticket_price_map_type>>;
  // 价格索引 - 二层类型
  using order_ticket_label_two_types_price_map_type =
      absl::node_hash_map<int32_t, atfw::util::memory::strong_rc_ptr<order_ticket_label_one_type_price_map_type>>;
  // 价格索引 - 三层类型
  using order_ticket_label_three_types_price_map_type =
      absl::node_hash_map<int32_t, atfw::util::memory::strong_rc_ptr<order_ticket_label_two_types_price_map_type>>;

  // 推荐索引 - 新上架
  using order_ticket_recommend_publish_new_map_type = absl::btree_map<
      // 第一维度: 时间
      time_t,
      // 第二维度: 稀有度
      absl::btree_map<int32_t,
                      // 第三、四维度: 推荐分，发售单ID
                      order_ticket_recommend_score_map_type>>;

  // 委托单 - (商品Key) -> (推荐分, ID) 索引
  using order_ticket_product_recommend_score_map_type =
      absl::node_hash_map<atfw::trade::DTradeMarketProductKey,
                          atfw::util::memory::strong_rc_ptr<order_ticket_recommend_score_map_type>,
                          atfw::trade_api::product_key_hash_type, atfw::trade_api::product_key_equal_type>;

  // 推荐索引 - 一层类型
  using order_ticket_label_one_type_recommend_score_map_type =
      absl::node_hash_map<int32_t, atfw::util::memory::strong_rc_ptr<order_ticket_recommend_score_map_type>>;
  // 推荐索引 - 二层类型
  using order_ticket_label_two_types_recommend_score_map_type =
      absl::node_hash_map<int32_t,
                          atfw::util::memory::strong_rc_ptr<order_ticket_label_one_type_recommend_score_map_type>>;
  // 推荐索引 - 三层类型
  using order_ticket_label_three_types_recommend_score_map_type =
      absl::node_hash_map<int32_t,
                          atfw::util::memory::strong_rc_ptr<order_ticket_label_two_types_recommend_score_map_type>>;

  // 委托单 - (生效时间, ID) 索引
  using order_ticket_effect_time_map_type =
      absl::btree_map<std::pair<time_t, int64_t>, atfw::util::memory::strong_rc_ptr<order_ticket>>;

  // 商品时间段sp
  using product_sp_cycle_type = time_t;
  // 商品 统计数据 索引
  using product_standard_price_time_map_type =
      atfw::memory::stl::unordered_map<atfw::trade::DTradeMarketProductKey,
                                       atfw::trade::trade_product_statistics_detail_by_cycle,
                                       atfw::trade_api::product_key_hash_type, atfw::trade_api::product_key_equal_type>;

  // 对应pb内的atfw::trade::trade_product_order_price_statistics_info
  struct product_order_price_stat_summary_info {
    int32_t order_type = 0;
    absl::btree_map<int64_t, atfw::trade::trade_product_onsale_price_statistics> order_price_stat;
    product_order_price_stat_summary_info() {}
  };

  using product_onsale_cache_stat_map_type =
      atfw::memory::stl::unordered_map<int32_t, product_order_price_stat_summary_info>;

  struct ATFW_UTIL_SYMBOL_LOCAL product_order_ticket_stat_st {
    // <order_type, stat> 订单汇总数据
    product_onsale_cache_stat_map_type onsale_summary_stat;
    // <order_type, <onsale_price, <order_ticket_id, item_count>>> 订单id <-> 数量 分布
    std::unordered_map<int32_t, std::unordered_map<int64_t, std::unordered_map<int64_t, int32_t>>> onsale_ticket_stat;
    // <ticket_id, last_price> 最近价格更新
    std::unordered_map<int64_t, int64_t> last_onsale_price_index;
    // 当前商品单一价格信息（最低价，均价等）
    std::unordered_map<int32_t, atfw::trade::trade_product_single_price_info> product_single_price_info;

    void clear() {
      onsale_summary_stat.clear();
      onsale_ticket_stat.clear();
      last_onsale_price_index.clear();
      product_single_price_info.clear();
    }
  };

  using product_onsale_ticket_stat_map_type =
      atfw::memory::stl::unordered_map<atfw::trade::DTradeMarketProductKey, product_order_ticket_stat_st,
                                       atfw::trade_api::product_key_hash_type, atfw::trade_api::product_key_equal_type>;

  using product_history_price_time_map_type =
      std::map<product_sp_cycle_type,
               atfw::util::memory::strong_rc_ptr<atfw::trade::trade_product_standard_price_summary>>;
  // 商品 历史sp
  using product_standard_price_history_map_type =
      atfw::memory::stl::unordered_map<atfw::trade::DTradeMarketProductKey, product_history_price_time_map_type,
                                       atfw::trade_api::product_key_hash_type, atfw::trade_api::product_key_equal_type>;

  // 拍卖单溢价排序
  using product_auction_order_stat_map_type =
      atfw::memory::stl::unordered_map<atfw::trade::DTradeMarketProductKey,
                                       atfw::trade::trade_product_deal_statistics_data,
                                       atfw::trade_api::product_key_hash_type, atfw::trade_api::product_key_equal_type>;

  // 全局商品当前sp信息缓存
  using global_calculate_pool_standard_price_map_type =
      atfw::memory::stl::unordered_map<atfw::trade::DTradeStandardPriceKey, product_history_price_time_map_type,
                                       atfw::trade_api::standard_price_key_hash_type,
                                       atfw::trade_api::standard_price_key_equal_type>;
  // 全局热销商品cache
  using global_top_sale_product_map_type = atfw::memory::stl::unordered_map<
      std::pair<int32_t, int32_t>,
      std::map<int32_t, std::map<int64_t, std::vector<atfw::trade::DTradeMarketProductKey>, std::greater<int64_t>>>,
      atfw::trade_api::trade_pair_hash_type, atfw::trade_api::trade_pair_equal_type>;
  // 全局溢价商品top
  using global_top_premium_product_map_type = atfw::memory::stl::unordered_map<
      std::pair<int32_t, int32_t>,
      std::map<int32_t, std::map<int32_t, std::vector<atfw::trade::DTradeMarketProductKey>, std::greater<int32_t>>>,
      atfw::trade_api::trade_pair_hash_type, atfw::trade_api::trade_pair_equal_type>;

  struct slot_data_order_type_db_slice_set;
  struct ATFW_UTIL_SYMBOL_LOCAL slot_data_order_type_db_data {
    uint64_t service_instance_id = 0;
    std::chrono::system_clock::time_point writable_timepoint = std::chrono::system_clock::from_time_t(0);

    // 0表示未拉取过，需要先拉取数据
    int32_t db_data_version = 0;

    int32_t db_dirty_version = 0;
    int32_t db_saved_version = 0;

    // 在迁出过程中，要暂存移除的单，以保证Dump Meta的时候可以获取到
    order_ticket_id_map_type moving_out_cache;

    // 分片保存
    int32_t current_saving_dirty_version = 0;
    atfw::util::memory::strong_rc_ptr<slot_data_order_type_db_slice_set> current_saving_slot_slices;
    size_t current_saving_meta_size = 0;
    int32_t current_saving_data_version = 0;

    // 分片拉取
    int32_t current_loading_slice_index = 0;
    int32_t current_loading_data_version = 0;
    atfw::util::memory::strong_rc_ptr<slot_data_order_type_db_slice_set> current_loading_slot_slices;

    slot_data_order_type_db_data() {}
  };

  struct ATFW_UTIL_SYMBOL_LOCAL slot_data_set_type {
    global_order_manager* manager = nullptr;

    int32_t area_code = 0;
    int32_t slot_id = 0;
    int64_t service_slot_version = 0;
    slot_timer_type::timer_wptr_t timer_handle;
    time_t nearest_timer_tick = 0;
    bool has_pending_timer_action = false;

    task_type_trait::task_type io_task;
    slot_data_order_type_db_data purchase_db_data;
    slot_data_order_type_db_data sales_db_data;
    slot_data_order_type_db_data auction_db_data;
    bool need_cleanup = false;

    std::chrono::system_clock::time_point next_leak_check_timepoint = std::chrono::system_clock::from_time_t(0);
    std::chrono::system_clock::time_point next_sp_check_timepoint = std::chrono::system_clock::from_time_t(0);
    std::chrono::system_clock::time_point next_busy_check_timepoint = std::chrono::system_clock::from_time_t(0);

    std::chrono::system_clock::time_point next_save_timepoint = std::chrono::system_clock::from_time_t(0);
    std::chrono::system_clock::time_point next_save_retry_timepoint = std::chrono::system_clock::from_time_t(0);
    std::chrono::system_clock::time_point next_load_retry_timepoint = std::chrono::system_clock::from_time_t(0);
    std::chrono::system_clock::time_point move_out_save_timepoint = std::chrono::system_clock::from_time_t(0);
    int32_t db_operation_continue_error_count = 0;

    // 所有有效订单（委托单）- ID 索引
    order_ticket_id_map_type slot_order_ticket_id_index;
    absl::node_hash_map<int32_t, order_ticket_type_product_map_type> slot_order_ticket_type_id_index;

    // 委托单定时器 - (生效时间, ID) 索引
    order_ticket_effect_time_map_type slot_order_ticket_timer;
    std::list<atfw::util::memory::strong_rc_ptr<order_ticket>> slot_order_ticket_force_process_timer;

    // 所有待GC订单（委托单）- ID 索引
    order_ticket_recycle_id_map_type slot_order_ticket_recycle_id_index;
    // 所有待GC订单（委托单）- (GC时间+ID 索引)
    absl::btree_set<order_ticket_recycle_timer_key, std::less<order_ticket_recycle_timer_key>,
                    atfw::memory::object_allocator::allocator<order_ticket_recycle_timer_key>>
        slot_order_ticket_recycle_timeout_index;

    // 多种订单 order_type -> (商品Key) -> (价格, ID) 索引
    // 方便添加索引和删除索引处统一处理
    atfw::memory::stl::unordered_map<int32_t, order_ticket_product_price_map_type> slot_order_type_ticket_price_index;
    atfw::memory::stl::unordered_map<int32_t, order_ticket_product_price_map_type> slot_price_mode_price_index;

    // 商铺SP -（商品key）-> (timestamp, lowest_price, standard_price) 索引
    // 只记录当前周期的当前slot的数据 <包含同质化交易的统计，拍卖行的交易统计>
    product_standard_price_time_map_type local_slot_product_price_stat_index;
    // 缓存挂单单号<商品key， <order_type, <onsale_price, <order_ticket_id>>>>
    product_onsale_ticket_stat_map_type local_slot_product_onsale_ticket_index;

    slot_data_set_type() {}
  };

  struct ATFW_UTIL_SYMBOL_LOCAL slot_data_group_type {
    std::chrono::system_clock::time_point last_visit_time = std::chrono::system_clock::from_time_t(0);
    slot_data_set_type slots[atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE];
  };

  using area_slots_index_type = std::unordered_map<int32_t, atfw::util::memory::strong_rc_ptr<slot_data_group_type>>;

  // 视图索引数据块
  struct ATFW_UTIL_SYMBOL_LOCAL index_view_price_cache_type {
    // 缓存过期时间
    std::chrono::system_clock::time_point expired_timepoint;
    // 是否上层索引集还有后续数据
    bool more_data = false;
    order_ticket_price_map_type view_index;
  };

  struct ATFW_UTIL_SYMBOL_LOCAL index_view_recommend_score_cache_type {
    // 缓存过期时间
    std::chrono::system_clock::time_point expired_timepoint;
    // 是否上层索引集还有后续数据
    bool more_data = false;
    order_ticket_recommend_score_map_type view_index;
  };

  struct ATFW_UTIL_SYMBOL_LOCAL global_market_price_index_data_type {
    // ======================== 索引 ========================
    // 委托单 - (价格, ID) 索引 : 混合商品
    order_ticket_price_map_type price_index;

    // 委托单 - (一级大类) -> (价格, ID) 索引 : 混合商品
    order_ticket_label_one_type_price_map_type major_index_type_price_index;

    // 委托单 - (二级大类) -> (价格, ID) 索引 : 混合商品
    order_ticket_label_one_type_price_map_type minor_index_type_price_index;

    // 委托单 - (稀有度) -> (价格, ID) 索引 : 混合商品
    order_ticket_label_one_type_price_map_type rarity_index_type_price_index;

    // 委托单 - (自定义索引的类型) -> (稀有度, 自定义索引的值) -> (价格, ID) 索引 : 混合商品
    absl::node_hash_map<int32_t, order_ticket_label_two_types_price_map_type> rarity_custom_price_index;
  };

  // 指定交易行有效订单索引集合
  struct ATFW_UTIL_SYMBOL_LOCAL global_market_index_data_type {
    // ======================== 索引 ========================
    // EnTradePriceMode
    atfw::memory::stl::unordered_map<int32_t, global_market_price_index_data_type> price_mode_price_index;

    // ======================== 推荐 ========================
    // 委托单 - (推荐分, ID) 推荐索引
    order_ticket_recommend_score_map_type recommend_score_index;

    // 委托单 - (一级大类) -> (推荐分, ID) 索引 : 混合商品
    order_ticket_label_one_type_recommend_score_map_type recommend_major_index_type_sp_index;

    // 委托单 - (二级大类) -> (推荐分, ID) 索引 : 混合商品
    order_ticket_label_one_type_recommend_score_map_type recommend_minor_index_type_sp_index;

    // 委托单 - (自定义索引的类型) -> (自定义索引的值) -> (推荐分, ID) 推荐索引
    absl::node_hash_map<int32_t, order_ticket_label_one_type_recommend_score_map_type> recommend_custom_sp_index;

    // 委托单 - (稀有度) -> (推荐分, ID) 推荐索引
    order_ticket_label_one_type_recommend_score_map_type recommend_rarity_sp_index;

    // 委托单 - (自定义索引的类型) -> (稀有度, 自定义索引的值) -> (推荐分, ID) 推荐索引
    absl::node_hash_map<int32_t, order_ticket_label_two_types_recommend_score_map_type>
        recommend_rarity_custom_sp_index;

    // 委托单 - 新上架推荐索引
    order_ticket_recommend_publish_new_map_type recommend_publish_new_index;
  };

  // 指定类型有效订单索引集合
  struct ATFW_UTIL_SYMBOL_LOCAL global_type_index_data_type {
    // 有效订单（委托单）- ID 索引
    order_ticket_id_map_type id_index;

    // 委托单 - (交易行ID) 索引
    absl::node_hash_map<int32_t, std::unique_ptr<global_market_index_data_type>> market_index;

    // 委托单 - (商品Key) -> (价格, ID) 索引
    atfw::memory::stl::unordered_map<int32_t, order_ticket_product_price_map_type> price_mode_price_index;

    // EnTradePriceMode 委托单 - (商品Key) -> (推荐分, ID) 索引
    order_ticket_product_recommend_score_map_type product_recommend_score_index;

    // 视图索引
    // 委托单 - (视图) -> (价格, ID) 索引 : 混合商品
    atfw::util::memory::lru_map<
        atfw::trade_api::product_label_view_key, index_view_price_cache_type,
        atfw::trade_api::product_label_view_key::hash_type, atfw::trade_api::product_label_view_key::equal_type,
        atfw::util::memory::lru_map_option<atfw::util::memory::compat_strong_ptr_mode::kStrongRc>>
        index_view_price_index;

    // 视图索引
    // 委托单 - (视图) -> (推荐分, ID) 索引 : 混合商品
    atfw::util::memory::lru_map<
        atfw::trade_api::product_label_view_key, index_view_recommend_score_cache_type,
        atfw::trade_api::product_label_view_key::hash_type, atfw::trade_api::product_label_view_key::equal_type,
        atfw::util::memory::lru_map_option<atfw::util::memory::compat_strong_ptr_mode::kStrongRc>>
        index_view_recommend_score_index;
  };

  // 有效订单（委托单）- 类型索引(出售单，订购单，拍卖单)
  using global_market_index_map_type = absl::node_hash_map<int32_t, global_type_index_data_type>;

  struct ATFW_UTIL_SYMBOL_LOCAL global_area_index_data_type {
    // 所有有效订单（委托单）- ID 索引
    order_ticket_id_map_type id_index;

    // 有效订单（委托单）- 区域索引
    absl::node_hash_map<int32_t, std::unique_ptr<global_market_index_map_type>> area_index;
  };

  atfw::util::memory::strong_rc_ptr<slot_data_group_type> mutable_slot_group(rpc::context& ctx, int32_t area_code,
                                                                             bool refresh_visit_time);

  rpc::result_code_type::value_type mutable_slot_data(rpc::context& ctx, int32_t area_code, int32_t slot_id,
                                                      bool refresh_visit_time,
                                                      atfw::util::memory::strong_rc_ptr<slot_data_group_type>& lifetime,
                                                      slot_data_set_type*& output);

  static bool is_slot_removable(slot_data_set_type& slot_data);

  static std::pair<gsl::string_view, slot_data_order_type_db_data*> get_slot_order_type_db_data(
      slot_data_set_type& slot_data, int32_t order_type) noexcept;

  static bool could_slot_local_order_type_writable(
      const slot_data_order_type_db_data& slot_order_type_db_data) noexcept;
  static bool could_slot_local_purchase_slot_writable(const slot_data_set_type& slot_data) noexcept;
  static bool could_slot_local_sales_slot_writable(const slot_data_set_type& slot_data) noexcept;
  static bool could_slot_local_auction_slot_writable(const slot_data_set_type& slot_data) noexcept;
  static bool could_slot_local_any_type_writable(const slot_data_set_type& slot_data) noexcept;
  static bool is_slot_local_order_type_writable(const slot_data_order_type_db_data& slot_order_type_db_data) noexcept;
  static bool is_slot_local_purchase_slot_writable(const slot_data_set_type& slot_data) noexcept;
  static bool is_slot_local_sales_slot_writable(const slot_data_set_type& slot_data) noexcept;
  static bool is_slot_local_auction_slot_writable(const slot_data_set_type& slot_data) noexcept;
  static bool is_slot_local_purchase_slot_running(const slot_data_set_type& slot_data) noexcept;
  static bool is_slot_local_sales_slot_running(const slot_data_set_type& slot_data) noexcept;
  static bool is_slot_local_auction_slot_running(const slot_data_set_type& slot_data) noexcept;

  static bool insert_or_update_into_slot(slot_data_set_type& slot_data,
                                         const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr);

  static bool remove_from_slot(slot_data_set_type& slot_data, int64_t order_ticket_id, bool no_recycle,
                               bool closing_mode);

  static std::tuple<bool, gsl::string_view, std::chrono::system_clock::time_point> next_slot_load_db_timepoint(
      slot_data_set_type& slot_data, bool closing_mode);
  static std::tuple<bool, gsl::string_view, std::chrono::system_clock::time_point> next_slot_save_db_timepoint(
      slot_data_set_type& slot_data, bool closing_mode);
  std::pair<time_t, gsl::string_view> next_slot_timer_tick(slot_data_set_type& slot_data);

  void process_slot_timer(rpc::context& ctx, const atfw::util::memory::strong_rc_ptr<slot_data_group_type>& lifetime,
                          slot_data_set_type& slot_data);

  void flush_slot_distribution_metrics(slot_data_set_type& slot_data,
                                       atfw::trade::DTradeOrderTicketMeta::TypeCase order_type);

  void process_slot_timer_prepare(rpc::context& ctx,
                                  const atfw::util::memory::strong_rc_ptr<slot_data_group_type>& lifetime,
                                  slot_data_set_type& slot_data);
  void process_slot_timer_post(rpc::context& ctx,
                               const atfw::util::memory::strong_rc_ptr<slot_data_group_type>& lifetime,
                               slot_data_set_type& slot_data);
  void process_slot_timer_checking(rpc::context& ctx,
                                   const atfw::util::memory::strong_rc_ptr<slot_data_group_type>& lifetime,
                                   slot_data_set_type& slot_data);

  void process_slot_load(rpc::context& ctx, atfw::util::memory::strong_rc_ptr<slot_data_group_type> lifetime,
                         slot_data_set_type& slot_data, bool load_purchase, bool load_sales, bool load_auction);
  ATFW_EXPLICIT_NODISCARD_ATTR static rpc::result_code_type process_slot_load_purchase(
      rpc::context& ctx, atfw::util::memory::strong_rc_ptr<slot_data_group_type> lifetime,
      slot_data_set_type& slot_data);
  ATFW_EXPLICIT_NODISCARD_ATTR static rpc::result_code_type process_slot_load_sales(
      rpc::context& ctx, atfw::util::memory::strong_rc_ptr<slot_data_group_type> lifetime,
      slot_data_set_type& slot_data);
  ATFW_EXPLICIT_NODISCARD_ATTR static rpc::result_code_type process_slot_load_auction(
      rpc::context& ctx, atfw::util::memory::strong_rc_ptr<slot_data_group_type> lifetime,
      slot_data_set_type& slot_data);
  ATFW_EXPLICIT_NODISCARD_ATTR static rpc::result_code_type process_slot_load_by_type_internal(
      rpc::context& ctx, slot_data_set_type& slot_data, int32_t order_type);
  ATFW_EXPLICIT_NODISCARD_ATTR static rpc::result_code_type process_slot_load_product(
      rpc::context& ctx, atfw::util::memory::strong_rc_ptr<slot_data_group_type> lifetime,
      slot_data_set_type& slot_data, const atfw::trade::DTradeMarketProductKey& key);

  static void reset_slot_load_retry_timeout(slot_data_set_type& slot_data);

  static void reset_slot_move_out_save_timepoint(slot_data_set_type& slot_data, bool closing_mode);

  ATFW_EXPLICIT_NODISCARD_ATTR static rpc::result_code_type process_slot_save_purchase(
      rpc::context& ctx, atfw::util::memory::strong_rc_ptr<slot_data_group_type> lifetime,
      slot_data_set_type& slot_data);
  ATFW_EXPLICIT_NODISCARD_ATTR static rpc::result_code_type process_slot_save_sales(
      rpc::context& ctx, atfw::util::memory::strong_rc_ptr<slot_data_group_type> lifetime,
      slot_data_set_type& slot_data);
  ATFW_EXPLICIT_NODISCARD_ATTR static rpc::result_code_type process_slot_save_auction(
      rpc::context& ctx, atfw::util::memory::strong_rc_ptr<slot_data_group_type> lifetime,
      slot_data_set_type& slot_data);

  ATFW_EXPLICIT_NODISCARD_ATTR static rpc::result_code_type::value_type process_slot_save_product_sale_stat(
      rpc::context& ctx, slot_data_set_type& slot_data,
      ::google::protobuf::RepeatedPtrField<atfw::trade::table_trade_product_metric_blob_data>& out_list);

  ATFW_EXPLICIT_NODISCARD_ATTR static rpc::result_code_type process_slot_save_by_type_internal(
      rpc::context& ctx, slot_data_set_type& slot_data, int32_t order_type);

  void add_slot_transfer_sync_data(slot_data_set_type& slot_data, int32_t order_type);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type process_slot_save_internal(rpc::context& ctx,
                                                                                slot_data_set_type& slot_data,
                                                                                int32_t order_type);

  void on_slot_meta_order_type_loaded(rpc::context& ctx, slot_data_set_type& slot_data, int32_t order_type);
  void on_slot_order_type_move_out(rpc::context& ctx, slot_data_set_type& slot_data, int32_t order_type);
  void process_slot_order_type_move_out(rpc::context& ctx, slot_data_set_type& slot_data, int32_t order_type);
  void process_slot_data_cleanup(slot_data_set_type& slot_data);
  static void process_slot_order_type_db_data_cleanup(slot_data_order_type_db_data& order_type_db_data, bool clear_load,
                                                      bool clear_save, bool clear_move_out);

  ATFW_EXPLICIT_NODISCARD_ATTR static rpc::result_code_type process_slot_save_product(
      rpc::context& ctx, atfw::util::memory::strong_rc_ptr<slot_data_group_type> lifetime,
      slot_data_set_type& slot_data, const atfw::trade::DTradeMarketProductKey& key);

  void process_slot_save(rpc::context& ctx, atfw::util::memory::strong_rc_ptr<slot_data_group_type> lifetime,
                         slot_data_set_type& slot_data, bool save_purchase, bool save_sales, bool save_auction);

  static bool has_slot_order_type_ticket(slot_data_set_type& slot_data, int32_t order_type) noexcept;
  static bool is_slot_order_type_dirty(slot_data_order_type_db_data& order_type_db_data) noexcept;
  static void mark_slot_order_type_dirty(slot_data_set_type& slot_data, int32_t order_type) noexcept;
  static void mark_slot_order_type_dirty(slot_data_order_type_db_data& order_type_db_data) noexcept;

  static bool is_slot_order_type_empty(slot_data_set_type& slot_data, int32_t order_type);

  static bool is_slot_order_type_running(slot_data_set_type& slot_data, int32_t order_type);

  static void reset_slot_save_retry_timeout(slot_data_set_type& slot_data, bool closing_mode);

  void process_slot_leak_checking(rpc::context& ctx,
                                  const atfw::util::memory::strong_rc_ptr<slot_data_group_type>& lifetime,
                                  slot_data_set_type& slot_data);

  void process_slot_data_set_leak_checking(rpc::context& ctx);

  void process_slot_data_set_leak_checking_internal(rpc::context& ctx, const slot_data_set_type& slot_set_data);

  void insert_slot_timer(const atfw::util::memory::strong_rc_ptr<slot_data_group_type>& lifetime,
                         slot_data_set_type& slot_data);

  void schedule_slot_timer(atfw::util::memory::strong_rc_ptr<slot_data_group_type> lifetime,
                           slot_data_set_type& slot_data);

  static bool could_be_writable(const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr,
                                slot_data_set_type& slot_data);

  bool could_be_writable(rpc::context& ctx, const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr);

  void setup_order_ticket_timer_and_price_index(rpc::context& ctx,
                                                const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr,
                                                bool refresh_visit_time);

  void update_order_ticket_slot_price_index(rpc::context& ctx,
                                            const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr,
                                            slot_data_set_type& slot_data);
  void update_order_ticket_global_price_index(rpc::context& ctx,
                                              const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr,
                                              slot_data_set_type& slot_data);

  static global_type_index_data_type* get_global_type_index_set(global_area_index_data_type& data_set,
                                                                int32_t area_code, int32_t order_type);
  static global_type_index_data_type* mutable_global_type_index_set(global_area_index_data_type& data_set,
                                                                    int32_t area_code, int32_t order_type);
  static global_market_index_data_type* get_global_market_index_set(global_type_index_data_type& data_set,
                                                                    int32_t trade_market_id);
  static void cleanup_global_market_index_set(global_type_index_data_type& data_set, int32_t trade_market_id);
  static global_market_index_data_type* mutable_global_market_index_set(global_type_index_data_type& data_set,
                                                                        int32_t trade_market_id);
  static global_market_index_data_type* get_global_market_index_set(global_area_index_data_type& data_set,
                                                                    int32_t area_code, int32_t order_type,
                                                                    int32_t trade_market_id);
  static global_market_index_data_type* mutable_global_market_index_set(global_area_index_data_type& data_set,
                                                                        int32_t area_code, int32_t order_type,
                                                                        int32_t trade_market_id);

  struct metrics_market_data;
  static void maybe_gc_global_index(int32_t area_code, int32_t order_type, global_type_index_data_type& index_data,
                                    const std::shared_ptr<metrics_market_data>& metrics_data);

  void process_force_remove_order_ticket(rpc::context& ctx,
                                         atfw::util::memory::strong_rc_ptr<order_ticket> order_ticket_ptr);

  void process_recycle_order_ticket(rpc::context& ctx, atfw::util::memory::strong_rc_ptr<order_ticket> order_ticket_ptr,
                                    bool force_remove = false);

  void process_restore_order_ticket(rpc::context& ctx,
                                    atfw::util::memory::strong_rc_ptr<order_ticket> order_ticket_ptr);

  void fetch_area_slots_with_cache(std::unique_ptr<area_slots_index_type>& out);

  static atfw::util::memory::strong_rc_ptr<index_view_price_cache_type> get_index_view_price_index(
      global_type_index_data_type& global_index, const atfw::trade_api::product_label_view_key& view_key,
      std::chrono::system_clock::time_point next_expired_timepoint);

  static std::pair<bool, atfw::util::memory::strong_rc_ptr<index_view_price_cache_type>> mutable_index_view_price_index(
      global_type_index_data_type& global_index, const atfw::trade_api::product_label_view_key& view_key,
      std::chrono::system_clock::time_point next_expired_timepoint,
      const std::shared_ptr<metrics_market_data>& metrics_data);

  static atfw::util::memory::strong_rc_ptr<index_view_recommend_score_cache_type> get_index_view_recommend_score_index(
      global_type_index_data_type& global_index, const atfw::trade_api::product_label_view_key& view_key,
      std::chrono::system_clock::time_point next_expired_timepoint);

  static std::pair<bool, atfw::util::memory::strong_rc_ptr<index_view_recommend_score_cache_type>>
  mutable_index_view_recommend_score_index(global_type_index_data_type& global_index,
                                           const atfw::trade_api::product_label_view_key& view_key,
                                           std::chrono::system_clock::time_point next_expired_timepoint,
                                           const std::shared_ptr<metrics_market_data>& metrics_data);

  void fetch_lock_foreach_forward(
      const order_ticket_price_map_type& data_source, const atfw::trade::SSTradeOrderPriceIdBoundUnit& price_unit,
      const atfw::trade::trade_order_fetch_lock_data& lock_data, bool check_transaction_lock,
      std::unordered_set<int64_t>* selected_order_ids,
      atfw::util::nostd::function_ref<bool(const atfw::util::memory::strong_rc_ptr<order_ticket>&)> fn);

  void fetch_lock_foreach_backward(
      const order_ticket_price_map_type& data_source, const atfw::trade::SSTradeOrderPriceIdBoundUnit& price_unit,
      const atfw::trade::trade_order_fetch_lock_data& lock_data, bool check_transaction_lock,
      std::unordered_set<int64_t>* selected_order_ids,
      atfw::util::nostd::function_ref<bool(const atfw::util::memory::strong_rc_ptr<order_ticket>&)> fn);

  void save_order_price_stat_brief(
      const slot_data_set_type& slot_data, const atfw::trade::DTradeMarketProductKey& key, int32_t order_type,
      google::protobuf::Map<int64_t, atfw::trade::trade_product_onsale_price_statistics>& out_stat_list,
      atfw::trade::trade_product_single_price_info* order_single_price_stat_ptr);

 private:
  struct confirmation_bucket_metircs_data {
    std::shared_ptr<std::atomic<int64_t>> count;
    std::string bucket_info;
  };

  struct metrics_product_time_histogram {
    // 每个分段桶的数量
    absl::node_hash_map<uint32_t, std::shared_ptr<confirmation_bucket_metircs_data>, absl::Hash<uint32_t>,
                        std::equal_to<uint32_t>,
                        atfw::memory::object_allocator::allocator<
                            // allocator value type
                            std::pair<const uint32_t, std::shared_ptr<confirmation_bucket_metircs_data>>
                            // allocator
                            >>
        confirmation_bucket_data_count;

    std::atomic<int64_t> expired_count;
    std::string order_type_str;
    int32_t rarity;
  };

  struct metrics_market_data {
    std::atomic<int64_t> index_view_hit_count;
    std::atomic<int64_t> index_view_miss_count;
    std::atomic<int64_t> index_view_zero_page_hit_count;
    std::atomic<int64_t> index_view_zero_page_miss_count;

    std::atomic<int64_t> search_index_view_cost_cpu_time_us;
    std::atomic<int64_t> search_fallback_index_cost_cpu_time_us;
    std::atomic<int64_t> search_recommend_index_cost_cpu_time_us;
    std::atomic<int64_t> update_global_index_cost_cpu_time_us;
    std::atomic<int64_t> update_index_view_cost_cpu_time_us;
    std::atomic<int64_t> update_recommend_index_cost_cpu_time_us;

    std::atomic<int64_t> order_ticket_count;
    std::atomic<int64_t> index_view_count;

    // 商品成交或过期的时间分段统计信息
    // product_id为key
    absl::node_hash_map<int32_t, std::shared_ptr<metrics_product_time_histogram>> product_histogram_metric;
  };

  struct metrics_order_type_data {
    absl::node_hash_map<int32_t, std::shared_ptr<metrics_market_data>> market_metric;

    std::unordered_set<int32_t> slot_distribution;
  };

  struct metrics_area_data {
    absl::node_hash_map<int32_t, std::shared_ptr<metrics_order_type_data>> order_type_metric;
  };

  // sp metircs
  struct metrics_sp_data {
    // only use in main sale slot
    bool is_sale_main_slot = false;
    int32_t rarity;
    std::atomic<int64_t> sp;

    // on sale metrics
    absl::node_hash_map<int64_t, std::shared_ptr<std::atomic<int64_t>>> price_count_map;
    std::atomic<int64_t> total_count;
  };
  struct metrics_market_sp_data {
    absl::node_hash_map<int32_t, std::shared_ptr<metrics_sp_data>> product_sp_metric;
  };
  struct metrics_area_sp_data {
    absl::node_hash_map<int32_t, std::shared_ptr<metrics_market_sp_data>> market_sp_metric;
  };

  struct metrics_global_data {
    absl::node_hash_map<int32_t, std::shared_ptr<metrics_area_data>> area_metric_data;

    time_t last_second_clear_timepoint;
    time_t last_minute_clear_timepoint;
    int64_t second_current_max_io_count;
    int64_t minute_current_max_io_count;
    std::atomic<int64_t> second_max_io_count;
    std::atomic<int64_t> minute_max_io_count;
    std::atomic<int64_t> order_ticket_db_retry_read_counter;
    std::atomic<int64_t> order_ticket_db_retry_write_counter;
    std::atomic<int64_t> order_ticket_fetch_lock_req_counter;
    std::atomic<int64_t> order_ticket_fetch_lock_fetch_return_counter;
    std::atomic<int64_t> order_ticket_fetch_lock_fetch_unlockable_skip_counter;
    std::atomic<int64_t> order_ticket_fetch_lock_fetch_finish_skip_counter;
    std::atomic<int64_t> order_ticket_fetch_lock_lock_success_counter;
    std::atomic<int64_t> order_ticket_fetch_lock_lock_failed_counter;
    std::atomic<int64_t> order_ticket_fetch_lock_unlock_success_counter;
    std::atomic<int64_t> order_ticket_fetch_lock_unlock_failed_counter;
    std::atomic<int64_t> order_ticket_fetch_order_ticket_meta_counter;
    std::atomic<int64_t> order_ticket_fetch_order_ticket_details_counter;
    std::atomic<int64_t> order_ticket_dump_order_ticket_wal_snapshot_counter;
    std::atomic<int64_t> order_ticket_constructor_counter_sales;
    std::atomic<int64_t> order_ticket_constructor_counter_purchase;
    std::atomic<int64_t> order_ticket_constructor_counter_auction;
    std::atomic<int64_t> order_ticket_destructor_counter_sales;
    std::atomic<int64_t> order_ticket_destructor_counter_purchase;
    std::atomic<int64_t> order_ticket_destructor_counter_auction;
    std::atomic<int64_t> onsale_order_ticket_id_cache_counter;

    // sp metircs
    absl::node_hash_map<int32_t, std::shared_ptr<metrics_area_sp_data>> area_sp_price_count_metric_data;
  };

  // leak_checking struct
  struct leak_checking_price_id_score_id_info {
    atfw::trade_api::trade_order_ticket_price_index_key last_price_id_;            // 用于(价格, ID) 索引
    atfw::trade_api::trade_order_ticket_recommend_score_index_key last_score_id_;  // 用于(推荐分, ID) 索引

    leak_checking_price_id_score_id_info();

    void price_id_init();
    void score_init();
    void init();
  };

 private:
  void tick_slot_distribute(atfw::util::time::time_utility::raw_time_t sys_now);

  // Tick stats io, return true if system is busy
  bool tick_stats_io();

  int tick_pending_timer_action(rpc::context& ctx, atfw::util::time::time_utility::raw_time_t& now,
                                atfw::util::time::time_utility::raw_time_t& tick_start, size_t io_events_per_tick,
                                std::chrono::system_clock::duration cpu_time_per_tick);

  int tick_slot_leak_collect(rpc::context& ctx, std::unique_ptr<area_slots_index_type>& frame_area_slots,
                             atfw::util::time::time_utility::raw_time_t& now);

  int tick_slot_leak_checking(rpc::context& ctx, std::unique_ptr<area_slots_index_type>& frame_area_slots,
                              atfw::util::time::time_utility::raw_time_t& now,
                              atfw::util::time::time_utility::raw_time_t& tick_start, size_t io_events_per_tick,
                              std::chrono::system_clock::duration cpu_time_per_tick);

  void tick_global_index_leak_checking(rpc::context& ctx);

  int tick_continue_process_slot_checking(rpc::context& ctx, std::unique_ptr<area_slots_index_type>& frame_area_slots,
                                          atfw::util::time::time_utility::raw_time_t& now,
                                          atfw::util::time::time_utility::raw_time_t& tick_start,
                                          size_t io_events_per_tick,
                                          std::chrono::system_clock::duration cpu_time_per_tick);

  void tick_broadcast(rpc::context& ctx);

  void tick_notify_transfer(rpc::context& ctx);

  void tick_metrics(rpc::context& ctx);

  void tick_price_pool_calculation(rpc::context& ctx);

  void tick_refresh_global_product_sp_cache(rpc::context& ctx);

  void tick_refresh_pool_calculate_heartbeat(rpc::context& ctx);

  std::shared_ptr<metrics_market_data> mutable_market_metrics_data(int32_t area_code, int32_t order_type,
                                                                   int32_t market_id);

  std::shared_ptr<metrics_sp_data> mutable_sp_price_count_metrics_data(int32_t area_code, int32_t market_id,
                                                                       int32_t product_id, bool is_sale_main_slot);

  // 全局索引泄漏检查及OSS日志
  void process_global_index_leak_recycle(
      rpc::context& ctx, std::pair<atfw::util::memory::strong_rc_ptr<order_ticket>, std::string>& order_ticket_info);

 public:
  static void send_index_leak_oss_log(
      rpc::context& ctx, std::pair<atfw::util::memory::strong_rc_ptr<order_ticket>, std::string>& order_ticket_info,
      std::string& index_name);

  static void send_global_index_leak_oss_log(
      rpc::context& ctx, std::pair<atfw::util::memory::strong_rc_ptr<order_ticket>, std::string>& order_ticket_info);

  static void send_order_type_id_product_index_leak_oss_log(
      rpc::context& ctx, std::pair<atfw::util::memory::strong_rc_ptr<order_ticket>, std::string>& order_ticket_info);

  static void send_not_ticket_index_leak_oss_log(rpc::context& ctx, int32_t area_code, int32_t market_id,
                                                 int32_t product_id, int32_t order_type, int32_t major, int32_t minor,
                                                 int32_t rarity, int32_t wearing_type, time_t publish_time,
                                                 std::string& reason);

 private:
  void setup_metrics();

  void global_metrics_increase_io_counter();

  int32_t get_calculate_pool_id_by_market_id(int32_t market_id) const;

  int32_t get_product_sp_calculate_duration_ts_by_calculate_pool_id(int32_t calculate_pool_id) const;

  product_sp_cycle_type get_current_product_sp_calculate_cycle_ts_by_calculate_pool_id(int32_t area_code,
                                                                                       int32_t calculate_pool_id) const;

  product_sp_cycle_type get_next_product_sp_calculate_cycle_ts_by_calculate_pool_id(int32_t area_code,
                                                                                    int32_t calculate_pool_id);

  product_sp_cycle_type get_current_product_sp_calculate_cycle_ts(const atfw::trade::DTradeMarketProductKey& key) {
    auto sp_ptr = get_current_product_sp_info_by_product_key(key);
    if (!sp_ptr) {
      return 0;
    }
    return sp_ptr->total_standard_price().timestamp().seconds();
  }

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type calculate_product_sp_by_pool_id(
      rpc::context& ctx, product_sp_cycle_type calculate_cycle_ts,
      const atfw::trade::DTradeStandardPriceKey& price_key);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type collect_calculate_product_sp_info_by_market(
      rpc::context& ctx, slot_data_set_type& slot_data, const atfw::trade::DTradeMarketProductKey& key,
      product_sp_cycle_type calculate_cycle_ts,
      atfw::trade::trade_product_statistics_detail_by_cycle& total_stats_data);

  int32_t get_main_slot_id_by_product_key(const atfw::trade::DTradeMarketProductKey& key, int32_t order_type) const;

  atfw::util::memory::strong_rc_ptr<atfw::atapp::etcd_discovery_node> get_main_server_node_by_product_key(
      const atfw::trade::DTradeMarketProductKey& key, int32_t order_type);

  atfw::util::memory::strong_rc_ptr<atfw::atapp::etcd_discovery_node> get_server_node_by_product_key_and_slot_id(
      const atfw::trade::DTradeMarketProductKey& key, int32_t slot_id, int32_t order_type);

  std::vector<int32_t> get_slot_id_by_product_key(const atfw::trade::DTradeMarketProductKey& key, int32_t order_type);

  bool check_product_sale_main_slot_is_local_service(const atfw::trade::DTradeMarketProductKey& key) const;
  bool check_product_is_in_sale_slot(const atfw::trade::DTradeMarketProductKey& key,
                                     slot_data_set_type& slot_data) const;
  bool check_product_is_in_sale_main_slot(const atfw::trade::DTradeMarketProductKey& key,
                                          slot_data_set_type& slot_data) const;

  bool check_local_service_is_product_calculate_pool_controller(
      const atfw::trade::DTradeStandardPriceKey& price_key) const;

  int32_t get_product_sale_main_slot_id(const atfw::trade::DTradeMarketProductKey& key) const;

  void save_product_stat_info(slot_data_set_type& slot_data, const distribution_order_idx& order_idx,
                              atfw::trade::trade_product_distribution_order_detail& out_stat, int64_t cycle_id = 0);

  void calculate_product_sp_by_slot(rpc::context& ctx, int32_t area_code, int32_t slot_id, int32_t calculate_pool_id,
                                    int32_t calculate_sp_ts,
                                    const ::google::protobuf::RepeatedField<int32_t>& product_ids);

  void sync_trade_market_calculate_cycle_index(rpc::context& ctx, int32_t area_code, int32_t calculate_pool_id,
                                               product_sp_cycle_type calculate_cycle_index);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_void_type static load_all_product_sp_by_sales_slot(
      rpc::context& ctx, slot_data_set_type& slot_data);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type static save_product_sp_info_to_db(
      rpc::context& ctx, const atfw::trade::DTradeMarketProductKey& key,
      product_sp_cycle_type product_calculate_start_ts, int32_t order_type,
      const atfw::trade::trade_product_statistics_detail_by_cycle& stats_info);

  // 设置指定商品（具体到交易行）的sp
  int32_t set_product_sp(rpc::context& ctx, const atfw::trade::DTradeMarketProductKey& key,
                         slot_data_set_type& slot_data,
                         const atfw::trade::trade_product_standard_price_summary& sp_summary_info, int32_t order_type);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type set_calculate_pool_sp(
      rpc::context& ctx, const atfw::trade::DTradeStandardPriceKey& key,
      const atfw::trade::trade_product_standard_price_summary& sp_info);

  rpc::result_code_type sync_pool_sp_info_to_all_service(
      rpc::context& ctx, const atfw::trade::DTradeStandardPriceKey& key,
      const atfw::trade::trade_product_standard_price_summary& sp_info);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type load_trade_market_calculate_pool_db(
      rpc::context& ctx, int32_t area_code, int32_t trade_calculate_pool_id);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type load_trade_market_calculate_pool_sp_db(
      rpc::context& ctx, const atfw::trade::DTradeStandardPriceKey& price_key);

  int32_t load_trade_market_calculate_pool_sp_db_by_pool_id(int32_t area_code, int32_t calculate_pool_id);

  void async_load_trade_market_calculate_pool_db_and_update_sp_lock(
      rpc::context& ctx, const atfw::trade::DTradeStandardPriceKey& price_key);

  // 根据商店type 遍历商店id
  using foreach_market_id_cb = std::function<int32_t(int32_t)>;
  int32_t foreach_market_id_by_market_type(int32_t market_type, const foreach_market_id_cb& cb) const;

  // 检查指定结算池的 结算周期
  void check_pool_cycle_heartbeat(rpc::context& ctx, int32_t area_code);

  void handle_pending_product_stat_info(rpc::context& ctx);

  void show_all_slot_status(bool log_ticket_id = false);

  bool check_slot_readyable_by_order_type(slot_data_set_type& slot_data, int32_t order_type);

  int64_t get_local_slot_stat_version(const slot_data_set_type& slot_data,
                                      const atfw::trade::DTradeMarketProductKey& key);
  void increase_local_slot_stat_version(slot_data_set_type& slot_data, const atfw::trade::DTradeMarketProductKey& key);

  void sum_of_product_local_deal_stat(int32_t order_type,
                                      const atfw::trade::trade_product_statistics_detail_by_cycle& in_stats,
                                      atfw::trade::trade_product_statistics_detail_by_cycle& out_stats);

  void sum_of_sp_calculate_stat_info(const atfw::trade::DTradeMarketProductKey& product_key,
                                     const atfw::trade::trade_product_deal_statistics_summary& in_stats,
                                     bool is_calculate_sp,
                                     atfw::trade::trade_product_standard_price_summary& out_sp_summary);

  bool init_trade_product_sp_info_summary(const atfw::trade::DTradeStandardPriceKey& price_key,
                                          atfw::trade::trade_product_standard_price_summary& out_sp_summary, int64_t sp,
                                          product_sp_cycle_type cycle_idx);

 public:
  using foreach_onsale_stat_info_cb = atfw::util::nostd::function_ref<bool(
      int64_t, int32_t, const atfw::trade::trade_product_onsale_price_statistics&)>;

  bool foreach_local_slot_product_onsale_stat_info(const slot_data_set_type& slot_data,
                                                   const atfw::trade::DTradeMarketProductKey& key, int32_t order_type,
                                                   const foreach_onsale_stat_info_cb fn);

  bool foreach_local_slot_product_onsale_stat_info(const slot_data_set_type& slot_data,
                                                   const atfw::trade::DTradeMarketProductKey& key,
                                                   const foreach_onsale_stat_info_cb fn);

  int32_t set_product_sp(rpc::context& ctx, const atfw::trade::SSTradeOrderProductStandardPriceSync& sync);

  void make_product_stat_sync_dirty(slot_data_set_type& slot_data, const atfw::trade::DTradeMarketProductKey& key);

  void make_product_stat_sync_dirty(slot_data_set_type& slot_data, const distribution_order_idx& order_idx);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type collect_calculate_product_sp_info_by_market(
      rpc::context& ctx, int32_t slot_id, const atfw::trade::DTradeMarketProductKey& key,
      product_sp_cycle_type calculate_cycle_ts,
      atfw::trade::trade_product_statistics_detail_by_cycle& total_stats_data);

  int32_t get_product_stat_info(rpc::context& ctx, const atfw::trade::SSTradeOrderGetProductStatisticsReq& req,
                                atfw::trade::SSTradeOrderGetProductStatisticsRsp& rsp);

  void update_product_deal_info(rpc::context& ctx, int32_t area_id, int32_t slot_id,
                                const order_ticket::ptr_type& order_ticket_ptr, int32_t total_price,
                                int32_t total_count, uint32_t unit_price, int32_t premium_rate = 0);

  void update_product_onsale_info(rpc::context& ctx, const order_ticket::ptr_type& order_ticket_ptr,
                                  EnProductOnSaleUpdateType type = EnProductOnSaleUpdateType::kAdd);

  void update_order_single_price_info(rpc::context& ctx, const order_ticket::ptr_type& order_ticket_ptr,
                                      order_ticket_price_map_type& price_index,
                                      atfw::trade::EnTradePriceMode price_mode);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type collect_product_deal_and_onsale_info(
      rpc::context& ctx, const atfw::trade::DTradeMarketProductKey& key,
      product_sp_cycle_type product_calculate_start_ts, int32_t order_type,
      atfw::trade::trade_product_statistics_detail_by_cycle& out_stats, bool is_sp_calculate);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type collect_product_stats_info_and_save_db(
      rpc::context& ctx, const atfw::trade::DTradeMarketProductKey& key, product_sp_cycle_type calculate_cycle_ts,
      int32_t order_type, atfw::trade::trade_product_statistics_detail_by_cycle& out_stats, bool need_clear_stat);

  int32_t on_product_heartbeat(rpc::context& ctx, const atfw::trade::SSTradeOrderProductHeartbeatSync& req);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type on_gm_set_price_key_sp(
      rpc::context& ctx, const google::protobuf::RepeatedPtrField<
                             atfw::trade::DTradeOrderGmSetProductStandardPirce_OneProductStandardPirce>& key_list);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type on_gm_get_price_key_sp(
      rpc::context& ctx, const atfw::trade::DTradeStandardPriceKey& price_key,
      atfw::trade::trade_product_standard_price_by_price_key& info);

  void on_stat_product_auction_order_deal(rpc::context& ctx, int32_t area_id, int32_t slot_id,
                                          const order_ticket::ptr_type& order_ticket_ptr,
                                          const atfw::trade::DTradeAuctionMeta& auction_ticket, int32_t total_price,
                                          int32_t total_count, uint32_t unit_price);

  // 更新全局结算池sp信息缓存
  void update_calculate_pool_price_info(const atfw::trade::DTradeStandardPriceKey& price_key,
                                        const atfw::trade::trade_product_standard_price_summary& sp_summary,
                                        bool opt_sp_cache = true);

  void do_local_product_sp_sync(rpc::context& ctx, int32_t slot_id, const atfw::trade::DTradeMarketProductKey& key,
                                const atfw::trade::trade_product_standard_price_summary& sp_info, int32_t order_type);

  // 全局热销商品缓存数据更新
  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_void_type refresh_global_top_sale_and_top_premium_product_info(
      rpc::context& ctx, int32_t area_code, int32_t market_id);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_void_type check_and_calculate_trade_market_pool(rpc::context& ctx,
                                                                                           int32_t area_code,
                                                                                           int32_t calculate_pool_id);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type has_pool_complete_calculate_by_cycle(
      rpc::context& ctx, int32_t area_code, int32_t calculate_pool_id, product_sp_cycle_type cycle_idx,
      uint64_t& out_calculate_sid);

  product_sp_cycle_type get_trade_market_calculate_ts(int32_t area_code, int32_t market_id);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type get_product_sp_calculate_cycle_info_from_db(
      rpc::context& ctx, const atfw::trade::DTradeMarketProductKey& key, product_sp_cycle_type cycle_ts,
      int32_t order_type, atfw::trade::trade_product_statistics_detail_by_cycle& out_data);

  // 检查当前节点服务是否是交易行结算检测节点
  bool check_trade_market_calculate_service(int32_t area_code, int32_t calculate_pool_id);

  // 校正锁定价格 by 当前服务
  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_void_type check_and_update_trade_product_sp_lock_by_local_service(
      rpc::context& ctx, int32_t area_code);

  // 新版 锁定价格 by 结算池
  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_void_type check_and_update_trade_product_sp_lock_by_calculate_pool(
      rpc::context& ctx, const atfw::trade::DTradeStandardPriceKey& key);

  // 计算最新sp
  int64_t calculate_product_pool_sp(
      int64_t current_product_sp,
      const ::excel::excel_config_type_traits::shared_ptr<const PROJECT_NAMESPACE_ID::config::ExcelTradeCommodity>&
          product_config,
      const atfw::trade::trade_product_standard_price_info* sp_info_ptr);

  // 计算集群sp
  int32_t calculate_product_pool_sp_by_group_summary(
      rpc::context& ctx, const atfw::trade::DTradeStandardPriceKey& price_key,
      const atfw::trade::trade_product_standard_price_summary& in_summary,
      atfw::trade::trade_product_standard_price_summary& out_summary, product_sp_cycle_type cycle_ts,
      const ::excel::excel_config_type_traits::shared_ptr<const PROJECT_NAMESPACE_ID::config::ExcelTradeCommodity>&
          product_config,
      bool auto_calculate);

  // 构建剪裁过的sp信息
  void construction_trade_pool_sp_info(const atfw::trade::DTradeStandardPriceKey& price_key);

  // 检查并淘汰冗余sp信息
  void check_and_eliminate_trade_pool_sp_info(const atfw::trade::DTradeStandardPriceKey& price_key);

 public:
  void update_metrics_product_time_histogram_data(atfw::util::memory::strong_rc_ptr<order_ticket> order_ticket_ptr);

  bool is_open_pressure_test() { return open_pressure_test_; }

  const order_ticket_id_map_type* get_order_ticket_id_index_by_area_order_type(int32_t area_code, int32_t order_type);

  void append_failed_db_load_price_key_set(const atfw::trade::DTradeStandardPriceKey& price_key);

  void append_finished_db_load_price_key_set(const atfw::trade::DTradeStandardPriceKey& price_key);

  void db_load_failed_product_calculate_pool();

 private:
  // HPA product sales order count
  void update_hpa_product_sales_count_in_tick();
  void setup_hpa_policy();

  void handle_pending_calculate_product(rpc::context& ctx);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type save_calculate_pool_cycle_to_db(rpc::context& ctx,
                                                                                     int32_t area_code,
                                                                                     int32_t calculate_pool_id);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type save_calculate_pool_product_sp_to_db(
      rpc::context& ctx, const atfw::trade::DTradeStandardPriceKey& key,
      const atfw::trade::trade_product_standard_price_summary& sp_info);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type check_and_update_unfinished_products_by_last_calculate_cycle(
      rpc::context& ctx, int32_t area_code, int32_t calculate_pool_id);

  void compare_and_update_sp_info_version_in_cache(
      rpc::context& ctx, const atfw::trade::DTradeStandardPriceKey& price_key,
      const atfw::trade::table_trade_product_calculate_pool_blob_data& db_blob);

 private:
  // IO计数和保护
  size_t io_events_per_tick_current_;
  time_t io_events_protect_current_tick_;
  std::chrono::system_clock::time_point io_events_protect_resume_timepoint_;

  // Slot索引, key: (area_id)
  area_slots_index_type area_slots_;
  global_area_index_data_type global_index_;
  std::chrono::system_clock::time_point next_global_index_leak_check_timepoint_;

  slot_timer_type timers_;
  std::list<std::function<void(rpc::context&)>> pending_timer_actions_;
  time_t last_process_slot_timepoint_;
  std::chrono::system_clock::time_point next_slot_cleanup_timepoint_;
  bool closing_;
  bool ready_;
  ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeOrderSlotTransferSync> pending_notify_transfer_;
  atfw::memory::stl::unordered_map<std::pair<int32_t, int32_t>, int32_t, atfw::trade_api::trade_pair_hash_type,
                                   atfw::trade_api::trade_pair_equal_type>
      last_calculate_sid_interrupt_times_map_;

  int64_t slot_distribute_version_;
  int64_t slot_distribute_etcd_current_revision_;
  int64_t slot_distribute_etcd_current_revision_action_sequence_;
  int64_t slot_distribute_etcd_next_revision_;
  int64_t slot_distribute_etcd_next_revision_action_sequence_;
  std::chrono::system_clock::time_point slot_distribute_etcd_next_update_time_;
  int32_t last_process_slot_index_;
  bool last_process_slot_only_writable_;
  bool product_calculate_pool_create_succ_;
  time_t last_process_slot_reset_time_;
  int32_t last_leak_checking_slot_index_;

  size_t stats_slot_io_rpc_counter_;
  time_t stats_last_print_timepoint_;
  size_t stats_last_print_io_rpc_counter_;
  time_t stats_last_print_busy_timepoint_;

  std::unordered_set<atfw::trade::DTradeStandardPriceKey, atfw::trade_api::standard_price_key_hash_type,
                     atfw::trade_api::standard_price_key_equal_type>
      pending_db_load_price_key_;
  std::unordered_set<atfw::trade::DTradeStandardPriceKey, atfw::trade_api::standard_price_key_hash_type,
                     atfw::trade_api::standard_price_key_equal_type>
      finished_db_load_price_key_;
  std::unordered_set<atfw::trade::DTradeStandardPriceKey, atfw::trade_api::standard_price_key_hash_type,
                     atfw::trade_api::standard_price_key_equal_type>
      failed_db_load_price_key_;

  // broadcast trigger
  std::unordered_map<int64_t, atfw::util::memory::strong_rc_ptr<order_ticket>> broadcast_trigger_;

  // Index
  std::unordered_map<const order_ticket*, atfw::util::memory::strong_rc_ptr<order_ticket>>
      pending_refresh_index_orders_;

  // metrics data
  metrics_global_data metrics_data_;

  // 商品成交或过期的时间分段统计信息
  // 单位为秒
  std::shared_ptr<metrics_product_time_histogram> mutable_product_time_histogram(
      const std::shared_ptr<metrics_market_data>& metrics_data, int32_t market_id, int32_t product_id);
  uint32_t metrics_order_ticket_time_histogram_bucket_count_;
  uint32_t last_push_bucket_index_;

  // global product pending calculate
  global_pending_calculate_product_list_type global_pending_calculate_products_;

  // global trade product current sp info
  // 全局结算池价格缓存
  global_calculate_pool_standard_price_map_type global_calculate_pool_sp_history_;
  // 同质化交易行热销
  global_top_sale_product_map_type global_top_sale_product_info_;
  global_top_premium_product_map_type global_top_premium_product_info_;

  std::chrono::system_clock::time_point next_refresh_global_product_sp_cache_timepoint_ =
      std::chrono::system_clock::from_time_t(0);
  std::chrono::system_clock::time_point next_sp_check_timepoint_ = std::chrono::system_clock::from_time_t(0);
  // 拍卖行结算时间缓存 --(商店id) -> set<cycle_index>
  // 全局交易行结算池时间缓存
  trade_market_sp_calculate_cycle_history_map_type global_trade_market_sp_calculate_cycle_history_;
  std::chrono::system_clock::time_point next_global_product_onsale_stat_sync_timepoint_ =
      std::chrono::system_clock::from_time_t(0);

  global_pending_sync_product_list_type global_pending_sync_product_stat_by_slot_;
  bool market_db_load_finish_{false};
  bool product_calculate_pool_db_load_finish_{false};

  std::chrono::system_clock::time_point next_refresh_pool_calculate_heartbeat_timepoint_ =
      std::chrono::system_clock::from_time_t(0);

  std::chrono::system_clock::time_point show_all_slot_status_timepoint_;

  slot_product_sales_order_count_map_type slot_product_sales_order_count_;  // 保存全部已有商品的数量
  int32_t last_product_sales_order_count_slot_index_;                       // 上次tick遍历后的slot index
  int32_t each_tick_product_sales_order_count_slot_count_;                  // 每次tick遍历统计多少个slot

  bool open_pressure_test_;

  atfw::util::memory::strong_rc_ptr<internal_algorithm_for_leak_checking> global_index_leak_checking_handle_;
};
