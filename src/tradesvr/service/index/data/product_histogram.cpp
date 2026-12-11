// Copyright 2026 atframework
// Create by owent on 2026-12-09

#include "data/product_histogram.h"

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <config/server_frame_build_feature.h>
#include <protocol/config/trade_index.config.pb.h>
#include <protocol/pbdesc/com.struct.trade.pb.h>
#include <protocol/pbdesc/svr.const.err.pb.h>
#include <protocol/pbdesc/trade_index_service.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <config/excel/config_easy_api.h>
#include <config/excel/config_set_ExcelTradeStandardPrice.h>
#include <config/logic_config.h>
#include <log/log_wrapper.h>
#include <rpc/db/local_db_interface.atfw.gen.h>
#include <rpc/rpc_async_invoke.h>
#include <rpc/rpc_common_types.h>
#include <rpc/rpc_context.h>
#include <rpc/rpc_utils.h>
#include <rpc/trade_index/tradeindexservice.atfw.gen.h>
#include <utility/protobuf_mini_dumper.h>

#include <string>
#include <utility>
#include <vector>

#include "logic/global_index_manager.h"
#include "time/time_utility.h"
#include "trade/sharding.h"

product_histogram::product_histogram(atfw::trade::DTradeMarketProductKey product_key, bool is_main_node)
    : is_main_node_(is_main_node),
      product_key_(std::move(product_key)),
      calculate_pool_id_(get_product_pool_id()),
      pull_successed_timepoint_(0),
      pull_interval_seconds_(0),
      is_need_pull_data_(false),
      standard_price_update_interval_seconds_(7200),
      wait_update_notify_seconds_(30),
      last_pull_timepoint_(0),
      db_delete_batch_max_count_(0),
      last_notify_distribution_cycle_(0),
      process_remove_interval_seconds_(120),
      last_process_remove_timepoint_(0),
      db_saved_histogram_max_count_(0) {
  // cfg values
  load_cfg_values();

  // log info
  log_product_key_info_ =
      atfw::util::log::format("{}:{}:{} pool {}", product_key_.area_code(), product_key_.trade_market_id(),
                              product_key_.trade_product_id(), calculate_pool_id_);

  FWLOGINFO("PRODUCT_HISTOGRAM {} created", log_product_key_info_);
}

product_histogram::~product_histogram() { FWLOGINFO("PRODUCT_HISTOGRAM {} destroy", log_product_key_info_); }

void product_histogram::load_cfg_values() {
  const auto& index_cfg = tradesvr_index_get_service_cfg();
  deployment_environment_ = static_cast<std::string>(logic_config::me()->get_deployment_environment_name());
  pull_interval_seconds_ = std::chrono::duration_cast<std::chrono::seconds>(
                               protobuf_to_system_clock(index_cfg.product_histogram_pull_interval()))
                               .count();
  db_delete_batch_max_count_ = index_cfg.product_histogram_db_delete_batch_max_count();
  process_remove_interval_seconds_ =
      std::chrono::duration_cast<std::chrono::seconds>(
          protobuf_to_system_clock(index_cfg.product_histogram_process_remove_interval()))
          .count();
  db_saved_histogram_max_count_ = index_cfg.product_histogram_db_saved_histogram_max_count();

  // read standard_price_update_interval_seconds_
  do {
    auto market_cfg = excel::get_ExcelTradeMarket_by_id(product_key_.trade_market_id());
    if (!market_cfg) {
      break;
    }
    int32_t update_plan_id = market_cfg->calculate_pool_id();
    if (update_plan_id <= 0) {
      update_plan_id = product_key_.trade_market_id();
    }
    auto standard_price_cfg = excel::get_ExcelTradeStandardPrice_by_id(update_plan_id);
    if (!standard_price_cfg) {
      break;
    }
    standard_price_update_interval_seconds_ = std::chrono::duration_cast<std::chrono::seconds>(
                                                  protobuf_to_system_clock(standard_price_cfg->update_interval()))
                                                  .count();
  } while (false);

  FWLOGWARNING(
      "PRODUCT_HISTOGRAM {} deployment_environment_ {} pull_interval_seconds_ {} db_delete_batch_max_count_ {} "
      "process_remove_interval_seconds_ {} db_saved_histogram_max_count_ {} standard_price_update_interval_seconds_ {}",
      log_product_key_info_, deployment_environment_, pull_interval_seconds_, db_delete_batch_max_count_,
      process_remove_interval_seconds_, db_saved_histogram_max_count_, standard_price_update_interval_seconds_);
}

