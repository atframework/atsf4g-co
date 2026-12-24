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

#include <algorithm>
#include <iterator>
#include <limits>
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
    const auto interval = standard_price_cfg->update_interval().seconds();
    if (interval > 0 && interval <= std::numeric_limits<int32_t>::max()) {
      standard_price_update_interval_seconds_ = interval;
    }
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
    applied_pull_sequence_ = ++pull_sequence_;
    is_need_pull_data_ = true;
    pull_successed_timepoint_ = 0;
    is_main_node_ = false;
    last_pull_timepoint_ = 0;
    notify_product_distribution_histogram_change();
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
  // 订单同步只在主槽合并。升主后首次查询前，历史缓存仍可能记着旧的副本身份。
  is_need_pull_data_ = true;
  FWLOGDEBUG("PRODUCT_HISTOGRAM {} is_main_node_ {} mark_need_pull_db_data", log_product_key_info_, is_main_node_);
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
  // 最新周期超过基准价结算间隔加容忍时间时，也要拉取最新数据
  if (history_standard_price_by_cycle_.empty()) {
    // 无历史数据，需要尝试拉取
    is_need_pull_data_ = true;
  }

  if (!is_need_pull_data_) {
    auto newest_cycle = history_standard_price_by_cycle_.rbegin()->first;
    auto now_cycle = std::chrono::system_clock::to_time_t(ctx.logical_now());
    if (now_cycle >= newest_cycle &&
        now_cycle - newest_cycle >= standard_price_update_interval_seconds_ + wait_update_notify_seconds_) {
      // 超过下次基准价结算的时间+容忍值，也需要尝试拉取
      FWLOGWARNING("PRODUCT_HISTOGRAM {} newest_cycle {} behind now_cycle {}.need pull", log_product_key_info_,
                   newest_cycle, now_cycle);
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
  // 先消费本次刷新标记，等待期间收到的新结算通知留给下一次查询。
  is_need_pull_data_ = false;

  // 拉取（Main Slot向数据库拉取，Replicate向Main Slot拉取）
  if (is_main_node_) {
    FWLOGDEBUG("PRODUCT_HISTOGRAM {} is_main_node_ {}. main_load_from_db", log_product_key_info_, is_main_node_);
    auto ret = RPC_AWAIT_CODE_RESULT(main_load_from_db(ctx));
    if (ret != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
      is_need_pull_data_ = true;
      FCTXLOGDEBUG(ctx, "PRODUCT_HISTOGRAM {} main_load_from_db failed. errcode {}({})", log_product_key_info_, ret,
                   protobuf_mini_dumper_get_error_msg(ret));
      RPC_RETURN_CODE(ret);
    }
  } else {
    FWLOGDEBUG("PRODUCT_HISTOGRAM {} is_main_node_ {}. replicated_load_from_main", log_product_key_info_,
               is_main_node_);
    auto ret = RPC_AWAIT_CODE_RESULT(replicated_load_from_main(ctx));
    if (ret != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
      is_need_pull_data_ = true;
      FCTXLOGDEBUG(ctx, "PRODUCT_HISTOGRAM {} replicated_load_from_main failed. errcode {}({})", log_product_key_info_,
                   ret, protobuf_mini_dumper_get_error_msg(ret));
      RPC_RETURN_CODE(ret);
    }
  }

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

std::vector<int64_t> product_histogram::remove_expired_or_same_cycle_data() {
  std::vector<int64_t> remove_cycles;
  auto& history = history_standard_price_by_cycle_;
  if (!is_main_node_ || history.size() <= 3) {
    return remove_cycles;
  }

  // 保留最新两个周期和窗口起点之前（含起点）的最后一个周期。
  const auto second_latest = std::next(history.rbegin())->first;
  const auto interval = std::chrono::duration_cast<std::chrono::seconds>(
                            protobuf_to_system_clock(tradesvr_index_get_service_cfg().slot_cycle_eliminate_interval()))
                            .count();
  if (interval > 0 && second_latest > interval) {
    auto first = history.upper_bound(second_latest - interval);
    if (first != history.begin()) {
      --first;
      for (auto it = history.begin(); it != first; ++it) {
        remove_cycles.push_back(it->first);
        FWLOGDEBUG("PRODUCT_HISTOGRAM {} remove expired cycle {}", log_product_key_info_, it->first);
      }
      history.erase(history.begin(), first);
    }
  }

  // 比较相邻保留点。B-tree 删除会使迭代器失效，先收集周期再统一删除。
  const auto expired_count = remove_cycles.size();
  auto base = history.begin();
  for (auto it = std::next(base); it != history.end() && it->first < second_latest; ++it) {
    if (is_same_cycle_data(*base->second, *it->second)) {
      remove_cycles.push_back(it->first);
    } else {
      base = it;
    }
  }
  for (size_t i = expired_count; i < remove_cycles.size(); ++i) {
    history.erase(remove_cycles[i]);
    FWLOGDEBUG("PRODUCT_HISTOGRAM {} remove same cycle {}", log_product_key_info_, remove_cycles[i]);
  }

  // NRVO
  return remove_cycles;
}

void product_histogram::notify_product_distribution_histogram_change() {
  // 同周期也可能修正成交量，空快照则回退到当前周期。由商品比较实际排序值。
  auto product_ptr = global_index_manager::me()->get_product_distribution(
      atfw::trade::DTradeOrderTicketMeta::kSalesOrder, product_key_);
  if (product_ptr) {
    product_ptr->on_histogram_changed(shared_from_this());
  } else if (!history_standard_price_by_cycle_.empty()) {
    FWLOGWARNING("PRODUCT_DISTRIBUTION get_product_distribution failed {} type={}", log_product_key_info_,
                 static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kSalesOrder));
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

  // 连续相同的价格可能已被裁剪，取查询时刻已经生效的最后一个价格。
  auto next = history_standard_price_by_cycle_.upper_bound(cycle);
  if (next == history_standard_price_by_cycle_.begin()) {
    return;
  }
  auto* rsp_data_ptr = rsp.add_product_standard_price_infos();
  protobuf_copy_message(*rsp_data_ptr, *std::prev(next)->second);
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
  const auto sequence = ++pull_sequence_;
  std::vector<rpc::db::table_trade_product_price_pool::table_trade_product_price_pool_list_message> db_data;
  auto ret = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_product_price_pool::get_all(
      ctx, deployment_environment_, product_key_.area_code(), pool_id, product_key_.trade_product_id(), db_data));

  if (ret == PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND || ret == PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND) {
    if (is_main_node_ && pool_id == calculate_pool_id_ && sequence > applied_pull_sequence_) {
      applied_pull_sequence_ = sequence;
      history_standard_price_by_cycle_.clear();
      notify_product_distribution_histogram_change();
    }
    FWLOGWARNING("PRODUCT_HISTOGRAM {} main_load_from_db no record.", log_product_key_info_);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
  }
  if (ret != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
    FWLOGERROR("PRODUCT_HISTOGRAM {} main_load_from_db failed. errcode {}({})", log_product_key_info_, ret,
               protobuf_mini_dumper_get_error_msg(ret));
    RPC_RETURN_CODE(ret);
  }

  if (!is_main_node_ || pool_id != calculate_pool_id_ || sequence < applied_pull_sequence_) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
  }

  // 主节点db数据加载（不需要通知通知从节点，从节点会主动拉取）
  FWLOGDEBUG("PRODUCT_HISTOGRAM {} main_load_from_db data size {}", log_product_key_info_, db_data.size());
  decltype(history_standard_price_by_cycle_) loaded;
  for (const auto& entry : db_data) {
    if (!entry.message) {
      continue;
    }
    const auto& record = **entry.message;
    auto cycle = record.timestamp();
    if (cycle <= 0) {
      FWLOGDEBUG("PRODUCT_HISTOGRAM {} main_load_from_db invalid cycle {}. skip", log_product_key_info_, cycle);
      continue;
    }
    const auto& summary = record.product_metric_blob_data().product_standard_price_summary();
    auto& data = loaded[cycle];
    if (data && data->version() > summary.version()) {
      continue;
    }
    if (!data) {
      data = atfw::util::memory::make_strong_rc<data_type>();
    }
    if (!data) {
      FWLOGERROR("PRODUCT_HISTOGRAM {} fail to create new data in history_standard_price_by_cycle_ cycle {}",
                 log_product_key_info_, cycle);
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_MALLOC);
    }
    auto& stats_info_ref = *data;
    protobuf_copy_message(stats_info_ref, summary);
    FWLOGDEBUG("PRODUCT_HISTOGRAM {} main_load_from_db cycle {} data {}", log_product_key_info_, cycle,
               stats_info_ref.DebugString());

    // TODO(any): OSSLOG
  }
  applied_pull_sequence_ = sequence;
  history_standard_price_by_cycle_.swap(loaded);
  notify_product_distribution_histogram_change();
  pull_successed_timepoint_ = now;

  const auto remove_cycles = remove_expired_or_same_cycle_data();
  if (!remove_cycles.empty() && db_delete_batch_max_count_ > 0) {
    // 周期按过期、重复的顺序排列，且每个周期都来自本次读取，只索引本批能删到的周期。
    const auto count = std::min(remove_cycles.size(), static_cast<size_t>(db_delete_batch_max_count_));
    cycle_index_map indexes_by_cycle;
    indexes_by_cycle.reserve(count);
    for (size_t i = 0; i < count; ++i) {
      indexes_by_cycle[remove_cycles[i]];
    }
    for (const auto& entry : db_data) {
      if (!entry.message) {
        continue;
      }
      auto it = indexes_by_cycle.find((**entry.message).timestamp());
      if (it != indexes_by_cycle.end()) {
        it->second.push_back(entry.list_index);
      }
    }
    auto cleanup =
        RPC_AWAIT_CODE_RESULT(main_remove_product_calculate_pool_from_db(ctx, remove_cycles, indexes_by_cycle));
    if (cleanup < 0 && cleanup != PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND) {
      FCTXLOGERROR(ctx, "PRODUCT_HISTOGRAM {} remove_by_index failed, result {}({})", log_product_key_info_, cleanup,
                   protobuf_mini_dumper_get_error_msg(cleanup));
    }
  }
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
  const auto pool_id = calculate_pool_id_;
  const auto sequence = ++pull_sequence_;
  auto res = RPC_AWAIT_CODE_RESULT(
      rpc::trade_index::unicast::product_histogram_replicated_pull_main(ctx, *index_server_node, *req, rsp));
  // 拉取期间切换了结算池，不能转发旧价格，也不能把旧回包当作新池的空快照。
  if (pool_id != calculate_pool_id_) {
    rsp.Clear();
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY);
  }
  if (res != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
    FWLOGERROR("PRODUCT_HISTOGRAM {} pull_from_main_internal failed by dest_server_id:{}", log_product_key_info_,
               index_server_node->get_discovery_info().id());
    RPC_RETURN_CODE(res);
  }
  if (rsp.result_code() != 0) {
    RPC_RETURN_CODE(rsp.result_code());
  }
  if (sequence < applied_pull_sequence_) {
    RPC_RETURN_CODE(res);
  }
  FWLOGDEBUG("PRODUCT_HISTOGRAM {} pull_from_main_internal result size {}", log_product_key_info_,
             rsp.product_standard_price_infos_size());
  // 完整接收快照后再替换。失败保留原缓存，成功的空快照仍清空历史。
  decltype(history_standard_price_by_cycle_) loaded;
  for (const auto& product_data : rsp.product_standard_price_infos()) {
    const auto cycle = product_data.total_standard_price().timestamp().seconds();
    if (cycle <= 0) {
      continue;
    }

    auto data = atfw::util::memory::make_strong_rc<data_type>(product_data);
    if (!data) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_MALLOC);
    }
    loaded[cycle] = std::move(data);
    FWLOGDEBUG("PRODUCT_HISTOGRAM {} get {} data {}", log_product_key_info_,
               product_data.total_standard_price().timestamp().seconds(), product_data.DebugString());

    // TODO(any): OSSLOG
  }
  applied_pull_sequence_ = sequence;
  history_standard_price_by_cycle_.swap(loaded);
  notify_product_distribution_histogram_change();
  RPC_RETURN_CODE(res);
}

