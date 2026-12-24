// Copyright 2026 atframework
// Create by owent on 2026-12-09

#pragma once

#include <config/server_frame_build_feature.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/common/svr.trade.common.pb.h>
#include <protocol/pbdesc/com.struct.trade.pb.h>
#include <protocol/pbdesc/svr.struct.pb.h>
#include <protocol/pbdesc/trade_index_service.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <absl/container/btree_map.h>
#include <dispatcher/task_type_traits.h>
#include <memory/rc_ptr.h>
#include <rpc/rpc_common_types.h>

#include <rpc/trade_index/tradeindexservice.atfw.gen.h>

#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace rpc {
class context;
}

// table_trade_product_price_pool表进行数据获取，主从加载，过期删除，重复剔除(只是保留3个cycle)等操作
// table_trade_product_histogram表顺带删除历史数据，仅保留最新的几个cycle(配置个数)
class product_histogram : public atfw::util::memory::enable_shared_rc_from_this<product_histogram> {
 public:
  using ptr_type = atfw::util::memory::strong_rc_ptr<product_histogram>;

  using data_type = atfw::trade::trade_product_standard_price_summary;

 public:
  void reload();
  void load_cfg_values();

  explicit product_histogram(atfw::trade::DTradeMarketProductKey product_key, bool is_main_node);
  ~product_histogram();

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type maybe_update(rpc::context&, bool is_main_node);

  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type pull(rpc::context&);

  bool has_cycle_between(int64_t cycle);
  void get_product_calculate_pool_by_cycle(int64_t cycle, bool is_main_node,
                                           atfw::trade::SSTradeProductHistogramPullRsp& rsp);
  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type pull_from_main_internal(
      rpc::context& ctx, atfw::trade::SSTradeProductHistogramPullRsp& rsp, int32_t ttl);

  void mark_need_pull_db_data();

  const data_type* get_standard_price_info(int64_t cycle = 0) const noexcept;

 private:
  // task相关
  void reset_task(task_type_trait::task_type& task);
  bool is_io_task_running(task_type_trait::task_type& task);
  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type await_io_task_finish(rpc::context& ctx,
                                                                          task_type_trait::task_type& task);

  // table_trade_product_price_pool相关
  int32_t get_product_pool_id();
  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type main_load_from_db(rpc::context& ctx);
  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type replicated_load_from_main(rpc::context& ctx);
  using cycle_index_map = std::unordered_map<int64_t, std::vector<uint64_t>>;
  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type main_remove_product_calculate_pool_from_db(
      rpc::context& ctx, const std::vector<int64_t>& remove_cycles, const cycle_index_map& indexes_by_cycle);
  void notify_product_distribution_histogram_change();

  // table_trade_product_histogram的过期删除和重复裁剪
  ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type process_remove_histogram_async(rpc::context& ctx);

  std::vector<int64_t> remove_expired_or_same_cycle_data();

  // 通用信息
  bool is_main_node_;
  atfw::trade::DTradeMarketProductKey product_key_;
  std::string deployment_environment_;
  std::string log_product_key_info_;
  int32_t calculate_pool_id_;

  // table_trade_product_price_pool相关
  // cycle_id => data_type
  absl::btree_map<int64_t, atfw::util::memory::strong_rc_ptr<data_type>> history_standard_price_by_cycle_;
  // 主从拉取都可能乱序完成。只有成功应用的快照才能阻止之前的请求写回。
  uint64_t pull_sequence_ = 0;
  uint64_t applied_pull_sequence_ = 0;
  time_t pull_successed_timepoint_;
  time_t pull_interval_seconds_;
  bool is_need_pull_data_;
  int64_t standard_price_update_interval_seconds_;
  int64_t wait_update_notify_seconds_;
  time_t last_pull_timepoint_;
  int32_t db_delete_batch_max_count_;

  // table_trade_product_histogram相关
  time_t process_remove_interval_seconds_;
  time_t last_process_remove_timepoint_;
  uint32_t db_saved_histogram_max_count_;
  task_type_trait::task_type histogram_io_task_;
};