int32_t product_histogram::get_product_pool_id() {
  int32_t calculate_pool_id = -1;
  // 获取当前商品对应的pool_id

  do {
    auto market_row = excel::get_ExcelTradeMarket_by_id(product_key_.trade_market_id());
    if (!market_row) {
      break;
    }
    calculate_pool_id = market_row->calculate_pool_id();
  } while (false);

  if (calculate_pool_id < 0) {
    FWLOGERROR("PRODUCT_HISTOGRAM {} fail to get calculate_pool_id.", log_product_key_info_);
  }
  return calculate_pool_id;
}

void product_histogram::reload() {
  // cfg values
  load_cfg_values();

  // read calculate_pool_id_
  int32_t new_pool_id = get_product_pool_id();
  if (new_pool_id > 0 && new_pool_id != calculate_pool_id_) {
    // 清理数据
    history_standard_price_by_cycle_.clear();
    is_need_pull_data_ = true;
    pull_successed_timepoint_ = 0;
    is_main_node_ = false;
    last_pull_timepoint_ = 0;
    last_notify_distribution_cycle_ = 0;
    FWLOGWARNING("PRODUCT_HISTOGRAM {} reset calculate_pool_id from {} to {}", log_product_key_info_,
                 calculate_pool_id_, new_pool_id);

    calculate_pool_id_ = new_pool_id;

    // log info
    log_product_key_info_ =
        atfw::util::log::format("{}:{}:{} pool {}", product_key_.area_code(), product_key_.trade_market_id(),
                                product_key_.trade_product_id(), calculate_pool_id_);
  }
}

void product_histogram::reset_task(task_type_trait::task_type& task) {
  if (!task_type_trait::empty(task) && task_type_trait::is_exiting(task)) {
    task_type_trait::reset_task(task);
  }
}

bool product_histogram::is_io_task_running(task_type_trait::task_type& task) {
  if (task_type_trait::empty(task)) {
    return false;
  }
  if (!task_type_trait::is_exiting(task)) {
    return true;
  }

  reset_task(task);
  return false;
}

rpc::result_code_type product_histogram::await_io_task_finish(rpc::context& ctx, task_type_trait::task_type& task) {
  int32_t ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;
  if (!is_io_task_running(task)) {
    RPC_RETURN_CODE(ret);
  }

  ret = RPC_AWAIT_CODE_RESULT(rpc::wait_task(ctx, task));
  if (ret == PROJECT_NAMESPACE_ID::EN_SUCCESS) {
    reset_task(task);
  }

  if (ret != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
    FCTXLOGERROR(ctx, "PRODUCT_HISTOGRAM {} await io task failed. errcode {}({})", log_product_key_info_, ret,
                 protobuf_mini_dumper_get_error_msg(ret));
  }
  RPC_RETURN_CODE(ret);
}

void product_histogram::mark_need_pull_db_data() {
  if (is_main_node_) {
    is_need_pull_data_ = true;
    FWLOGDEBUG("PRODUCT_HISTOGRAM {} is_main_node_ {} mark_need_pull_db_data", log_product_key_info_, is_main_node_);
  } else {
    FWLOGERROR("PRODUCT_HISTOGRAM {} mark_need_pull_db_data not on main node", log_product_key_info_);
  }
}

const product_histogram::data_type* product_histogram::get_standard_price_info(int64_t cycle) const noexcept {
  auto iter = history_standard_price_by_cycle_.rbegin();
  while (iter != history_standard_price_by_cycle_.rend()) {
    const auto& standard_price = (iter++)->second;
    if (standard_price && (cycle == 0 || cycle == standard_price->total_standard_price().timestamp().seconds())) {
      return standard_price.get();
    }
  }
  return nullptr;
}