rpc::result_code_type product_histogram::main_remove_product_calculate_pool_from_db(
    rpc::context& ctx, const std::vector<int64_t>& remove_cycles, const cycle_index_map& indexes_by_cycle) {
  if (!is_main_node_ || calculate_pool_id_ < 0 || db_delete_batch_max_count_ <= 0) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
  }
  const auto limit = static_cast<size_t>(db_delete_batch_max_count_);
  std::vector<uint64_t> remove_indexes;
  remove_indexes.reserve(std::min(limit, remove_cycles.size()));
  for (auto cycle : remove_cycles) {
    auto found = indexes_by_cycle.find(cycle);
    if (found == indexes_by_cycle.end()) {
      continue;
    }
    const auto& indexes = found->second;
    const auto count = std::min(indexes.size(), limit - remove_indexes.size());
    remove_indexes.insert(remove_indexes.end(), indexes.begin(),
                          indexes.begin() + static_cast<std::vector<uint64_t>::difference_type>(count));
    if (remove_indexes.size() == limit) {
      break;
    }
  }

  if (remove_indexes.empty()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
  }
  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_product_price_pool::remove_by_index(
      ctx, deployment_environment_, product_key_.area_code(), calculate_pool_id_, product_key_.trade_product_id(),
      gsl::span<const uint64_t>{remove_indexes})));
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