rpc::result_code_type product_histogram::maybe_update(rpc::context& ctx, bool is_main_node) {
  if (calculate_pool_id_ < 0) {
    FWLOGERROR("PRODUCT_HISTOGRAM {} calculate_pool_id_ {} < 0.return", log_product_key_info_, calculate_pool_id_);
    // RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);
    // 不能阻塞主流程
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
  }

  if (is_main_node != is_main_node_) {
    FWLOGERROR("PRODUCT_HISTOGRAM {} wrong is_main_node {}. reset to {}", log_product_key_info_, is_main_node_,
               is_main_node);
    is_main_node_ = is_main_node;
  }

  // 判断是否需要重新拉取数据
  // 主节点收到order 服的基准价格结算时，表示一定有新的product_histogram落库，可以进行db拉取；标记后通知从节点
  // 从节点收到主节点对应更新通知后，后续可以进行数据拉取
  // 同时最新cycle超过order服结算SP的时间间隔+容忍值，认为也需要到拉取最新数据
  if (history_standard_price_by_cycle_.empty()) {
    // 无历史数据，需要尝试拉取
    is_need_pull_data_ = true;
  }

  if (!is_need_pull_data_) {
    auto newest_cycle = history_standard_price_by_cycle_.rbegin()->first;
    auto now_cycle = std::chrono::system_clock::to_time_t(ctx.logical_now());
    auto max_cycle = newest_cycle + standard_price_update_interval_seconds_ + wait_update_notify_seconds_;
    if (max_cycle <= now_cycle) {
      // 超过下次SP结算的时间+容忍值，也需要尝试拉取
      FWLOGWARNING("PRODUCT_HISTOGRAM {} newest_cycle {} max_cycle {} behind now_cycle {}.need pull",
                   log_product_key_info_, newest_cycle, max_cycle, now_cycle);
      is_need_pull_data_ = true;
    }
  }
  FWLOGDEBUG("PRODUCT_HISTOGRAM {} is_main_node_ {} history_standard_price_by_cycle_ size {} is_need_pull_data_ {}",
             log_product_key_info_, is_main_node_, history_standard_price_by_cycle_.size(), is_need_pull_data_);
  if (is_need_pull_data_) {
    FWLOGDEBUG("PRODUCT_HISTOGRAM {} is_main_node_ {}. pull", log_product_key_info_, is_main_node_);
    auto ret = RPC_AWAIT_CODE_RESULT(pull(ctx));
    if (ret != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
      FCTXLOGDEBUG(ctx, "PRODUCT_HISTOGRAM {} main_load_from_db await io task failed. errcode {}({})",
                   log_product_key_info_, ret, protobuf_mini_dumper_get_error_msg(ret));
      RPC_RETURN_CODE(ret);
    }

    // 在拉取product histogram同时处理calculcate pool的裁剪和过期
    if (is_main_node_) {
      FWLOGDEBUG("PRODUCT_HISTOGRAM {} process_remove_histogram_async", log_product_key_info_);
      RPC_AWAIT_IGNORE_RESULT(process_remove_histogram_async(ctx));
    }
  }
  RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
}

rpc::result_code_type product_histogram::pull(rpc::context& ctx) {
  auto now = std::chrono::system_clock::to_time_t(ctx.logical_now());
  if (now - last_pull_timepoint_ < pull_interval_seconds_) {
    // pull限频
    FWLOGDEBUG("PRODUCT_HISTOGRAM {} last_pull_timepoint skip load.", log_product_key_info_);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
  }
  // pull限频
  last_pull_timepoint_ = now;

  // 拉取（Main Slot向数据库拉取，Replicate向Main Slot拉取）
  if (is_main_node_) {
    FWLOGDEBUG("PRODUCT_HISTOGRAM {} is_main_node_ {}. main_load_from_db", log_product_key_info_, is_main_node_);
    auto ret = RPC_AWAIT_CODE_RESULT(main_load_from_db(ctx));
    if (ret != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
      FCTXLOGDEBUG(ctx, "PRODUCT_HISTOGRAM {} main_load_from_db failed. errcode {}({})", log_product_key_info_, ret,
                   protobuf_mini_dumper_get_error_msg(ret));
      RPC_RETURN_CODE(ret);
    }
  } else {
    FWLOGDEBUG("PRODUCT_HISTOGRAM {} is_main_node_ {}. replicated_load_from_main", log_product_key_info_,
               is_main_node_);
    auto ret = RPC_AWAIT_CODE_RESULT(replicated_load_from_main(ctx));
    if (ret != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
      FCTXLOGDEBUG(ctx, "PRODUCT_HISTOGRAM {} replicated_load_from_main failed. errcode {}({})", log_product_key_info_,
                   ret, protobuf_mini_dumper_get_error_msg(ret));
      RPC_RETURN_CODE(ret);
    }
  }

  // 拉取成功
  is_need_pull_data_ = false;

  RPC_AWAIT_IGNORE_RESULT(remove_expired_or_same_cycle_data(ctx));

  // 拉取完成通知product distribution历史周期变化
  notify_product_distribution_histogram_change();

  RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
}

namespace {
static bool is_same_standard_price(const atfw::trade::trade_product_standard_price_info& base_info,
                                   const atfw::trade::trade_product_standard_price_info& current_info) {
  if (current_info.standard_price() != base_info.standard_price()) {
    return false;
  }
  if (current_info.total_price() != base_info.total_price()) {
    return false;
  }
  if (current_info.total_count() != base_info.total_count()) {
    return false;
  }
  if (current_info.max_price() != base_info.max_price()) {
    return false;
  }
  if (current_info.min_price() != base_info.min_price()) {
    return false;
  }
  return true;
}

static bool is_same_cycle_data(const product_histogram::data_type& base_info,
                               const product_histogram::data_type& current_info) {
  return is_same_standard_price(base_info.total_standard_price(), current_info.total_standard_price());
}
}  // namespace

ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type product_histogram::remove_expired_or_same_cycle_data(
    rpc::context& ctx) {
  do {
    if (!is_main_node_) {
      break;
    }

    if (history_standard_price_by_cycle_.empty()) {
      break;
    }

    // 至少要保留三个cycle的数据（7天前，最新2个，和中间）
    if (history_standard_price_by_cycle_.size() <= 3) {
      break;
    }
    std::vector<int64_t> all_cycles;
    for (auto& product_data : history_standard_price_by_cycle_) {
      all_cycles.push_back(product_data.first);
    }

    // 优先判断需要强制保留的cycle
    // 最新的cycle需要保留
    auto max_keep_cycle = all_cycles[all_cycles.size() - 1];
    auto second_max_keep_cycle = all_cycles[all_cycles.size() - 2];
    auto min_keep_cycle = all_cycles[0];
    bool has_expired_last_cycle = false;
    do {
      // 获取7天前，已经过期的cycles里面最后的cycle，需要保留
      //    最长保存时间按照slot_cycle_eliminate_interval配置
      auto expired_interval =
          std::chrono::duration_cast<std::chrono::seconds>(
              protobuf_to_system_clock(tradesvr_index_get_service_cfg().slot_cycle_eliminate_interval()))
              .count();
      if (second_max_keep_cycle <= expired_interval) {
        break;
      }
      auto search_min_cycle = second_max_keep_cycle - expired_interval;
      // FWLOGDEBUG(
      //     "PRODUCT_HISTOGRAM {} min_keep_cycle {} search_min_cycle {} second_max_keep_cycle {} max_keep_cycle {}",
      //     log_product_key_info_, min_keep_cycle, search_min_cycle, second_max_keep_cycle, max_keep_cycle);
      if (search_min_cycle > min_keep_cycle && search_min_cycle < second_max_keep_cycle) {
        // 有过期的数据
        // 从前向后遍历，找到最小于等search_min_cycle的cycle进行保留
        for (size_t i = 0; i < all_cycles.size() - 1; i++) {
          if (all_cycles[i] <= search_min_cycle && all_cycles[i + 1] > search_min_cycle) {
            // FWLOGDEBUG("PRODUCT_HISTOGRAM {} found min_keep_cycle {} search_min_cycle {}", log_product_key_info_,
            //            min_keep_cycle, search_min_cycle);
            min_keep_cycle = all_cycles[i];
            has_expired_last_cycle = true;
            break;
          }
        }
      }
    } while (false);
    // 此时已获得max_keep_cycle, second_max_keep_cycle 和min_keep_cycle
    FWLOGDEBUG(
        "PRODUCT_HISTOGRAM {} max_keep_cycle {} second_max_keep_cycle {} min_keep_cycle {} "
        "has_expired_last_cycle {}",
        log_product_key_info_, max_keep_cycle, second_max_keep_cycle, min_keep_cycle, has_expired_last_cycle);

    std::vector<std::pair<int64_t, std::string>> all_db_remove_cycles;
    std::vector<int64_t> expired_cycles;
    std::vector<int64_t> same_cycles;

    // 判断过期数据，后续执行db删除
    // 低于min_keep_cycle的都需要删除
    for (auto& product_data : history_standard_price_by_cycle_) {
      if (product_data.first < min_keep_cycle) {
        expired_cycles.push_back(product_data.first);
        all_db_remove_cycles.emplace_back(product_data.first, "expired");
      } else {
        break;
      }
    }
    for (const auto& expired : expired_cycles) {
      history_standard_price_by_cycle_.erase(expired);
      FWLOGWARNING("PRODUCT_HISTOGRAM {} remove expired cycle {}", log_product_key_info_, expired);
    }

    if (history_standard_price_by_cycle_.size() <= 3) {
      break;
    }

    // 合并重复数据，后续执行db删除
    all_cycles.clear();
    for (auto& product_data : history_standard_price_by_cycle_) {
      all_cycles.push_back(product_data.first);
    }
    // 从min_keep_cycle向后遍历，如果相同则删除后一个，直到second_max_keep_cycle
    size_t base_index = 0;
    size_t check_index = base_index + 1;
    // 从min_keep_cycle作为base开始向后遍历，和base相同的则删除，不同的重置base继续向前比较
    // 最后两个为second_max_keep_cycle和max_keep_cycle，不需要比较删除，遍历完成
    size_t check_end_index = all_cycles.size() - 2;
    while (check_index < check_end_index) {
      auto& base_cycle = all_cycles[base_index];
      auto& current_cycle = all_cycles[check_index];
      FWLOGDEBUG("PRODUCT_HISTOGRAM {} check check_index {} base_index {}", log_product_key_info_, check_index,
                 base_index);

      if (current_cycle == second_max_keep_cycle || current_cycle == max_keep_cycle) {
        // 比较结束
        break;
      }

      if (history_standard_price_by_cycle_.find(current_cycle) == history_standard_price_by_cycle_.end()) {
        // current_cycle已经不存在，current_cycle后移
        FWLOGERROR("PRODUCT_HISTOGRAM {} fail to get current_cycle {} in history_standard_price_by_cycle_",
                   log_product_key_info_, current_cycle);
        check_index++;
        if (check_index == check_end_index) {
          break;
        }
        continue;
      }
      if (history_standard_price_by_cycle_.find(base_cycle) == history_standard_price_by_cycle_.end()) {
        // base_cycle已经不存在，整体后移
        FWLOGERROR("PRODUCT_HISTOGRAM {} fail to get base_cycle {} in history_standard_price_by_cycle_",
                   log_product_key_info_, base_cycle);
        base_index = check_index;
        check_index = base_index + 1;
        if (check_index == check_end_index) {
          break;
        }
        continue;
      }

      auto& current_info = *history_standard_price_by_cycle_[current_cycle];
      auto& base_info = *history_standard_price_by_cycle_[base_cycle];

      // 不比较timestamp和version
      bool same_cycle = is_same_cycle_data(base_info, current_info);
      if (same_cycle) {
        same_cycles.push_back(current_cycle);
        all_db_remove_cycles.emplace_back(current_cycle, "same");
        // 相同则current_index后移
        check_index++;
        if (check_index == check_end_index) {
          break;
        }
        continue;
      }
      // 不同则base_index和current_index都前移
      base_index = check_index;
      check_index = base_index + 1;
      if (check_index == check_end_index) {
        break;
      }
    }
    for (const auto& same : same_cycles) {
      history_standard_price_by_cycle_.erase(same);
      FWLOGWARNING("PRODUCT_HISTOGRAM {} remove same cycle {}", log_product_key_info_, same);
    }

    FWLOGDEBUG("PRODUCT_HISTOGRAM {} status history_standard_price_by_cycle_ left size {}", log_product_key_info_,
               history_standard_price_by_cycle_.size());
    // for (auto& product_data : history_standard_price_by_cycle_) {
    //   FWLOGDEBUG("PRODUCT_HISTOGRAM {} status min_cycle {} cycle {} second_max_keep_cycle {} max_keep_cycle {}",
    //              log_product_key_info_, min_keep_cycle, product_data.first, second_max_keep_cycle, max_keep_cycle);
    // }

    // 通知删除db内数据
    RPC_AWAIT_IGNORE_RESULT(main_remove_product_calculate_pool_from_db(ctx, all_db_remove_cycles));
  } while (false);
  RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
}

void product_histogram::notify_product_distribution_histogram_change() {
  if (history_standard_price_by_cycle_.empty()) {
    return;
  }
  auto newest_cycle = history_standard_price_by_cycle_.rbegin()->first;
  if (newest_cycle != last_notify_distribution_cycle_) {
    last_notify_distribution_cycle_ = newest_cycle;
    auto product_ptr = global_index_manager::me()->get_product_distribution(
        atfw::trade::DTradeOrderTicketMeta::kSalesOrder, product_key_);
    if (!product_ptr) {
      FWLOGWARNING("PRODUCT_DISTRIBUTION get_product_distribution failed {} type={}", log_product_key_info_,
                   static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kSalesOrder));
      return;
    }
    product_ptr->on_histogram_changed(shared_from_this());
  }
}

bool product_histogram::has_cycle_between(int64_t cycle) {
  if (cycle == 0) {
    return false;
  }
  if (history_standard_price_by_cycle_.empty()) {
    return false;
  }
  if (cycle >= history_standard_price_by_cycle_.begin()->first &&
      cycle <= history_standard_price_by_cycle_.rbegin()->first) {
    return true;
  }
  return false;
}

void product_histogram::get_product_calculate_pool_by_cycle(int64_t cycle, bool is_main_node,
                                                            atfw::trade::SSTradeProductHistogramPullRsp& rsp) {
  FWLOGDEBUG("PRODUCT_HISTOGRAM {} cycle {} is_main_node {}", log_product_key_info_, cycle, is_main_node);
  if (is_main_node != is_main_node_) {
    FWLOGERROR("PRODUCT_HISTOGRAM {} wrong is_main_node {}. reset to {}", log_product_key_info_, is_main_node_,
               is_main_node);
    is_main_node_ = is_main_node;
  }
  if (history_standard_price_by_cycle_.empty()) {
    return;
  }

  // 请求的cycle大于等于最大数据cycle，则拉取全部
  if (cycle >= history_standard_price_by_cycle_.rbegin()->first) {
    // 全部数据
    cycle = 0;
  }

  if (cycle == 0) {
    // 填充全部数据
    for (auto& product_data : history_standard_price_by_cycle_) {
      auto* rsp_data_ptr = rsp.add_product_standard_price_infos();
      protobuf_copy_message(*rsp_data_ptr, *product_data.second);
      // FWLOGDEBUG("PRODUCT_HISTOGRAM {} fill data {}", log_product_key_info_, rsp_data_ptr->DebugString());
    }
    return;
  }

  if (cycle < history_standard_price_by_cycle_.rbegin()->first) {
    // 特定cycle的数据不存在
    return;
  }

  // 只取特定cycle的一个点数据
  auto lower_bound_iter = history_standard_price_by_cycle_.lower_bound(cycle);
  if (lower_bound_iter == history_standard_price_by_cycle_.end()) {
    FWLOGERROR("PRODUCT_HISTOGRAM {} fail to get cycle {}. is_main_node {}", log_product_key_info_, cycle,
               is_main_node);
    return;
  }
  // 填充数据
  auto* rsp_data_ptr = rsp.add_product_standard_price_infos();
  protobuf_copy_message(*rsp_data_ptr, *lower_bound_iter->second);
  // FWLOGDEBUG("PRODUCT_HISTOGRAM {} fill data {}", log_product_key_info_, rsp_data_ptr->DebugString());
}

rpc::result_code_type product_histogram::main_load_from_db(rpc::context& ctx) {
  // 判断是否主节点
  if (!is_main_node_) {
    FWLOGERROR("PRODUCT_HISTOGRAM {} main_load_from_db not in main node.return.", log_product_key_info_);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);
  }
  if (calculate_pool_id_ < 0) {
    FWLOGWARNING("PRODUCT_HISTOGRAM {} calculate_pool_id_ {} < 0.return", log_product_key_info_, calculate_pool_id_);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);
  }

  // 判断是否已有数据
  auto now = std::chrono::system_clock::to_time_t(ctx.logical_now());
  if (history_standard_price_by_cycle_.size() > 0 && now - pull_successed_timepoint_ < pull_interval_seconds_) {
    // pull限频
    // 有数据并且已经在限制间隔内加载过，则跳过db加载；正常情况下，单个商品主节点不会大量触发db全量加载
    FWLOGWARNING("PRODUCT_HISTOGRAM {} main_load_from_db load_successed_timepoint skip load.", log_product_key_info_);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
  }

  const int32_t pool_id = calculate_pool_id_;
  std::vector<rpc::db::table_trade_product_price_pool::table_trade_product_price_pool_list_message> db_data;
  auto ret = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_product_price_pool::get_all(
      ctx, deployment_environment_, product_key_.area_code(), pool_id, product_key_.trade_product_id(), db_data));

  if (ret == PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND || ret == PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND) {
    FWLOGWARNING("PRODUCT_HISTOGRAM {} main_load_from_db no record.", log_product_key_info_);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
  }
  if (ret != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
    FWLOGERROR("PRODUCT_HISTOGRAM {} main_load_from_db failed. errcode {}({})", log_product_key_info_, ret,
               protobuf_mini_dumper_get_error_msg(ret));
    RPC_RETURN_CODE(ret);
  }

  if (!is_main_node_ || pool_id != calculate_pool_id_) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
  }

  // 主节点db数据加载（不需要通知通知从节点，从节点会主动拉取）
  FWLOGDEBUG("PRODUCT_HISTOGRAM {} main_load_from_db data size {}", log_product_key_info_, db_data.size());
  history_standard_price_by_cycle_.clear();
  for (const auto& entry : db_data) {
    if (!entry.message) {
      continue;
    }
    const auto& record = **entry.message;
    auto cycle = record.timestamp();
    if (cycle == 0) {
      FWLOGDEBUG("PRODUCT_HISTOGRAM {} main_load_from_db cycle == 0. skip", log_product_key_info_);
      continue;
    }
    history_standard_price_by_cycle_[cycle] = atfw::util::memory::make_strong_rc<data_type>();
    if (!history_standard_price_by_cycle_[cycle]) {
      FWLOGERROR("PRODUCT_HISTOGRAM {} fail to create new data in history_standard_price_by_cycle_ cycle {}",
                 log_product_key_info_, cycle);
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_MALLOC);
    }
    auto& stats_info_ref = *history_standard_price_by_cycle_[cycle];
    protobuf_copy_message(stats_info_ref, record.product_metric_blob_data().product_standard_price_summary());
    FWLOGDEBUG("PRODUCT_HISTOGRAM {} main_load_from_db cycle {} data {}", log_product_key_info_, cycle,
               stats_info_ref.DebugString());

    // TODO(any): OSSLOG
  }
  pull_successed_timepoint_ = now;
  RPC_RETURN_CODE(ret);
}

rpc::result_code_type product_histogram::replicated_load_from_main(rpc::context& ctx) {
  // 判断是否从节点
  if (is_main_node_) {
    FWLOGERROR("PRODUCT_HISTOGRAM {} replicated_load_from_main in main node.return.", log_product_key_info_);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);
  }
  if (calculate_pool_id_ < 0) {
    FWLOGWARNING("PRODUCT_HISTOGRAM {} calculate_pool_id_ {} < 0.return", log_product_key_info_, calculate_pool_id_);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);
  }

  // 判断是否已有数据
  auto now = std::chrono::system_clock::to_time_t(ctx.logical_now());
  if (history_standard_price_by_cycle_.size() > 0 && now - pull_successed_timepoint_ < pull_interval_seconds_) {
    // pull限频
    // 有数据并且已经在限制间隔内加载过，则跳过加载；正常情况下，单个商品从节点不会大量触发main全量加载
    FWLOGWARNING("PRODUCT_HISTOGRAM {} main_load_from_db load_successed_timepoint skip load.", log_product_key_info_);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
  }

  // 向main节点发起拉取请求
  rpc::context::message_holder<atfw::trade::SSTradeProductHistogramPullRsp> rpc_rsp_body{ctx};
  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(pull_from_main_internal(ctx, *rpc_rsp_body, 0)));
}

rpc::result_code_type product_histogram::pull_from_main_internal(rpc::context& ctx,
                                                                 atfw::trade::SSTradeProductHistogramPullRsp& rsp,
                                                                 int32_t ttl) {
  rpc::context::message_holder<atfw::trade::SSTradeProductHistogramPullReq> req{ctx};
  protobuf_copy_message(*req->mutable_trade_product_key(), product_key_);
  req->set_ttl(ttl);

  auto index_server_node = atfw::trade_api::get_server_node_of_index_slot(
      product_key_.area_code(), atfw::trade_api::get_index_main_slot(product_key_),
      logic_hpa_discovery_select_mode::kReady);
  if (!index_server_node) {
    FWLOGERROR("PRODUCT_HISTOGRAM {} get_server_node_of_index_slot failed byslot_id:{}", log_product_key_info_,
               atfw::trade_api::get_index_main_slot(product_key_));
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);
  }
  auto res = RPC_AWAIT_CODE_RESULT(
      rpc::trade_index::unicast::product_histogram_replicated_pull_main(ctx, *index_server_node, *req, rsp));
  if (res != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
    FWLOGERROR("PRODUCT_HISTOGRAM {} pull_from_main_internal failed by dest_server_id:{}", log_product_key_info_,
               index_server_node->get_discovery_info().id());
  }
  if (rsp.result_code() != 0) {
    RPC_RETURN_CODE(rsp.result_code());
  }
  FWLOGDEBUG("PRODUCT_HISTOGRAM {} pull_from_main_internal result size {}", log_product_key_info_,
             rsp.product_standard_price_infos_size());
  // 处理main节点返回的数据
  history_standard_price_by_cycle_.clear();
  for (const auto& product_data : rsp.product_standard_price_infos()) {
    if (!product_data.has_total_standard_price() || 0 == product_data.total_standard_price().timestamp().seconds()) {
      continue;
    }

    history_standard_price_by_cycle_[product_data.total_standard_price().timestamp().seconds()] =
        atfw::util::memory::make_strong_rc<data_type>(product_data);
    FWLOGDEBUG("PRODUCT_HISTOGRAM {} get {} data {}", log_product_key_info_,
               product_data.total_standard_price().timestamp().seconds(), product_data.DebugString());

    // TODO(any): OSSLOG
  }
  RPC_RETURN_CODE(res);
}

rpc::result_code_type product_histogram::main_remove_product_calculate_pool_from_db(
    rpc::context& ctx, std::vector<std::pair<int64_t, std::string>>& all_db_remove_cycles) {
  // 判断是否主节点
  if (!is_main_node_) {
    FWLOGERROR("PRODUCT_HISTOGRAM {} main_remove_product_calculate_pool_from_db not in main node.return.",
               log_product_key_info_);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);
  }
  if (calculate_pool_id_ < 0) {
    FWLOGWARNING("PRODUCT_HISTOGRAM {} calculate_pool_id_ {} < 0.return", log_product_key_info_, calculate_pool_id_);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);
  }

  if (all_db_remove_cycles.empty()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
  }

  const int32_t pool_id = calculate_pool_id_;
  std::vector<rpc::db::table_trade_product_price_pool::table_trade_product_price_pool_list_message> db_data;
  auto result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_product_price_pool::get_all(
      ctx, deployment_environment_, product_key_.area_code(), pool_id, product_key_.trade_product_id(), db_data));
  if (result == PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND ||
      result == PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
  }
  if (result < 0) {
    RPC_RETURN_CODE(result);
  }

  std::vector<uint64_t> remove_indexes;
  for (const auto& cycle : all_db_remove_cycles) {
    for (const auto& entry : db_data) {
      if (entry.message && (**entry.message).timestamp() == cycle.first) {
        remove_indexes.push_back(entry.list_index);
      }
    }
    if (remove_indexes.size() >= static_cast<size_t>(db_delete_batch_max_count_)) {
      remove_indexes.resize(static_cast<size_t>(db_delete_batch_max_count_));
      break;
    }
  }

  if (remove_indexes.empty() || !is_main_node_ || pool_id != calculate_pool_id_) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
  }
  result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_product_price_pool::remove_by_index(
      ctx, deployment_environment_, product_key_.area_code(), pool_id, product_key_.trade_product_id(),
      gsl::span<const uint64_t>{remove_indexes}));
  // TODO(any): OSSLOG
  RPC_RETURN_CODE(result);
}

rpc::result_code_type product_histogram::process_remove_histogram_async(rpc::context& ctx) {
  if (is_io_task_running(histogram_io_task_)) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
  }
  auto now = std::chrono::system_clock::to_time_t(ctx.logical_now());
  if (now - last_process_remove_timepoint_ < process_remove_interval_seconds_) {
    // 限频
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
  }
  last_process_remove_timepoint_ = now;

  auto self = shared_from_this();
  auto invoke_result = rpc::async_invoke(
      ctx, "process_remove_histogram_async", [self](rpc::context& child_ctx) -> rpc::result_code_type {
        std::vector<rpc::db::table_trade_product_histogram::table_trade_product_histogram_list_message> db_data;
        auto result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_product_histogram::get_all(
            child_ctx, self->deployment_environment_, self->product_key_.area_code(),
            self->product_key_.trade_market_id(), self->product_key_.trade_product_id(), db_data));
        if (result == PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND ||
            result == PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND) {
          RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
        }
        if (result < 0) {
          FCTXLOGERROR(child_ctx, "PRODUCT_HISTOGRAM {} get_all failed, result {}({})", self->log_product_key_info_,
                       result, protobuf_mini_dumper_get_error_msg(result));
          RPC_RETURN_CODE(result);
        }

        // 按周期保留最新的记录，列表索引用于删除。
        absl::btree_map<int64_t, std::vector<uint64_t>> indexes_by_cycle;
        for (const auto& entry : db_data) {
          if (entry.message) {
            indexes_by_cycle[(**entry.message).timestamp()].push_back(entry.list_index);
          }
        }
        if (indexes_by_cycle.size() <= self->db_saved_histogram_max_count_) {
          RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
        }

        const auto expired_count = indexes_by_cycle.size() - self->db_saved_histogram_max_count_;
        std::vector<uint64_t> expired_indexes;
        auto cycle = indexes_by_cycle.begin();
        for (size_t expired = 0; expired < expired_count; ++expired, ++cycle) {
          expired_indexes.insert(expired_indexes.end(), cycle->second.begin(), cycle->second.end());
          if (expired_indexes.size() >= static_cast<size_t>(self->db_delete_batch_max_count_)) {
            expired_indexes.resize(static_cast<size_t>(self->db_delete_batch_max_count_));
            break;
          }
        }

        if (!expired_indexes.empty() && self->is_main_node_) {
          result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_product_histogram::remove_by_index(
              child_ctx, self->deployment_environment_, self->product_key_.area_code(),
              self->product_key_.trade_market_id(), self->product_key_.trade_product_id(),
              gsl::span<const uint64_t>{expired_indexes}));
          // TODO(any): OSSLOG
          if (result < 0 && result != PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND) {
            FCTXLOGERROR(child_ctx, "PRODUCT_HISTOGRAM {} remove_by_index failed, result {}({})",
                         self->log_product_key_info_, result, protobuf_mini_dumper_get_error_msg(result));
            RPC_RETURN_CODE(result);
          }
        }
        RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
      });

  if (invoke_result.is_error()) {
    FWLOGERROR("PRODUCT_HISTOGRAM {} invoke_result failed. errcode {}({})", log_product_key_info_,
               *invoke_result.get_error(), protobuf_mini_dumper_get_error_msg(*invoke_result.get_error()));
    RPC_RETURN_CODE(*invoke_result.get_error());
  }
  histogram_io_task_ = *invoke_result.get_success();
  RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
}
