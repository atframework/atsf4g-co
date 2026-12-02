// Copyright 2026 atframework
// Created by owent on 2026-11-30

#include "logic/global_order_manager.h"

#include <opentelemetry/semconv/incubating/rpc_attributes.h>

//clang-format off
#include <config/compiler/protobuf_prefix.h>
//clang-format on

#include <google/protobuf/duration.pb.h>
#include <protocol/common/svr.trade.common.pb.h>
#include <protocol/config/com.const.config.pb.h>
#include <protocol/config/com.struct.trade.config.pb.h>
#include <protocol/config/trade_order.config.pb.h>
#include <protocol/pbdesc/com.const.pb.h>
#include <protocol/pbdesc/com.struct.trade.pb.h>
#include <protocol/pbdesc/svr.const.err.pb.h>

//clang-format off
#include <config/compiler/protobuf_suffix.h>
//clang-format on

#include <atframe/modules/etcd_module.h>

#include <utility/random_engine.h>

#include <absl/strings/str_join.h>

#include <config/excel/config_easy_api.h>
#include <config/excel/config_manager.h>
#include <config/excel_config_const_index.h>
#include <config/extern_service_types.h>
#include <config/logic_config.h>

#include <dispatcher/task_manager.h>

#include <tsf4g_migrate/tsf4g_migrate_helper.h>
#include <tsf4g_migrate/tsf4g_migrate_module.h>
#include <tsf4g_migrate/tsf4g_migrate_tbuspp.h>
#include <tsf4g_migrate/tsf4g_migrate_tbuspp_connector.h>

#include <rpc/rpc_async_invoke.h>
#include <rpc/rpc_common_types.h>
#include <rpc/rpc_utils.h>
#include <rpc/trade/tradeindexservice.h>
#include <rpc/trade/tradeorderservice.h>

#include <utility/protobuf_mini_dumper.h>

#include <trade/sharding.h>

#include <memory/object_allocator.h>

#include <config/excel_config_trade_market_index.h>
#include <config/server_frame_build_feature.h>
#include <data/order_ticket.h>
#include <log/log_wrapper.h>
#include <logic/hpa/logic_hpa_controller.h>
#include <logic/hpa/logic_hpa_observer.h>
#include <logic/hpa/logic_hpa_policy.h>
#include <logic/item_util/item_trade.h>
#include <logic/logic_server_setup.h>
#include <protocol/pbdesc/trade_order_service.pb.h>
#include <rpc/rpc_common_types.h>
#include <rpc/telemetry/opentelemetry_utility.h>
#include <rpc/telemetry/rpc_global_service.h>
#include <time/time_utility.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <unordered_set>
#include <vector>

#include "data/order_utility.h"
#include "logic/internal_algorithm_for_leak_checking.h"
#include "logic/internal_algorithm_for_order_ticket_common.h"
#include "logic/internal_algorithm_for_order_ticket_price.h"
#include "logic/internal_algorithm_for_order_ticket_recommend_score.h"

#if defined(PROJECT_TRADE_DEBUG_VERBOSE) && PROJECT_TRADE_DEBUG_VERBOSE
#  define PROJECT_TRADE_DEBUG_TRACE_ORDER 1
#else
#  define PROJECT_TRADE_DEBUG_TRACE_ORDER 0
#endif

namespace {

static constexpr const int32_t kProductSPCalculateFallbackDuration = 2 * atfw::util::time::time_utility::HOUR_SECONDS;

static atfw::trade::trade_order_ticket_key convert_meta_to_key(const atfw::trade::DTradeOrderTicketMeta& meta) {
  atfw::trade::trade_order_ticket_key ret;
  ret.set_area_code(meta.trade_product_key().area_code());
  ret.set_slot_id(meta.slot_id());
  ret.set_trade_order_ticket_id(meta.trade_order_ticket_id());

  ret.set_order_type(meta.type_case());

  return ret;
}

template <class Rep, class Period>
static time_t convert_to_timer_tick(std::chrono::duration<Rep, Period> delta) {
  // 100ms per tick
  time_t ret = static_cast<time_t>(std::chrono::duration_cast<std::chrono::milliseconds>(delta).count() / 100);

  // 确保定时器一定是有效值
  if (ret <= 0) {
    ret = 0;
  }

  return ret;
}

static time_t convert_to_timer_tick(std::chrono::system_clock::time_point tp) {
  // 100ms per tick
  return convert_to_timer_tick(tp.time_since_epoch());
}

static std::chrono::system_clock::duration convert_to_system_clock_duration(const ::google::protobuf::Duration& dur) {
  return std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds{dur.seconds()} +
                                                                         std::chrono::microseconds{dur.nanos() / 1000});
}

template <class Rep, class Period>
static std::chrono::system_clock::duration random_duration(const ::google::protobuf::Duration& l,
                                                           const ::google::protobuf::Duration& rand_add,
                                                           std::chrono::duration<Rep, Period> min_value) {
  int64_t offset = rand_add.seconds() * 1000000 + rand_add.nanos() / 1000;
  std::chrono::system_clock::duration ret;
  if (offset <= 0) {
    ret = std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds{l.seconds()} +
                                                                          std::chrono::nanoseconds{l.nanos()});
  } else {
    ret = std::chrono::duration_cast<std::chrono::system_clock::duration>(
        std::chrono::seconds{l.seconds()} + std::chrono::nanoseconds{l.nanos()} +
        std::chrono::microseconds{atfw::util::random_engine::fast_random_between<int64_t>(0, offset + 1)});
  }

  if (ret < min_value) {
    ret = std::chrono::duration_cast<std::chrono::system_clock::duration>(min_value);
  }

  return ret;
}
}  // namespace

struct global_order_manager::slot_data_order_type_db_slice_set {
  std::list<tdr2pb::local::TABLE_TRADE_ORDER_TICKET_SLOT> data_slice;
};

#define DEBUG_SP_CACHE_INFO(price_key, info_map)                                                               \
  do {                                                                                                         \
    FWLOGDEBUG("DEBUG--price_key:{}:{}:{} info in cache---", price_key.area_code(), price_key.price_pool_id(), \
               price_key.trade_product_id());                                                                  \
    for (auto& pair : info_map) {                                                                              \
      FWLOGDEBUG("cycle_idx:{} sp:{}", static_cast<int32_t>(pair.first), pair.second->standard_price());       \
    }                                                                                                          \
  } while (false);

#define SUM_OF_PRODUCT_STAT(in_local_deal_info, out_product_sp_info)                                                  \
  do {                                                                                                                \
    out_product_sp_info.set_total_price(out_product_sp_info.total_price() + in_local_deal_info.total_price());        \
    out_product_sp_info.set_total_count(out_product_sp_info.total_count() + in_local_deal_info.total_count());        \
    if (in_local_deal_info.max_price() > out_product_sp_info.max_price()) {                                           \
      out_product_sp_info.set_max_price(in_local_deal_info.max_price());                                              \
    }                                                                                                                 \
    if (in_local_deal_info.min_price() > 0 &&                                                                         \
        (0 == out_product_sp_info.min_price() || in_local_deal_info.min_price() < out_product_sp_info.min_price())) { \
      out_product_sp_info.set_min_price(in_local_deal_info.min_price());                                              \
    }                                                                                                                 \
  } while (false);

#define SUM_OF_LOCAL_DEAL_STAT(out_stat, in_stat)                                                               \
  do {                                                                                                          \
    out_stat.set_total_price(out_stat.total_price() + in_stat.total_price());                                   \
    out_stat.set_total_count(out_stat.total_count() + in_stat.total_count());                                   \
    if (in_stat.max_price() > out_stat.max_price()) {                                                           \
      out_stat.set_max_price(in_stat.max_price());                                                              \
    }                                                                                                           \
    if (in_stat.min_price() > 0 && (0 == out_stat.min_price() || in_stat.min_price() < out_stat.min_price())) { \
      out_stat.set_min_price(in_stat.min_price());                                                              \
    }                                                                                                           \
  } while (false);

#define SUM_OF_LOCAL_DEAL_RATE_STAT(out_stat, in_stat)                          \
  do {                                                                          \
    out_stat.set_deal_count(out_stat.deal_count() + in_stat.deal_count());      \
    if (in_stat.max_premium_price_rate() > out_stat.max_premium_price_rate()) { \
      out_stat.set_max_premium_price_rate(in_stat.max_premium_price_rate());    \
    }                                                                           \
  } while (false);

global_order_manager::global_order_manager()
    : io_events_per_tick_current_{256},
      io_events_protect_current_tick_{0},
      io_events_protect_resume_timepoint_{std::chrono::system_clock::from_time_t(0)},
      next_global_index_leak_check_timepoint_{std::chrono::system_clock::from_time_t(0)},
      last_process_slot_timepoint_{0},
      next_slot_cleanup_timepoint_{std::chrono::system_clock::from_time_t(0)},
      closing_{false},
      ready_{false},
      slot_distribute_version_{0},
      slot_distribute_etcd_current_revision_{0},
      slot_distribute_etcd_current_revision_action_sequence_{0},
      slot_distribute_etcd_next_revision_{0},
      slot_distribute_etcd_next_revision_action_sequence_{0},
      slot_distribute_etcd_next_update_time_{std::chrono::system_clock::from_time_t(0)},
      last_process_slot_index_{0},
      last_process_slot_only_writable_{false},
      last_process_slot_reset_time_{0},
      last_leak_checking_slot_index_{0},
      stats_slot_io_rpc_counter_{0},
      stats_last_print_timepoint_{0},
      stats_last_print_io_rpc_counter_{0},
      stats_last_print_busy_timepoint_{0},
      metrics_order_ticket_time_histogram_bucket_count_{10},
      last_push_bucket_index_{0},
      show_all_slot_status_timepoint_{std::chrono::system_clock::from_time_t(0)},
      last_product_sales_order_count_slot_index_(0),
      each_tick_product_sales_order_count_slot_count_(10),
      open_pressure_test_(false) {
  global_index_leak_checking_handle_ =
      atfw::memory::object_allocator::make_strong_rc<internal_algorithm_for_leak_checking>();
}

global_order_manager::~global_order_manager() {}

int global_order_manager::tick() {
  int ret = 0;
  if (!ready_) {
    return ret;
  }

  auto now = atfw::util::time::time_utility::now();
  auto tick_start = now;

  // 时间转定时器tick单位
  time_t timer_point = convert_to_timer_tick(now);
  if (timer_point == last_process_slot_timepoint_) {
    return ret;
  }
  last_process_slot_timepoint_ = timer_point;

  // IO消峰
  auto sys_now = atfw::util::time::time_utility::sys_now();
  if (sys_now >= io_events_protect_resume_timepoint_) {
    resume_io_event_busy();
  }

  // Slot 变化冷静期
  tick_slot_distribute(sys_now);

  rpc::context ctx{rpc::context::create_without_task()};

  // 如果后续有要执行的事件，这里需要设置tracer
  bool has_event = !pending_refresh_index_orders_.empty() || !pending_timer_actions_.empty() ||
                   sys_now > next_slot_cleanup_timepoint_ ||
                   last_leak_checking_slot_index_ < atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE ||
                   last_process_slot_index_ < atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE ||
                   !broadcast_trigger_.empty() || !pending_notify_transfer_.empty() ||
                   sys_now > next_sp_check_timepoint_ || sys_now > next_refresh_global_product_sp_cache_timepoint_ ||
                   sys_now > next_global_product_onsale_stat_sync_timepoint_;

  // internal 链路跟踪
  rpc::telemetry::tracer tick_tracer;
  rpc::telemetry::trace_attribute_pair_type tracer_attributes[] = {
      {opentelemetry::semconv::rpc::kRpcSystemName, "internal"},
      {opentelemetry::semconv::rpc::kRpcMethod, "global_order_manager/tick"}};
  if (has_event) {
    rpc::telemetry::trace_start_option trace_start_option;
    trace_start_option.dispatcher = nullptr;
    trace_start_option.is_remote = false;
    trace_start_option.kind = atframework::RpcTraceSpan::SPAN_KIND_INTERNAL;
    trace_start_option.attributes = tracer_attributes;
    tick_tracer = ctx.make_tracer("global_order_manager.tick", std::move(trace_start_option));
  }

  // Lazy 刷新订单索引
  refresh_order_index(ctx);

  // 定时器
  timers_.tick(timer_point);

  // 多个模块共享时间片配置
  auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();
  std::chrono::system_clock::duration cpu_time_per_tick =
      protobuf_to_chrono_duration<std::chrono::system_clock::duration>(order_server_cfg.cpu_time_per_tick());
  if (cpu_time_per_tick < std::chrono::milliseconds{4}) {
    cpu_time_per_tick = std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::milliseconds{4});
  }

  // 准备IO操作统计(IO消峰用)
  bool is_task_system_busy = tick_stats_io();
  size_t io_events_per_tick = io_events_per_tick_current_;
  if (!is_task_system_busy) {
    ret += tick_pending_timer_action(ctx, now, tick_start, io_events_per_tick, cpu_time_per_tick);
  }

  std::unique_ptr<area_slots_index_type> frame_area_slots;
  if (atfw::util::time::time_utility::sys_now() > next_slot_cleanup_timepoint_) {
    ret += tick_slot_leak_collect(ctx, frame_area_slots, now);
  }

  // Slot Leak checking
  if (last_leak_checking_slot_index_ < atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE && !is_task_system_busy) {
    ret += tick_slot_leak_checking(ctx, frame_area_slots, now, tick_start, io_events_per_tick, cpu_time_per_tick);
  }

  // Global index leak checking
  tick_global_index_leak_checking(ctx);

  if (!is_task_system_busy) {
    ret += tick_continue_process_slot_checking(ctx, frame_area_slots, now, tick_start, io_events_per_tick,
                                               cpu_time_per_tick);
  }

  // 广播
  if (!broadcast_trigger_.empty()) {
    tick_broadcast(ctx);
  }

  // 通知Slot迁出
  if (!pending_notify_transfer_.empty()) {
    tick_notify_transfer(ctx);
  }

  // Clear metric second and minute io count
  tick_metrics(ctx);

  // 本节点的交易行结算检查 by market_id
  if (atfw::util::time::time_utility::sys_now() > next_sp_check_timepoint_) {
    tick_price_pool_calculation(ctx);
  }

  if (atfw::util::time::time_utility::sys_now() > next_refresh_global_product_sp_cache_timepoint_) {
    tick_refresh_global_product_sp_cache(ctx);
  }

  // calculate cycle heartbeat
  if (atfw::util::time::time_utility::sys_now() > next_refresh_pool_calculate_heartbeat_timepoint_) {
    tick_refresh_pool_calculate_heartbeat(ctx);
  }

  // pending product stats sync to index
  if (atfw::util::time::time_utility::sys_now() > next_global_product_onsale_stat_sync_timepoint_) {
    // FWLOGINFO("{}", "start check slot product pending onsale stats to sync!");
    handle_pending_product_stat_info(ctx);
  }

  update_hpa_product_sales_count_in_tick();

  handle_pending_calculate_product(ctx);

  rpc::telemetry::trace_finish_option finish_option;
  finish_option.attributes = tracer_attributes;
  finish_option.result_code = 0;
  tick_tracer.finish(std::move(finish_option));

  show_all_slot_status(true);

  return ret;
}

int global_order_manager::init() {
  auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();

  next_global_index_leak_check_timepoint_ = std::chrono::system_clock::from_time_t(0);
  slot_distribute_version_ =
      atfw::util::time::time_utility::get_sys_now() * 1000000 + atfw::util::time::time_utility::get_now_usec();
  slot_distribute_etcd_current_revision_ = 0;
  slot_distribute_etcd_current_revision_action_sequence_ = 0;
  slot_distribute_etcd_next_revision_ = 0;
  slot_distribute_etcd_next_revision_action_sequence_ = 0;
  slot_distribute_etcd_next_update_time_ =
      atfw::util::time::time_utility::sys_now() +
      convert_to_system_clock_duration(
          logic_config::me()->get_server_cfg().tradesvr().common().order_slot_stabilization_window());

  last_process_slot_index_ = 0;
  last_process_slot_only_writable_ = false;
  last_process_slot_reset_time_ = atfw::util::time::time_utility::get_sys_now();

  last_leak_checking_slot_index_ = 0;
  next_slot_cleanup_timepoint_ = atfw::util::time::time_utility::sys_now();

  last_process_slot_timepoint_ = convert_to_timer_tick(atfw::util::time::time_utility::now());
  timers_.init(last_process_slot_timepoint_);

  io_events_per_tick_current_ = order_server_cfg.io_events_per_tick_max();
  if (io_events_per_tick_current_ <= 0) {
    io_events_per_tick_current_ = 256;
  }
  io_events_protect_current_tick_ = last_process_slot_timepoint_;
  io_events_protect_resume_timepoint_ = atfw::util::time::time_utility::sys_now() +
                                        convert_to_system_clock_duration(order_server_cfg.io_events_protect_interval());

  metrics_data_.last_second_clear_timepoint = 0;
  metrics_data_.last_minute_clear_timepoint = 0;
  metrics_data_.second_current_max_io_count = 0;
  metrics_data_.minute_current_max_io_count = 0;
  metrics_data_.second_max_io_count.store(0, std::memory_order_release);
  metrics_data_.minute_max_io_count.store(0, std::memory_order_release);
  metrics_data_.order_ticket_db_retry_read_counter.store(0, std::memory_order_release);
  metrics_data_.order_ticket_db_retry_write_counter.store(0, std::memory_order_release);
  metrics_data_.order_ticket_fetch_lock_req_counter.store(0, std::memory_order_release);
  metrics_data_.order_ticket_fetch_lock_fetch_return_counter.store(0, std::memory_order_release);
  metrics_data_.order_ticket_fetch_lock_fetch_unlockable_skip_counter.store(0, std::memory_order_release);
  metrics_data_.order_ticket_fetch_lock_fetch_finish_skip_counter.store(0, std::memory_order_release);
  metrics_data_.order_ticket_fetch_lock_lock_success_counter.store(0, std::memory_order_release);
  metrics_data_.order_ticket_fetch_lock_lock_failed_counter.store(0, std::memory_order_release);
  metrics_data_.order_ticket_fetch_lock_unlock_success_counter.store(0, std::memory_order_release);
  metrics_data_.order_ticket_fetch_lock_unlock_failed_counter.store(0, std::memory_order_release);
  metrics_data_.order_ticket_fetch_order_ticket_meta_counter.store(0, std::memory_order_release);
  metrics_data_.order_ticket_fetch_order_ticket_details_counter.store(0, std::memory_order_release);
  metrics_data_.order_ticket_dump_order_ticket_wal_snapshot_counter.store(0, std::memory_order_release);
  metrics_data_.order_ticket_constructor_counter_sales.store(0, std::memory_order_release);
  metrics_data_.order_ticket_constructor_counter_purchase.store(0, std::memory_order_release);
  metrics_data_.order_ticket_constructor_counter_auction.store(0, std::memory_order_release);
  metrics_data_.order_ticket_destructor_counter_sales.store(0, std::memory_order_release);
  metrics_data_.order_ticket_destructor_counter_purchase.store(0, std::memory_order_release);
  metrics_data_.order_ticket_destructor_counter_auction.store(0, std::memory_order_release);
  metrics_data_.onsale_order_ticket_id_cache_counter.store(0, std::memory_order_release);

  metrics_order_ticket_time_histogram_bucket_count_ =
      order_server_cfg.metrics_order_ticket_time_histogram_bucket_count();

  return 0;
}

int global_order_manager::reload() {
  rpc::context ctx{rpc::context::create_without_task()};
  FWLOGINFO("global_order_manager::reload() check_and_update_trade_product_sp_lock_by_local_service");
  int32_t area_code = 0;
  auto invoke_result = rpc::async_invoke(
      ctx, "global_order_manager.check_and_update_trade_product_sp_lock_by_local_service",
      [area_code](rpc::context& child_ctx) -> rpc::result_code_type {
        rpc::result_code_type::value_type ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;

        RPC_AWAIT_IGNORE_VOID(
            global_order_manager::me()->check_and_update_trade_product_sp_lock_by_local_service(child_ctx, area_code));

        RPC_RETURN_CODE(ret);
      });

  metrics_order_ticket_time_histogram_bucket_count_ =
      logic_config::me()->get_server_cfg().tradesvr().order().metrics_order_ticket_time_histogram_bucket_count();
  last_push_bucket_index_ = 0;

  auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();
  io_events_per_tick_current_ = order_server_cfg.io_events_per_tick_max();
  if (io_events_per_tick_current_ <= 0) {
    io_events_per_tick_current_ = 256;
  }
  io_events_protect_current_tick_ = last_process_slot_timepoint_;
  io_events_protect_resume_timepoint_ = atfw::util::time::time_utility::sys_now() +
                                        convert_to_system_clock_duration(order_server_cfg.io_events_protect_interval());

  open_pressure_test_ = order_server_cfg.open_pressure_test();

  std::chrono::system_clock::duration global_index_leak_check_interval =
      std::chrono::duration_cast<std::chrono::system_clock::duration>(
          std::chrono::seconds{order_server_cfg.global_index_leak_check_interval().seconds()} +
          std::chrono::nanoseconds{order_server_cfg.global_index_leak_check_interval().nanos()});
  if (global_index_leak_check_interval < std::chrono::minutes{1}) {
    global_index_leak_check_interval =
        std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::minutes{5});
  }
  next_global_index_leak_check_timepoint_ =
      atfw::util::time::time_utility::sys_now() + global_index_leak_check_interval;

  auto calculate_pool_map = excel::get_ExcelTradeMarket_all_of_calculate_pool_id();

  std::unordered_set<atfw::trade::DTradeStandardPriceKey, atfw::trade_api::standard_price_key_hash_type,
                     atfw::trade_api::standard_price_key_equal_type>
      current_pending_db_load_price_key;
  for (const auto& price_key : pending_db_load_price_key_) {
    current_pending_db_load_price_key.insert(price_key);
  }
  for (auto& pool_pair : calculate_pool_map) {
    int32_t calculate_pool_id = std::get<0>(pool_pair.first);
    auto sharing_market_product_map = excel::get_trade_product_sharing_makert_by_calculate_pool_id(calculate_pool_id);
    if (!sharing_market_product_map) {
      continue;
    }

    for (auto& sharing_product_pair : *sharing_market_product_map) {
      int32_t product_id = sharing_product_pair.first;
      atfw::trade::DTradeStandardPriceKey price_key;
      price_key.set_area_code(area_code);
      price_key.set_price_pool_id(calculate_pool_id);
      price_key.set_trade_product_id(product_id);
      current_pending_db_load_price_key.erase(price_key);
      if (pending_db_load_price_key_.find(price_key) == pending_db_load_price_key_.end() &&
          finished_db_load_price_key_.find(price_key) == finished_db_load_price_key_.end() &&
          failed_db_load_price_key_.find(price_key) == failed_db_load_price_key_.end()) {
        pending_timer_actions_.push_back([price_key](rpc::context& child_ctx) {
          global_order_manager::me()->async_load_trade_market_calculate_pool_db_and_update_sp_lock(child_ctx,
                                                                                                   price_key);
        });
      }
    }
    // 删除已经不在表中的索引
    for (const auto& price_key : current_pending_db_load_price_key) {
      pending_db_load_price_key_.erase(price_key);
    }
  }

  return 0;
}

void global_order_manager::ready() {
  ready_ = true;

  setup_metrics();
  setup_hpa_policy();

  std::shared_ptr<tsf4g_migrate_tbuspp> tbuspp_mod = tsf4g_migrate_get_tbupp_handle();
  if (!tbuspp_mod) {
    FWLOGERROR("tbuspp module not found");
    return;
  }

  if (!tbuspp_mod->get_connector()) {
    FWLOGERROR("tbuspp connector not found");
    return;
  }

  {
    auto self_node = tbuspp_mod->get_discovery_by_id(logic_config::me()->get_local_server_id());
    if (self_node) {
      slot_distribute_etcd_current_revision_ = self_node->get_version().modify_revision;
      slot_distribute_etcd_current_revision_action_sequence_ = 0;
      slot_distribute_etcd_next_revision_ = slot_distribute_etcd_current_revision_;
      slot_distribute_etcd_next_revision_action_sequence_ = 0;
    }
  }

  tbuspp_mod->get_connector()->add_listener_on_bind(
      [](const tsf4g_migrate_tbuspp_ins_t&, const atfw::atapp::etcd_discovery_node& discovery) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }

        if (atframe::component::logic_service_type::EN_LST_TRADESVR_ORDER == discovery.get_discovery_info().type_id()) {
          int64_t discovery_version = discovery.get_version().modify_revision;
          if (global_order_manager::me()->slot_distribute_etcd_next_revision_ == discovery_version) {
            ++global_order_manager::me()->slot_distribute_etcd_next_revision_action_sequence_;
          } else {
            global_order_manager::me()->slot_distribute_etcd_next_revision_ = discovery_version;
            global_order_manager::me()->slot_distribute_etcd_next_revision_action_sequence_ = 0;
          }
          if (global_order_manager::me()->slot_distribute_etcd_next_update_time_ <=
              std::chrono::system_clock::from_time_t(0)) {
            global_order_manager::me()->slot_distribute_etcd_next_update_time_ =
                atfw::util::time::time_utility::sys_now() +
                convert_to_system_clock_duration(
                    logic_config::me()->get_server_cfg().tradesvr().common().order_slot_stabilization_window());
          }
        }
      });

  tbuspp_mod->get_connector()->add_listener_on_unbind(
      [](const tsf4g_migrate_tbuspp_ins_t&, const atfw::atapp::etcd_discovery_node& discovery) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }

        if (atframe::component::logic_service_type::EN_LST_TRADESVR_ORDER == discovery.get_discovery_info().type_id()) {
          int64_t discovery_version = discovery.get_version().modify_revision;
          if (global_order_manager::me()->slot_distribute_etcd_next_revision_ == discovery_version) {
            ++global_order_manager::me()->slot_distribute_etcd_next_revision_action_sequence_;
          } else {
            global_order_manager::me()->slot_distribute_etcd_next_revision_ = discovery_version;
            global_order_manager::me()->slot_distribute_etcd_next_revision_action_sequence_ = 0;
          }
          if (global_order_manager::me()->slot_distribute_etcd_next_update_time_ <=
              std::chrono::system_clock::from_time_t(0)) {
            global_order_manager::me()->slot_distribute_etcd_next_update_time_ =
                atfw::util::time::time_utility::sys_now() +
                convert_to_system_clock_duration(
                    logic_config::me()->get_server_cfg().tradesvr().common().order_slot_stabilization_window());
          }
        }
      });

  tbuspp_mod->get_connector()->add_listener_on_update(
      [](const tsf4g_migrate_tbuspp_ins_t&, const atfw::atapp::etcd_discovery_node& discovery) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }
        if (atframe::component::logic_service_type::EN_LST_TRADESVR_ORDER == discovery.get_discovery_info().type_id()) {
          int64_t discovery_version = discovery.get_version().modify_revision;
          if (discovery_version >= global_order_manager::me()->slot_distribute_etcd_next_revision_) {
            if (global_order_manager::me()->slot_distribute_etcd_next_revision_ == discovery_version) {
              ++global_order_manager::me()->slot_distribute_etcd_next_revision_action_sequence_;
            } else {
              global_order_manager::me()->slot_distribute_etcd_next_revision_ = discovery_version;
              global_order_manager::me()->slot_distribute_etcd_next_revision_action_sequence_ = 0;
            }
            if (global_order_manager::me()->slot_distribute_etcd_next_update_time_ <=
                std::chrono::system_clock::from_time_t(0)) {
              global_order_manager::me()->slot_distribute_etcd_next_update_time_ =
                  atfw::util::time::time_utility::sys_now() +
                  convert_to_system_clock_duration(
                      logic_config::me()->get_server_cfg().tradesvr().common().order_slot_stabilization_window());
            }
          }
        }
      });

  int32_t area_code = 0;
  auto calculate_pool_map = excel::get_ExcelTradeMarket_all_of_calculate_pool_id();
  for (auto& pool_pair : calculate_pool_map) {
    int32_t calculate_pool_id = std::get<0>(pool_pair.first);

    // 加载结算池商品表
    load_trade_market_calculate_pool_sp_db_by_pool_id(area_code, calculate_pool_id);
  }
  // rpc::context ctx{rpc::context::create_without_task()};
  // FWLOGINFO("global_order_manager::ready() check_and_update_trade_product_sp_lock_by_local_service");
  // int32_t area_code = 0;
  // auto invoke_result = rpc::async_invoke(
  //     ctx, "global_order_manager.check_and_update_trade_product_sp_lock_by_local_service",
  //     [area_code](rpc::context& child_ctx) -> rpc::result_code_type {
  //       rpc::result_code_type::value_type ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;

  //       RPC_AWAIT_IGNORE_VOID(
  //           global_order_manager::me()->check_and_update_trade_product_sp_lock_by_local_service(child_ctx,
  //           area_code));

  //       RPC_RETURN_CODE(ret);
  //     });
}

void global_order_manager::stop() {
  if (closing_) {
    return;
  }

  closing_ = true;

  // 立即触发Slot重算
  if (last_process_slot_index_ >= atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE) {
    last_process_slot_index_ = 0;
    last_process_slot_only_writable_ = true;
    last_process_slot_reset_time_ = atfw::util::time::time_utility::get_sys_now();
  }
}

void global_order_manager::cleanup() {
  for (auto& area_data : area_slots_) {
    if (!area_data.second) {
      continue;
    }

    for (auto& slot_data : area_data.second->slots) {
      if (slot_data.slot_order_ticket_id_index.empty() && is_slot_removable(slot_data)) {
        continue;
      }

      FWLOGWARNING("slot {}:{} is cleanup while still running, order ticket count: {}", slot_data.area_code,
                   slot_data.slot_id, slot_data.slot_order_ticket_id_index.size());
    }
  }
}

bool global_order_manager::is_closing() { return closing_; }

bool global_order_manager::is_closed() {
  if (!broadcast_trigger_.empty() || !pending_refresh_index_orders_.empty()) {
    return false;
  }

  // 判断是否执行完迁出
  size_t checked_count = 0;
  for (auto& area_data : area_slots_) {
    if (!area_data.second) {
      continue;
    }

    for (auto& slot_data : area_data.second->slots) {
      if (!is_slot_removable(slot_data)) {
        // FWLOGDEBUG("slot {}:{} is not removable", slot_data.area_code, slot_data.slot_id);
        return false;
      }

      ++checked_count;
    }
  }

  FWLOGDEBUG("{} slots checked and all removable", checked_count);
  return true;
}

void global_order_manager::refresh_order_index(rpc::context& parent_ctx) {
  if (pending_refresh_index_orders_.empty()) {
    return;
  }

  rpc::telemetry::trace_attribute_pair_type tracer_attributes[] = {
      {opentelemetry::semconv::rpc::kRpcSystemName, "internal"},
      {opentelemetry::semconv::rpc::kRpcMethod, "global_order_manager/refresh_order_index"}};

  rpc::context ctx{parent_ctx, rpc::telemetry::trace_inherit_options{rpc::context::parent_mode::kParent, false}};
  rpc::telemetry::trace_start_option start_option;
  start_option.dispatcher = nullptr;
  start_option.is_remote = false;
  start_option.kind = atframework::RpcTraceSpan::SPAN_KIND_INTERNAL;
  start_option.attributes = tracer_attributes;
  rpc::telemetry::tracer tracer = ctx.make_tracer("global_order_manager.refresh_order_index", std::move(start_option));

  std::unordered_map<const order_ticket*, atfw::util::memory::strong_rc_ptr<order_ticket>> pending_refresh_index_orders;
  pending_refresh_index_orders_.swap(pending_refresh_index_orders);
  for (auto& order_ticket_pair : pending_refresh_index_orders) {
    if (!order_ticket_pair.second) {
      continue;
    }

    atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_lifetime;
    slot_data_set_type* slot_data = nullptr;
    mutable_slot_data(ctx, order_ticket_pair.second->get_area_code(), order_ticket_pair.second->get_slot_id(), false,
                      slot_lifetime, slot_data);
    if (!slot_lifetime || !slot_data) {
      continue;
    }

    auto order_iter = slot_data->slot_order_ticket_id_index.find(order_ticket_pair.second->get_order_ticket_id());
    if (order_iter != slot_data->slot_order_ticket_id_index.end() && order_iter->second &&
        order_iter->second != order_ticket_pair.second) {
      FCTXLOGWARNING(ctx, "{} is replaced by {}, we will ignore index updating.", *order_ticket_pair.second,
                     *order_iter->second);
      continue;
    }

    // Slot price index
    update_order_ticket_slot_price_index(ctx, order_ticket_pair.second, *slot_data);

    // Global price index
    update_order_ticket_global_price_index(ctx, order_ticket_pair.second, *slot_data);

    // Global recommend index
    internal_algorithm_for_order_ticket_recommend_score::update_order_ticket_global_recommend_index(
        ctx, *this, order_ticket_pair.second);
  }

  rpc::telemetry::trace_finish_option finish_option;
  finish_option.attributes = tracer_attributes;
  finish_option.result_code = 0;
  tracer.finish(std::move(finish_option));
}

void global_order_manager::schedule_update_order_index(
    const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
  if (!order_ticket_ptr) {
    return;
  }

  pending_refresh_index_orders_[order_ticket_ptr.get()] = order_ticket_ptr;
}

void global_order_manager::process_slot_timer(rpc::context& ctx,
                                              const atfw::util::memory::strong_rc_ptr<slot_data_group_type>& lifetime,
                                              slot_data_set_type& slot_data) {
  process_slot_timer_prepare(ctx, lifetime, slot_data);
  process_slot_timer_post(ctx, lifetime, slot_data);
  insert_slot_timer(lifetime, slot_data);
  process_slot_timer_checking(ctx, lifetime, slot_data);
}

rpc::result_code_type global_order_manager::mutable_readable_order_ticket(
    rpc::context& ctx, const atfw::trade::trade_order_ticket_key& key,
    atfw::util::memory::strong_rc_ptr<order_ticket>& output) {
  atfw::util::memory::strong_rc_ptr<order_ticket> obj_ptr;
  bool from_recycle_bin = false;
  rpc::result_code_type::value_type ret = mutable_order_ticket(ctx, key, obj_ptr, from_recycle_bin);
  if (!obj_ptr || ret < 0) {
    RPC_RETURN_CODE(ret);
  }

  bool has_changed = false;
  if (!obj_ptr->is_readable()) {
    // 更新价格索引或定时器
    global_metrics_increase_io_counter();
    ret = RPC_AWAIT_CODE_RESULT(order_ticket::manager_accessor::make_readable(ctx, *obj_ptr));
    if (ret < 0) {
      process_recycle_order_ticket(ctx, obj_ptr);
      RPC_RETURN_CODE(ret);
    }

    atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
    slot_data_set_type* slot_data = nullptr;
    mutable_slot_data(ctx, key.area_code(), key.slot_id(), true, slot_group, slot_data);
    if (slot_data != nullptr) {
      insert_or_update_into_slot(*slot_data, obj_ptr);
    }
    has_changed = true;

    mark_slot_order_type_dirty(*slot_data, obj_ptr->get_order_type());
  }

  if (!from_recycle_bin) {
    if (obj_ptr->is_final_finished() && !obj_ptr->is_db_dirty()) {
      process_recycle_order_ticket(ctx, obj_ptr);
    }
  }

  bool could_make_writable = could_be_writable(ctx, obj_ptr);
  if (!could_make_writable && !obj_ptr->is_db_dirty() && !obj_ptr->is_final_finished()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_SLOT_MOVED);
  }

  if (has_changed) {
    setup_order_ticket_timer_and_price_index(ctx, obj_ptr, true);
  }

  if (from_recycle_bin) {
    if (!obj_ptr->is_final_finished()) {
      process_restore_order_ticket(ctx, obj_ptr);
    }
  }

  obj_ptr->refresh_feature_limit(ctx);

  output = obj_ptr;
  RPC_RETURN_CODE(ret);
}

bool global_order_manager::is_forbidden_mutable_writeable_order_ticket() {
  if (closing_) {
    return true;
  }

  return false;
}

rpc::result_code_type global_order_manager::mutable_writeable_order_ticket(
    rpc::context& ctx, const atfw::trade::trade_order_ticket_key& key,
    atfw::util::memory::strong_rc_ptr<order_ticket>& output) {
  if (is_forbidden_mutable_writeable_order_ticket()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_SLOT_MOVED);
  }

  atfw::util::memory::strong_rc_ptr<order_ticket> obj_ptr;
  bool from_recycle_bin = false;
  rpc::result_code_type::value_type ret = mutable_order_ticket(ctx, key, obj_ptr, from_recycle_bin);
  if (!obj_ptr || ret < 0) {
    RPC_RETURN_CODE(ret);
  }

  bool has_changed = false;
  if (!obj_ptr->is_readable() || (!obj_ptr->is_writeable() && !obj_ptr->is_final_finished())) {
    bool from_readable = obj_ptr->is_readable();
    // 更新价格索引或定时器
    global_metrics_increase_io_counter();
    ret = RPC_AWAIT_CODE_RESULT(order_ticket::manager_accessor::make_writeable(ctx, *obj_ptr));
    if (ret < 0) {
      process_recycle_order_ticket(ctx, obj_ptr);
      RPC_RETURN_CODE(ret);
    }

    atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
    slot_data_set_type* slot_data = nullptr;
    mutable_slot_data(ctx, key.area_code(), key.slot_id(), true, slot_group, slot_data);
    if (slot_data != nullptr) {
      insert_or_update_into_slot(*slot_data, obj_ptr);
    }
    has_changed = true;

    if (!from_readable) {
      mark_slot_order_type_dirty(*slot_data, obj_ptr->get_order_type());
    }
  }

  if (!from_recycle_bin) {
    if (obj_ptr->is_final_finished() && !obj_ptr->is_db_dirty()) {
      process_recycle_order_ticket(ctx, obj_ptr);
    }
  }

  if (!obj_ptr->is_writeable() && !obj_ptr->is_final_finished()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_SLOT_MOVED);
  }

  if (obj_ptr->is_writeable() && obj_ptr->get_state() <= atfw::trade::EN_TRADE_ORDER_TICKET_STATE_UNPROCESSED) {
    if (obj_ptr->create_confirm(ctx, 0, nullptr)) {
      has_changed = true;
      mark_need_broadcast(obj_ptr);
    }
  }

  if (has_changed) {
    setup_order_ticket_timer_and_price_index(ctx, obj_ptr, true);
  }

  if (from_recycle_bin) {
    if (!obj_ptr->is_final_finished()) {
      process_restore_order_ticket(ctx, obj_ptr);
    }
  }

  obj_ptr->refresh_feature_limit(ctx);

  output = obj_ptr;
  RPC_RETURN_CODE(ret);
}

int32_t global_order_manager::async_mutable_writeable_order_ticket(
    rpc::context& ctx, atfw::util::memory::strong_rc_ptr<order_ticket> order_ticket_ptr) {
  if (!order_ticket_ptr) {
    return PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
  }

  auto invoke_result =
      rpc::async_invoke(ctx, "global_order_manager.async_mutable_writeable_order_ticket",
                        [order_ticket_ptr](rpc::context& child_ctx) -> rpc::result_code_type {
                          rpc::result_code_type::value_type ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;

                          if (!global_order_manager::is_instance_destroyed() && !order_ticket_ptr->is_writeable()) {
                            atfw::util::memory::strong_rc_ptr<order_ticket> out;
                            global_order_manager::me()->global_metrics_increase_io_counter();

                            ret = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(
                                child_ctx, order_ticket_ptr->get_ticket_key(), out));
                            if (ret >= 0) {
                              out->broadcast_event_logs(child_ctx);
                            }
                          }

                          RPC_RETURN_CODE(ret);
                        });

  if (invoke_result.is_error()) {
    FWLOGERROR("{} start load from DB failed, res: {}({})", *order_ticket_ptr, *invoke_result.get_error(),
               protobuf_mini_dumper_get_error_msg(*invoke_result.get_error()));
    return *invoke_result.get_error();
  }

  return 0;
}

int32_t global_order_manager::async_save_order_ticket(
    rpc::context& ctx, atfw::util::memory::strong_rc_ptr<order_ticket> order_ticket_ptr) {
  if (!order_ticket_ptr) {
    return PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
  }

  if (order_ticket_ptr->has_db_save_waiting()) {
    return PROJECT_NAMESPACE_ID::EN_SUCCESS;
  }

  if (!order_ticket_ptr->is_db_dirty() && !order_ticket_ptr->is_db_save_interval_dirty()) {
    return PROJECT_NAMESPACE_ID::EN_SUCCESS;
  }

  auto invoke_result = rpc::async_invoke(
      ctx, "global_order_manager.async_save_order_ticket",
      [order_ticket_ptr](rpc::context& child_ctx) -> rpc::result_code_type {
        global_order_manager::me()->global_metrics_increase_io_counter();

        rpc::result_code_type::value_type ret = RPC_AWAIT_CODE_RESULT(order_ticket_ptr->save(child_ctx));

        if (!global_order_manager::is_instance_destroyed()) {
          global_order_manager::me()->setup_order_ticket_timer_and_price_index(child_ctx, order_ticket_ptr, false);
        }

        order_ticket_ptr->broadcast_event_logs(child_ctx);
        RPC_RETURN_CODE(ret);
      });

  if (invoke_result.is_error()) {
    FWLOGERROR("{} start save to DB failed, res: {}({})", *order_ticket_ptr, *invoke_result.get_error(),
               protobuf_mini_dumper_get_error_msg(*invoke_result.get_error()));
    return *invoke_result.get_error();
  }

  return 0;
}

rpc::result_code_type global_order_manager::publish_order(rpc::context& ctx,
                                                          const atfw::trade::DTradeOrderTicketMeta& meta,
                                                          uint64_t operator_server_id,
                                                          const PROJECT_NAMESPACE_ID::DUserIDKey& operator_user_key) {
  atfw::util::memory::strong_rc_ptr<order_ticket> obj_ptr;
  rpc::result_code_type::value_type ret =
      RPC_AWAIT_CODE_RESULT(mutable_writeable_order_ticket(ctx, convert_meta_to_key(meta), obj_ptr));
  if (!obj_ptr || ret < 0) {
    RPC_RETURN_CODE(ret);
  }

  if (!obj_ptr->create_confirm(ctx, operator_server_id, &operator_user_key)) {
    obj_ptr->broadcast_event_logs(ctx);
    RPC_RETURN_CODE(ret);
  }

  global_metrics_increase_io_counter();
  ret = RPC_AWAIT_CODE_RESULT(obj_ptr->save(ctx));
  // 更新价格索引或定时器
  setup_order_ticket_timer_and_price_index(ctx, obj_ptr, true);
  obj_ptr->broadcast_event_logs(ctx);

  RPC_RETURN_CODE(ret);
}

rpc::result_code_type global_order_manager::cancel_order(rpc::context& ctx,
                                                         const atfw::trade::SSTradeOrderCancelOrderReq& req,
                                                         atfw::trade::SSTradeOrderCancelOrderRsp& rsp,
                                                         uint64_t operator_server_id,
                                                         const PROJECT_NAMESPACE_ID::DUserIDKey* operator_user_key,
                                                         int64_t acknowledge_event_id) {
  order_ticket::ptr_type obj_ptr;
  rpc::result_code_type::value_type res =
      RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, req.ticket_key(), obj_ptr));

  if (res < 0) {
    rsp.set_result_code(res);
    RPC_RETURN_CODE(0);
  }

  if (!obj_ptr->lockable()) {
    if (open_pressure_test_) {
      FWLOGWARNING("order {} is_purchase {} locked by {} {}", obj_ptr->get_meta().trade_order_ticket_id(),
                   obj_ptr->get_meta().has_purchase_order(), obj_ptr->get_lock().lock_by_server_id(),
                   obj_ptr->get_lock().lock_by_server_name());
    }
    rsp.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_LOCKED);
    RPC_RETURN_CODE(0);
  }

  if (req.has_options() && req.options().auction_no_bidder()) {
    if (obj_ptr->is_auction_order() && obj_ptr->get_auction_meta().has_bid_order_meta() &&
        obj_ptr->get_auction_meta().bid_order_meta().price() >=
            obj_ptr->get_auction_meta().auction_order_meta().current_price()) {
      rsp.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_AUCTION_CAN_NOT_CANCEL_WITH_BIDDER);
      RPC_RETURN_CODE(0);
    }
  }

  res = obj_ptr->close_trading(ctx, atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL);
  if (res < 0) {
    rsp.set_result_code(res);
    RPC_RETURN_CODE(0);
  }

  if (obj_ptr->is_io_task_running()) {
    res = RPC_AWAIT_CODE_RESULT(obj_ptr->await_io_task_running(ctx));
    if (res < 0) {
      rsp.set_result_code(res);
      RPC_RETURN_CODE(res);
    }
  }

  if (0 != operator_server_id && nullptr != operator_user_key && obj_ptr->subscribable(*operator_user_key) &&
      acknowledge_event_id > 0) {
    obj_ptr->subscribe(ctx, operator_server_id, *operator_user_key, acknowledge_event_id);
  }

  obj_ptr->broadcast_event_logs(ctx);
  if (!obj_ptr->is_finished()) {
    rsp.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_INVAILD_DATA);
    RPC_RETURN_CODE(0);
  }

  RPC_RETURN_CODE(0);
}

void global_order_manager::remove_order(rpc::context& ctx, const atfw::trade::trade_order_ticket_key& key,
                                        atfw::util::memory::strong_rc_ptr<order_ticket>* output) {
  if (key.slot_id() <= 0 || key.slot_id() > atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE ||
      key.trade_order_ticket_id() == 0) {
    return;
  }

  if (!is_valid_area_code(key.area_code())) {
    return;
  }

  atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
  slot_data_set_type* slot_data = nullptr;
  auto res = mutable_slot_data(ctx, key.area_code(), key.slot_id(), true, slot_group, slot_data);
  if (res < 0 || nullptr == slot_data) {
    return;
  }

  atfw::util::memory::strong_rc_ptr<order_ticket> order_ticket_ptr = nullptr;
  auto iter = slot_data->slot_order_ticket_id_index.find(key.trade_order_ticket_id());
  if (iter != slot_data->slot_order_ticket_id_index.end()) {
    order_ticket_ptr = iter->second;
  }

  if (order_ticket_ptr) {
    if (output != nullptr) {
      *output = order_ticket_ptr;
    }

    if (!order_ticket_ptr->is_finished()) {
      order_ticket_ptr->close_trading(ctx, atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL);
    }
    if (order_ticket_ptr->is_db_dirty()) {
      setup_order_ticket_timer_and_price_index(ctx, order_ticket_ptr, false);
    } else {
      process_recycle_order_ticket(ctx, order_ticket_ptr);
    }
  }
}

void global_order_manager::fetch_sales_order(rpc::context& ctx, const atfw::trade::SSTradeOrderFetchSalesOrderReq& req,
                                             atfw::trade::SSTradeOrderFetchSalesOrderRsp& rsp) {
  if (!is_valid_area_code(req.product_key().area_code())) {
    rsp.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_AREA_CODE);
    return;
  }

  int32_t order_type = static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
  auto price_unit = &req.price_id_bound_info();

  for (auto& slot_id : req.slot_ids()) {
    if (slot_id <= 0) {
      rsp.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_AREA_CODE);
      continue;
    }
    if (slot_id > atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE) {
      continue;
    }

    atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
    slot_data_set_type* slot_data = nullptr;
    mutable_slot_data(ctx, req.product_key().area_code(), slot_id, true, slot_group, slot_data);
    if (!slot_group || !slot_data) {
      continue;
    }

    if (!is_slot_local_sales_slot_running(*slot_data)) {
      FWLOGINFO("Try to fetch product_key {}:{}:{} at slot {}, but not running", req.product_key().area_code(),
                req.product_key().trade_market_id(), req.product_key().trade_product_id(), slot_id);
      continue;
    }

    auto order_type_iter = slot_data->slot_order_type_ticket_price_index.find(order_type);
    if (order_type_iter == slot_data->slot_order_type_ticket_price_index.end()) {
      continue;
    }

    auto product_iter = order_type_iter->second.find(req.product_key());
    if (product_iter == order_type_iter->second.end()) {
      continue;
    }

    if (!product_iter->second) {
      order_type_iter->second.erase(product_iter);
      FWLOGWARNING("!product_iter->second. slot_id {} product_key {}", slot_id, req.product_key().DebugString());
      continue;
    }

    int32_t count = 0;
    fetch_lock_foreach_forward(
        *product_iter->second, *price_unit, req.check_fetch_lock(), true, nullptr,
        [price_unit, &count, &rsp, &ctx](const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
          if (!order_ticket_ptr) {
            return true;
          }

          if (count >= price_unit->count()) {
            rsp.set_has_more_data(true);
            return false;
          }

          order_ticket_ptr->dump_meta(ctx, *rsp.add_orders());
          ++count;
          return true;
        });
  }

  FCTXLOGDEBUG(ctx,
               "fetch_sales_order trade_product_id {} min bound ({} {}) max bound ({} {}) req_count {} rsp_count {} "
               "has_more_data {}",
               req.product_key().trade_product_id(), price_unit->bound_min().price(),
               price_unit->bound_min().trade_order_ticket_id(), price_unit->bound_max().price(),
               price_unit->bound_max().trade_order_ticket_id(), price_unit->count(), rsp.orders_size(),
               rsp.has_more_data());
}

void global_order_manager::fetch_purchase_order(rpc::context& ctx,
                                                const atfw::trade::SSTradeOrderFetchPurchaseOrderReq& req,
                                                atfw::trade::SSTradeOrderFetchPurchaseOrderRsp& rsp) {
  if (!is_valid_area_code(req.product_key().area_code())) {
    rsp.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_AREA_CODE);
    return;
  }

  std::vector<const PROJECT_NAMESPACE_ID::atfw::trade::SSTradeOrderPriceIdBoundUnit*> prices;
  prices.reserve(static_cast<size_t>(req.price_id_bound_infos_size()));
  for (auto& price_unit : req.price_id_bound_infos()) {
    prices.push_back(&price_unit);
  }
  // 从后向前搜，增加匹配命中率
  std::sort(prices.begin(), prices.end(),
            [](const PROJECT_NAMESPACE_ID::atfw::trade::SSTradeOrderPriceIdBoundUnit* l,
               const PROJECT_NAMESPACE_ID::atfw::trade::SSTradeOrderPriceIdBoundUnit* r) {
              return l->bound_min().price() > r->bound_min().price();
            });

  int32_t order_type = static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder);

  for (auto& slot_id : req.slot_ids()) {
    if (slot_id <= 0) {
      rsp.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_AREA_CODE);
      continue;
    }
    if (slot_id > atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE) {
      continue;
    }

    atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
    slot_data_set_type* slot_data = nullptr;
    mutable_slot_data(ctx, req.product_key().area_code(), slot_id, true, slot_group, slot_data);
    if (!slot_group || !slot_data) {
      continue;
    }

    if (!is_slot_local_purchase_slot_running(*slot_data)) {
      FWLOGINFO("Try to fetch product_key {}:{}:{} at slot {}, but not running", req.product_key().area_code(),
                req.product_key().trade_market_id(), req.product_key().trade_product_id(), slot_id);
      continue;
    }

    auto order_type_iter = slot_data->slot_order_type_ticket_price_index.find(order_type);
    if (order_type_iter == slot_data->slot_order_type_ticket_price_index.end()) {
      continue;
    }

    auto product_iter = order_type_iter->second.find(req.product_key());
    if (product_iter == order_type_iter->second.end()) {
      // FWLOGDEBUG("no price index for {}:{}:{} slot_id {}", req.product_key().area_code(),
      //            req.product_key().trade_market_id(), req.product_key().trade_product_id(), slot_id);
      continue;
    }

    if (!product_iter->second) {
      order_type_iter->second.erase(product_iter);
      // FWLOGDEBUG("nullptr price index for {}:{}:{} slot_id {}", req.product_key().area_code(),
      //            req.product_key().trade_market_id(), req.product_key().trade_product_id(), slot_id);
      continue;
    }

    // 购买单从后往前匹配，这样可以尽可能匹配成功
    if (product_iter->second->empty()) {
      // FWLOGDEBUG("empty price index for {}:{}:{} slot_id {}", req.product_key().area_code(),
      //            req.product_key().trade_market_id(), req.product_key().trade_product_id(), slot_id);
      continue;
    }

    std::unordered_set<int64_t> select_order_ids;
    select_order_ids.reserve(static_cast<size_t>(256));

    for (const auto& price_unit : prices) {
      if (price_unit == nullptr) {
        continue;
      }
      if (price_unit->count() <= 0) {
        continue;
      }
      if (product_iter->second->empty()) {
        continue;
      }

      int32_t count = 0;
      fetch_lock_foreach_backward(
          *product_iter->second, *price_unit, req.check_fetch_lock(), true, &select_order_ids,
          [price_unit, &count, &rsp, &ctx](const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
            if (!order_ticket_ptr) {
              return true;
            }

            if (count >= price_unit->count()) {
              rsp.set_has_more_data(true);
              return false;
            }

            order_ticket_ptr->dump_meta(ctx, *rsp.add_orders());
            ++count;

            return true;
          });
    }
  }
}

int32_t global_order_manager::fetch_lock(rpc::context& ctx, const atfw::trade::SSTradeOrderFetchLockOrderReq& req,
                                         atfw::trade::SSTradeOrderFetchLockOrderRsp& rsp) {
  std::unordered_set<int32_t> invalid_area_codes;

  if (req.fetch_lock_data().lock_timeout().seconds() <= 0 ||
      (0 == req.fetch_lock_data().lock_by_server_id() && req.fetch_lock_data().lock_by_server_name().empty())) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  int64_t lock_failed_counter = 0;
  int64_t lock_success_counter = 0;

  for (auto& lock_product : req.try_lock()) {
    if (!is_valid_area_code(lock_product.product_key().area_code())) {
      invalid_area_codes.insert(lock_product.product_key().area_code());
      continue;
    }
    auto result_product = rsp.add_locked();
    if (nullptr == result_product) {
      FCTXLOGERROR(ctx, "malloc product {}:{}:{} failed", lock_product.product_key().area_code(),
                   lock_product.product_key().trade_market_id(), lock_product.product_key().trade_product_id());
      continue;
    }
    protobuf_copy_message(*result_product->mutable_product_key(), lock_product.product_key());
    result_product->set_order_type(lock_product.order_type());

    auto type_index_ptr =
        get_global_type_index_set(global_index_, lock_product.product_key().area_code(), lock_product.order_type());
    if (!type_index_ptr) {
      FWLOGDEBUG("area_code {}, order_type {} type_index_ptr not found", lock_product.product_key().area_code(),
                 lock_product.order_type());
      continue;
    }

    auto& product_current_price_index =
        type_index_ptr->price_mode_price_index[atfw::trade::EN_TRADE_PRICE_MODE_CURRENT];
    auto iter_product = product_current_price_index.find(lock_product.product_key());
    if (iter_product == product_current_price_index.end()) {
      FWLOGDEBUG("{}:{}:{} iter_product == type_index_ptr->product_current_price_index.end().continue",
                 lock_product.product_key().area_code(), lock_product.product_key().trade_market_id(),
                 lock_product.product_key().trade_product_id());
      continue;
    }
    if (!iter_product->second) {
      FWLOGDEBUG("{}:{}:{} !iter_product->second.continue", lock_product.product_key().area_code(),
                 lock_product.product_key().trade_market_id(), lock_product.product_key().trade_product_id());
      continue;
    }

    std::vector<const PROJECT_NAMESPACE_ID::atfw::trade::SSTradeOrderPriceIdBoundUnit*> prices;
    prices.reserve(static_cast<size_t>(lock_product.lock_unit_size()));
    for (auto& price_unit : lock_product.lock_unit()) {
      prices.push_back(&price_unit);
    }

    // 反向则从后向前搜，增加匹配命中率
    if (lock_product.reverse_order()) {
      std::sort(prices.begin(), prices.end(),
                [](const PROJECT_NAMESPACE_ID::atfw::trade::SSTradeOrderPriceIdBoundUnit* l,
                   const PROJECT_NAMESPACE_ID::atfw::trade::SSTradeOrderPriceIdBoundUnit* r) {
                  return l->bound_min().price() > r->bound_min().price();
                });
    }

    for (auto& lock_bound : prices) {
      auto result_unit = result_product->add_lock_unit();
      auto area_code = lock_product.product_key().area_code();
      auto market_id = lock_product.product_key().trade_market_id();
      auto product_id = lock_product.product_key().trade_product_id();
      if (nullptr == result_unit) {
        FCTXLOGERROR(ctx, "malloc product {}:{}:{} unit(min: {}:{}, max: {}:{}) failed", area_code, market_id,
                     product_id, lock_bound->bound_min().price(), lock_bound->bound_min().trade_order_ticket_id(),
                     lock_bound->bound_max().price(), lock_bound->bound_max().trade_order_ticket_id());
        continue;
      }
      protobuf_copy_message(*result_unit->mutable_price_id_bound_info(), *lock_bound);

      metrics_data_.order_ticket_fetch_lock_req_counter.fetch_add(lock_bound->count(), std::memory_order_release);

      if (lock_product.reverse_order()) {
        fetch_lock_foreach_backward(
            // For format
            *iter_product->second, *lock_bound, req.fetch_lock_data(), true, nullptr,
            [&result_unit, &lock_bound, &lock_failed_counter, &lock_success_counter, &ctx,
             &req](const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
              if (!order_ticket_ptr) {
                return true;
              }

              if (result_unit->order_tickets_size() >= lock_bound->count()) {
                // 获取对应count数量的订单后，iter都没有达到order_upper_bound(默认为end)，则认为还有余下的订单
                result_unit->set_has_more_data(true);
                return false;
              }

              auto ret = order_ticket_ptr->fetch_lock(ctx, req.fetch_lock_data());
              if (ret < 0) {
                FWLOGWARNING("fetch_lock fail ret {} req {}", ret, req.DebugString());
                ++lock_failed_counter;
                return true;
              }

              ++lock_success_counter;
              order_ticket_ptr->dump_meta(ctx, *result_unit->add_order_tickets());

              return true;
            });
      } else {
        fetch_lock_foreach_forward(
            // For format
            *iter_product->second, *lock_bound, req.fetch_lock_data(), true, nullptr,
            [&result_unit, &lock_bound, &lock_failed_counter, &lock_success_counter, &ctx,
             &req](const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
              if (!order_ticket_ptr) {
                return true;
              }

              if (result_unit->order_tickets_size() >= lock_bound->count()) {
                // 获取对应count数量的订单后，iter都没有达到order_upper_bound(默认为end)，则认为还有余下的订单
                result_unit->set_has_more_data(true);
                return false;
              }

              auto ret = order_ticket_ptr->fetch_lock(ctx, req.fetch_lock_data());
              if (ret < 0) {
                FWLOGWARNING("fetch_lock fail ret {} req {}", ret, req.DebugString());
                ++lock_failed_counter;
                return true;
              }

              ++lock_success_counter;
              order_ticket_ptr->dump_meta(ctx, *result_unit->add_order_tickets());

              return true;
            });
      }
    }
  }

  for (auto& invalid_area_code : invalid_area_codes) {
    rsp.add_invalid_area_codes(invalid_area_code);
  }

  if (lock_failed_counter > 0) {
    metrics_data_.order_ticket_fetch_lock_lock_failed_counter.fetch_add(lock_failed_counter, std::memory_order_release);
  }

  if (lock_success_counter > 0) {
    metrics_data_.order_ticket_fetch_lock_lock_success_counter.fetch_add(lock_success_counter,
                                                                         std::memory_order_release);
  }

  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t global_order_manager::fetch_unlock(rpc::context& ctx, const atfw::trade::SSTradeOrderFetchUnlockOrderReq& req,
                                           atfw::trade::SSTradeOrderFetchUnlockOrderRsp& rsp) {
  if (0 == req.check_lock_data().lock_by_server_id() && req.check_lock_data().lock_by_server_name().empty()) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  std::unordered_set<int32_t> invalid_area_codes;

  int64_t unlock_failed_counter = 0;
  int64_t unlock_success_counter = 0;

  for (auto& lock_product : req.unlock()) {
    if (!is_valid_area_code(lock_product.product_key().area_code())) {
      invalid_area_codes.insert(lock_product.product_key().area_code());
      continue;
    }
    auto result_product = rsp.add_unlocked();
    if (nullptr == result_product) {
      FCTXLOGERROR(ctx, "malloc product {}:{}:{} failed", lock_product.product_key().area_code(),
                   lock_product.product_key().trade_market_id(), lock_product.product_key().trade_product_id());
      continue;
    }
    protobuf_copy_message(*result_product->mutable_product_key(), lock_product.product_key());

    for (auto& order_ticket_id : lock_product.trade_order_ticket_id()) {
      auto iter_order_ticket = global_index_.id_index.find(order_ticket_id);
      if (iter_order_ticket == global_index_.id_index.end()) {
        continue;
      }
      if (!iter_order_ticket->second) {
        continue;
      }

      if (iter_order_ticket->second->fetch_unlock(ctx, req.check_lock_data().lock_by_server_id(),
                                                  req.check_lock_data().lock_by_server_name(),
                                                  req.check_lock_data().lock_type())) {
        result_product->add_trade_order_ticket_id(order_ticket_id);

        ++unlock_success_counter;
      } else {
        ++unlock_failed_counter;
      }
    }
  }

  for (auto& invalid_area_code : invalid_area_codes) {
    rsp.add_invalid_area_codes(invalid_area_code);
  }

  if (unlock_failed_counter > 0) {
    metrics_data_.order_ticket_fetch_lock_unlock_failed_counter.fetch_add(unlock_failed_counter,
                                                                          std::memory_order_release);
  }

  if (unlock_success_counter > 0) {
    metrics_data_.order_ticket_fetch_lock_unlock_success_counter.fetch_add(unlock_success_counter,
                                                                           std::memory_order_release);
  }

  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

bool global_order_manager::is_valid_area_code(int32_t area_code) const noexcept { return area_code >= 0; }

int32_t global_order_manager::search(rpc::context& ctx, int32_t area_code,
                                     atfw::trade::DTradeOrderTicketMeta::TypeCase order_type,
                                     const atfw::trade::DTradeOrderTicketSearchRule& query, int32_t count,
                                     ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeOrderTicketMeta>& output,
                                     bool& query_has_more_data) {
  if (!is_valid_area_code(area_code)) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_AREA_CODE;
  }

  switch (order_type) {
    case atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder:
    case atfw::trade::DTradeOrderTicketMeta::kSalesOrder:
    case atfw::trade::DTradeOrderTicketMeta::kAuctionOrder:
      break;
    default:
      return PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
  }

  if (query.trade_market_id() <= 0) {
    return PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
  }

  auto area_iter = global_index_.area_index.find(area_code);
  if (area_iter == global_index_.area_index.end()) {
    return PROJECT_NAMESPACE_ID::EN_SUCCESS;
  }
  if (!area_iter->second) {
    return PROJECT_NAMESPACE_ID::EN_SUCCESS;
  }
  auto type_iter = area_iter->second->find(static_cast<int32_t>(order_type));
  if (type_iter == area_iter->second->end()) {
    return PROJECT_NAMESPACE_ID::EN_SUCCESS;
  }

#if PROJECT_TRADE_DEBUG_TRACE_ORDER
  FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from query {}", query.ShortDebugString());
#endif
  atfw::trade_api::product_label_view_key view_key{query};
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
  FCTXLOGDEBUG(ctx, "[OWenT Debug]: search from view_key {}", view_key.get_search_rule().ShortDebugString());
#endif
  output.Reserve(count);

  auto next_index_view_expire = atfw::util::time::time_utility::now();
  {
    auto expire_duration = logic_config::me()->get_server_cfg().tradesvr().order().index_view_cache_timeout();
    if (expire_duration.seconds() <= 0) {
      expire_duration.set_seconds(1);
    }
    next_index_view_expire += std::chrono::duration_cast<std::chrono::system_clock::duration>(
        std::chrono::seconds{expire_duration.seconds()} + std::chrono::nanoseconds{expire_duration.nanos()});
  }

  bool is_finished = false;
  atfw::trade_api::trade_order_ticket_price_index_key output_bound =
      atfw::trade_api::trade_order_ticket_price_index_key::min(view_key.get_search_rule().price_mode());

  std::shared_ptr<metrics_market_data> metrics_data =
      mutable_market_metrics_data(area_code, static_cast<int32_t>(order_type), query.trade_market_id());

  // 先尝试从无限价无分页的索引查找
  if (!view_key.is_page_start()) {
    is_finished = internal_algorithm_for_order_ticket_price::search_price_with_index_view(
        ctx, *this, type_iter->second, area_code, static_cast<int32_t>(order_type), view_key.make_page_start(),
        view_key.get_search_rule().price_mode(), view_key.get_search_rule().min_price(),
        view_key.get_search_rule().max_price(), view_key.get_search_rule().bound_exclude(), count,
        next_index_view_expire, false, output, output_bound, query_has_more_data, metrics_data);

#if PROJECT_TRADE_DEBUG_TRACE_ORDER
    FCTXLOGDEBUG(ctx,
                 "[OWenT Debug]: search from page start finished:\n\tmin_price: {}, "
                 "max_price: {}\n\tbound_exclude: {}, {}\n\toutput_bound: {}",
                 view_key.get_search_rule().min_price(), view_key.get_search_rule().max_price(),
                 view_key.get_search_rule().bound_exclude().price(),
                 view_key.get_search_rule().bound_exclude().trade_order_ticket_id(), output_bound);
#endif
  }
  if (!is_finished && output.size() < count) {
    internal_algorithm_for_order_ticket_price::search_price_with_index_view(
        ctx, *this, type_iter->second, area_code, static_cast<int32_t>(order_type), view_key,
        view_key.get_search_rule().price_mode(), view_key.get_search_rule().min_price(),
        view_key.get_search_rule().max_price(), view_key.get_search_rule().bound_exclude(), count,
        next_index_view_expire, true, output, output_bound, query_has_more_data, metrics_data);
#if PROJECT_TRADE_DEBUG_TRACE_ORDER
    FCTXLOGDEBUG(ctx,
                 "[OWenT Debug]: search from page start finished:\n\tmin_price: {}, "
                 "max_price: {}\n\tbound_exclude: {}, {}\n\toutput_bound: {}",
                 view_key.get_search_rule().min_price(), view_key.get_search_rule().max_price(),
                 view_key.get_search_rule().bound_exclude().price(),
                 view_key.get_search_rule().bound_exclude().trade_order_ticket_id(), output_bound);
#endif
  }

  maybe_gc_global_index(area_code, static_cast<int32_t>(order_type), type_iter->second, metrics_data);
  return PROJECT_NAMESPACE_ID::EN_SUCCESS;
}

int32_t global_order_manager::recommend(rpc::context& ctx, const atfw::trade::DTradeRecommendOrderTicketRule& query,
                                        atfw::trade::DTradeRecommendOrderTicketResult& output) {
  output.set_area_code(query.area_code());
  output.set_order_ticket_type(query.order_ticket_type());
  output.set_trade_market_id(query.trade_market_id());

  if (!is_valid_area_code(query.area_code())) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_AREA_CODE;
  }

  auto next_index_view_expire = atfw::util::time::time_utility::now();
  {
    auto expire_duration = logic_config::me()->get_server_cfg().tradesvr().order().index_view_cache_timeout();
    if (expire_duration.seconds() <= 0) {
      expire_duration.set_seconds(1);
    }
    next_index_view_expire += std::chrono::duration_cast<std::chrono::system_clock::duration>(
        std::chrono::seconds{expire_duration.seconds()} + std::chrono::nanoseconds{expire_duration.nanos()});
  }

  global_type_index_data_type* type_index_ptr =
      get_global_type_index_set(global_index_, query.area_code(), query.order_ticket_type());
  if (nullptr == type_index_ptr) {
    return PROJECT_NAMESPACE_ID::EN_SUCCESS;
  }

  global_market_index_data_type* market_index_ptr =
      get_global_market_index_set(*type_index_ptr, query.trade_market_id());
  if (nullptr == market_index_ptr) {
    return PROJECT_NAMESPACE_ID::EN_SUCCESS;
  }

  std::shared_ptr<global_order_manager::metrics_market_data> metrics_data =
      mutable_market_metrics_data(query.area_code(), query.order_ticket_type(), query.trade_market_id());

  auto metric_begin_timepoint = std::chrono::steady_clock::now();

  // 装备强度推荐
  if (query.has_sp_score_rule()) {
    internal_algorithm_for_order_ticket_recommend_score::recommend_by_sp_score(
        ctx, *this, query.area_code(), query.order_ticket_type(), query.trade_market_id(), *type_index_ptr,
        *market_index_ptr, query.sp_score_rule(), next_index_view_expire, *output.mutable_sp_score_result(),
        metrics_data);
  }

  // 装备强度推荐（Batch）
  for (auto& batch_query : query.batch_rule()) {
    auto batch_result = output.add_batch_result();
    if (nullptr == batch_result) {
      FCTXLOGERROR(ctx, "malloc DTradeRecommendOrderTicketBasicResult for {} failed", batch_query.ShortDebugString());
      continue;
    }
    batch_result->set_sequence(batch_query.sequence());
    if (batch_query.has_private_data()) {
      protobuf_copy_message(*batch_result->mutable_private_data(), batch_query.private_data());
    }

    internal_algorithm_for_order_ticket_recommend_score::recommend_by_sp_score(
        ctx, *this, query.area_code(), query.order_ticket_type(), query.trade_market_id(), *type_index_ptr,
        *market_index_ptr, batch_query.rule(), next_index_view_expire, *batch_result->mutable_result(), metrics_data);
  }

  // 新上架推荐
  if (query.has_publish_new_rule()) {
    internal_algorithm_for_order_ticket_recommend_score::recommend_by_publish_new(
        ctx, *this, *market_index_ptr, query.trade_market_id(), query.publish_new_rule(),
        *output.mutable_publish_new_result(), metrics_data);
  }

  // 热销(销售量最高)推荐
  if (query.has_best_selling_amount_rule()) {
    uint32_t trade_market_product_best_selling_count =
        excel::get_const_config().trade_market_product_best_selling_count();
    if (trade_market_product_best_selling_count <= 0) {
      trade_market_product_best_selling_count = 20;
    }

    ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeMarketProductKey> best_selling_set;
    best_selling_set.Reserve(static_cast<int>(trade_market_product_best_selling_count));
    get_top_sale_and_top_premium_product_by_last_calculate_cycle(
        ctx, query.area_code(), query.trade_market_id(),
        static_cast<atfw::trade::DTradeOrderTicketMeta::TypeCase>(query.order_ticket_type()),
        trade_market_product_best_selling_count, 0, &best_selling_set, nullptr);

    internal_algorithm_for_order_ticket_recommend_score::recommend_by_best_selling_amount(
        ctx, *this, best_selling_set, *market_index_ptr, query.trade_market_id(), *type_index_ptr,
        query.best_selling_amount_rule(), *output.mutable_best_selling_amount_result(), metrics_data);
  }

  // 热销(抬价最高)推荐
  if (query.has_best_selling_price_increase_rule()) {
    uint32_t trade_market_product_price_increase_count =
        excel::get_const_config().trade_market_product_price_increase_count();
    if (trade_market_product_price_increase_count <= 0) {
      trade_market_product_price_increase_count = 20;
    }

    ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeMarketProductKey> best_selling_set;
    best_selling_set.Reserve(static_cast<int>(trade_market_product_price_increase_count));
    get_top_sale_and_top_premium_product_by_last_calculate_cycle(
        ctx, query.area_code(), query.trade_market_id(),
        static_cast<atfw::trade::DTradeOrderTicketMeta::TypeCase>(query.order_ticket_type()), 0,
        trade_market_product_price_increase_count, nullptr, &best_selling_set);
    internal_algorithm_for_order_ticket_recommend_score::recommend_by_best_selling_price_increase(
        ctx, *this, best_selling_set, *market_index_ptr, query.trade_market_id(), *type_index_ptr,
        query.best_selling_price_increase_rule(), *output.mutable_best_selling_price_increase_result(), metrics_data);
  }

  // 我需要的（指定品质和二级大类）推荐
  if (query.has_rarity_wearing_part_rule()) {
    internal_algorithm_for_order_ticket_recommend_score::recommend_by_rarity_wearing_part(
        ctx, *this, *market_index_ptr, query.trade_market_id(), query.rarity_wearing_part_rule(),
        *output.mutable_rarity_wearing_part_result(), metrics_data);
  }

  auto metric_end_timepoint = std::chrono::steady_clock::now();
  if (metrics_data) {
    metrics_data->search_recommend_index_cost_cpu_time_us += static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(metric_end_timepoint - metric_begin_timepoint).count());
  }

  maybe_gc_global_index(query.area_code(), query.order_ticket_type(), *type_index_ptr, metrics_data);
  return PROJECT_NAMESPACE_ID::EN_SUCCESS;
}

void global_order_manager::force_trigger_order_ticket_timer(
    rpc::context& ctx, atfw::util::memory::strong_rc_ptr<order_ticket> order_ticket_ptr) {
  if (!order_ticket_ptr) {
    return;
  }

  setup_order_ticket_timer_and_price_index(ctx, order_ticket_ptr, false);
}

std::shared_ptr<global_order_manager::metrics_product_time_histogram>
global_order_manager::mutable_product_time_histogram(
    const std::shared_ptr<global_order_manager::metrics_market_data>& metrics_data, int32_t market_id,
    int32_t product_id) {
  std::shared_ptr<metrics_product_time_histogram> ret;
  if (metrics_data) {
    do {
      auto iter_product_time = metrics_data->product_histogram_metric.find(product_id);
      if (iter_product_time == metrics_data->product_histogram_metric.end() || !iter_product_time->second) {
        break;
      }
      ret = iter_product_time->second;
      if (ret) {
        return ret;
      }
    } while (false);

    // 如果不存在创建后上写锁添加
    ret = atfw::memory::object_allocator::make_shared<metrics_product_time_histogram>();
    if (!ret) {
      return ret;
    }

    ret->expired_count.store(0, std::memory_order_release);

    int32_t rarity = 0;
    auto group = ::excel::config_manager::me()->get_current_config_group();
    if (group) {
      auto commodity_row = excel::get_ExcelTradeCommodity_by_id_market_id(product_id, market_id);
      if (commodity_row) {
        auto item_id = commodity_row->item_id();
        auto ItemTemplate = excel::get_ExcelItemType_by_type_id(group, item_id);
        if (ItemTemplate) {
          auto ue_item_row = excel::get_UESourceItemType_by_type_id(group, ItemTemplate->ue_source_type_id());
          if (ue_item_row) {
            rarity = ue_item_row->rarity();
          }
        }
      }
    }
    ret->rarity = rarity;

    {
      ret->confirmation_bucket_data_count.clear();
      // 即使分段没有数据，也上报0
      for (uint32_t i = 0; i < metrics_order_ticket_time_histogram_bucket_count_; i++) {
        ret->confirmation_bucket_data_count[i] =
            atfw::memory::object_allocator::make_shared<confirmation_bucket_metircs_data>();
        ret->confirmation_bucket_data_count[i]->count =
            atfw::memory::object_allocator::make_shared<std::atomic<int64_t>>(0);
        ret->confirmation_bucket_data_count[i]->bucket_info = atfw::util::log::format(
            "{}_{}-{}", i + 1, i + 2, global_order_manager::me()->metrics_order_ticket_time_histogram_bucket_count_);
      }
    }
    metrics_data->product_histogram_metric[product_id] = ret;
  }
  return ret;
}

void global_order_manager::update_metrics_product_time_histogram_data(
    atfw::util::memory::strong_rc_ptr<order_ticket> order_ticket_ptr) {
  if (!order_ticket_ptr) {
    return;
  }

  // 仅统计confirmation和expired
  if (order_ticket_ptr->get_state() != tgf::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION &&
      order_ticket_ptr->get_state() != tgf::EN_TRADE_ORDER_TICKET_STATE_EXPIRATION) {
    return;
  }

  // 仅统计同质化交易
  auto market_row = excel::get_ExcelTradeMarket_by_id(order_ticket_ptr->get_trade_market_id());
  if (market_row == nullptr) {
    return;
  }
  if (market_row->market_type() != tgf::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS) {
    return;
  }

  std::shared_ptr<global_order_manager::metrics_market_data> metrics_data = mutable_market_metrics_data(
      order_ticket_ptr->get_area_code(), order_ticket_ptr->get_order_type(), order_ticket_ptr->get_trade_market_id());
  if (!metrics_data) {
    return;
  }
  // 获取对应的metrics_product_time_histogram
  std::shared_ptr<global_order_manager::metrics_product_time_histogram> product_time_histogram_ptr =
      mutable_product_time_histogram(metrics_data, order_ticket_ptr->get_trade_market_id(),
                                     order_ticket_ptr->get_meta().trade_product_key().trade_product_id());
  if (!product_time_histogram_ptr) {
    return;
  }

  // 设置名称
  if (product_time_histogram_ptr->order_type_str == "") {
    if (order_ticket_ptr->get_order_type() == atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder) {
      product_time_histogram_ptr->order_type_str = "Purchase";
    } else if (order_ticket_ptr->get_order_type() == atfw::trade::DTradeOrderTicketMeta::kSalesOrder) {
      product_time_histogram_ptr->order_type_str = "Sales";
    } else {
      return;
    }
  }

  if (order_ticket_ptr->get_state() == tgf::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION) {
    // 对应分段计数
    auto used_time =
        atfw::util::time::time_utility::get_now() - order_ticket_ptr->get_meta().valid_begin_timestamp().seconds();
    auto total_time = order_ticket_ptr->get_meta().valid_end_timestamp().seconds() -
                      order_ticket_ptr->get_meta().valid_begin_timestamp().seconds();
    if (total_time <= 0) {
      total_time = 1;
    }
    auto bucket_index =
        static_cast<uint32_t>(used_time * metrics_order_ticket_time_histogram_bucket_count_ / total_time);
    // 从0开始到metrics_order_ticket_time_histogram_bucket_count_ - 1
    if (bucket_index >= metrics_order_ticket_time_histogram_bucket_count_) {
      bucket_index = metrics_order_ticket_time_histogram_bucket_count_ - 1;
    }

    // 成交，统计分段数量
    auto data_iter = product_time_histogram_ptr->confirmation_bucket_data_count.end();
    data_iter = product_time_histogram_ptr->confirmation_bucket_data_count.find(bucket_index);

    if (data_iter == product_time_histogram_ptr->confirmation_bucket_data_count.end() || !data_iter->second ||
        !data_iter->second->count) {
      {
        product_time_histogram_ptr->confirmation_bucket_data_count[bucket_index] =
            atfw::memory::object_allocator::make_shared<confirmation_bucket_metircs_data>();
        product_time_histogram_ptr->confirmation_bucket_data_count[bucket_index]->count =
            atfw::memory::object_allocator::make_shared<std::atomic<int64_t>>(1);
        product_time_histogram_ptr->confirmation_bucket_data_count[bucket_index]->bucket_info =
            atfw::util::log::format("{}_{}-{}", bucket_index + 1, bucket_index + 2,
                                    global_order_manager::me()->metrics_order_ticket_time_histogram_bucket_count_);
      }
    } else {
      if (data_iter->second) {
        if (!data_iter->second->count) {
          data_iter->second->count = atfw::memory::object_allocator::make_shared<std::atomic<int64_t>>(1);
        } else {
          *data_iter->second->count += 1;
        }
      }
    }
  } else {
    // 过期
    if (order_ticket_ptr->get_state() == tgf::EN_TRADE_ORDER_TICKET_STATE_EXPIRATION) {
      product_time_histogram_ptr->expired_count += 1;
    }
  }
}

const global_order_manager::order_ticket_id_map_type*
global_order_manager::get_order_ticket_id_index_by_area_order_type(int32_t area_code, int32_t order_type) {
  auto iter_area = global_index_.area_index.find(area_code);
  if (iter_area == global_index_.area_index.end()) {
    return nullptr;
  }

  if (!iter_area->second) {
    return nullptr;
  }

  auto iter_order_type = iter_area->second->find(order_type);
  if (iter_order_type == iter_area->second->end()) {
    return nullptr;
  }

  return &iter_order_type->second.id_index;
}

void global_order_manager::save_order_price_stat_brief(
    const slot_data_set_type& slot_data, const atfw::trade::DTradeMarketProductKey& key, int32_t order_type,
    google::protobuf::Map<int64_t, atfw::trade::trade_product_onsale_price_statistics>& out_stat_list,
    atfw::trade::trade_product_single_price_info* order_single_price_stat_ptr) {
  auto key_find = slot_data.local_slot_product_onsale_ticket_index.find(key);
  if (key_find == slot_data.local_slot_product_onsale_ticket_index.end()) return;

  do {
    auto& onsale_summary_stat = key_find->second.onsale_summary_stat;
    auto it_find = onsale_summary_stat.find(order_type);
    if (it_find == onsale_summary_stat.end()) break;

    auto& price_stat_map = it_find->second.order_price_stat;
    for (auto& onsale_pair : price_stat_map) {
      auto& stat_info = out_stat_list[onsale_pair.first];
      protobuf_copy_message(stat_info, onsale_pair.second);
    }
  } while (false);

  // 商品单个价格信息（最低价等）
  do {
    if (!order_single_price_stat_ptr) {
      break;
    }
    // 填充product_single_price_info的价格信息
    auto price_fixed_iter = key_find->second.product_single_price_info.find(atfw::trade::EN_TRADE_PRICE_MODE_FIXED);
    if (price_fixed_iter != key_find->second.product_single_price_info.end() &&
        price_fixed_iter->second.min_price() > 0) {
      protobuf_copy_message(*order_single_price_stat_ptr, price_fixed_iter->second);
    } else {
      auto price_current_iter =
          key_find->second.product_single_price_info.find(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT);
      if (price_current_iter != key_find->second.product_single_price_info.end()) {
        protobuf_copy_message(*order_single_price_stat_ptr, price_current_iter->second);
      }
    }
  } while (false);
}

void global_order_manager::merge_order_price_stat_brief(
    const atfw::trade::trade_product_order_price_statistics_info& in_stat_info,
    atfw::trade::trade_product_order_price_statistics_info& out_stat_info) {
  if (0 == out_stat_info.order_type()) {
    out_stat_info.set_order_type(in_stat_info.order_type());
  }

  for (auto& pair : in_stat_info.order_price_stat()) {
    auto& order_stat = (*out_stat_info.mutable_order_price_stat())[pair.first];
    order_stat.set_onsale_price(pair.second.onsale_price());
    order_stat.set_order_ticket_count(order_stat.order_ticket_count() + pair.second.order_ticket_count());
    order_stat.set_item_count(order_stat.item_count() + pair.second.item_count());
  }
}

void global_order_manager::fetch_product_by_index(rpc::context& ctx, const atfw::trade::SSTradeOrderProductLoadReq& req,
                                                  atfw::trade::SSTradeOrderProductLoadRsp& rsp) {
  for (auto& order_key : req.product_order_key()) {
    auto& key = order_key.product_key();
    int32_t slot_id = order_key.order_slot_id();
    int32_t ret = 0;
    do {
      atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
      slot_data_set_type* slot_data = nullptr;
      mutable_slot_data(ctx, key.area_code(), slot_id, false, slot_group, slot_data);
      if (!slot_group || !slot_data) {
        FWLOGDEBUG("Not found slot data by slot_id:{}", slot_id);
        ret = PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
        break;
      }

      atfw::util::memory::strong_rc_ptr<atfw::atapp::etcd_discovery_node> server_node = nullptr;
      if (order_key.order_type() == atfw::trade::DTradeOrderTicketMeta::kSalesOrder) {
        if (!is_slot_local_sales_slot_running(*slot_data)) {
          ret = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY;
          break;
        }

        bool correct_slot_id = false;
        for (size_t i = 0; i < atfw::trade_api::get_sales_slot_count(key); ++i) {
          if (slot_id == atfw::trade_api::get_sales_slot_id(key, i)) {
            correct_slot_id = true;
            break;
          }
        }

        if (!correct_slot_id) {
          ret = PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
          FWLOGDEBUG("Invalid slot_id:{}", slot_id);
          break;
        }
        server_node = atfw::trade_api::get_server_node_of_sales_slot(key.area_code(), slot_id);
      } else if (order_key.order_type() == atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder) {
        if (!is_slot_local_purchase_slot_running(*slot_data)) {
          ret = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY;
          break;
        }

        bool correct_slot_id = false;
        for (size_t i = 0; i < atfw::trade_api::get_purchase_slot_count(key); ++i) {
          if (slot_id == atfw::trade_api::get_purchase_slot_id(key, i)) {
            correct_slot_id = true;
            break;
          }
        }

        if (!correct_slot_id) {
          ret = PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
          FWLOGDEBUG("Invalid slot_id:{}", slot_id);
          break;
        }
        server_node = atfw::trade_api::get_server_node_of_purchase_slot(key.area_code(), slot_id);
      } else if (order_key.order_type() == atfw::trade::DTradeOrderTicketMeta::kAuctionOrder) {
        if (!is_slot_local_auction_slot_running(*slot_data)) {
          ret = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY;
          break;
        }

        bool correct_slot_id = false;
        for (size_t i = 0; i < atfw::trade_api::get_auction_slot_count(key); ++i) {
          if (slot_id == atfw::trade_api::get_auction_slot_id(key, i)) {
            correct_slot_id = true;
            break;
          }
        }

        if (!correct_slot_id) {
          ret = PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
          FWLOGDEBUG("Invalid slot_id:{}", slot_id);
          break;
        }
        server_node = atfw::trade_api::get_server_node_of_auction_slot(key.area_code(), slot_id);
      } else {
        ret = PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
        break;
      }

      if (!server_node) {
        ret = PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
        break;
      }

      if (server_node->get_discovery_info().id() != logic_config::me()->get_local_server_id()) {
        ret = PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
        FWLOGDEBUG("server node is not match with local server, request {} vs local {}",
                   server_node->get_discovery_info().id(), logic_config::me()->get_local_server_id());
        break;
      }
      auto it_find = slot_data->local_slot_product_price_stat_index.find(key);
      if (it_find == slot_data->local_slot_product_price_stat_index.end()) {
        // slot 本地未产生记录 或者扩容 等情况 属于符合预期直接跳过
        break;
      }

      auto mute_order_info = rsp.add_product_detail();
      // 裁剪同步到client的统计数据（非相关不同步）
      save_product_stat_info(*slot_data, {order_key.order_type(), order_key.need_price_pool(), key}, *mute_order_info,
                             order_key.cycle_id());

    } while (false);

    if (ret != 0) rsp.set_result_code(ret);
  }
}

int32_t global_order_manager::fetch_hot_sale(rpc::context& ctx,
                                             const atfw::trade::SSTradeOrderFetchProductHotSaleReq& req,
                                             atfw::trade::SSTradeOrderFetchProductHotSaleRsp& rsp) {
  int32_t ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;
  if (!is_valid_area_code(req.area_code())) {
    ret = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_AREA_CODE;
    return ret;
  }

  if (!global_top_sale_product_info_.empty()) {
    rsp.set_has_ready(false);
    return 0;
  }

  rsp.set_has_ready(true);
  auto fetch_num = static_cast<uint32_t>(req.top_n() > 0 ? req.top_n() : 0);
  get_top_sale_and_top_premium_product_by_last_calculate_cycle(ctx, req.area_code(), req.market_id(),
                                                               atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
                                                               fetch_num, 0, rsp.mutable_product_key(), nullptr);
  return ret;
}

rpc::result_code_type::value_type global_order_manager::mutable_order_ticket(
    rpc::context& ctx, const atfw::trade::trade_order_ticket_key& key,
    atfw::util::memory::strong_rc_ptr<order_ticket>& output, bool& from_recycle_bin) {
  from_recycle_bin = false;
  if (key.slot_id() <= 0 || key.slot_id() > atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE ||
      key.trade_order_ticket_id() == 0) {
    return PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
  }

  if (!is_valid_area_code(key.area_code())) {
    return PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
  }

  atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
  slot_data_set_type* slot_data = nullptr;
  auto res = mutable_slot_data(ctx, key.area_code(), key.slot_id(), true, slot_group, slot_data);
  if (res >= 0 && nullptr == slot_data) {
    res = PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
  }
  if (res < 0) {
    return res;
  }

  // 检查Slot可写
  if (key.order_type() == atfw::trade::DTradeOrderTicketMeta::kSalesOrder) {
    if (!is_slot_local_sales_slot_running(*slot_data)) {
      return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY;
    }
  } else if (key.order_type() == atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder) {
    if (!is_slot_local_purchase_slot_running(*slot_data)) {
      return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY;
    }
  } else if (key.order_type() == atfw::trade::DTradeOrderTicketMeta::kAuctionOrder) {
    if (!is_slot_local_auction_slot_running(*slot_data)) {
      return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY;
    }
  } else {
    return PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
  }

  auto iter = slot_data->slot_order_ticket_id_index.find(key.trade_order_ticket_id());
  if (iter != slot_data->slot_order_ticket_id_index.end()) {
    output = iter->second;
    if (output) {
      if (output->is_readable() && !output->check_cache(key)) {
        output.reset();
        return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_NOT_FOUND;
      }
      return 0;
    }
  }

  auto iter_recycle = slot_data->slot_order_ticket_recycle_id_index.find(key.trade_order_ticket_id());
  if (iter_recycle != slot_data->slot_order_ticket_recycle_id_index.end()) {
    output = iter_recycle->second.second;
    if (output) {
      from_recycle_bin = true;

      if (output->is_readable() && !output->check_cache(key)) {
        output.reset();
        return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_NOT_FOUND;
      }

      return 0;
    }
  }

  output = order_ticket::create(key);
  if (!output) {
    FWLOGERROR("malloc order_ticket {} failed", key.trade_order_ticket_id());
    return PROJECT_NAMESPACE_ID::EN_ERR_SYSTEM_BUSY;
  }

  insert_or_update_into_slot(*slot_data, output);
  return 0;
}

void global_order_manager::mark_need_broadcast(
    const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
  if (!order_ticket_ptr) {
    return;
  }

  broadcast_trigger_[order_ticket_ptr->get_order_ticket_id()] = order_ticket_ptr;
}

atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> global_order_manager::mutable_slot_group(
    rpc::context& /*ctx*/, int32_t area_code, bool refresh_visit_time) {
  if (!is_valid_area_code(area_code)) {
    return nullptr;
  }

  auto iter = area_slots_.find(area_code);
  if (iter != area_slots_.end()) {
    if (iter->second) {
      if (refresh_visit_time) {
        iter->second->last_visit_time = atfw::util::time::time_utility::now();
      }

      return iter->second;
    }
  }

  atfw::util::memory::strong_rc_ptr<slot_data_group_type> ret =
      atfw::memory::object_allocator::make_strong_rc<slot_data_group_type>();
  if (!ret) {
    return ret;
  }

  ret->last_visit_time = atfw::util::time::time_utility::now();
  area_slots_[area_code] = ret;

  // 初始化定时器
  for (int32_t i = 0; i < atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE; ++i) {
    auto& slot_data = ret->slots[i];
    slot_data.manager = this;
    slot_data.slot_id = i + 1;
    slot_data.area_code = area_code;

    schedule_slot_timer(ret, slot_data);
  }
  return ret;
}

rpc::result_code_type::value_type global_order_manager::mutable_slot_data(
    rpc::context& ctx, int32_t area_code, int32_t slot_id, bool refresh_visit_time,
    atfw::util::memory::strong_rc_ptr<slot_data_group_type>& lifetime, slot_data_set_type*& output) {
  if (slot_id <= 0 || slot_id > atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE) {
    return PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
  }

  if (!is_valid_area_code(area_code)) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_AREA_CODE;
  }

  lifetime = mutable_slot_group(ctx, area_code, refresh_visit_time);
  if (!lifetime) {
    return PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
  }

  if (slot_id > atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE) {
    output = &lifetime->slots[(slot_id - 1) % atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE];
  } else {
    output = &lifetime->slots[slot_id - 1];
  }

  return PROJECT_NAMESPACE_ID::EN_SUCCESS;
}

bool global_order_manager::is_slot_removable(slot_data_set_type& slot_data) {
  // 未完全迁出则不能移除
  if (slot_data.purchase_db_data.db_data_version > 0 || slot_data.sales_db_data.db_data_version > 0 ||
      slot_data.auction_db_data.db_data_version > 0) {
    return false;
  }

  bool id_index_empty = slot_data.slot_order_ticket_id_index.empty();
  bool order_type_set_empty = true;
  for (auto& order_type_set : slot_data.slot_order_ticket_type_id_index) {
    if (!order_type_set.second.id_index.empty()) {
      order_type_set_empty = false;
      break;
    }
  }

  return id_index_empty || order_type_set_empty;
}

std::pair<gsl::string_view, global_order_manager::slot_data_order_type_db_data*>
global_order_manager::get_slot_order_type_db_data(slot_data_set_type& slot_data, int32_t order_type) noexcept {
  switch (order_type) {
    case atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder:
      return {"purchase", &slot_data.purchase_db_data};
    case atfw::trade::DTradeOrderTicketMeta::kSalesOrder:
      return {"sales", &slot_data.sales_db_data};
    case atfw::trade::DTradeOrderTicketMeta::kAuctionOrder:
      return {"auction", &slot_data.auction_db_data};
    default:
      break;
  }

  return {"unknown", nullptr};
}

bool global_order_manager::could_slot_local_order_type_writable(
    const slot_data_order_type_db_data& slot_order_type_db_data) noexcept {
  return logic_config::me()->get_local_server_id() == slot_order_type_db_data.service_instance_id;
}

bool global_order_manager::could_slot_local_purchase_slot_writable(const slot_data_set_type& slot_data) noexcept {
  return could_slot_local_order_type_writable(slot_data.purchase_db_data);
}

bool global_order_manager::could_slot_local_sales_slot_writable(const slot_data_set_type& slot_data) noexcept {
  return could_slot_local_order_type_writable(slot_data.sales_db_data);
}

bool global_order_manager::could_slot_local_auction_slot_writable(const slot_data_set_type& slot_data) noexcept {
  return could_slot_local_order_type_writable(slot_data.auction_db_data);
}

bool global_order_manager::could_slot_local_any_type_writable(const slot_data_set_type& slot_data) noexcept {
  return could_slot_local_purchase_slot_writable(slot_data) || could_slot_local_sales_slot_writable(slot_data) ||
         could_slot_local_auction_slot_writable(slot_data);
}

bool global_order_manager::is_slot_local_order_type_writable(
    const slot_data_order_type_db_data& slot_order_type_db_data) noexcept {
  return could_slot_local_order_type_writable(slot_order_type_db_data) &&
         atfw::util::time::time_utility::now() > slot_order_type_db_data.writable_timepoint;
}

bool global_order_manager::is_slot_local_purchase_slot_writable(const slot_data_set_type& slot_data) noexcept {
  return is_slot_local_order_type_writable(slot_data.purchase_db_data);
}

bool global_order_manager::is_slot_local_sales_slot_writable(const slot_data_set_type& slot_data) noexcept {
  return is_slot_local_order_type_writable(slot_data.sales_db_data);
}

bool global_order_manager::is_slot_local_auction_slot_writable(const slot_data_set_type& slot_data) noexcept {
  return is_slot_local_order_type_writable(slot_data.auction_db_data);
}

bool global_order_manager::is_slot_local_purchase_slot_running(const slot_data_set_type& slot_data) noexcept {
  return is_slot_local_purchase_slot_writable(slot_data) && slot_data.purchase_db_data.db_data_version > 0;
}

bool global_order_manager::is_slot_local_sales_slot_running(const slot_data_set_type& slot_data) noexcept {
  return is_slot_local_sales_slot_writable(slot_data) && slot_data.sales_db_data.db_data_version > 0;
}

bool global_order_manager::is_slot_local_auction_slot_running(const slot_data_set_type& slot_data) noexcept {
  return is_slot_local_auction_slot_writable(slot_data) && slot_data.auction_db_data.db_data_version > 0;
}

bool global_order_manager::insert_or_update_into_slot(
    slot_data_set_type& slot_data, const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
  if (!order_ticket_ptr) {
    return false;
  }

  atfw::trade_api::product_key_equal_type product_key_equal;
  auto id_iter = slot_data.slot_order_ticket_id_index.find(order_ticket_ptr->get_order_ticket_id());
  if (id_iter != slot_data.slot_order_ticket_id_index.end()) {
    if (id_iter->second != order_ticket_ptr) {
      FWLOGWARNING("slot {}:{} slot_order_ticket_id_index {} will replace old record {}", slot_data.area_code,
                   slot_data.slot_id, *order_ticket_ptr, *id_iter->second);
    } else if (product_key_equal(order_ticket_ptr->get_stored_slot_product_key(),
                                 order_ticket_ptr->get_product_key())) {
      return true;
    }

    remove_from_slot(slot_data, order_ticket_ptr->get_order_ticket_id(), true, false);

    FWLOGDEBUG("slot {}:{} slot_order_ticket_id_index.update order {}", slot_data.area_code, slot_data.slot_id,
               order_ticket_ptr->get_order_ticket_id());
  } else {
    FWLOGDEBUG("slot {}:{} slot_order_ticket_id_index.insert order {}", slot_data.area_code, slot_data.slot_id,
               order_ticket_ptr->get_order_ticket_id());
  }

  slot_data.need_cleanup = true;
  slot_data.slot_order_ticket_id_index[order_ticket_ptr->get_order_ticket_id()] = order_ticket_ptr;
  auto& type_id_index_set = slot_data.slot_order_ticket_type_id_index[order_ticket_ptr->get_order_type()];

  auto product_key = order_ticket_ptr->get_product_key();
  FWLOGDEBUG("slot {}:{} slot_order_ticket_type_id_index.id_index.replace order {}", slot_data.area_code,
             slot_data.slot_id, order_ticket_ptr->get_order_type(), order_ticket_ptr->get_order_ticket_id());
  type_id_index_set.id_index[order_ticket_ptr->get_order_ticket_id()] = order_ticket_ptr;
  FWLOGDEBUG("slot {}:{} slot_order_ticket_type_id_index.product_index({} -> {}, {}).replace order {}",
             slot_data.area_code, slot_data.slot_id, order_ticket_ptr->get_order_type(), product_key.trade_market_id(),
             product_key.trade_product_id(), order_ticket_ptr->get_order_ticket_id());
  type_id_index_set.product_index[product_key][order_ticket_ptr->get_order_ticket_id()] = order_ticket_ptr;

  order_ticket::manager_accessor::set_stored_slot_product_key(*order_ticket_ptr, product_key);

  // 从 Recycle 中移除
  do {
    auto recycle_iter = slot_data.slot_order_ticket_recycle_id_index.find(order_ticket_ptr->get_order_ticket_id());
    if (recycle_iter == slot_data.slot_order_ticket_recycle_id_index.end()) {
      break;
    }

    slot_data.slot_order_ticket_recycle_timeout_index.erase(recycle_iter->second.first);
    slot_data.slot_order_ticket_recycle_id_index.erase(recycle_iter);
  } while (false);

  // 新插入则从 moving out 缓存中移除
  do {
    auto slot_db_data = get_slot_order_type_db_data(slot_data, order_ticket_ptr->get_order_type());
    if (slot_db_data.second == nullptr) {
      break;
    }

    slot_db_data.second->moving_out_cache.erase(order_ticket_ptr->get_order_ticket_id());
  } while (false);

  if (order_ticket_ptr->is_readable()) {
    mark_slot_order_type_dirty(slot_data, order_ticket_ptr->get_order_type());
  }
  return true;
}

bool global_order_manager::remove_from_slot(slot_data_set_type& slot_data, int64_t order_ticket_id, bool no_recycle,
                                            bool closing_mode) {
  auto iter = slot_data.slot_order_ticket_id_index.find(order_ticket_id);
  if (iter == slot_data.slot_order_ticket_id_index.end()) {
    return false;
  }
  atfw::util::memory::strong_rc_ptr<order_ticket> order_ticket_ptr = iter->second;
  if (!order_ticket_ptr) {
    slot_data.slot_order_ticket_id_index.erase(iter);
    return false;
  }

  // 移除定时器
  auto old_slot_timer = order_ticket_ptr->get_stored_slot_timer();
  if (old_slot_timer.first > 0) {
    slot_data.slot_order_ticket_timer.erase(old_slot_timer);
    order_ticket::manager_accessor::set_stored_slot_timer(*order_ticket_ptr, order_ticket::get_invalid_timer_timeout());

#ifdef PROJECT_TRADE_DEBUG_TRACE_ORDER
    FWLOGINFO("{} remove timer", *order_ticket_ptr);
#else
    FWLOGDEBUG("{} remove timer", *order_ticket_ptr);
#endif
  }

  FWLOGDEBUG("slot {}:{} slot_order_ticket_id_index.erase order {}", slot_data.area_code, slot_data.slot_id,
             order_ticket_ptr->get_order_ticket_id());
  slot_data.slot_order_ticket_id_index.erase(iter);
  slot_data.need_cleanup = true;

  do {
    // 如果已经结束，不需要再Dump
    if (order_ticket_ptr->is_final_finished()) {
      break;
    }
    auto slot_db_data = get_slot_order_type_db_data(slot_data, order_ticket_ptr->get_order_type());
    if (slot_db_data.second == nullptr) {
      break;
    }

    // 已迁出，忽略
    if (slot_db_data.second->db_data_version <= 0) {
      break;
    }

    // 未迁出，无需临时缓存
    if (slot_db_data.second->service_instance_id == logic_config::me()->get_local_server_id()) {
      break;
    }

    // 最终结束前都必须Meta入库
    if (!could_be_writable(order_ticket_ptr, slot_data) && !order_ticket_ptr->is_final_finished()) {
      slot_db_data.second->moving_out_cache[order_ticket_ptr->get_order_ticket_id()] = order_ticket_ptr;
    }
  } while (false);

  do {
    auto iter_type = slot_data.slot_order_ticket_type_id_index.find(order_ticket_ptr->get_order_type());
    if (iter_type == slot_data.slot_order_ticket_type_id_index.end()) {
      break;
    }

    FWLOGDEBUG("slot {}:{} slot_order_ticket_type_id_index.id_index.erase order {} -> {}", slot_data.area_code,
               slot_data.slot_id, order_ticket_ptr->get_order_type(), order_ticket_ptr->get_order_ticket_id());
    iter_type->second.id_index.erase(order_ticket_ptr->get_order_ticket_id());
    auto product_key = order_ticket_ptr->get_stored_slot_product_key();
    auto iter_type_product = iter_type->second.product_index.find(product_key);
    if (iter_type_product != iter_type->second.product_index.end()) {
      iter_type_product->second.erase(order_ticket_ptr->get_order_ticket_id());
      if (iter_type_product->second.empty()) {
        FWLOGDEBUG("slot {}:{} slot_order_ticket_type_id_index.product_index({} -> {}, {}).erase order {}",
                   slot_data.area_code, slot_data.slot_id, order_ticket_ptr->get_order_type(),
                   product_key.trade_market_id(), product_key.trade_product_id(),
                   order_ticket_ptr->get_order_ticket_id());
        iter_type->second.product_index.erase(iter_type_product);
      }
    }

    if (iter_type->second.id_index.empty() && iter_type->second.product_index.empty()) {
      slot_data.slot_order_ticket_type_id_index.erase(iter_type);
    }

  } while (false);

  order_ticket::manager_accessor::set_stored_slot_product_key(*order_ticket_ptr, atfw::trade::DTradeMarketProductKey());

  if (no_recycle) {
#ifdef PROJECT_TRADE_DEBUG_TRACE_ORDER
    FWLOGINFO("{} remove without recycle, has io task: {}, shared_ptr.count: {}", *order_ticket_ptr,
              order_ticket_ptr->is_io_task_running() ? "yes" : "no", order_ticket_ptr.use_count());
#else
    FWLOGDEBUG("{} remove without recycle, has io task: {}, shared_ptr.count: {}", *order_ticket_ptr,
               order_ticket_ptr->is_io_task_running() ? "yes" : "no", order_ticket_ptr.use_count());
#endif
    auto recycle_iter = slot_data.slot_order_ticket_recycle_id_index.find(order_ticket_ptr->get_order_ticket_id());
    if (recycle_iter != slot_data.slot_order_ticket_recycle_id_index.end()) {
      slot_data.slot_order_ticket_recycle_timeout_index.erase(recycle_iter->second.first);
      slot_data.slot_order_ticket_recycle_id_index.erase(recycle_iter);
    }
  } else {
#ifdef PROJECT_TRADE_DEBUG_TRACE_ORDER
    FWLOGINFO("{} move to recycle bin", *order_ticket_ptr);
#else
    FWLOGDEBUG("{} move to recycle bin", *order_ticket_ptr);
#endif
    int64_t order_ticket_recycle_cleanup_timeout = 0;
    // 如果处于清理状态，定时器要缩短
    if (closing_mode) {
      order_ticket_recycle_cleanup_timeout =
          logic_config::me()->get_server_cfg().tradesvr().order().order_ticket_recycle_close_interval().seconds();
    } else {
      order_ticket_recycle_cleanup_timeout =
          logic_config::me()->get_server_cfg().tradesvr().order().order_ticket_recycle_cleanup_timeout().seconds();
    }

    order_ticket_recycle_timer_key recycle_timer_key = {
        atfw::util::time::time_utility::get_now() + order_ticket_recycle_cleanup_timeout,
        order_ticket_ptr->get_order_ticket_id()};

    slot_data.slot_order_ticket_recycle_id_index[order_ticket_ptr->get_order_ticket_id()] =
        order_ticket_recycle_data_type(recycle_timer_key, order_ticket_ptr);
    slot_data.slot_order_ticket_recycle_timeout_index.insert(recycle_timer_key);
  }

  if (order_ticket_ptr->is_readable()) {
    mark_slot_order_type_dirty(slot_data, order_ticket_ptr->get_order_type());
  }
  return true;
}

std::tuple<bool, gsl::string_view, std::chrono::system_clock::time_point>
global_order_manager::next_slot_load_db_timepoint(slot_data_set_type& slot_data, bool closing_mode) {
  using return_type = std::tuple<bool, gsl::string_view, std::chrono::system_clock::time_point>;
  uint64_t local_server_id = logic_config::me()->get_local_server_id();

  // 场景一，Slot迁出，需要立刻保存数据
  auto now = atfw::util::time::time_utility::now();
  if (local_server_id != slot_data.purchase_db_data.service_instance_id &&
      slot_data.purchase_db_data.db_data_version > 0) {
    reset_slot_move_out_save_timepoint(slot_data, closing_mode);
    return return_type{true, "purchase slot move out and save",
                       std::max(slot_data.move_out_save_timepoint, slot_data.next_save_retry_timepoint)};
  }
  if (local_server_id != slot_data.sales_db_data.service_instance_id && slot_data.sales_db_data.db_data_version > 0) {
    reset_slot_move_out_save_timepoint(slot_data, closing_mode);
    return return_type{true, "sales slot move out and save",
                       std::max(slot_data.move_out_save_timepoint, slot_data.next_save_retry_timepoint)};
  }
  if (local_server_id != slot_data.auction_db_data.service_instance_id &&
      slot_data.auction_db_data.db_data_version > 0) {
    reset_slot_move_out_save_timepoint(slot_data, closing_mode);
    return return_type{true, "auction slot move out and save",
                       std::max(slot_data.move_out_save_timepoint, slot_data.next_save_retry_timepoint)};
  }

  return_type tick_timepoint{false, "", std::chrono::system_clock::from_time_t(0)};
  // 场景二，Slot迁入，写保护时间
  if (local_server_id == slot_data.purchase_db_data.service_instance_id) {
    // 写保护时间
    if (slot_data.purchase_db_data.writable_timepoint > now) {
      if (!std::get<0>(tick_timepoint) || slot_data.purchase_db_data.writable_timepoint < std::get<2>(tick_timepoint)) {
        tick_timepoint =
            return_type{true, "purchase slot move in and load", slot_data.purchase_db_data.writable_timepoint};
      }
    } else if (!is_slot_local_purchase_slot_running(slot_data)) {
      // 写保护结束
      if (!std::get<0>(tick_timepoint) || now < std::get<2>(tick_timepoint)) {
        tick_timepoint = return_type{true, "purchase slot move in and load", now};
      }
    }
  }
  if (local_server_id == slot_data.sales_db_data.service_instance_id) {
    // 写保护时间
    if (slot_data.sales_db_data.writable_timepoint > now) {
      if (!std::get<0>(tick_timepoint) || slot_data.sales_db_data.writable_timepoint < std::get<2>(tick_timepoint)) {
        tick_timepoint = return_type{true, "sales slot move in and load", slot_data.sales_db_data.writable_timepoint};
      }
    } else if (!is_slot_local_sales_slot_running(slot_data)) {
      // 写保护结束
      if (!std::get<0>(tick_timepoint) || now < std::get<2>(tick_timepoint)) {
        tick_timepoint = return_type{true, "sales slot move in and load", now};
      }
    }
  }
  if (local_server_id == slot_data.auction_db_data.service_instance_id) {
    // 写保护时间
    if (slot_data.auction_db_data.writable_timepoint > now) {
      if (!std::get<0>(tick_timepoint) || slot_data.auction_db_data.writable_timepoint < std::get<2>(tick_timepoint)) {
        tick_timepoint =
            return_type{true, "auction slot move in and load", slot_data.auction_db_data.writable_timepoint};
      }
    } else if (!is_slot_local_auction_slot_running(slot_data)) {
      // 写保护结束
      if (!std::get<0>(tick_timepoint) || now < std::get<2>(tick_timepoint)) {
        tick_timepoint = return_type{true, "auction slot move in and load", now};
      }
    }
  }

  return tick_timepoint;
}

std::tuple<bool, gsl::string_view, std::chrono::system_clock::time_point>
global_order_manager::next_slot_save_db_timepoint(slot_data_set_type& slot_data, bool closing_mode) {
  using return_type = std::tuple<bool, gsl::string_view, std::chrono::system_clock::time_point>;

  uint64_t local_server_id = logic_config::me()->get_local_server_id();

  return_type tick_timepoint{false, "", std::chrono::system_clock::from_time_t(0)};

  // 场景三，定时保存
  if (local_server_id == slot_data.purchase_db_data.service_instance_id ||
      local_server_id == slot_data.sales_db_data.service_instance_id ||
      local_server_id == slot_data.auction_db_data.service_instance_id) {
    if (closing_mode || slot_data.next_save_retry_timepoint > slot_data.next_save_timepoint) {
      if (!std::get<0>(tick_timepoint) || slot_data.next_save_retry_timepoint < std::get<2>(tick_timepoint)) {
        tick_timepoint = return_type{true, "retry save slot", slot_data.next_save_retry_timepoint};
      }
    } else {
      if (!std::get<0>(tick_timepoint) || slot_data.next_save_timepoint < std::get<2>(tick_timepoint)) {
        tick_timepoint = return_type{true, "save slot", slot_data.next_save_timepoint};
      }
    }
  }

  return tick_timepoint;
}

std::pair<time_t, gsl::string_view> global_order_manager::next_slot_timer_tick(slot_data_set_type& slot_data) {
  if (!task_type_trait::empty(slot_data.io_task)) {
    if (task_type_trait::is_exiting(slot_data.io_task)) {
      task_type_trait::reset_task(slot_data.io_task);
    } else {
      // 如果有IO任务，IO 任务结束后会重启定时器，不需要这里插入
      return {0, ""};
    }
  }

  // 数据库读定时器
  using tick_timepoint_type = std::tuple<bool, gsl::string_view, std::chrono::system_clock::time_point>;
  tick_timepoint_type tick_timepoint = next_slot_load_db_timepoint(slot_data, closing_);
  auto now = atfw::util::time::time_utility::now();

  if (std::get<0>(tick_timepoint)) {
    // 场景四，Move out时优先考虑委托单定时器
    if (!slot_data.slot_order_ticket_timer.empty()) {
      std::chrono::system_clock::time_point first_timeout =
          std::chrono::system_clock::from_time_t((*slot_data.slot_order_ticket_timer.begin()).first.first);
      if (!std::get<0>(tick_timepoint) || first_timeout < std::get<2>(tick_timepoint)) {
        tick_timepoint = tick_timepoint_type{true, "order ticket timer(move out)", first_timeout};
      }
    }

    // 增加额外的一个tick的延迟以防时间判定误差
    return {convert_to_timer_tick(std::get<2>(tick_timepoint) - now) + 1, std::get<1>(tick_timepoint)};
  }

  // 数据库写定时器
  tick_timepoint = next_slot_save_db_timepoint(slot_data, closing_);

  // 场景四，委托单定时器
  if (!slot_data.slot_order_ticket_timer.empty()) {
    std::chrono::system_clock::time_point first_timeout =
        std::chrono::system_clock::from_time_t((*slot_data.slot_order_ticket_timer.begin()).first.first + 1);
    if (!std::get<0>(tick_timepoint) || first_timeout < std::get<2>(tick_timepoint)) {
      tick_timepoint = tick_timepoint_type{true, "order ticket timer(slot)", first_timeout};
    }
  }

  // 场景五，有要处理的订单GC
  if (!slot_data.slot_order_ticket_recycle_timeout_index.empty()) {
    // 要处理快速流程和stoping特殊流程
    time_t quick_offset = 0;
    if (closing_) {
      quick_offset =
          logic_config::me()->get_server_cfg().tradesvr().order().order_ticket_recycle_cleanup_timeout().seconds() -
          logic_config::me()->get_server_cfg().tradesvr().order().order_ticket_recycle_stop_timeout().seconds();
    } else if (slot_data.slot_order_ticket_recycle_id_index.size() >
               logic_config::me()->get_server_cfg().tradesvr().order().order_ticket_recycle_quick_count()) {
      quick_offset =
          logic_config::me()->get_server_cfg().tradesvr().order().order_ticket_recycle_cleanup_timeout().seconds() -
          logic_config::me()->get_server_cfg().tradesvr().order().order_ticket_recycle_quick_timeout().seconds();
    }

    // +1秒，执行回收是now > first
    std::chrono::system_clock::time_point first_timeout = std::chrono::system_clock::from_time_t(
        (*slot_data.slot_order_ticket_recycle_timeout_index.begin()).first - quick_offset + 1);
    if (!std::get<0>(tick_timepoint) || first_timeout < std::get<2>(tick_timepoint)) {
      tick_timepoint = tick_timepoint_type{true, "order ticket recycle", first_timeout};
    }
  }

  if (std::get<0>(tick_timepoint)) {
    // 增加额外的一个tick的延迟以防时间判定误差
    return {convert_to_timer_tick(std::get<2>(tick_timepoint) - now) + 1, std::get<1>(tick_timepoint)};
  }

  return {0, ""};
}

void global_order_manager::flush_slot_distribution_metrics(slot_data_set_type& slot_data,
                                                           atfw::trade::DTradeOrderTicketMeta::TypeCase order_type) {
  std::shared_ptr<metrics_order_type_data> order_type_data;

  {
    auto& area = metrics_data_.area_metric_data[slot_data.area_code];
    if (!area) {
      area = atfw::memory::stl::make_shared<metrics_area_data>();
    }
    if (!area) {
      metrics_data_.area_metric_data.erase(slot_data.area_code);
      return;
    }

    auto& type_set = area->order_type_metric[static_cast<int32_t>(order_type)];
    if (!type_set) {
      type_set = atfw::memory::stl::make_shared<metrics_order_type_data>();
    }
    if (!type_set) {
      area->order_type_metric.erase(static_cast<int32_t>(order_type));
      return;
    }
    order_type_data = type_set;
  }
  if (!order_type_data) {
    return;
  }

  order_type_data->slot_distribution.insert(slot_data.slot_id);
}

void global_order_manager::process_slot_timer_prepare(
    rpc::context& ctx, const atfw::util::memory::strong_rc_ptr<slot_data_group_type>& /*lifetime*/,
    slot_data_set_type& slot_data) {
  if (!task_type_trait::empty(slot_data.io_task)) {
    if (task_type_trait::is_exiting(slot_data.io_task)) {
      task_type_trait::reset_task(slot_data.io_task);
    } else {
      // 重试
      return;
    }
  }

  uint64_t local_server_id = logic_config::me()->get_local_server_id();
  auto now = atfw::util::time::time_utility::now();

  // Writable protect
  if (slot_data.service_slot_version != slot_distribute_version_) {
    auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();
    std::chrono::system_clock::duration slot_move_in_writable_protect =
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::seconds{order_server_cfg.slot_move_in_writable_protect().seconds()} +
            std::chrono::nanoseconds{order_server_cfg.slot_move_in_writable_protect().nanos()});
    if (slot_move_in_writable_protect < std::chrono::seconds{1}) {
      slot_move_in_writable_protect =
          std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds{60});
    }
    bool has_move_out = false;

    slot_data.service_slot_version = slot_distribute_version_;
    {
      auto server_node = atfw::trade_api::get_server_node_of_purchase_slot(slot_data.area_code, slot_data.slot_id);
      uint64_t purchase_service_instance_id = 0;
      gsl::string_view purchase_service_instance_name = "[NONE]";
      if (server_node) {
        purchase_service_instance_id = server_node->get_discovery_info().id();
        purchase_service_instance_name = server_node->get_discovery_info().name();
      }
      // 停服时预期slot不能签到本节点，当etcd先下线时后续消息不回再被处理。这里要清理掉
      if (purchase_service_instance_id == local_server_id && closing_) {
        purchase_service_instance_id = 0;
      }

      if (purchase_service_instance_id != slot_data.purchase_db_data.service_instance_id) {
        if (slot_data.purchase_db_data.service_instance_id == local_server_id) {
          has_move_out = true;
          FWLOGINFO("slot {}:{}({}) move out purchase to {}({:#x})", slot_data.area_code, slot_data.slot_id,
                    reinterpret_cast<const void*>(&slot_data), purchase_service_instance_name,
                    purchase_service_instance_id);

          on_slot_order_type_move_out(ctx, slot_data, atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder);
        }

        slot_data.purchase_db_data.service_instance_id = purchase_service_instance_id;
        if (slot_data.purchase_db_data.service_instance_id == local_server_id) {
          slot_data.purchase_db_data.writable_timepoint = now + slot_move_in_writable_protect;
          FWLOGINFO("slot {}:{}({}) move in purchase", slot_data.area_code, slot_data.slot_id,
                    reinterpret_cast<const void*>(&slot_data));
        } else if (slot_data.purchase_db_data.db_data_version > 0 &&
                   !is_slot_order_type_dirty(slot_data.purchase_db_data) &&
                   !has_slot_order_type_ticket(slot_data, atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder)) {
          // 可能不需要保存,直接淘汰即可
          process_slot_order_type_move_out(ctx, slot_data, atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder);
        }
      }

      if (purchase_service_instance_id == local_server_id) {
        flush_slot_distribution_metrics(slot_data, atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder);
      }
    }

    {
      auto server_node = atfw::trade_api::get_server_node_of_sales_slot(slot_data.area_code, slot_data.slot_id);
      uint64_t sales_service_instance_id = 0;
      gsl::string_view sales_service_instance_name = "[NONE]";
      if (server_node) {
        sales_service_instance_id = server_node->get_discovery_info().id();
        sales_service_instance_name = server_node->get_discovery_info().name();
      }
      // 停服时预期slot不能签到本节点，当etcd先下线时后续消息不回再被处理。这里要清理掉
      if (sales_service_instance_id == local_server_id && closing_) {
        sales_service_instance_id = 0;
      }

      if (sales_service_instance_id != slot_data.sales_db_data.service_instance_id) {
        if (slot_data.sales_db_data.service_instance_id == local_server_id) {
          has_move_out = true;
          FWLOGINFO("slot {}:{}({}) move out sales to {}({:#x})", slot_data.area_code, slot_data.slot_id,
                    reinterpret_cast<const void*>(&slot_data), sales_service_instance_name, sales_service_instance_id);

          on_slot_order_type_move_out(ctx, slot_data, atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
        }

        slot_data.sales_db_data.service_instance_id = sales_service_instance_id;
        if (slot_data.sales_db_data.service_instance_id == local_server_id) {
          slot_data.sales_db_data.writable_timepoint = now + slot_move_in_writable_protect;
          FWLOGINFO("slot {}:{}({}) move in sales", slot_data.area_code, slot_data.slot_id,
                    reinterpret_cast<const void*>(&slot_data));
        } else if (slot_data.sales_db_data.db_data_version > 0 && !is_slot_order_type_dirty(slot_data.sales_db_data) &&
                   !has_slot_order_type_ticket(slot_data, atfw::trade::DTradeOrderTicketMeta::kSalesOrder)) {
          // 可能不需要保存,直接淘汰即可
          process_slot_order_type_move_out(ctx, slot_data, atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
        }
      }

      if (sales_service_instance_id == local_server_id) {
        flush_slot_distribution_metrics(slot_data, atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
      }
    }

    {
      auto server_node = atfw::trade_api::get_server_node_of_auction_slot(slot_data.area_code, slot_data.slot_id);
      uint64_t auction_service_instance_id = 0;
      gsl::string_view auction_service_instance_name = "[NONE]";
      if (server_node) {
        auction_service_instance_id = server_node->get_discovery_info().id();
        auction_service_instance_name = server_node->get_discovery_info().name();
      }
      // 停服时预期slot不能签到本节点，当etcd先下线时后续消息不回再被处理。这里要清理掉
      if (auction_service_instance_id == local_server_id && closing_) {
        auction_service_instance_id = 0;
      }

      if (auction_service_instance_id != slot_data.auction_db_data.service_instance_id) {
        if (slot_data.auction_db_data.service_instance_id == local_server_id) {
          has_move_out = true;
          FWLOGINFO("slot {}:{}({}) move out auction to {}({:#x})", slot_data.area_code, slot_data.slot_id,
                    reinterpret_cast<const void*>(&slot_data), auction_service_instance_name,
                    auction_service_instance_id);

          on_slot_order_type_move_out(ctx, slot_data, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder);
        }

        slot_data.auction_db_data.service_instance_id = auction_service_instance_id;
        if (slot_data.auction_db_data.service_instance_id == local_server_id) {
          slot_data.auction_db_data.writable_timepoint = now + slot_move_in_writable_protect;
          FWLOGINFO("slot {}:{}({}) move in auction", slot_data.area_code, slot_data.slot_id,
                    reinterpret_cast<const void*>(&slot_data));
        } else if (slot_data.auction_db_data.db_data_version > 0 &&
                   !is_slot_order_type_dirty(slot_data.auction_db_data) &&
                   !has_slot_order_type_ticket(slot_data, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder)) {
          // 可能不需要保存,直接淘汰即可
          process_slot_order_type_move_out(ctx, slot_data, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder);
        }
      }

      if (auction_service_instance_id == local_server_id) {
        flush_slot_distribution_metrics(slot_data, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder);
      }
    }
    if (has_move_out) {
      reset_slot_move_out_save_timepoint(slot_data, closing_);

      if (slot_data.next_save_retry_timepoint <= now) {
        if (closing_) {
          slot_data.next_save_retry_timepoint =
              now + random_duration(order_server_cfg.slot_save_db_stop_retry_interval_base(),
                                    order_server_cfg.slot_save_db_stop_retry_interval_random(),
                                    std::chrono::milliseconds{200});
        } else {
          slot_data.next_save_retry_timepoint =
              now + random_duration(order_server_cfg.slot_save_db_quick_move_out_interval_base(),
                                    order_server_cfg.slot_save_db_quick_move_out_interval_random(),
                                    std::chrono::seconds{1});
        }
      }
    }
  }
}

void global_order_manager::process_slot_timer_post(
    rpc::context& ctx, const atfw::util::memory::strong_rc_ptr<slot_data_group_type>& lifetime,
    slot_data_set_type& slot_data) {
  if (!task_type_trait::empty(slot_data.io_task)) {
    if (task_type_trait::is_exiting(slot_data.io_task)) {
      task_type_trait::reset_task(slot_data.io_task);
    } else {
      // 重试
      return;
    }
  }

  uint64_t local_server_id = logic_config::me()->get_local_server_id();
  auto now = atfw::util::time::time_utility::now();
  auto now_sec = atfw::util::time::time_utility::get_now();

  bool is_purchase_writable = is_slot_local_purchase_slot_writable(slot_data);
  bool is_sales_writable = is_slot_local_sales_slot_writable(slot_data);
  bool is_auction_writable = is_slot_local_auction_slot_writable(slot_data);

  // 激活延迟生效的委托单
  auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();
  size_t io_events_per_tick = io_events_per_tick_current_;
  bool is_task_system_busy = task_manager::me()->is_busy() || task_manager::me()->is_busy_warn();
  size_t stats_slot_io_rpc_counter = stats_slot_io_rpc_counter_;

  stats_slot_io_rpc_counter = stats_slot_io_rpc_counter_;

  // 强制触发timer，迁出时所有涉及到的订单都需要强制执行一次定时器以降低定时器间隔
  while (!slot_data.slot_order_ticket_force_process_timer.empty() &&
         (stats_slot_io_rpc_counter_ - stats_slot_io_rpc_counter) <= io_events_per_tick) {
    if (is_task_system_busy) {
      FWLOGWARNING(
          "There are a lot running tasks({}) and the whole system is busy now, we will delay the slot {}:{}({}) force "
          "process timer",
          task_manager::me()->get_native_manager()->get_task_size(), slot_data.area_code, slot_data.slot_id,
          reinterpret_cast<const void*>(&slot_data));
      break;
    }

    auto iter = slot_data.slot_order_ticket_force_process_timer.begin();
    atfw::util::memory::strong_rc_ptr<order_ticket> order_ticket_ptr = *iter;
    slot_data.slot_order_ticket_force_process_timer.erase(iter);
    if (!order_ticket_ptr) {
      continue;
    }

    slot_data.slot_order_ticket_timer.erase(order_ticket_ptr->get_stored_slot_timer());
    order_ticket::manager_accessor::set_stored_slot_timer(*order_ticket_ptr, order_ticket::get_invalid_timer_timeout());

    FWLOGDEBUG("{} force active timer", *order_ticket_ptr);
    setup_order_ticket_timer_and_price_index(ctx, order_ticket_ptr, false);
  }

  while (!slot_data.slot_order_ticket_timer.empty() &&
         (stats_slot_io_rpc_counter_ - stats_slot_io_rpc_counter) <= io_events_per_tick) {
    auto iter = slot_data.slot_order_ticket_timer.begin();
    std::chrono::system_clock::time_point first_timeout = std::chrono::system_clock::from_time_t((*iter).first.first);
    // Closing 状态要立刻发起关闭流程
    if (first_timeout > now) {
      break;
    }

    if (is_task_system_busy) {
      FWLOGWARNING(
          "There are a lot running tasks({}) and the whole system is busy now, we will delay the slot {}:{}({}) timer",
          task_manager::me()->get_native_manager()->get_task_size(), slot_data.area_code, slot_data.slot_id,
          reinterpret_cast<const void*>(&slot_data));
      break;
    }

    auto order_ticket_ptr = (*iter).second;
    slot_data.slot_order_ticket_timer.erase(iter);
    order_ticket::manager_accessor::set_stored_slot_timer(*order_ticket_ptr, order_ticket::get_invalid_timer_timeout());

    FWLOGDEBUG("{} active timer", *order_ticket_ptr);
    setup_order_ticket_timer_and_price_index(ctx, order_ticket_ptr, false);
  }

  // Interval load or save
  do {
    // 重新判断是否需要保存数据
    bool need_save_purchase = false;
    bool need_save_sales = false;
    bool need_save_auction = false;
    bool slot_is_removable = is_slot_removable(slot_data);
    // 如果是slot迁出，需要强制保存
    if (local_server_id != slot_data.purchase_db_data.service_instance_id &&
        slot_data.purchase_db_data.db_data_version > 0) {
      need_save_purchase = is_slot_order_type_dirty(slot_data.purchase_db_data);
    }
    if (local_server_id != slot_data.sales_db_data.service_instance_id && slot_data.sales_db_data.db_data_version > 0) {
      need_save_sales = is_slot_order_type_dirty(slot_data.sales_db_data);
    }
    if (local_server_id != slot_data.auction_db_data.service_instance_id &&
        slot_data.auction_db_data.db_data_version > 0) {
      need_save_auction = is_slot_order_type_dirty(slot_data.auction_db_data);
    }

    if (!is_purchase_writable && !is_sales_writable && !is_auction_writable && !need_save_purchase &&
        !need_save_sales && !need_save_auction && slot_is_removable) {
      break;
    }

    bool should_load = false;
    if ((is_purchase_writable && slot_data.purchase_db_data.db_data_version == 0) ||
        (is_sales_writable && slot_data.sales_db_data.db_data_version == 0) ||
        (is_auction_writable && slot_data.auction_db_data.db_data_version == 0)) {
      // 数据库读，防雪崩
      if (now < slot_data.next_load_retry_timepoint) {
        break;
      }
      process_slot_load(ctx, lifetime, slot_data,
                        is_purchase_writable && slot_data.purchase_db_data.db_data_version == 0,
                        is_sales_writable && slot_data.sales_db_data.db_data_version == 0,
                        is_auction_writable && slot_data.auction_db_data.db_data_version == 0);
      should_load = true;
    }

    // Loading, skip save
    if (should_load ||
        (!task_type_trait::empty(slot_data.io_task) && !task_type_trait::is_exiting(slot_data.io_task))) {
      break;
    }

    if (!slot_is_removable && now < slot_data.next_save_retry_timepoint) {
      break;
    }

    // 重置后续timer时间
    if (atfw::util::time::time_utility::now() >= slot_data.next_save_timepoint) {
      if (slot_data.purchase_db_data.db_data_version > 0) {
        need_save_purchase = is_slot_order_type_dirty(slot_data.purchase_db_data);
      }
      if (slot_data.sales_db_data.db_data_version > 0) {
        need_save_sales = is_slot_order_type_dirty(slot_data.sales_db_data);
      }
      if (slot_data.auction_db_data.db_data_version > 0) {
        need_save_auction = is_slot_order_type_dirty(slot_data.auction_db_data);
      }

      reset_slot_save_retry_timeout(slot_data, closing_);
      if (closing_) {
        slot_data.next_save_timepoint =
            atfw::util::time::time_utility::now() +
            random_duration(order_server_cfg.slot_save_db_stop_retry_interval_base(),
                            order_server_cfg.slot_save_db_stop_retry_interval_random(), std::chrono::seconds{1});
      } else {
        slot_data.next_save_timepoint =
            atfw::util::time::time_utility::now() + random_duration(order_server_cfg.slot_save_db_interval(),
                                                                    order_server_cfg.slot_save_db_interval_random(),
                                                                    std::chrono::minutes{1});
      }
    }

    if (!need_save_purchase && slot_data.purchase_db_data.db_data_version > 0 &&
        !is_slot_order_type_dirty(slot_data.purchase_db_data) &&
        !has_slot_order_type_ticket(slot_data, atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder)) {
      // 可能不需要保存,直接淘汰即可
      process_slot_order_type_move_out(ctx, slot_data, atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder);
    }

    if (!need_save_sales && slot_data.sales_db_data.db_data_version > 0 &&
        !is_slot_order_type_dirty(slot_data.sales_db_data) &&
        !has_slot_order_type_ticket(slot_data, atfw::trade::DTradeOrderTicketMeta::kSalesOrder)) {
      // 可能不需要保存,直接淘汰即可
      process_slot_order_type_move_out(ctx, slot_data, atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
    }

    if (!need_save_auction && slot_data.auction_db_data.db_data_version > 0 &&
        !is_slot_order_type_dirty(slot_data.auction_db_data) &&
        !has_slot_order_type_ticket(slot_data, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder)) {
      // 可能不需要保存,直接淘汰即可
      process_slot_order_type_move_out(ctx, slot_data, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder);
    }

    if (!need_save_purchase && !need_save_sales && !need_save_auction) {
      FWLOGDEBUG("slot {}:{} do not need slot save", slot_data.area_code, slot_data.slot_id);
      break;
    }

#if defined(PROJECT_TRADE_DEBUG_VERBOSE) && PROJECT_TRADE_DEBUG_VERBOSE
    FWLOGINFO("slot {}:{} process slot save", slot_data.area_code, slot_data.slot_id);
#else
    FWLOGDEBUG("slot {}:{} process slot save", slot_data.area_code, slot_data.slot_id);
#endif
    process_slot_save(ctx, lifetime, slot_data, need_save_purchase, need_save_sales, need_save_auction);
  } while (false);

  // GC
  uint64_t quick_gc_count;
  time_t quick_gc_timeout_offset;
  if (closing_) {
    quick_gc_count = 0;
    quick_gc_timeout_offset =
        logic_config::me()->get_server_cfg().tradesvr().order().order_ticket_recycle_cleanup_timeout().seconds() -
        logic_config::me()->get_server_cfg().tradesvr().order().order_ticket_recycle_stop_timeout().seconds();
  } else {
    quick_gc_count = logic_config::me()->get_server_cfg().tradesvr().order().order_ticket_recycle_quick_count();
    quick_gc_timeout_offset =
        logic_config::me()->get_server_cfg().tradesvr().order().order_ticket_recycle_cleanup_timeout().seconds() -
        logic_config::me()->get_server_cfg().tradesvr().order().order_ticket_recycle_quick_timeout().seconds();
  }

  while (!slot_data.slot_order_ticket_recycle_timeout_index.empty()) {
    auto first_key = *slot_data.slot_order_ticket_recycle_timeout_index.begin();
    if (first_key.first >= now_sec) {
      if (slot_data.slot_order_ticket_recycle_id_index.size() <= quick_gc_count ||
          first_key.first >= now_sec + quick_gc_timeout_offset) {
        break;
      }
    }

    auto id_iter = slot_data.slot_order_ticket_recycle_id_index.find(first_key.second);
    slot_data.slot_order_ticket_recycle_timeout_index.erase(first_key);
    if (id_iter != slot_data.slot_order_ticket_recycle_id_index.end()) {
#ifdef PROJECT_TRADE_DEBUG_TRACE_ORDER
      if (id_iter->second.second) {
        FWLOGINFO("{} cleanup from recycle bin, has io task: {}, shared_ptr.count: {}", *id_iter->second.second,
                  id_iter->second.second->is_io_task_running() ? "yes" : "no", id_iter->second.second.use_count());
      }
#else
      if (id_iter->second.second) {
        FWLOGDEBUG("{} cleanup from recycle bin, has io task: {}, shared_ptr.count: {}", *id_iter->second.second,
                   id_iter->second.second->is_io_task_running() ? "yes" : "no", id_iter->second.second.use_count());
      }
#endif
      slot_data.slot_order_ticket_recycle_id_index.erase(id_iter);
    }
  }
}

void global_order_manager::process_slot_timer_checking(
    rpc::context& ctx, const atfw::util::memory::strong_rc_ptr<slot_data_group_type>& lifetime,
    slot_data_set_type& slot_data) {
  auto now = atfw::util::time::time_utility::now();
  if (slot_data.next_leak_check_timepoint < now) {
    auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();
    std::chrono::system_clock::duration slot_leak_check_interval =
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::seconds{order_server_cfg.slot_leak_check_interval().seconds()} +
            std::chrono::nanoseconds{order_server_cfg.slot_leak_check_interval().nanos()});
    if (slot_leak_check_interval < std::chrono::minutes{1}) {
      slot_leak_check_interval =
          std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::minutes{30});
    }
    slot_data.next_leak_check_timepoint = now + slot_leak_check_interval;
    process_slot_leak_checking(ctx, lifetime, slot_data);
  }

  do {
    if (slot_data.next_busy_check_timepoint >= now) {
      break;
    }

    if (!could_slot_local_any_type_writable(slot_data)) {
      break;
    }

    auto now_sec = atfw::util::time::time_utility::get_now();

    time_t quick_gc_timeout_offset =
        logic_config::me()->get_server_cfg().tradesvr().order().order_ticket_recycle_cleanup_timeout().seconds() -
        logic_config::me()->get_server_cfg().tradesvr().order().order_ticket_recycle_quick_timeout().seconds();
    uint64_t order_ticket_recycle_quick_count =
        logic_config::me()->get_server_cfg().tradesvr().order().order_ticket_recycle_quick_count();
    slot_data.next_busy_check_timepoint = now + std::chrono::minutes{1};

    time_t next_recycle_timeout = 0;
    time_t next_valid_order_timeout = 0;
    int64_t next_valid_order_id = 0;
    if (!slot_data.slot_order_ticket_recycle_timeout_index.empty()) {
      next_recycle_timeout = slot_data.slot_order_ticket_recycle_timeout_index.begin()->first;
    }
    if (!slot_data.slot_order_ticket_timer.empty()) {
      next_valid_order_timeout = slot_data.slot_order_ticket_timer.begin()->first.first;
      next_valid_order_id = slot_data.slot_order_ticket_timer.begin()->first.second;
    }

    if (slot_data.slot_order_ticket_recycle_id_index.size() > order_ticket_recycle_quick_count ||
        task_manager::me()->is_busy() || task_manager::me()->is_busy_warn()) {
      FWLOGWARNING(
          "slot {}:{} is busy:\n\tslot_order_ticket_id.size: {}, global id_index.size: "
          "{}, next_valid_order_timeout: {}, {}\n\torder_ticket_recycle_id.size: {}, "
          "order_ticket_recycle_timeout.size: {}, next_recycle_timeout: {}, "
          "current quick timepoint: {}\n\tnearest_timer_tick: {}, current timer tick: {}, tick offset: "
          "{}\n\tbroadcast_trigger: {}, pending_refresh_index_orders: {}, pending_timer_actions: {}\n\tslot "
          "timer.size: {}, sales_price_index: {}, purchase_price_index: {} auciton_price_index: {}",
          slot_data.area_code, slot_data.slot_id, slot_data.slot_order_ticket_id_index.size(),
          global_index_.id_index.size(), next_valid_order_timeout, next_valid_order_id,
          slot_data.slot_order_ticket_recycle_id_index.size(), slot_data.slot_order_ticket_recycle_timeout_index.size(),
          next_recycle_timeout, now_sec + quick_gc_timeout_offset, slot_data.nearest_timer_tick,
          timers_.get_last_tick(), slot_data.nearest_timer_tick - timers_.get_last_tick(), broadcast_trigger_.size(),
          pending_refresh_index_orders_.size(), pending_timer_actions_.size(), slot_data.slot_order_ticket_timer.size(),
          slot_data.slot_order_type_ticket_price_index[atfw::trade::DTradeOrderTicketMeta::kSalesOrder].size(),
          slot_data.slot_order_type_ticket_price_index[atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder].size(),
          slot_data.slot_order_type_ticket_price_index[atfw::trade::DTradeOrderTicketMeta::kAuctionOrder].size());
    } else if (next_recycle_timeout != 0 || next_valid_order_timeout != 0 ||
               slot_data.nearest_timer_tick - timers_.get_last_tick() <= 1) {
      FWLOGINFO(
          "slot {}:{} is not busy:\n\tslot_order_ticket_id.size: {}, global id_index.size: "
          "{}, next_valid_order_timeout: {}, {}\n\torder_ticket_recycle_id.size: {}, "
          "order_ticket_recycle_timeout.size: {}, next_recycle_timeout: {}, "
          "current quick timepoint: {}\n\tnearest_timer_tick: {}, current timer tick: {}, tick offset: "
          "{}\n\tbroadcast_trigger: {}, pending_refresh_index_orders: {}, pending_timer_actions: {}\n\tslot "
          "timer.size: {}, sales_price_index: {}, purchase_price_index: {} auciton_price_index: {}",
          slot_data.area_code, slot_data.slot_id, slot_data.slot_order_ticket_id_index.size(),
          global_index_.id_index.size(), next_valid_order_timeout, next_valid_order_id,
          slot_data.slot_order_ticket_recycle_id_index.size(), slot_data.slot_order_ticket_recycle_timeout_index.size(),
          next_recycle_timeout, now_sec + quick_gc_timeout_offset, slot_data.nearest_timer_tick,
          timers_.get_last_tick(), slot_data.nearest_timer_tick - timers_.get_last_tick(), broadcast_trigger_.size(),
          pending_refresh_index_orders_.size(), pending_timer_actions_.size(), slot_data.slot_order_ticket_timer.size(),
          slot_data.slot_order_type_ticket_price_index[atfw::trade::DTradeOrderTicketMeta::kSalesOrder].size(),
          slot_data.slot_order_type_ticket_price_index[atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder].size(),
          slot_data.slot_order_type_ticket_price_index[atfw::trade::DTradeOrderTicketMeta::kAuctionOrder].size());
    } else {
      FWLOGDEBUG(
          "slot {}:{} is not busy:\n\tslot_order_ticket_id.size: {}, global id_index.size: "
          "{}, next_valid_order_timeout: {}, {}\n\torder_ticket_recycle_id.size: {}, "
          "order_ticket_recycle_timeout.size: {}, next_recycle_timeout: {}, "
          "current quick timepoint: {}\n\tnearest_timer_tick: {}, current timer tick: {}, tick offset: "
          "{}\n\tbroadcast_trigger: {}, pending_refresh_index_orders: {}, pending_timer_actions: {}\n\tslot "
          "timer.size: {}, sales_price_index: {}, purchase_price_index: {} auciton_price_index: {}",
          slot_data.area_code, slot_data.slot_id, slot_data.slot_order_ticket_id_index.size(),
          global_index_.id_index.size(), next_valid_order_timeout, next_valid_order_id,
          slot_data.slot_order_ticket_recycle_id_index.size(), slot_data.slot_order_ticket_recycle_timeout_index.size(),
          next_recycle_timeout, now_sec + quick_gc_timeout_offset, slot_data.nearest_timer_tick,
          timers_.get_last_tick(), slot_data.nearest_timer_tick - timers_.get_last_tick(), broadcast_trigger_.size(),
          pending_refresh_index_orders_.size(), pending_timer_actions_.size(), slot_data.slot_order_ticket_timer.size(),
          slot_data.slot_order_type_ticket_price_index[atfw::trade::DTradeOrderTicketMeta::kSalesOrder].size(),
          slot_data.slot_order_type_ticket_price_index[atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder].size(),
          slot_data.slot_order_type_ticket_price_index[atfw::trade::DTradeOrderTicketMeta::kAuctionOrder].size());
    }
  } while (false);
}

rpc::result_code_type global_order_manager::process_slot_load_product(
    rpc::context& ctx, atfw::util::memory::strong_rc_ptr<slot_data_group_type>, slot_data_set_type& slot_data,
    const atfw::trade::DTradeMarketProductKey& key) {
  // FWLOGDEBUG("process_slot_load_product by proudct:{}:{}:{} slot_id:{}", key.area_code(), key.trade_market_id(),
  //            key.trade_product_id(), slot_data.slot_id);
  std::vector<rpc::shared_message<tdr2pb::local::TABLE_TRADE_PRODUCT_HISTOGRAM>> out_table_list;

  global_order_manager::me()->global_metrics_increase_io_counter();
  auto deployment_environment = static_cast<std::string>(logic_config::me()->get_deployment_environment_name());
  int32_t res = RPC_AWAIT_CODE_RESULT(rpc::db::TABLE_TRADE_PRODUCT_HISTOGRAM::get_by_index(
      ctx, deployment_environment, slot_data.area_code, key.trade_market_id(), key.trade_product_id(), 0, 0,
      out_table_list, "product_index"));

  bool is_sale_main_slot = global_order_manager::me()->check_product_is_in_sale_main_slot(key, slot_data);
  // 不存在则插入
  if (res == PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND || res == PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND) {
    // 主slot 进行插入操作 从slot什么都不做
    rpc::shared_message<::tdr2pb::local::TABLE_TRADE_PRODUCT_HISTOGRAM> db_table{ctx};
    if (is_sale_main_slot) {
      int64_t cur_cycle_ts = global_order_manager::me()->get_current_product_sp_calculate_cycle_ts(key);
      if (cur_cycle_ts < 0) {
        FWLOGERROR("get_current_product_sp_calculate_cycle_ts failed by product:{}:{}:{}", key.area_code(),
                   key.trade_market_id(), key.trade_product_id());
        RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_UNKNOWN);
      }

      db_table->set_deployment_environment(deployment_environment);
      db_table->set_area_code(slot_data.area_code);
      db_table->set_trade_market_id(key.trade_market_id());
      db_table->set_trade_product_id(key.trade_product_id());
      db_table->set_timestamp(cur_cycle_ts);
      auto mute_blob = db_table->mutable_product_metric_blob_data();
      protobuf_copy_message(*(mute_blob->mutable_product_key()), key);

      mute_blob->mutable_stats_info()->mutable_timestamp()->set_seconds(cur_cycle_ts);
      mute_blob->mutable_stats_info()->set_version(1);
      global_order_manager::me()->global_metrics_increase_io_counter();
      int32_t db_record_version = 0;
      res = RPC_AWAIT_CODE_RESULT(
          rpc::db::TABLE_TRADE_PRODUCT_HISTOGRAM::add(ctx, std::move(db_table), &db_record_version));
      FWLOGDEBUG("product {}:{}:{} add record to db by cycle_ts:{} db_version:{}", key.area_code(),
                 key.trade_market_id(), key.trade_product_id(), cur_cycle_ts, db_record_version);
    } else {
      if (res == PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT || res == PROJECT_NAMESPACE_ID::EN_ERR_TIMEOUT) {
        global_order_manager::me()->add_io_event_busy();
      }
      res = 0;
    }
  }

  if (res < 0) {
    if (res == PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT || res == PROJECT_NAMESPACE_ID::EN_ERR_TIMEOUT) {
      global_order_manager::me()->add_io_event_busy();
    }
    FWLOGERROR("product {}:{}:{} load product from db failed, result: {}({})", key.area_code(), key.trade_market_id(),
               key.trade_product_id(), res, protobuf_mini_dumper_get_error_msg(res));
    RPC_RETURN_CODE(res);
  }

  RPC_RETURN_CODE(0);
}

rpc::result_code_type global_order_manager::load_trade_market_calculate_pool_db(rpc::context& ctx, int32_t area_code,
                                                                                int32_t trade_calculate_pool_id) {
  FWLOGINFO("load_trade_market_calculate_pool_db by area_code:{} trade_calculate_pool_id:{}", area_code,
            trade_calculate_pool_id);

  global_order_manager::me()->global_metrics_increase_io_counter();
  rpc::shared_message<::tdr2pb::local::TABLE_TRADE_CALCULATE_POOL> db_table{ctx};
  int32_t db_record_version = 0;
  auto deployment_environment = static_cast<std::string>(logic_config::me()->get_deployment_environment_name());
  int32_t res = RPC_AWAIT_CODE_RESULT(rpc::db::TABLE_TRADE_CALCULATE_POOL::get(
      ctx, deployment_environment, area_code, trade_calculate_pool_id, db_table, &db_record_version));
  // 不存在则插入
  if (res == PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND || res == PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND) {
    if (global_order_manager::me()->check_trade_market_calculate_service(area_code, trade_calculate_pool_id)) {
      db_table->set_deployment_environment(deployment_environment);
      db_table->set_area_code(area_code);
      db_table->set_calculate_pool_id(trade_calculate_pool_id);
      auto mute_blob_data = db_table->mutable_calculate_pool_blob_data();
      mute_blob_data->set_area_code(area_code);
      mute_blob_data->set_trade_calculate_pool_id(trade_calculate_pool_id);
      auto mute_market_list = mute_blob_data->mutable_calculate_pool_detail_info();
      // init
      auto cycle_index =
          get_current_product_sp_calculate_cycle_ts_by_calculate_pool_id(area_code, trade_calculate_pool_id);
      mute_market_list->add_calculate_cycle_ts_list(static_cast<int32_t>(cycle_index));

      global_order_manager::me()->global_metrics_increase_io_counter();
      int32_t ret =
          RPC_AWAIT_CODE_RESULT(rpc::db::TABLE_TRADE_CALCULATE_POOL::add(ctx, db_table.clone(ctx), &db_record_version));
      FWLOGINFO("add db record for TABLE_TRADE_CALCULATE_POOL by area_code:{} trade_calculate_pool_id:{} res:{}",
                area_code, trade_calculate_pool_id, ret);
      if (ret < 0) {
        if (ret == PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT || ret == PROJECT_NAMESPACE_ID::EN_ERR_TIMEOUT) {
          global_order_manager::me()->add_io_event_busy();
        }
        FWLOGERROR("trade market pool{}:{} add record failed, result: {}({})", area_code, trade_calculate_pool_id, ret,
                   protobuf_mini_dumper_get_error_msg(ret));
        RPC_RETURN_CODE(ret);
      }
    }
  } else {
    if (res < 0) {
      if (res == PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT || res == PROJECT_NAMESPACE_ID::EN_ERR_TIMEOUT) {
        global_order_manager::me()->add_io_event_busy();
      }
      FWLOGERROR("trade market pool {}:{} load from db failed, result: {}({})", area_code, trade_calculate_pool_id, res,
                 protobuf_mini_dumper_get_error_msg(res));
      RPC_RETURN_CODE(res);
    }
  }

  global_trade_market_sp_calculate_cycle_history_.clear();
  auto& calculate_detail = db_table->calculate_pool_blob_data().calculate_pool_detail_info();

  auto& market_cycle_history_st = global_trade_market_sp_calculate_cycle_history_[std::make_pair(
      db_table->area_code(), db_table->calculate_pool_id())];
  market_cycle_history_st.calculate_cycle_idx_list.insert(calculate_detail.calculate_cycle_ts_list().begin(),
                                                          calculate_detail.calculate_cycle_ts_list().end());
  market_cycle_history_st.unfinish_product_ids.insert(calculate_detail.unfinish_product_ids().begin(),
                                                      calculate_detail.unfinish_product_ids().end());

  market_db_load_finish_ = true;
  FWLOGDEBUG("load_trade_market_calculate_pool_db success by area_id:{} market_id:{}", area_code,
             trade_calculate_pool_id);

  RPC_RETURN_CODE(0);
}

rpc::result_code_type global_order_manager::load_trade_market_calculate_pool_sp_db(
    rpc::context& ctx, const atfw::trade::DTradeStandardPriceKey& price_key) {
  FWLOGDEBUG("load_trade_market_calculate_pool_sp_db by price_key:{}:{}:{}", price_key.area_code(),
             price_key.price_pool_id(), price_key.trade_product_id());
  std::vector<rpc::shared_message<tdr2pb::local::TABLE_PRODUCT_CALCULATE_POOL>> out_table_list;

  global_order_manager::me()->global_metrics_increase_io_counter();
  auto deployment_environment = static_cast<std::string>(logic_config::me()->get_deployment_environment_name());
  int32_t res = RPC_AWAIT_CODE_RESULT(rpc::db::TABLE_PRODUCT_CALCULATE_POOL::get_by_index(
      ctx, deployment_environment, price_key.area_code(), price_key.price_pool_id(), price_key.trade_product_id(), 0,
      out_table_list, "calculate_product_index"));

  // bool is_controller_service =
  //     global_order_manager::me()->check_local_service_is_product_calculate_pool_controller(price_key);
  // 不存在则插入
  if (res != 0) {
    if (res != PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND && res != PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND) {
      if (res == PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT || res == PROJECT_NAMESPACE_ID::EN_ERR_TIMEOUT) {
        global_order_manager::me()->add_io_event_busy();
      }

      FWLOGERROR("trade market pool sp db by price_key:{}:{}:{} load from db failed, result: {}({})",
                 price_key.area_code(), price_key.price_pool_id(), price_key.trade_product_id(), res,
                 protobuf_mini_dumper_get_error_msg(res));
      RPC_RETURN_CODE(res);
    }
  }

  global_calculate_pool_sp_history_[price_key].clear();
  for (const auto& record : out_table_list) {
    auto& blob_data = record->product_metric_blob_data();
    // 这里向上兼容老数据块
    if (blob_data.has_product_sp_info()) {
      atfw::trade::trade_product_standard_price_summary sp_summary;
      protobuf_copy_message(*sp_summary.mutable_total_sp_info(), blob_data.product_sp_info());
      update_calculate_pool_price_info(blob_data.price_key(), sp_summary, false);
      FWLOGDEBUG("---load from old db by price_key:{}:{}:{} cycle_idx:{} sp:{}", price_key.area_code(),
                 price_key.price_pool_id(), price_key.trade_product_id(),
                 blob_data.product_sp_info().timestamp().seconds(), blob_data.product_sp_info().standard_price());
    } else {
      update_calculate_pool_price_info(blob_data.price_key(), blob_data.product_sp_summary(), false);
      auto& sp_info = blob_data.product_sp_summary().total_sp_info();
      FWLOGDEBUG("---load from db by price_key:{}:{}:{} cycle_idx:{} sp:{}", price_key.area_code(),
                 price_key.price_pool_id(), price_key.trade_product_id(), sp_info.timestamp().seconds(),
                 sp_info.standard_price());
    }
  }

  // 构建剪裁数据
  construction_trade_pool_sp_info(price_key);
  // // DEBUG INFO FIXME(summerxiong)
  // auto& sp_info = global_calculate_pool_sp_history_[price_key];
  // DEBUG_SP_CACHE_INFO(price_key, sp_info);
  RPC_RETURN_CODE(0);
}

int32_t global_order_manager::load_trade_market_calculate_pool_sp_db_by_pool_id(int32_t area_code,
                                                                                int32_t calculate_pool_id) {
  FWLOGINFO("load_trade_market_calculate_pool_sp_db_by_pool_id by area_code:{} calculate_pool_id:{}", area_code,
            calculate_pool_id);

  auto sharing_market_product_map = excel::get_trade_product_sharing_makert_by_calculate_pool_id(calculate_pool_id);
  if (!sharing_market_product_map) {
    FWLOGERROR("excel::get_trade_product_sharing_makert_by_calculate_pool_id failed by calculate_pool_id:{}",
               calculate_pool_id);
    return PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
  }

  for (auto& sharing_product_pair : *sharing_market_product_map) {
    int32_t product_id = sharing_product_pair.first;
    atfw::trade::DTradeStandardPriceKey price_key;
    price_key.set_area_code(area_code);
    price_key.set_price_pool_id(calculate_pool_id);
    price_key.set_trade_product_id(product_id);
    pending_db_load_price_key_.insert(price_key);
    pending_timer_actions_.push_back([price_key](rpc::context& child_ctx) {
      global_order_manager::me()->async_load_trade_market_calculate_pool_db_and_update_sp_lock(child_ctx, price_key);
    });
  }

  return 0;
}

void global_order_manager::async_load_trade_market_calculate_pool_db_and_update_sp_lock(
    rpc::context& ctx, const atfw::trade::DTradeStandardPriceKey& price_key) {
  auto pool_product_load_ret = rpc::async_invoke(
      ctx, "global_order_manager::load_trade_market_calculate_pool_sp_db",
      [price_key](rpc::context& child_ctx) -> rpc::result_code_type {
        int32_t res = RPC_AWAIT_CODE_RESULT(
            global_order_manager::me()->load_trade_market_calculate_pool_sp_db(child_ctx, price_key));

        if (res == 0) {
          // 校正商品锁定sp
          RPC_AWAIT_IGNORE_VOID(global_order_manager::me()->check_and_update_trade_product_sp_lock_by_calculate_pool(
              child_ctx, price_key));
          global_order_manager::me()->append_finished_db_load_price_key_set(price_key);

        } else {
          global_order_manager::me()->append_failed_db_load_price_key_set(price_key);
        }
        RPC_RETURN_CODE(res);
      });
}

void global_order_manager::append_failed_db_load_price_key_set(const atfw::trade::DTradeStandardPriceKey& price_key) {
  failed_db_load_price_key_.insert(price_key);
}

void global_order_manager::append_finished_db_load_price_key_set(const atfw::trade::DTradeStandardPriceKey& price_key) {
  pending_db_load_price_key_.erase(price_key);
  finished_db_load_price_key_.insert(price_key);
}

void global_order_manager::db_load_failed_product_calculate_pool() {
  for (const auto& price_key : failed_db_load_price_key_) {
    pending_db_load_price_key_.insert(price_key);
    pending_timer_actions_.push_back([price_key](rpc::context& child_ctx) {
      global_order_manager::me()->async_load_trade_market_calculate_pool_db_and_update_sp_lock(child_ctx, price_key);
    });
  }
  failed_db_load_price_key_.clear();
}

void global_order_manager::process_slot_load(rpc::context& ctx,
                                             atfw::util::memory::strong_rc_ptr<slot_data_group_type> lifetime,
                                             slot_data_set_type& slot_data, bool load_purchase, bool load_sales,
                                             bool load_auction) {
  FWLOGINFO("slot {}:{}({}) start to load. purchase: {}, sales: {}, auction: {}", slot_data.area_code,
            slot_data.slot_id, reinterpret_cast<const void*>(&slot_data), load_purchase ? "yes" : "no",
            load_sales ? "yes" : "no", load_auction ? "yes" : "no");

  reset_slot_load_retry_timeout(slot_data);

  auto task_timeout =
      convert_to_system_clock_duration(logic_config::me()->get_server_cfg().tradesvr().order().slot_io_task_timeout());
  if (task_timeout < std::chrono::seconds{1}) {
    task_timeout = std::chrono::seconds{16};
  }

  slot_data_set_type* slot_ptr = &slot_data;
  auto invoke_result = rpc::async_invoke(
      ctx, "global_order_manager.process_slot_load",
      [lifetime, load_purchase, load_sales, load_auction, slot_ptr](rpc::context& child_ctx) -> rpc::result_code_type {
        rpc::result_code_type::value_type ret = 0;

        {
          auto reset_task = gsl::finally([&]() {
            if (task_type_trait::get_task_id(slot_ptr->io_task) == child_ctx.get_task_context().task_id) {
              task_type_trait::reset_task(slot_ptr->io_task);
            }
          });

          global_order_manager::me()->process_slot_timer_prepare(child_ctx, lifetime, *slot_ptr);

          if (load_purchase) {
            auto res = RPC_AWAIT_CODE_RESULT(process_slot_load_purchase(child_ctx, lifetime, *slot_ptr));
            if (res < 0) {
              ret = res;
            }
          }
          if (ret >= 0 && load_sales) {
            auto res = RPC_AWAIT_CODE_RESULT(process_slot_load_sales(child_ctx, lifetime, *slot_ptr));
            if (res < 0) {
              ret = res;
            }

            // if (res == 0) {
            //   RPC_AWAIT_IGNORE_VOID(load_all_product_sp_by_sales_slot(child_ctx, *slot_ptr));
            // }
          }
          if (ret >= 0 && load_auction) {
            auto res = RPC_AWAIT_CODE_RESULT(process_slot_load_auction(child_ctx, lifetime, *slot_ptr));
            if (res < 0) {
              ret = res;
            }
          }

          if (ret < 0) {
            reset_slot_load_retry_timeout(*slot_ptr);
          }

          // 如果需要保存则重置一下下次保存时间
          if (slot_ptr->purchase_db_data.db_data_version != 0 || slot_ptr->sales_db_data.db_data_version != 0 ||
              slot_ptr->auction_db_data.db_data_version != 0) {
            auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();

            if (global_order_manager::me()->closing_) {
              slot_ptr->next_save_timepoint =
                  atfw::util::time::time_utility::now() +
                  random_duration(order_server_cfg.slot_save_db_stop_retry_interval_base(),
                                  order_server_cfg.slot_save_db_stop_retry_interval_random(), std::chrono::seconds{1});
            } else {
              slot_ptr->next_save_timepoint =
                  atfw::util::time::time_utility::now() +
                  random_duration(order_server_cfg.slot_save_db_interval(),
                                  order_server_cfg.slot_save_db_interval_random(), std::chrono::minutes{1});
            }
          }
        }

        // 重置定时器
        if (!global_order_manager::is_instance_destroyed()) {
          global_order_manager::me()->schedule_slot_timer(lifetime, *slot_ptr);
        }

        RPC_RETURN_CODE(ret);
      },
      task_timeout);

  if (invoke_result.is_error()) {
    FWLOGERROR("slot {}:{}({}) start load from DB failed, res: {}({})", slot_data.area_code, slot_data.slot_id,
               reinterpret_cast<const void*>(&slot_data), *invoke_result.get_error(),
               protobuf_mini_dumper_get_error_msg(*invoke_result.get_error()));

    // 启动失败则等一会儿再重试
    auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();

    if (load_purchase) {
      slot_data.purchase_db_data.writable_timepoint =
          atfw::util::time::time_utility::now() +
          random_duration(order_server_cfg.slot_move_in_writable_protect_quick_retry_base(),
                          order_server_cfg.slot_move_in_writable_protect_quick_retry_random(),
                          std::chrono::seconds{10});
    }
    if (load_sales) {
      slot_data.sales_db_data.writable_timepoint =
          atfw::util::time::time_utility::now() +
          random_duration(order_server_cfg.slot_move_in_writable_protect_quick_retry_base(),
                          order_server_cfg.slot_move_in_writable_protect_quick_retry_random(),
                          std::chrono::seconds{10});
    }
    if (load_auction) {
      slot_data.auction_db_data.writable_timepoint =
          atfw::util::time::time_utility::now() +
          random_duration(order_server_cfg.slot_move_in_writable_protect_quick_retry_base(),
                          order_server_cfg.slot_move_in_writable_protect_quick_retry_random(),
                          std::chrono::seconds{10});
    }
    return;
  }

  if (invoke_result.is_success() && !task_type_trait::is_exiting(*invoke_result.get_success())) {
    slot_data.io_task = *invoke_result.get_success();
  }
}

rpc::result_code_type global_order_manager::process_slot_load_purchase(
    rpc::context& ctx, atfw::util::memory::strong_rc_ptr<slot_data_group_type>, slot_data_set_type& slot_data) {
  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(process_slot_load_by_type_internal(
      ctx, slot_data, static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder))));
}

rpc::result_code_type global_order_manager::process_slot_load_sales(
    rpc::context& ctx, atfw::util::memory::strong_rc_ptr<slot_data_group_type>, slot_data_set_type& slot_data) {
  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(process_slot_load_by_type_internal(
      ctx, slot_data, static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kSalesOrder))));
}

rpc::result_code_type global_order_manager::process_slot_load_auction(
    rpc::context& ctx, atfw::util::memory::strong_rc_ptr<slot_data_group_type>, slot_data_set_type& slot_data) {
  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(process_slot_load_by_type_internal(
      ctx, slot_data, static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kAuctionOrder))));
}

rpc::result_code_type global_order_manager::process_slot_load_by_type_internal(rpc::context& ctx,
                                                                               slot_data_set_type& slot_data,
                                                                               int32_t order_type) {
  // 多种类型订单，统一在一个函数内处理，逻辑相同，仅Type不同
  gsl::string_view order_type_log_str;
  slot_data_order_type_db_data* db_data_ptr = nullptr;
  std::tie(order_type_log_str, db_data_ptr) = get_slot_order_type_db_data(slot_data, order_type);
  if (nullptr == db_data_ptr) {
    FWLOGERROR("slot {}:{} wrong order_type {}", slot_data.area_code, slot_data.slot_id, order_type);
    RPC_RETURN_CODE(0);
  }

  int32_t db_record_version = 0;
  auto deployment_environment = static_cast<std::string>(logic_config::me()->get_deployment_environment_name());

  // 一个分片存不下会扩展为多分片，第一个not found或者分片内指示无下一个分片时中断
  bool more_slice = true;
  int32_t res = 0;
  while (more_slice) {
    if (slot_data.manager != nullptr) {
      slot_data.manager->global_metrics_increase_io_counter();
    }

    rpc::shared_message<::tdr2pb::local::TABLE_TRADE_ORDER_TICKET_SLOT> db_table{ctx};
    res = RPC_AWAIT_CODE_RESULT(rpc::db::TABLE_TRADE_ORDER_TICKET_SLOT::get(
        ctx, deployment_environment, slot_data.area_code, order_type, slot_data.slot_id,
        db_data_ptr->current_loading_slice_index, db_table, &db_record_version));
    // 不存在则插入
    if (res == PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND || res == PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND) {
      more_slice = false;

      db_table->set_deployment_environment(deployment_environment);
      db_table->set_area_code(slot_data.area_code);
      db_table->set_order_type(order_type);
      db_table->set_slot_id(slot_data.slot_id);
      db_table->set_slice_index(db_data_ptr->current_loading_slice_index);
      db_table->mutable_order_meta_blob_data()->Clear();

      if (slot_data.manager != nullptr) {
        slot_data.manager->global_metrics_increase_io_counter();
      }

      if (db_data_ptr->current_loading_slice_index == 0) {
        res = RPC_AWAIT_CODE_RESULT(rpc::db::TABLE_TRADE_ORDER_TICKET_SLOT::add(
            ctx,
            db_table.allocate_clone(
                atfw::memory::object_allocator::allocator<::tdr2pb::local::TABLE_TRADE_ORDER_TICKET_SLOT>(), ctx),
            &db_record_version));
      } else {
        res = 0;
      }
    }
    if (res < 0) {
      if (res == PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT || res == PROJECT_NAMESPACE_ID::EN_ERR_TIMEOUT) {
        slot_data.manager->add_io_event_busy();
      }

      FWLOGERROR("slot {}:{}({}) load {} from db failed, slice index: {}, result: {}({})", slot_data.area_code,
                 slot_data.slot_id, reinterpret_cast<const void*>(&slot_data), order_type_log_str,
                 db_data_ptr->current_loading_slice_index, res, protobuf_mini_dumper_get_error_msg(res));

      // 启动失败则等一会儿再重试
      auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();
      std::chrono::system_clock::duration slot_move_in_writable_protect_retry =
          std::chrono::duration_cast<std::chrono::system_clock::duration>(
              std::chrono::seconds{order_server_cfg.slot_move_in_writable_protect_retry().seconds()} +
              std::chrono::nanoseconds{order_server_cfg.slot_move_in_writable_protect_retry().nanos()});
      if (slot_move_in_writable_protect_retry < std::chrono::seconds{1}) {
        slot_move_in_writable_protect_retry =
            std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds{30});
      }
      db_data_ptr->writable_timepoint = atfw::util::time::time_utility::now() + slot_move_in_writable_protect_retry;

      // 如果已经迁出，要走到下面的流程清理数据再退出
      // 否则这里失败退出不重置 current_loading_slice_index,下次继续读这个分片
      if (db_data_ptr->service_instance_id == logic_config::me()->get_local_server_id()) {
        ++slot_data.db_operation_continue_error_count;
        RPC_RETURN_CODE(res);
      } else {
        slot_data.db_operation_continue_error_count = 0;
        break;
      }
    } else {
      slot_data.need_cleanup = true;
      more_slice = db_table->order_meta_blob_data().more_meta_slice();

      if (db_data_ptr->current_loading_slice_index == 0) {
        db_data_ptr->current_loading_data_version = db_record_version;
      }
      ++db_data_ptr->current_loading_slice_index;
      if (!db_data_ptr->current_loading_slot_slices) {
        db_data_ptr->current_loading_slot_slices =
            atfw::memory::object_allocator::make_strong_rc<slot_data_order_type_db_slice_set>();
      }

      FWLOGINFO("slot {}:{}({}) load slice {} of {} from db success, order count: {}, version: {}, dirty version: {}",
                slot_data.area_code, slot_data.slot_id, reinterpret_cast<const void*>(&slot_data),
                db_table->slice_index(), order_type_log_str, db_table->order_meta_blob_data().meta_size(),
                db_record_version, db_data_ptr->db_dirty_version);

      db_data_ptr->current_loading_slot_slices->data_slice.emplace_back(*db_table);

      slot_data.db_operation_continue_error_count = 0;

      // 没读取完移出了则放弃后续读取
      if (db_data_ptr->service_instance_id != logic_config::me()->get_local_server_id()) {
        break;
      }
    }
  }

  // 拉完数据后又变更了则忽略
  if (db_data_ptr->service_instance_id != logic_config::me()->get_local_server_id()) {
    FWLOGINFO("slot {}:{}({}) load {} from db success, version: {}. But ignored because slot node move to {}.",
              slot_data.area_code, slot_data.slot_id, reinterpret_cast<const void*>(&slot_data), order_type_log_str,
              db_data_ptr->current_loading_data_version, db_data_ptr->service_instance_id);

    // 清空临时的Dump缓存
    process_slot_order_type_db_data_cleanup(*db_data_ptr, true, true, true);

    RPC_RETURN_CODE(res);
  }

  size_t order_count = 0;
  size_t slice_count = 0;
  if (db_data_ptr->current_loading_slot_slices) {
    slice_count = db_data_ptr->current_loading_slot_slices->data_slice.size();
    for (auto& db_table : db_data_ptr->current_loading_slot_slices->data_slice) {
      auto& blob_data = *db_table.mutable_order_meta_blob_data();
      slot_data.slot_order_ticket_id_index.reserve(static_cast<size_t>(blob_data.meta_size()));
      for (auto& order_ticket_meta : *blob_data.mutable_meta()) {
        atfw::util::memory::strong_rc_ptr<order_ticket> order_ticket_inst;
        auto id_iter = slot_data.slot_order_ticket_id_index.find(order_ticket_meta.trade_order_ticket_id());
        if (id_iter != slot_data.slot_order_ticket_id_index.end()) {
          order_ticket_inst = id_iter->second;
        }
        if (order_ticket_inst && !order_ticket_inst->check_cache(order_ticket_meta)) {
          order_ticket_inst.reset();
        }
        if (!order_ticket_inst) {
          order_ticket_inst = order_ticket::create(std::move(order_ticket_meta));
          insert_or_update_into_slot(slot_data, order_ticket_inst);
          ++order_count;
        } else {
          if (!order_ticket_inst->is_readable()) {
            order_ticket_inst->load(ctx, order_ticket_meta, true);
            insert_or_update_into_slot(slot_data, order_ticket_inst);
            ++order_count;
          }
        }

        // 更新价格索引或定时器
        if (!global_order_manager::is_instance_destroyed()) {
          global_order_manager::me()->setup_order_ticket_timer_and_price_index(ctx, order_ticket_inst, false);
        }
      }

      for (auto& stat_data : blob_data.product_stats_process()) {
        // stat info
        auto& stat_info = slot_data.local_slot_product_price_stat_index[stat_data.product_key()];
        protobuf_copy_message(stat_info, stat_data.stats_info());
        // 确保即使slot迁移 version总保持最新 防止version回退
        stat_info.set_version(std::max(stat_info.version(), atfw::util::time::time_utility::get_sys_now() * 1000000 +
                                                                atfw::util::time::time_utility::get_now_usec()));
        // group stat info
        load_product_data_require_stat_info(stat_data.product_key(), stat_info, slot_data);
      }
    }
  }

  db_data_ptr->db_data_version = db_data_ptr->current_loading_data_version;
  ++db_data_ptr->db_dirty_version;
  db_data_ptr->db_saved_version = db_data_ptr->db_dirty_version;
  if (db_data_ptr->db_data_version > 0) {
    slot_data.need_cleanup = true;
  }

  FWLOGINFO("slot {}:{}({}) load {} from db success, order count: {}, slice count: {}, version: {}, dirty version: {}",
            slot_data.area_code, slot_data.slot_id, reinterpret_cast<const void*>(&slot_data), order_type_log_str,
            order_count, slice_count, db_data_ptr->db_data_version, db_data_ptr->db_dirty_version);

  // 清空临时的Dump缓存
  process_slot_order_type_db_data_cleanup(*db_data_ptr, true, true, true);

  if (!global_order_manager::is_instance_destroyed()) {
    global_order_manager::me()->on_slot_meta_order_type_loaded(ctx, slot_data, order_type);
  }
  RPC_RETURN_CODE(0);
}

void global_order_manager::load_product_data_require_stat_info(
    const atfw::trade::DTradeMarketProductKey& key, atfw::trade::trade_product_statistics_detail_by_cycle& stat_info,
    slot_data_set_type& slot_data) {
  auto& group_stat_map = slot_data.local_slot_product_stat_by_data_require_index[key];

  for (auto& pair : *stat_info.mutable_local_deal_summary()) {
    auto& deal_stat_by_order_type = pair.second;
    auto& order_stat_map = group_stat_map[pair.first];

    for (auto& data_require : deal_stat_by_order_type.data_require_list()) {
      auto& stat_cache = order_stat_map[data_require.group_key()];
      protobuf_copy_message(stat_cache, data_require);
    }
    // 冗余数据清理
    deal_stat_by_order_type.clear_data_require_list();
  }
}

void global_order_manager::reset_slot_load_retry_timeout(slot_data_set_type& slot_data) {
  auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();
  std::chrono::system_clock::duration slot_load_db_retry_interval_unit =
      random_duration(order_server_cfg.slot_load_db_retry_interval_unit(),
                      order_server_cfg.slot_load_db_retry_interval_random(), std::chrono::seconds{1});
  std::chrono::system_clock::duration slot_load_db_retry_interval_max =
      std::chrono::duration_cast<std::chrono::system_clock::duration>(
          std::chrono::seconds{order_server_cfg.slot_load_db_retry_interval_max().seconds()} +
          std::chrono::nanoseconds{order_server_cfg.slot_load_db_retry_interval_max().nanos()});
  if (slot_load_db_retry_interval_max < std::chrono::seconds{1}) {
    slot_load_db_retry_interval_max =
        std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds{30});
  }

  std::chrono::system_clock::duration slot_load_db_retry_interval = slot_load_db_retry_interval_unit;
  slot_load_db_retry_interval *= slot_data.db_operation_continue_error_count;
  if (slot_load_db_retry_interval > slot_load_db_retry_interval_max) {
    slot_data.next_load_retry_timepoint = atfw::util::time::time_utility::now() + slot_load_db_retry_interval_max;
  } else if (slot_data.db_operation_continue_error_count < 1) {
    slot_data.next_load_retry_timepoint = atfw::util::time::time_utility::now() + slot_load_db_retry_interval_unit;
  } else {
    slot_data.next_load_retry_timepoint = atfw::util::time::time_utility::now() + slot_load_db_retry_interval;
  }
}

void global_order_manager::reset_slot_move_out_save_timepoint(slot_data_set_type& slot_data, bool closing_mode) {
  auto now = atfw::util::time::time_utility::now();
  if (now > slot_data.move_out_save_timepoint) {
    // 之前设置过，不需要再触发
    return;
  }

  auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();

  if (closing_mode) {
    auto cleanup_delay =
        random_duration(order_server_cfg.slot_save_db_stop_retry_interval_base(),
                        order_server_cfg.slot_save_db_stop_retry_interval_random(), std::chrono::milliseconds{200});
    FWLOGDEBUG("slot {}:{} is schedule to be cleanup after {}ms", slot_data.area_code, slot_data.slot_id,
               std::chrono::duration_cast<std::chrono::milliseconds>(cleanup_delay).count());
    slot_data.move_out_save_timepoint = now + cleanup_delay;
  } else {
    slot_data.move_out_save_timepoint =
        now + random_duration(order_server_cfg.slot_save_db_quick_move_out_interval_base(),
                              order_server_cfg.slot_save_db_quick_move_out_interval_random(), std::chrono::seconds{3});
  }
}

void global_order_manager::add_slot_transfer_sync_data(slot_data_set_type& slot_data, int32_t order_type) {
  atfw::trade::DTradeOrderSlotTransferSync sync_data;
  sync_data.set_area_code(slot_data.area_code);
  sync_data.set_order_type(order_type);
  sync_data.set_slot_id(slot_data.slot_id);
  sync_data.set_etcd_revision(slot_distribute_etcd_current_revision_);
  protobuf_copy_message(*pending_notify_transfer_.Add(), sync_data);

  FWLOGDEBUG("slot {}:{} will transfer_sync_data for order_type {}, etcd_revision {}", slot_data.area_code,
             slot_data.slot_id, get_slot_order_type_db_data(slot_data, order_type).first,
             slot_distribute_etcd_current_revision_);
}

namespace {
static void process_slot_save_append_db_table(std::list<tdr2pb::local::TABLE_TRADE_ORDER_TICKET_SLOT>& data_slice,
                                              int32_t area_code, int32_t slot_id, int32_t order_type,
                                              int32_t slice_index, bool more_slice,
                                              tdr2pb::local::TABLE_TRADE_ORDER_TICKET_SLOT&& db_table) {
  db_table.set_deployment_environment(static_cast<std::string>(logic_config::me()->get_deployment_environment_name()));
  db_table.set_area_code(area_code);
  db_table.set_order_type(order_type);
  db_table.set_slot_id(slot_id);
  db_table.set_slice_index(slice_index);

  auto blob_data = db_table.mutable_order_meta_blob_data();
  if (nullptr != blob_data) {
    blob_data->set_more_meta_slice(more_slice);
  }

  data_slice.emplace_back();
  (*data_slice.rbegin()).Swap(&db_table);

  blob_data = db_table.mutable_order_meta_blob_data();
  if (nullptr != blob_data) {
    blob_data->set_more_meta_slice(false);
    blob_data->clear_meta();
    // blob_data->clear_product_auction_stats_process();
    blob_data->clear_product_stats_process();
  }
}
}  // namespace

rpc::result_code_type global_order_manager::process_slot_save_by_type_internal(rpc::context& ctx,
                                                                               slot_data_set_type& slot_data,
                                                                               int32_t order_type) {
  // 多种类型订单，统一在一个函数内处理，逻辑相同，仅Type不同
  gsl::string_view order_type_log_str;
  slot_data_order_type_db_data* db_data_ptr = nullptr;
  std::tie(order_type_log_str, db_data_ptr) = get_slot_order_type_db_data(slot_data, order_type);
  if (nullptr == db_data_ptr) {
    FWLOGERROR("slot {}:{} wrong order_type {}", slot_data.area_code, slot_data.slot_id, order_type);
    RPC_RETURN_CODE(0);
  }
  int32_t order_ticket_max_count_per_slot =
      logic_config::me()->get_server_cfg().tradesvr().order().order_ticket_max_count_per_slot();
  if (order_ticket_max_count_per_slot <= 1) {
    order_ticket_max_count_per_slot = 10000;
  }

  if (!db_data_ptr->current_saving_slot_slices) {
    db_data_ptr->current_saving_slot_slices =
        atfw::memory::object_allocator::make_strong_rc<slot_data_order_type_db_slice_set>();
  }
  // 如果前一次保存未完成，这里要继续之前的保存。否则才是新创建一批保存
  if (db_data_ptr->current_saving_slot_slices->data_slice.empty()) {
    db_data_ptr->current_saving_data_version = 0;
    db_data_ptr->current_saving_meta_size = 0;
    db_data_ptr->current_saving_dirty_version = db_data_ptr->db_dirty_version;

    tdr2pb::local::TABLE_TRADE_ORDER_TICKET_SLOT db_table;
    // 一个分片存不下可以扩展为多分片存储
    // 第一个分片用于存储商品统计数据
    int32_t current_slice_index = 0;
    {
      auto blob_data = db_table.mutable_order_meta_blob_data();
      // stat info
      int ret = process_slot_save_product_sale_stat(ctx, slot_data, *blob_data->mutable_product_stats_process());
      if (ret < 0) {
        FWLOGERROR("slot {}:{}({}) save {} product sale stat to db failed, order count: {}, esult: {}({})",
                   slot_data.area_code, slot_data.slot_id, reinterpret_cast<const void*>(&slot_data),
                   order_type_log_str, blob_data->meta_size(), ret, protobuf_mini_dumper_get_error_msg(ret));
        RPC_RETURN_CODE(ret);
      }

      // ret = process_slot_save_product_auction_stat(ctx, slot_data,
      // *blob_data->mutable_product_auction_stats_process()); if (ret < 0) {
      //   FWLOGERROR("slot {}:{}({}) save {} product acution stat to db failed, order count: {}, result: {}({})",
      //              slot_data.area_code, slot_data.slot_id, reinterpret_cast<const void*>(&slot_data),
      //              order_type_log_str, blob_data->meta_size(), ret, protobuf_mini_dumper_get_error_msg(ret));
      //   RPC_RETURN_CODE(ret);
      // }
    }
    // Dump订单
    do {
      const order_ticket_id_map_type* dumped_set = nullptr;
      auto iter = slot_data.slot_order_ticket_type_id_index.find(order_type);
      if (iter != slot_data.slot_order_ticket_type_id_index.end()) {
        dumped_set = &iter->second.id_index;
      }

      if (dumped_set != nullptr) {
        for (auto& order_ticket_inst : *dumped_set) {
          if (!order_ticket_inst.second) {
            continue;
          }

          if (!order_ticket_inst.second->is_readable()) {
            continue;
          }

          auto blob_data = db_table.mutable_order_meta_blob_data();
          if (blob_data->meta_size() >= order_ticket_max_count_per_slot) {
            process_slot_save_append_db_table(db_data_ptr->current_saving_slot_slices->data_slice, slot_data.area_code,
                                              slot_data.slot_id, order_type, current_slice_index, true,
                                              std::move(db_table));

            ++current_slice_index;
            blob_data = db_table.mutable_order_meta_blob_data();
          }

          order_ticket_inst.second->dump_meta(ctx, *blob_data->add_meta());
          ++db_data_ptr->current_saving_meta_size;
        }
      }

      // 临时Move out缓存
      for (auto& order_ticket_inst : db_data_ptr->moving_out_cache) {
        if (!order_ticket_inst.second) {
          continue;
        }

        if (nullptr != dumped_set && dumped_set->end() != dumped_set->find(order_ticket_inst.first)) {
          continue;
        }

        auto blob_data = db_table.mutable_order_meta_blob_data();
        if (blob_data->meta_size() >= order_ticket_max_count_per_slot) {
          process_slot_save_append_db_table(db_data_ptr->current_saving_slot_slices->data_slice, slot_data.area_code,
                                            slot_data.slot_id, order_type, current_slice_index, true,
                                            std::move(db_table));
          ++current_slice_index;
          blob_data = db_table.mutable_order_meta_blob_data();
        }

        order_ticket_inst.second->dump_meta(ctx, *blob_data->add_meta());
        ++db_data_ptr->current_saving_meta_size;
      }
    } while (false);

    if (current_slice_index == 0 || db_table.order_meta_blob_data().meta_size() > 0) {
      process_slot_save_append_db_table(db_data_ptr->current_saving_slot_slices->data_slice, slot_data.area_code,
                                        slot_data.slot_id, order_type, current_slice_index, false, std::move(db_table));
    }
  }

  size_t slice_count = 0;
  while (db_data_ptr->current_saving_slot_slices && !db_data_ptr->current_saving_slot_slices->data_slice.empty()) {
    if (slot_data.manager != nullptr) {
      slot_data.manager->global_metrics_increase_io_counter();
    }
    int32_t db_record_version = 0;
    int32_t slice_index;
    int32_t res;
    int32_t meta_szie;
    {
      auto& db_table = *db_data_ptr->current_saving_slot_slices->data_slice.begin();

      slice_index = db_table.slice_index();
      meta_szie = db_table.order_meta_blob_data().meta_size();
      res = RPC_AWAIT_CODE_RESULT(rpc::db::TABLE_TRADE_ORDER_TICKET_SLOT::replace(
          ctx,
          rpc::allocate_clone_shared_message<tdr2pb::local::TABLE_TRADE_ORDER_TICKET_SLOT>(
              atfw::memory::object_allocator::allocator<::tdr2pb::local::TABLE_TRADE_ORDER_TICKET_SLOT>(), ctx,
              db_table),
          &db_record_version));
    }
    if (res < 0) {
      FWLOGERROR("slot {}:{}({}) save {} to db failed, slice index: {}, order count: {}, result: {}({})",
                 slot_data.area_code, slot_data.slot_id, reinterpret_cast<const void*>(&slot_data), order_type_log_str,
                 slice_index, meta_szie, res, protobuf_mini_dumper_get_error_msg(res));

      if (res == PROJECT_NAMESPACE_ID::err::EN_DB_OLD_VERSION) {
        // 重置版本号，触发重拉数据
        db_data_ptr->db_data_version = 0;
      }

      ++slot_data.db_operation_continue_error_count;
      RPC_RETURN_CODE(res);
    } else {
      slot_data.db_operation_continue_error_count = 0;
      if (db_data_ptr->current_saving_data_version == 0) {
        db_data_ptr->current_saving_data_version = db_record_version;
      }

      if (db_data_ptr->current_saving_slot_slices && !db_data_ptr->current_saving_slot_slices->data_slice.empty()) {
        db_data_ptr->current_saving_slot_slices->data_slice.pop_front();
      }

      ++slice_count;

      FWLOGINFO("slot {}:{}({}) save slice {} of {} to db success, order count: {}, version: {}, dirty version: {}",
                slot_data.area_code, slot_data.slot_id, reinterpret_cast<const void*>(&slot_data), slice_index,
                order_type_log_str, meta_szie, db_record_version, db_data_ptr->current_saving_dirty_version);
    }
  }

  db_data_ptr->db_data_version = db_data_ptr->current_saving_data_version;
  if (db_data_ptr->db_saved_version < db_data_ptr->current_saving_dirty_version) {
    db_data_ptr->db_saved_version = db_data_ptr->current_saving_dirty_version;
  }
  if (db_data_ptr->db_data_version > 0) {
    slot_data.need_cleanup = true;
  }

  FWLOGINFO("slot {}:{}({}) save {} to db success, order count: {}, slice count: {}, version: {}, dirty version: {}",
            slot_data.area_code, slot_data.slot_id, reinterpret_cast<const void*>(&slot_data), order_type_log_str,
            db_data_ptr->current_saving_meta_size, slice_count, db_data_ptr->db_data_version,
            db_data_ptr->current_saving_dirty_version);

  // 清空临时的Dump缓存
  process_slot_order_type_db_data_cleanup(*db_data_ptr, true, true, true);
  RPC_RETURN_CODE(0);
}

rpc::result_code_type::value_type global_order_manager::process_slot_save_product_sale_stat(
    rpc::context&, slot_data_set_type& slot_data,
    ::google::protobuf::RepeatedPtrField<atfw::trade::table_trade_product_metric_blob_data>& out_list) {
  for (auto& pair : slot_data.local_slot_product_price_stat_index) {
    auto mute_product_stat = out_list.Add();
    auto mute_stat_detail = mute_product_stat->mutable_stats_info();

    protobuf_copy_message(*mute_product_stat->mutable_product_key(), pair.first);
    protobuf_copy_message(*mute_stat_detail, pair.second);

    // product require data stat
    auto it_find = slot_data.local_slot_product_stat_by_data_require_index.find(pair.first);
    if (it_find == slot_data.local_slot_product_stat_by_data_require_index.end()) continue;

    auto& require_datat_by_order_type_map = it_find->second;
    for (auto& order_pair : require_datat_by_order_type_map) {
      auto& out_stat_summary = (*mute_stat_detail->mutable_local_deal_summary())[order_pair.first];
      for (auto& require_data : order_pair.second) {
        auto mute_require_data = out_stat_summary.add_data_require_list();
        protobuf_copy_message(*mute_require_data, require_data.second);
      }
    }
  }

  return 0;
}

rpc::result_code_type global_order_manager::process_slot_save_purchase(
    rpc::context& ctx, atfw::util::memory::strong_rc_ptr<slot_data_group_type>, slot_data_set_type& slot_data) {
  return global_order_manager::me()->process_slot_save_internal(ctx, slot_data,
                                                                atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder);
}

rpc::result_code_type global_order_manager::process_slot_save_sales(
    rpc::context& ctx, atfw::util::memory::strong_rc_ptr<slot_data_group_type>, slot_data_set_type& slot_data) {
  return global_order_manager::me()->process_slot_save_internal(ctx, slot_data,
                                                                atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
}

rpc::result_code_type global_order_manager::process_slot_save_auction(
    rpc::context& ctx, atfw::util::memory::strong_rc_ptr<slot_data_group_type>, slot_data_set_type& slot_data) {
  return global_order_manager::me()->process_slot_save_internal(ctx, slot_data,
                                                                atfw::trade::DTradeOrderTicketMeta::kAuctionOrder);
}

rpc::result_code_type global_order_manager::process_slot_save_internal(rpc::context& ctx, slot_data_set_type& slot_data,
                                                                       int32_t order_type) {
  // slot存储
  auto ret = RPC_AWAIT_CODE_RESULT(process_slot_save_by_type_internal(ctx, slot_data, order_type));
  if (ret < 0) {
    RPC_RETURN_CODE(ret);
  }

  process_slot_order_type_move_out(ctx, slot_data, order_type);
  RPC_RETURN_CODE(0);
}

void global_order_manager::on_slot_meta_order_type_loaded(rpc::context& /*ctx*/, slot_data_set_type& slot_data,
                                                          int32_t order_type) {
  uint64_t local_server_id = logic_config::me()->get_local_server_id();
  //! FIXME(owentou): 临时触发更新商品缓存，后面要改成index服务来心跳确认
  for (auto& market_group_cfg : excel::get_ExcelTradeCommodity_all_of_market_id()) {
    if (market_group_cfg.second->empty()) {
      continue;
    }

    bool market_order_type_checked = false;

    for (auto& commodify_cfg : *market_group_cfg.second) {
      if (!commodify_cfg) {
        continue;
      }

      switch (order_type) {
        case atfw::trade::DTradeOrderTicketMeta::kAuctionOrder: {
          if (!market_order_type_checked) {
            auto market_cfg = excel::get_ExcelTradeMarket_by_id(commodify_cfg->market_id());
            if (!market_cfg) {
              break;
            }
            if (market_cfg->market_type() != PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_AUCTION) {
              break;
            }
            auto order_type_service_node =
                atfw::trade_api::get_server_node_of_auction_slot(slot_data.area_code, slot_data.slot_id);
            if (!order_type_service_node || local_server_id != order_type_service_node->get_discovery_info().id()) {
              break;
            }

            market_order_type_checked = true;
          }

          atfw::trade::DTradeMarketProductKey product_key;
          product_key.set_area_code(slot_data.area_code);
          product_key.set_trade_market_id(commodify_cfg->market_id());
          product_key.set_trade_product_id(commodify_cfg->id());
          size_t slot_count = atfw::trade_api::get_auction_slot_count(product_key);
          for (size_t i = 0; i < slot_count; ++i) {
            if (slot_data.slot_id == atfw::trade_api::get_auction_slot_id(product_key, i)) {
              make_product_stat_sync_dirty(
                  slot_data,
                  {static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kAuctionOrder), false, product_key});
              break;
            }
          }
          break;
        }
        case atfw::trade::DTradeOrderTicketMeta::kSalesOrder: {
          if (!market_order_type_checked) {
            auto market_cfg = excel::get_ExcelTradeMarket_by_id(commodify_cfg->market_id());
            if (!market_cfg) {
              break;
            }
            if (market_cfg->market_type() == PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_AUCTION) {
              break;
            }
            auto order_type_service_node =
                atfw::trade_api::get_server_node_of_sales_slot(slot_data.area_code, slot_data.slot_id);
            if (!order_type_service_node || local_server_id != order_type_service_node->get_discovery_info().id()) {
              break;
            }

            market_order_type_checked = true;
          }

          atfw::trade::DTradeMarketProductKey product_key;
          product_key.set_area_code(slot_data.area_code);
          product_key.set_trade_market_id(commodify_cfg->market_id());
          product_key.set_trade_product_id(commodify_cfg->id());
          size_t slot_count = atfw::trade_api::get_sales_slot_count(product_key);
          for (size_t i = 0; i < slot_count; ++i) {
            if (slot_data.slot_id == atfw::trade_api::get_sales_slot_id(product_key, i)) {
              make_product_stat_sync_dirty(
                  slot_data,
                  {static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kSalesOrder), false, product_key});
              break;
            }
          }
          break;
        }
        case atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder: {
          if (!market_order_type_checked) {
            auto market_cfg = excel::get_ExcelTradeMarket_by_id(commodify_cfg->market_id());
            if (!market_cfg) {
              break;
            }
            if (market_cfg->market_type() == PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_AUCTION) {
              break;
            }
            auto order_type_service_node =
                atfw::trade_api::get_server_node_of_purchase_slot(slot_data.area_code, slot_data.slot_id);
            if (!order_type_service_node || local_server_id != order_type_service_node->get_discovery_info().id()) {
              break;
            }

            market_order_type_checked = true;
          }

          atfw::trade::DTradeMarketProductKey product_key;
          product_key.set_area_code(slot_data.area_code);
          product_key.set_trade_market_id(commodify_cfg->market_id());
          product_key.set_trade_product_id(commodify_cfg->id());
          size_t slot_count = atfw::trade_api::get_purchase_slot_count(product_key);
          for (size_t i = 0; i < slot_count; ++i) {
            if (slot_data.slot_id == atfw::trade_api::get_purchase_slot_id(product_key, i)) {
              make_product_stat_sync_dirty(
                  slot_data,
                  {static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder), false, product_key});
              break;
            }
          }
          break;
        }
        default:
          break;
      }

      if (!market_order_type_checked) {
        break;
      }
    }
  }
}

void global_order_manager::on_slot_order_type_move_out(rpc::context& /*ctx*/, slot_data_set_type& slot_data,
                                                       int32_t order_type) {
  // 所有订单强制执行一次定时器，保证所有订单都进入快速保存
  do {
    auto iter = slot_data.slot_order_ticket_type_id_index.find(order_type);
    if (iter == slot_data.slot_order_ticket_type_id_index.end()) {
      break;
    }

    for (auto& order : iter->second.id_index) {
      if (order.second) {
        slot_data.slot_order_ticket_force_process_timer.push_back(order.second);
      }
    }
  } while (false);

  // Slot也要进入快速保存
  auto now = atfw::util::time::time_utility::now();
  if (slot_data.move_out_save_timepoint <= now) {
    reset_slot_move_out_save_timepoint(slot_data, closing_);

    auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();
    if (closing_) {
      if (slot_data.next_save_retry_timepoint >=
          now + convert_to_system_clock_duration(order_server_cfg.slot_save_db_stop_retry_interval_base()) +
              convert_to_system_clock_duration(order_server_cfg.slot_save_db_stop_retry_interval_random())) {
        slot_data.next_save_retry_timepoint =
            now + random_duration(order_server_cfg.slot_save_db_stop_retry_interval_base(),
                                  order_server_cfg.slot_save_db_stop_retry_interval_random(),
                                  std::chrono::milliseconds{200});
      }
    }
  }
}

void global_order_manager::process_slot_order_type_move_out(rpc::context& /*ctx*/, slot_data_set_type& slot_data,
                                                            int32_t order_type) {
  gsl::string_view order_type_log_str;
  slot_data_order_type_db_data* db_data_ptr = nullptr;
  std::tie(order_type_log_str, db_data_ptr) = get_slot_order_type_db_data(slot_data, order_type);
  if (nullptr == db_data_ptr) {
    FWLOGERROR("slot {}:{} wrong order_type {}", slot_data.area_code, slot_data.slot_id, order_type);
    return;
  }
  if (could_slot_local_order_type_writable(*db_data_ptr)) {
    return;
  }

  // slot迁出
  bool is_out = db_data_ptr->service_instance_id != logic_config::me()->get_local_server_id();
  if (is_out && db_data_ptr->db_data_version > 0) {
    // 通知新service 已让出slot
    add_slot_transfer_sync_data(slot_data, order_type);
  }

  db_data_ptr->db_data_version = 0;
  db_data_ptr->writable_timepoint = std::chrono::system_clock::from_time_t(0);
  // 清空临时的Dump缓存
  process_slot_order_type_db_data_cleanup(*db_data_ptr, is_out, true, true);

  if (is_slot_removable(slot_data)) {
    // 如果io_task在运行，则后续会再执行清理，这里可以跳过
    if (task_type_trait::empty(slot_data.io_task) || task_type_trait::is_exiting(slot_data.io_task)) {
      process_slot_data_cleanup(slot_data);
    }
  }
  return;
}

void global_order_manager::process_slot_data_cleanup(slot_data_set_type& slot_data) {
  if (!is_slot_removable(slot_data)) {
    FWLOGDEBUG("slot {}:{} still have data, we will cleanup it when all data saved.", slot_data.area_code,
               slot_data.slot_id);
    return;
  }

  uint64_t local_server_id = logic_config::me()->get_local_server_id();

  if (!slot_data.need_cleanup) {
    // 清理缓存
    process_slot_order_type_db_data_cleanup(slot_data.purchase_db_data,
                                            slot_data.purchase_db_data.service_instance_id != local_server_id,
                                            slot_data.purchase_db_data.db_data_version == 0, true);
    process_slot_order_type_db_data_cleanup(slot_data.sales_db_data,
                                            slot_data.sales_db_data.service_instance_id != local_server_id,
                                            slot_data.sales_db_data.db_data_version == 0, true);
    process_slot_order_type_db_data_cleanup(slot_data.auction_db_data,
                                            slot_data.auction_db_data.service_instance_id != local_server_id,
                                            slot_data.auction_db_data.db_data_version == 0, true);

    return;
  }

  slot_data.need_cleanup = false;
  FWLOGINFO("slot {}:{} cleanup.", slot_data.area_code, slot_data.slot_id);
  for (auto& order_type_set : slot_data.slot_order_ticket_type_id_index) {
    if (!order_type_set.second.id_index.empty()) {
      for (auto& recycle_id : order_type_set.second.id_index) {
        if (recycle_id.second) {
          FWLOGWARNING("{} cleanup leak from slot_order_ticket_type_id_index", *recycle_id.second,
                       recycle_id.second->is_io_task_running() ? "yes" : "no", recycle_id.second.use_count());
        }
      }
      order_type_set.second.id_index.clear();
    }

    order_type_set.second.product_index.clear();
  }

  for (auto& recycle_id : slot_data.slot_order_ticket_recycle_id_index) {
#ifdef PROJECT_TRADE_DEBUG_TRACE_ORDER
    if (recycle_id.second.second) {
      FWLOGINFO("{} cleanup from recycle bin, has io task: {}, shared_ptr.count: {}", *recycle_id.second.second,
                recycle_id.second.second->is_io_task_running() ? "yes" : "no", recycle_id.second.second.use_count());
    }
#else
    if (recycle_id.second.second) {
      FWLOGDEBUG("{} cleanup from recycle bin, has io task: {}, shared_ptr.count: {}", *recycle_id.second.second,
                 recycle_id.second.second->is_io_task_running() ? "yes" : "no", recycle_id.second.second.use_count());
    }
#endif
  }

  // 清理剩余订单数据
  slot_data.slot_order_type_ticket_price_index.clear();
  slot_data.slot_order_ticket_timer.clear();
  slot_data.slot_order_ticket_force_process_timer.clear();
  slot_data.slot_order_ticket_recycle_id_index.clear();
  slot_data.slot_order_ticket_recycle_timeout_index.clear();
  slot_data.slot_price_mode_price_index.clear();
  // 清理sp统计缓存数据
  slot_data.local_slot_product_price_stat_index.clear();
  slot_data.local_slot_product_stat_by_data_require_index.clear();
  slot_data.local_slot_product_onsale_ticket_index.clear();

  // 保护性再删除一次全订单
  order_ticket_id_map_type slot_order_ticket_id_index = slot_data.slot_order_ticket_id_index;
  for (auto& leak_order : slot_order_ticket_id_index) {
    if (!leak_order.second) {
      continue;
    }
    FWLOGWARNING("{} cleanup(maybe leak) when clean slot", *leak_order.second);
  }

  // 清理缓存
  process_slot_order_type_db_data_cleanup(slot_data.purchase_db_data, true, true, true);
  process_slot_order_type_db_data_cleanup(slot_data.sales_db_data, true, true, true);
  process_slot_order_type_db_data_cleanup(slot_data.auction_db_data, true, true, true);
}

void global_order_manager::process_slot_order_type_db_data_cleanup(slot_data_order_type_db_data& order_type_db_data,
                                                                   bool clear_load, bool clear_save,
                                                                   bool clear_move_out) {
  if (clear_move_out) {
    order_type_db_data.moving_out_cache.clear();
  }

  if (clear_save) {
    order_type_db_data.current_saving_dirty_version = 0;
    order_type_db_data.current_saving_meta_size = 0;
    order_type_db_data.current_saving_slot_slices.reset();
    order_type_db_data.current_saving_data_version = 0;
  }

  if (clear_load) {
    order_type_db_data.current_loading_slice_index = 0;
    order_type_db_data.current_loading_data_version = 0;
    order_type_db_data.current_loading_slot_slices.reset();
  }
}

void global_order_manager::reset_slot_save_retry_timeout(slot_data_set_type& slot_data, bool closing_mode) {
  auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();

  if (closing_mode) {
    slot_data.next_save_retry_timepoint =
        atfw::util::time::time_utility::now() +
        random_duration(order_server_cfg.slot_save_db_stop_retry_interval_base(),
                        order_server_cfg.slot_save_db_stop_retry_interval_random(), std::chrono::milliseconds{200});
    return;
  }

  std::chrono::system_clock::duration slot_save_db_retry_interval_unit =
      random_duration(order_server_cfg.slot_save_db_retry_interval_unit(),
                      order_server_cfg.slot_save_db_retry_interval_random(), std::chrono::seconds{1});

  std::chrono::system_clock::duration slot_save_db_retry_interval_max =
      std::chrono::duration_cast<std::chrono::system_clock::duration>(
          std::chrono::seconds{order_server_cfg.slot_save_db_retry_interval_max().seconds()} +
          std::chrono::nanoseconds{order_server_cfg.slot_save_db_retry_interval_max().nanos()});
  if (slot_save_db_retry_interval_max < std::chrono::seconds{1}) {
    slot_save_db_retry_interval_max =
        std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds{30});
  }

  std::chrono::system_clock::duration slot_save_db_retry_interval = slot_save_db_retry_interval_unit;
  slot_save_db_retry_interval *= slot_data.db_operation_continue_error_count;
  if (slot_save_db_retry_interval > slot_save_db_retry_interval_max) {
    slot_data.next_save_retry_timepoint = atfw::util::time::time_utility::now() + slot_save_db_retry_interval_max;
  } else if (slot_data.db_operation_continue_error_count < 1) {
    slot_data.next_save_retry_timepoint = atfw::util::time::time_utility::now() + slot_save_db_retry_interval_unit;
  } else {
    slot_data.next_save_retry_timepoint = atfw::util::time::time_utility::now() + slot_save_db_retry_interval;
  }
}

void global_order_manager::process_slot_save(rpc::context& ctx,
                                             atfw::util::memory::strong_rc_ptr<slot_data_group_type> lifetime,
                                             slot_data_set_type& slot_data, bool save_purchase, bool save_sales,
                                             bool save_auction) {
  FWLOGINFO("slot {}:{}({}) start to save. purchase: {}, sales: {}, auction: {}", slot_data.area_code,
            slot_data.slot_id, reinterpret_cast<const void*>(&slot_data), save_purchase ? "yes" : "no",
            save_sales ? "yes" : "no", save_auction ? "yes" : "no");

  auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();

  auto task_timeout = convert_to_system_clock_duration(order_server_cfg.slot_io_task_timeout());
  if (task_timeout < std::chrono::seconds{1}) {
    task_timeout = std::chrono::seconds{16};
  }

  slot_data_set_type* slot_ptr = &slot_data;
  auto invoke_result = rpc::async_invoke(
      ctx, "global_order_manager.process_slot_save",
      [lifetime, save_purchase, save_sales, save_auction, slot_ptr](rpc::context& child_ctx) -> rpc::result_code_type {
        rpc::result_code_type::value_type ret = 0;

        {
          auto reset_task = gsl::finally([&]() {
            if (task_type_trait::get_task_id(slot_ptr->io_task) == child_ctx.get_task_context().task_id) {
              task_type_trait::reset_task(slot_ptr->io_task);
            }
          });

          if (save_purchase) {
            if (global_order_manager::is_slot_order_type_dirty(slot_ptr->purchase_db_data)) {
              auto res = RPC_AWAIT_CODE_RESULT(process_slot_save_purchase(child_ctx, lifetime, *slot_ptr));
              if (res < 0) {
                ret = res;
              }
            } else {
              FWLOGWARNING(
                  "slot {}:{} not dirty.skip purchase save, should be detected before process slot save, dirty "
                  "verion:{}, saved version: {}",
                  slot_ptr->area_code, slot_ptr->slot_id, slot_ptr->purchase_db_data.db_dirty_version,
                  slot_ptr->purchase_db_data.db_saved_version);
            }
          }

          if (ret >= 0 && save_sales) {
            if (global_order_manager::is_slot_order_type_dirty(slot_ptr->sales_db_data)) {
              auto res = RPC_AWAIT_CODE_RESULT(process_slot_save_sales(child_ctx, lifetime, *slot_ptr));
              if (res < 0) {
                ret = res;
              }
            } else {
              FWLOGWARNING(
                  "slot {}:{} not dirty.skip sales save, should be detected before process slot save, dirty "
                  "verion:{}, saved version: {}",
                  slot_ptr->area_code, slot_ptr->slot_id, slot_ptr->sales_db_data.db_dirty_version,
                  slot_ptr->sales_db_data.db_saved_version);
            }
          }

          if (ret >= 0 && save_auction) {
            if (global_order_manager::is_slot_order_type_dirty(slot_ptr->auction_db_data)) {
              auto res = RPC_AWAIT_CODE_RESULT(process_slot_save_auction(child_ctx, lifetime, *slot_ptr));
              if (res < 0) {
                ret = res;
              }
            } else {
              FWLOGWARNING(
                  "slot {}:{} not dirty.skip auction save, should be detected before process slot save, dirty "
                  "verion:{}, saved version: {}",
                  slot_ptr->area_code, slot_ptr->slot_id, slot_ptr->auction_db_data.db_dirty_version,
                  slot_ptr->auction_db_data.db_saved_version);
            }
          }

          if (ret < 0) {
            reset_slot_save_retry_timeout(*slot_ptr, global_order_manager::me()->closing_);
          }
        }

        // 重置定时器
        if (!global_order_manager::is_instance_destroyed()) {
          global_order_manager::me()->schedule_slot_timer(lifetime, *slot_ptr);
        }

        RPC_RETURN_CODE(ret);
      },
      task_timeout);

  if (invoke_result.is_error()) {
    if (*invoke_result.get_error() == PROJECT_NAMESPACE_ID::err::EN_ORDER_SLOT_MOVE_OUT_SAVE_WAIT) {
      slot_data.move_out_save_timepoint = atfw::util::time::time_utility::now() + std::chrono::seconds{1};
    } else {
      FWLOGERROR("slot {}:{}({}) start save to DB failed, res: {}({})", slot_data.area_code, slot_data.slot_id,
                 reinterpret_cast<const void*>(&slot_data), *invoke_result.get_error(),
                 protobuf_mini_dumper_get_error_msg(*invoke_result.get_error()));

      if (closing_) {
        slot_data.next_save_timepoint =
            atfw::util::time::time_utility::now() +
            random_duration(order_server_cfg.slot_save_db_stop_retry_interval_base(),
                            order_server_cfg.slot_save_db_stop_retry_interval_random(), std::chrono::milliseconds{200});
        slot_data.next_save_retry_timepoint =
            atfw::util::time::time_utility::now() +
            random_duration(order_server_cfg.slot_save_db_stop_retry_interval_base(),
                            order_server_cfg.slot_save_db_stop_retry_interval_random(), std::chrono::milliseconds{200});
      } else {
        slot_data.next_save_timepoint =
            atfw::util::time::time_utility::now() +
            random_duration(order_server_cfg.slot_save_db_quick_retry_save_interval(),
                            order_server_cfg.slot_save_db_quick_retry_save_interval_random(), std::chrono::minutes{1});

        slot_data.next_save_retry_timepoint =
            atfw::util::time::time_utility::now() +
            random_duration(order_server_cfg.slot_save_db_quick_retry_interval_base(),
                            order_server_cfg.slot_save_db_quick_retry_interval_random(), std::chrono::seconds{4});
      }
    }
    return;
  }

  if (invoke_result.is_success() && !task_type_trait::is_exiting(*invoke_result.get_success())) {
    slot_data.io_task = *invoke_result.get_success();
  }
}

gsl::string_view global_order_manager::mark_order_ticket_slot_order_type_dirty(
    rpc::context& ctx, int32_t area_code, int32_t slot_id, atfw::trade::DTradeOrderTicketMeta::TypeCase order_type,
    bool debug_order_ticket_dirty) {
  if (slot_id <= 0 || slot_id > atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE) {
    return "slot id invalid";
  }

  if (!is_valid_area_code(area_code)) {
    return "area code invalid";
  }

  atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
  slot_data_set_type* slot_data = nullptr;
  auto res = mutable_slot_data(ctx, area_code, slot_id, false, slot_group, slot_data);
  if (res >= 0 && nullptr == slot_data) {
    return "can not mutable slot data";
  }
  if (!slot_group || !slot_data) {
    return "can not mutable slot group";
  }
  if (res < 0) {
    return "can not mutable slot data";
  }

  slot_data_order_type_db_data* db_data_ptr = nullptr;
  switch (order_type) {
    case atfw::trade::DTradeOrderTicketMeta::kSalesOrder:
      if (!is_slot_local_sales_slot_writable(*slot_data)) {
        return "slot sales not writable";
      }
      db_data_ptr = &slot_data->sales_db_data;
      break;
    case atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder:
      if (!is_slot_local_purchase_slot_writable(*slot_data)) {
        return "slot purchase not writable";
      }
      db_data_ptr = &slot_data->purchase_db_data;
      break;
    case atfw::trade::DTradeOrderTicketMeta::kAuctionOrder:
      if (!is_slot_local_auction_slot_writable(*slot_data)) {
        return "slot auction not writable";
      }
      db_data_ptr = &slot_data->auction_db_data;
      break;
    default:
      return "unknown slot order type";
  }

  mark_slot_order_type_dirty(*db_data_ptr);

  do {
    if (!debug_order_ticket_dirty) {
      break;
    }

    auto iter = slot_data->slot_order_ticket_type_id_index.find(static_cast<int32_t>(order_type));
    if (iter == slot_data->slot_order_ticket_type_id_index.end()) {
      break;
    }
    for (auto& order : iter->second.id_index) {
      if (order.second && order.second->is_writeable()) {
        order.second->debug_make_db_dirty();
      }
    }
  } while (false);

  return "success";
}

bool global_order_manager::has_slot_order_type_ticket(slot_data_set_type& slot_data, int32_t order_type) noexcept {
  gsl::string_view order_type_log_str;
  slot_data_order_type_db_data* db_data_ptr = nullptr;
  std::tie(order_type_log_str, db_data_ptr) = get_slot_order_type_db_data(slot_data, order_type);
  if (nullptr == db_data_ptr) {
    FWLOGERROR("slot {}:{} wrong order_type {}", slot_data.area_code, slot_data.slot_id, order_type);
    return false;
  }

  auto iter = slot_data.slot_order_ticket_type_id_index.find(order_type);
  if (iter == slot_data.slot_order_ticket_type_id_index.end()) {
    return false;
  }

  return !iter->second.id_index.empty();
}

bool global_order_manager::is_slot_order_type_dirty(slot_data_order_type_db_data& order_type_db_data) noexcept {
  return order_type_db_data.db_dirty_version > order_type_db_data.db_saved_version;
}

void global_order_manager::mark_slot_order_type_dirty(slot_data_set_type& slot_data, int32_t order_type) noexcept {
  gsl::string_view order_type_log_str;
  slot_data_order_type_db_data* db_data_ptr = nullptr;
  std::tie(order_type_log_str, db_data_ptr) = get_slot_order_type_db_data(slot_data, order_type);
  if (nullptr == db_data_ptr) {
    FWLOGERROR("slot {}:{} wrong order_type {}", slot_data.area_code, slot_data.slot_id, order_type);
    return;
  }

  if (!is_slot_local_order_type_writable(*db_data_ptr)) {
    return;
  }

  mark_slot_order_type_dirty(*db_data_ptr);
}

void global_order_manager::mark_slot_order_type_dirty(slot_data_order_type_db_data& order_type_db_data) noexcept {
  if (order_type_db_data.db_data_version == 0) {
    return;
  }

  ++order_type_db_data.db_dirty_version;
}

bool global_order_manager::is_slot_order_type_empty(slot_data_set_type& slot_data, int32_t order_type) {
  auto order_type_int = static_cast<int32_t>(order_type);
  if (slot_data.slot_order_ticket_type_id_index.find(order_type_int) ==
      slot_data.slot_order_ticket_type_id_index.end()) {
    return true;
  }

  return slot_data.slot_order_ticket_type_id_index[order_type_int].id_index.empty();
}

void global_order_manager::process_slot_leak_checking(
    rpc::context& ctx, const atfw::util::memory::strong_rc_ptr<slot_data_group_type>& lifetime,
    slot_data_set_type& slot_data) {
  if (!is_slot_removable(slot_data)) {
    // Checking timer or io task
    do {
      if (!task_type_trait::empty(slot_data.io_task)) {
        if (task_type_trait::is_exiting(slot_data.io_task)) {
          task_type_trait::reset_task(slot_data.io_task);
        }
      }

      if (!task_type_trait::empty(slot_data.io_task)) {
        break;
      }

      // 有待执行的定时器回调则忽略
      if (slot_data.has_pending_timer_action) {
        break;
      }

      auto old_timer = slot_data.timer_handle.lock();
      if (!old_timer) {
        time_t ticks = next_slot_timer_tick(slot_data).first;
        if (ticks > 0) {
          insert_slot_timer(lifetime, slot_data);
          FWLOGERROR("slot {}:{}({}) loss timer but should have one.", slot_data.area_code, slot_data.slot_id,
                     reinterpret_cast<const void*>(&slot_data));
        }
      }
    } while (false);
  }

  // 检查交易单漏移入回收队列，超时转自动结束
  {
    time_t now_sec = atfw::util::time::time_utility::get_now();
    auto now = atfw::util::time::time_utility::now();
    time_t time_tolerate = logic_config::me()->get_const_settings().time_tolerate();

    auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();
    std::chrono::system_clock::duration create_protect_interval =
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::seconds{order_server_cfg.slot_move_in_writable_protect().seconds()} +
            std::chrono::nanoseconds{order_server_cfg.slot_move_in_writable_protect().nanos()});

    create_protect_interval += std::chrono::duration_cast<std::chrono::system_clock::duration>(
        std::chrono::seconds{order_server_cfg.slot_load_db_retry_interval_unit().seconds()} +
        std::chrono::nanoseconds{order_server_cfg.slot_load_db_retry_interval_unit().nanos()});

    create_protect_interval += std::chrono::duration_cast<std::chrono::system_clock::duration>(
        std::chrono::seconds{order_server_cfg.slot_load_db_retry_interval_random().seconds()} +
        std::chrono::nanoseconds{order_server_cfg.slot_load_db_retry_interval_random().nanos()});

    create_protect_interval +=
        std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds{time_tolerate});

    std::list<atfw::util::memory::strong_rc_ptr<order_ticket>> leak_order_tickets;
    for (auto& order_ticket_ptr : slot_data.slot_order_ticket_id_index) {
      if (!order_ticket_ptr.second) {
        continue;
      }

      if ((order_ticket_ptr.second->is_final_finished() &&
           order_ticket_ptr.second->get_final_finished_timepoint() + std::chrono::seconds{time_tolerate} <
               atfw::util::time::time_utility::now()) ||
          (order_ticket_ptr.second->get_expire_timepoint().first + time_tolerate < now_sec &&
           // 正在处于拉取状态的订单容忍一次重试时间
           order_ticket_ptr.second->get_memory_created_timepoint() + create_protect_interval < now)) {
        leak_order_tickets.push_back(order_ticket_ptr.second);
      }
    }

    for (auto& leak_order_ticket : leak_order_tickets) {
      FWLOGWARNING("{} leak, we will try to recycle it", *leak_order_ticket);
      // 如果可写需要通过定时器接口先设置保存
      if (leak_order_ticket->is_writeable()) {
        setup_order_ticket_timer_and_price_index(ctx, leak_order_ticket, false);
      } else {
        process_recycle_order_ticket(ctx, leak_order_ticket);
      };
    }
  }

  // 检查交易单类型索引
  {
    std::vector<std::pair<atfw::util::memory::strong_rc_ptr<order_ticket>, std::string>>
        leak_order_type_id_product_index_orders;
    size_t type_id_count = 0;
    for (auto& type_id_index : slot_data.slot_order_ticket_type_id_index) {
      size_t current_id_count = static_cast<size_t>(type_id_index.second.id_index.size());
      size_t current_type_product_count = 0;
      for (auto& type_product_index : type_id_index.second.product_index) {
        current_type_product_count += static_cast<size_t>(type_product_index.second.size());
      }

      if (current_id_count != current_type_product_count) {
        FWLOGWARNING(
            "trade type product mismatch leak(type={}, id count={}, sum of product count={}), we will try to "
            "remove "
            "invalid index",
            type_id_index.first, current_id_count, current_type_product_count);

        std::vector<int64_t> invalid_ids;
        std::vector<std::pair<atfw::trade::DTradeMarketProductKey, int64_t>> invalid_product_keys;

        // 交叉对比商品索引
        for (auto& order_ticket_pair : type_id_index.second.id_index) {
          if (!order_ticket_pair.second) {
            invalid_ids.push_back(order_ticket_pair.first);
            continue;
          }

          auto product_iter = type_id_index.second.product_index.find(order_ticket_pair.second->get_product_key());
          if (product_iter == type_id_index.second.product_index.end()) {
            invalid_ids.push_back(order_ticket_pair.first);
            leak_order_type_id_product_index_orders.push_back(
                std::make_pair(order_ticket_pair.second, "TypeIdIndex_NotIn_ProductIndex"));
          } else if (product_iter->second.end() == product_iter->second.find(order_ticket_pair.first)) {
            invalid_ids.push_back(order_ticket_pair.first);
            leak_order_type_id_product_index_orders.push_back(
                std::make_pair(order_ticket_pair.second, "TypeIdIndex_NotIn_ProductIndex"));
          }
        }

        for (auto& product_pair : type_id_index.second.product_index) {
          for (auto& order_ticket_pair : product_pair.second) {
            if (type_id_index.second.id_index.find(order_ticket_pair.first) == type_id_index.second.id_index.end()) {
              invalid_product_keys.push_back({product_pair.first, order_ticket_pair.first});
              leak_order_type_id_product_index_orders.push_back(
                  std::make_pair(order_ticket_pair.second, "ProductIndex_NotIn_TypeIdIndex"));
            }
          }
        }

        // 清理错误数据
        for (auto& order_ticket_id : invalid_ids) {
          FWLOGWARNING("trade type product mismatch leak(type={}), we will try to remove invalid id_index {}",
                       type_id_index.first, order_ticket_id);
          type_id_index.second.id_index.erase(order_ticket_id);
        }
        for (auto& product_key : invalid_product_keys) {
          FWLOGWARNING(
              "trade type product mismatch leak(type={}), we will try to remove invalid product_index {},{},{} "
              "order_ticket_id {}",
              type_id_index.first, product_key.first.area_code(), product_key.first.trade_market_id(),
              product_key.first.trade_product_id(), product_key.second);
          auto iter_product = type_id_index.second.product_index.find(product_key.first);
          if (iter_product == type_id_index.second.product_index.end()) {
            continue;
          }
          iter_product->second.erase(product_key.second);
          if (iter_product->second.empty()) {
            type_id_index.second.product_index.erase(iter_product);
          }
        }

        current_id_count = static_cast<size_t>(type_id_index.second.id_index.size());
      }

      type_id_count += current_id_count;
    }

    if (type_id_count != static_cast<size_t>(slot_data.slot_order_ticket_id_index.size())) {
      FWLOGWARNING("trade {} mismatch leak, we will try to remove invalid index", "sum(type id)");
      std::vector<std::pair<int32_t, int64_t>> invalid_ids;
      std::vector<std::pair<int32_t, std::pair<atfw::trade::DTradeMarketProductKey, int64_t>>> invalid_product_keys;
      for (auto& type_id_index : slot_data.slot_order_ticket_type_id_index) {
        for (auto& order_ticket_pair : type_id_index.second.id_index) {
          if (!order_ticket_pair.second) {
            invalid_ids.push_back({type_id_index.first, order_ticket_pair.first});
            continue;
          }

          if (slot_data.slot_order_ticket_id_index.end() ==
              slot_data.slot_order_ticket_id_index.find(order_ticket_pair.first)) {
            invalid_ids.push_back({type_id_index.first, order_ticket_pair.first});
            invalid_product_keys.push_back(
                {type_id_index.first, {order_ticket_pair.second->get_product_key(), order_ticket_pair.first}});
            leak_order_type_id_product_index_orders.push_back(
                std::make_pair(order_ticket_pair.second, "TypeIdIndex_NotIn_TicketIdIndex"));
          }
        }
      }

      // 清理错误数据
      for (auto& order_ticket_id : invalid_ids) {
        FWLOGWARNING("trade type product mismatch leak(type={}), we will try to remove invalid id_index {}",
                     order_ticket_id.first, order_ticket_id.second);
        auto type_iter = slot_data.slot_order_ticket_type_id_index.find(order_ticket_id.first);
        if (type_iter == slot_data.slot_order_ticket_type_id_index.end()) {
          continue;
        }
        type_iter->second.id_index.erase(order_ticket_id.second);
      }

      for (auto& product_key : invalid_product_keys) {
        FWLOGWARNING(
            "trade type product mismatch leak(type={}), we will try to remove invalid product_index {},{},{} "
            "order_ticket_id {}",
            product_key.first, product_key.second.first.area_code(), product_key.second.first.trade_market_id(),
            product_key.second.first.trade_product_id(), product_key.second.second);
        auto type_iter = slot_data.slot_order_ticket_type_id_index.find(product_key.first);
        if (type_iter == slot_data.slot_order_ticket_type_id_index.end()) {
          continue;
        }

        auto iter_product = type_iter->second.product_index.find(product_key.second.first);
        if (iter_product == type_iter->second.product_index.end()) {
          continue;
        }
        iter_product->second.erase(product_key.second.second);
        if (iter_product->second.empty()) {
          type_iter->second.product_index.erase(iter_product);
        }
      }
    }
    for (auto& leak_index_order : leak_order_type_id_product_index_orders) {
      send_order_type_id_product_index_leak_oss_log(ctx, leak_index_order);
    }
  }

  // 检查Move out缓存泄露,
  {
    auto local_server_id = logic_config::me()->get_local_server_id();
    slot_data_order_type_db_data* order_type_db_data[] = {&slot_data.purchase_db_data, &slot_data.sales_db_data,
                                                          &slot_data.auction_db_data};
    for (auto& db_data_ptr : order_type_db_data) {
      bool clear_move_out = false;
      // 正在迁出是允许临时Move out缓存的
      if (!(db_data_ptr->db_data_version > 0 && local_server_id != db_data_ptr->service_instance_id)) {
        clear_move_out = !db_data_ptr->moving_out_cache.empty();
      }

      bool clear_loading = false;
      bool clear_saving = false;

      // 有IO任务则忽略。可能正在move in或move out
      if (!task_type_trait::empty(slot_data.io_task) && !task_type_trait::is_exiting(slot_data.io_task)) {
        clear_loading = (local_server_id != db_data_ptr->service_instance_id || db_data_ptr->db_data_version > 0) &&
                        !!db_data_ptr->current_loading_slot_slices;
        clear_saving = local_server_id != db_data_ptr->service_instance_id && db_data_ptr->db_data_version <= 0 &&
                       !!db_data_ptr->current_saving_dirty_version;
      }

      if (clear_loading || clear_saving || clear_move_out) {
        FWLOGWARNING("slot {}:{} moving_out_cache leak", slot_data.area_code, slot_data.slot_id);
        process_slot_order_type_db_data_cleanup(*db_data_ptr, clear_loading, clear_saving, clear_move_out);
      }
    }
  }
}

bool global_order_manager::is_slot_order_type_running(slot_data_set_type& slot_data, int32_t order_type) {
  // 判断slot是否running
  bool is_slot_running = false;
  switch (order_type) {
    case atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder:
      is_slot_running = is_slot_local_purchase_slot_running(slot_data);
      break;
    case atfw::trade::DTradeOrderTicketMeta::kSalesOrder:
      is_slot_running = is_slot_local_sales_slot_running(slot_data);
      break;
    case atfw::trade::DTradeOrderTicketMeta::kAuctionOrder:
      is_slot_running = is_slot_local_auction_slot_running(slot_data);
      break;
    default:
      FWLOGERROR("wrong order_type {}", order_type);
  }
  return is_slot_running;
}

void global_order_manager::process_slot_data_set_leak_checking(rpc::context& ctx) {
  if (is_instance_destroyed() || closing_) {
    return;
  }
  if (area_slots_.empty()) {
    return;
  }
  for (const auto& area_slot : area_slots_) {
    auto group_data = area_slot.second;
    if (!group_data) {
      continue;
    }
    for (int i = 0; i < atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE; i++) {
      const auto& slot_set = group_data->slots[i];
      process_slot_data_set_leak_checking_internal(ctx, slot_set);
    }
  }
}

void global_order_manager::process_slot_data_set_leak_checking_internal(rpc::context& ctx,
                                                                        const slot_data_set_type& slot_set_data) {
  // 仅比较slot_order_ticket_recycle_id_index和slot_order_ticket_recycle_timeout_index的size是否相同
  auto id_size = static_cast<int32_t>(slot_set_data.slot_order_ticket_recycle_id_index.size());
  auto timer_size = static_cast<int32_t>(slot_set_data.slot_order_ticket_recycle_timeout_index.size());
  int32_t area_code = slot_set_data.area_code;
  auto slot_id = slot_set_data.slot_id;
  if (id_size != timer_size) {
    FWLOGWARNING(
        "LEAKCHECKING slot data recycle info leak.area_code {} slot_id {} slot_order_ticket_recycle_id_index size {} "
        "not equal slot_order_ticket_recycle_timeout_index size {}",
        area_code, slot_id, id_size, timer_size);
    // 暂时复用Index泄露的OSS上报
    std::string reason =
        atfw::util::log::format("slot_id {} recycle id_size {} != time_size {}", slot_id, id_size, timer_size);
    send_not_ticket_index_leak_oss_log(ctx, area_code, 0 /*market_id*/, 0 /*product_id*/, 0 /*order_type*/, 0 /*major*/,
                                       0 /*minor*/, 0 /*rarity*/, 0 /*wearing_type*/, 0 /*publish_time*/, reason);
  }
}

void global_order_manager::tick_slot_distribute(atfw::util::time::time_utility::raw_time_t sys_now) {
  // 未变化则跳过
  if (slot_distribute_etcd_next_revision_ == slot_distribute_etcd_current_revision_ &&
      slot_distribute_etcd_next_revision_action_sequence_ == slot_distribute_etcd_current_revision_action_sequence_) {
    return;
  }

  // Stop阶段忽略冷静窗口
  if (!(sys_now >= slot_distribute_etcd_next_update_time_ || closing_)) {
    return;
  }

  slot_distribute_etcd_current_revision_ = slot_distribute_etcd_next_revision_;
  slot_distribute_etcd_current_revision_action_sequence_ = slot_distribute_etcd_next_revision_action_sequence_;
  ++slot_distribute_version_;
  last_process_slot_index_ = 0;
  last_process_slot_only_writable_ = false;
  last_process_slot_reset_time_ = atfw::util::time::time_utility::get_sys_now();
  slot_distribute_etcd_next_update_time_ = std::chrono::system_clock::from_time_t(0);

  FWLOGINFO(
      "Order server distribute changed, slot_distribute_etcd_current_revision {}:{} slot_distribute_version {}:{}",
      slot_distribute_etcd_current_revision_, slot_distribute_etcd_current_revision_action_sequence_,
      slot_distribute_version_, slot_distribute_etcd_next_revision_action_sequence_);

  // 如果保护时间内发生GC，也要延后。否则会误判泄露
  auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();
  std::chrono::system_clock::duration slot_move_in_writable_protect =
      std::chrono::duration_cast<std::chrono::system_clock::duration>(
          std::chrono::seconds{order_server_cfg.slot_move_in_writable_protect().seconds()} +
          std::chrono::nanoseconds{order_server_cfg.slot_move_in_writable_protect().nanos()});
  if (slot_move_in_writable_protect < std::chrono::seconds{1}) {
    slot_move_in_writable_protect =
        std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds{60});
  }

  if (next_slot_cleanup_timepoint_ < sys_now + slot_move_in_writable_protect) {
    next_slot_cleanup_timepoint_ = sys_now + slot_move_in_writable_protect;
  }
  if (next_global_index_leak_check_timepoint_ < sys_now + slot_move_in_writable_protect) {
    next_global_index_leak_check_timepoint_ = sys_now + slot_move_in_writable_protect;
  }

  // 清理Slot分布的Metric数据
  {
    for (auto& area_data : metrics_data_.area_metric_data) {
      if (!area_data.second) {
        continue;
      }

      for (auto& type_data : area_data.second->order_type_metric) {
        if (!type_data.second) {
          continue;
        }

        type_data.second->slot_distribution.clear();
      }
    }
  }
}

bool global_order_manager::tick_stats_io() {
  if (stats_last_print_timepoint_ !=
      atfw::util::time::time_utility::get_now() / atfw::util::time::time_utility::MINITE_SECONDS) {
    stats_last_print_timepoint_ =
        atfw::util::time::time_utility::get_now() / atfw::util::time::time_utility::MINITE_SECONDS;
    FWLOGWARNING("[STATISTICS]: Previous minute:\n\tIO RPC Counter: {}",
                 stats_slot_io_rpc_counter_ - stats_last_print_io_rpc_counter_);

    stats_last_print_io_rpc_counter_ = stats_slot_io_rpc_counter_;
  }

  // 错峰，每个Tick只执行一部分IO事件
  bool is_task_system_busy = task_manager::me()->is_busy() || task_manager::me()->is_busy_warn();
  if (is_task_system_busy) {
    if (atfw::util::time::time_utility::get_now() / atfw::util::time::time_utility::MINITE_SECONDS !=
        stats_last_print_busy_timepoint_) {
      stats_last_print_busy_timepoint_ =
          atfw::util::time::time_utility::get_now() / atfw::util::time::time_utility::MINITE_SECONDS;
      FWLOGWARNING(
          "There are a lot running tasks({}) and the whole system is busy now, we will delay the timer and io tasks",
          task_manager::me()->get_native_manager()->get_task_size());
    }
  } else if (stats_last_print_busy_timepoint_ != 0) {
    stats_last_print_busy_timepoint_ = 0;
    FWLOGWARNING(
        "There are {} tasks and the whole system is resumed from busy now, we will continue the timer "
        "and io tasks",
        task_manager::me()->get_native_manager()->get_task_size());
  }

  return is_task_system_busy;
}

int global_order_manager::tick_pending_timer_action(rpc::context& ctx, atfw::util::time::time_utility::raw_time_t& now,
                                                    atfw::util::time::time_utility::raw_time_t& tick_start,
                                                    size_t io_events_per_tick,
                                                    std::chrono::system_clock::duration cpu_time_per_tick) {
  int ret = 0;
  size_t slot_io_rpc_counter = stats_slot_io_rpc_counter_;
  size_t triggered_event_count = 0;
  while ((stats_slot_io_rpc_counter_ - slot_io_rpc_counter) < io_events_per_tick && !pending_timer_actions_.empty()) {
    auto fn = std::move(pending_timer_actions_.front());
    pending_timer_actions_.pop_front();

    if (fn) {
      rpc::context child_ctx{ctx, rpc::telemetry::trace_inherit_options{rpc::context::parent_mode::kParent, false}};
      fn(child_ctx);
      ++ret;
    }

    ++triggered_event_count;
    if ((triggered_event_count & 7) == 0) {
      atfw::util::time::time_utility::update();
      now = atfw::util::time::time_utility::now();
      if ((now - tick_start) > cpu_time_per_tick) {
        break;
      }
    }
  }

  return ret;
}

int global_order_manager::tick_slot_leak_collect(rpc::context& ctx,
                                                 std::unique_ptr<area_slots_index_type>& frame_area_slots,
                                                 atfw::util::time::time_utility::raw_time_t& now) {
  int ret = 0;

  FWLOGINFO("{}", "start slot leak checking");
  auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();

  std::chrono::system_clock::duration slot_leak_check_interval =
      protobuf_to_chrono_duration<std::chrono::system_clock::duration>(order_server_cfg.slot_leak_check_interval());
  if (slot_leak_check_interval < std::chrono::minutes{1}) {
    slot_leak_check_interval =
        std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::minutes{30});
  }
  next_slot_cleanup_timepoint_ = atfw::util::time::time_utility::sys_now() + slot_leak_check_interval;
  last_leak_checking_slot_index_ = 0;

  fetch_area_slots_with_cache(frame_area_slots);

  std::unordered_set<int32_t> expired_area_codes;
  expired_area_codes.reserve(frame_area_slots->size());

  std::chrono::system_clock::duration slot_keepalive_timeout =
      protobuf_to_chrono_duration<std::chrono::system_clock::duration>(order_server_cfg.slot_keepalive_timeout());
  if (slot_keepalive_timeout < std::chrono::minutes{1}) {
    slot_keepalive_timeout = std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::hours{2});
  }

  for (auto& area_slot : *frame_area_slots) {
    if (!area_slot.second) {
      expired_area_codes.insert(area_slot.first);
      continue;
    }

    bool need_remove = false;
    if ((area_slot.second->last_visit_time + slot_keepalive_timeout) < now) {
      need_remove = true;

      // 如果有未保存的数据不能删除,兼容GM改时间
      for (int32_t i = 0; i < atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE; ++i) {
        if (!is_slot_removable(area_slot.second->slots[i])) {
          if (need_remove) {
            need_remove = false;
          }
        }
      }

      if (need_remove) {
        expired_area_codes.insert(area_slot.first);
      }
    }

    for (int32_t i = 0; i < atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE; ++i) {
      if (need_remove) {
        auto timer_inst = area_slot.second->slots[i].timer_handle.lock();
        if (timer_inst) {
          slot_timer_type::remove_timer(*timer_inst);
        }
      }
    }
  }

  // gc area
  for (auto& area_code : expired_area_codes) {
    area_slots_.erase(area_code);
    ++ret;
  }

  // reload area codes in current service nodes
  for (const auto& area_code : logic_config::me()->get_logic().trade().available_area_code()) {
    if (area_code >= 0) {
      mutable_slot_group(ctx, area_code, true);
    }
  }

  return ret;
}

int global_order_manager::tick_slot_leak_checking(rpc::context& ctx,
                                                  std::unique_ptr<area_slots_index_type>& frame_area_slots,
                                                  atfw::util::time::time_utility::raw_time_t& now,
                                                  atfw::util::time::time_utility::raw_time_t& tick_start,
                                                  size_t io_events_per_tick,
                                                  std::chrono::system_clock::duration cpu_time_per_tick) {
  int ret = 0;
  int32_t previous_slot_index = last_leak_checking_slot_index_;
  size_t slot_io_rpc_counter = stats_slot_io_rpc_counter_;
  size_t triggered_event_count = 0;
  tick_start += (now - tick_start) / 2;
  for (; (stats_slot_io_rpc_counter_ - slot_io_rpc_counter) < io_events_per_tick &&
         last_leak_checking_slot_index_ < atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE;
       ++last_leak_checking_slot_index_) {
    if ((now - tick_start) > cpu_time_per_tick) {
      break;
    }

    fetch_area_slots_with_cache(frame_area_slots);
    for (auto& area_slot : *frame_area_slots) {
      if (!area_slot.second) {
        continue;
      }

      auto& slot_data = area_slot.second->slots[last_leak_checking_slot_index_];
      process_slot_leak_checking(ctx, area_slot.second, slot_data);

      ++ret;
    }

    ++triggered_event_count;
    if ((triggered_event_count & 7) == 0) {
      atfw::util::time::time_utility::update();
      now = atfw::util::time::time_utility::now();
    }
  }

  if (last_leak_checking_slot_index_ > previous_slot_index) {
    FWLOGINFO("Leak checking for {} slots in {}us",
              (last_leak_checking_slot_index_ - previous_slot_index) * static_cast<int32_t>(area_slots_.size()),
              std::chrono::duration_cast<std::chrono::microseconds>(now - tick_start).count());
  }

  return ret;
}

void global_order_manager::tick_global_index_leak_checking(rpc::context& ctx) {
  if (!global_index_leak_checking_handle_) {
    global_index_leak_checking_handle_ =
        atfw::memory::object_allocator::make_strong_rc<internal_algorithm_for_leak_checking>();
  }

  if (!global_index_leak_checking_handle_) {
    return;
  }

  auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();
  if (atfw::util::time::time_utility::sys_now() > next_global_index_leak_check_timepoint_) {
    std::chrono::system_clock::duration global_index_leak_check_interval =
        protobuf_to_chrono_duration<std::chrono::system_clock::duration>(
            order_server_cfg.global_index_leak_check_interval());
    if (global_index_leak_check_interval < std::chrono::minutes{1}) {
      global_index_leak_check_interval =
          std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::minutes{5});
    }

    next_global_index_leak_check_timepoint_ =
        atfw::util::time::time_utility::sys_now() + global_index_leak_check_interval;

    global_index_leak_checking_handle_->start_new_leak_checking();

    process_slot_data_set_leak_checking(ctx);
  }
  global_index_leak_checking_handle_->tick(ctx);
}

int global_order_manager::tick_continue_process_slot_checking(rpc::context& /*ctx*/,
                                                              std::unique_ptr<area_slots_index_type>& frame_area_slots,
                                                              atfw::util::time::time_utility::raw_time_t& now,
                                                              atfw::util::time::time_utility::raw_time_t& tick_start,
                                                              size_t io_events_per_tick,
                                                              std::chrono::system_clock::duration cpu_time_per_tick) {
  int ret = 0;
  // Version reload 要触发交易行数据重算定时器
  if (last_process_slot_index_ < atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE) {
    int32_t previous_slot_index = last_process_slot_index_;
    size_t triggered_event_count = 0;
    size_t slot_io_rpc_counter = stats_slot_io_rpc_counter_;
    tick_start += (now - tick_start) / 2;
    for (; (stats_slot_io_rpc_counter_ - slot_io_rpc_counter) < io_events_per_tick &&
           last_process_slot_index_ < atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE;
         ++last_process_slot_index_) {
      if ((now - tick_start) > cpu_time_per_tick) {
        break;
      }

      fetch_area_slots_with_cache(frame_area_slots);
      for (auto& area_slot : *frame_area_slots) {
        if (!area_slot.second) {
          continue;
        }

        auto& slot_data = area_slot.second->slots[last_process_slot_index_];

        // 有待执行的定时器，不需要重复重算
        if (slot_data.has_pending_timer_action) {
          continue;
        }

        if (last_process_slot_only_writable_ && !could_slot_local_any_type_writable(slot_data)) {
          continue;
        }

        schedule_slot_timer(area_slot.second, slot_data);

        ++ret;
      }

      ++triggered_event_count;
      if ((triggered_event_count & 7) == 0) {
        atfw::util::time::time_utility::update();
        now = atfw::util::time::time_utility::now();
      }
    }

    if (last_process_slot_index_ > previous_slot_index) {
      FWLOGINFO("Reload for {} slots in {}us",
                (last_process_slot_index_ - previous_slot_index) * static_cast<int32_t>(frame_area_slots->size()),
                std::chrono::duration_cast<std::chrono::microseconds>(now - tick_start).count());
    }
  } else {
    // 如果处于关闭过程中，为了防止slot meta保存饥饿，这里每秒重置一次扫描，触发强制保存
    if (closing_) {
      if ((last_process_slot_reset_time_ >> 2) != (atfw::util::time::time_utility::get_sys_now() >> 2)) {
        last_process_slot_only_writable_ = true;
        last_process_slot_reset_time_ = atfw::util::time::time_utility::get_sys_now();
      }
    }
  }

  return ret;
}

void global_order_manager::tick_broadcast(rpc::context& ctx) {
  std::unordered_map<int64_t, atfw::util::memory::strong_rc_ptr<order_ticket>> pending_broadcast;
  pending_broadcast.swap(broadcast_trigger_);
  broadcast_trigger_.reserve(2048);

  for (auto& order_ticket_info : pending_broadcast) {
    if (nullptr == order_ticket_info.second) {
      continue;
    }

    order_ticket_info.second->broadcast_event_logs(ctx);
  }
}

void global_order_manager::tick_notify_transfer(rpc::context& ctx) {
  std::unordered_map<uint64_t, ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeOrderSlotTransferSync>>
      pending_transfer_server;
  ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeOrderSlotTransferSync> pending_transfer;
  pending_transfer.Swap(&pending_notify_transfer_);
  for (auto& data : pending_transfer) {
    uint64_t server_id = 0;
    switch (data.order_type()) {
      case atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder: {
        auto server_node = atfw::trade_api::get_server_node_of_purchase_slot(data.area_code(), data.slot_id());
        if (server_node) {
          server_id = server_node->get_discovery_info().id();
        }
        break;
      }
      case atfw::trade::DTradeOrderTicketMeta::kSalesOrder: {
        auto server_node = atfw::trade_api::get_server_node_of_sales_slot(data.area_code(), data.slot_id());
        if (server_node) {
          server_id = server_node->get_discovery_info().id();
        }
        break;
      }
      case atfw::trade::DTradeOrderTicketMeta::kAuctionOrder: {
        auto server_node = atfw::trade_api::get_server_node_of_auction_slot(data.area_code(), data.slot_id());
        if (server_node) {
          server_id = server_node->get_discovery_info().id();
        }
        break;
      }
      default: {
        break;
      }
    }
    if (server_id != 0) {
      protobuf_move_message(*pending_transfer_server[server_id].Add(), std::move(data));
    }
  }
  for (auto& iter : pending_transfer_server) {
    rpc::context::message_holder<PROJECT_NAMESPACE_ID::SSTradeSlotTransferSync> rpc_req_body{ctx};
    rpc_req_body->mutable_transfer_data()->Swap(&iter.second);
    int32_t res = rpc::trade::trade_slot_transfer_sync(ctx, iter.first, *rpc_req_body);
    if (0 != res) {
      FWLOGERROR("send trade_slot_transfer_sync to server {:#x} failed, res: {}({})", iter.first, res,
                 protobuf_mini_dumper_get_error_msg(res));
    }
  }
}

void global_order_manager::tick_metrics(rpc::context& /*ctx*/) {
  auto sys_now_sec = atfw::util::time::time_utility::get_sys_now();
  if (sys_now_sec != metrics_data_.last_second_clear_timepoint) {
    metrics_data_.last_second_clear_timepoint = sys_now_sec;
    metrics_data_.second_current_max_io_count = 0;
  }

  if ((sys_now_sec / atfw::util::time::time_utility::MINITE_SECONDS) != metrics_data_.last_minute_clear_timepoint) {
    metrics_data_.last_minute_clear_timepoint = sys_now_sec / atfw::util::time::time_utility::MINITE_SECONDS;
    metrics_data_.minute_current_max_io_count = 0;
  }
}

void global_order_manager::tick_price_pool_calculation(rpc::context& ctx) {
  if (!failed_db_load_price_key_.empty()) {
    db_load_failed_product_calculate_pool();
  }
  if (pending_db_load_price_key_.empty() && !finished_db_load_price_key_.empty()) {
    product_calculate_pool_db_load_finish_ = true;
  }
  FWLOGINFO("{}", "start check_and_calculate_trade_market_pool");
  int32_t area_code = 0;
  next_sp_check_timepoint_ = atfw::util::time::time_utility::sys_now() + std::chrono::minutes{1};
  if (!market_db_load_finish_) {
    auto calculate_pool_map = excel::get_ExcelTradeMarket_all_of_calculate_pool_id();
    for (auto& pool_pair : calculate_pool_map) {
      int32_t calculate_pool_id = std::get<0>(pool_pair.first);
      // 加载结算池表
      auto market_load_async_ret = rpc::async_invoke(
          ctx, "global_order_manager::load_trade_market_calculate_pool_db",
          [calculate_pool_id, area_code](rpc::context& child_ctx) -> rpc::result_code_type {
            int32_t res = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->load_trade_market_calculate_pool_db(
                child_ctx, area_code, calculate_pool_id));
            RPC_RETURN_CODE(res);
          });
    }
  }

  if (market_db_load_finish_ && product_calculate_pool_db_load_finish_) {
    auto calculate_pool_map = excel::get_ExcelTradeMarket_all_of_calculate_pool_id();
    for (auto& pool_pair : calculate_pool_map) {
      int32_t calculate_pool_id = std::get<0>(pool_pair.first);
      if (check_trade_market_calculate_service(area_code, calculate_pool_id)) {
        // 同质化交易行的sp 结算周期切换 检测
        auto invoke_result =
            rpc::async_invoke(ctx, "global_order_manager.check_and_calculate_trade_market_pool",
                              [calculate_pool_id, area_code](rpc::context& child_ctx) -> rpc::result_code_type {
                                RPC_AWAIT_IGNORE_VOID(global_order_manager::me()->check_and_calculate_trade_market_pool(
                                    child_ctx, area_code, calculate_pool_id));

                                RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
                              });

        if (invoke_result.is_error()) {
          FWLOGERROR("area_code:{} calculate_pool_id:{} check_and_calculate_trade_market_pool, res: {}({})", area_code,
                     calculate_pool_id, *invoke_result.get_error(),
                     protobuf_mini_dumper_get_error_msg(*invoke_result.get_error()));
        }
      }
    }
  }
}

void global_order_manager::tick_refresh_global_product_sp_cache(rpc::context& ctx) {
  FWLOGINFO("{}", "start refresh global product sp cache");

  auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();
  std::chrono::system_clock::duration global_sp_cache_refresh_interval =
      protobuf_to_chrono_duration<std::chrono::system_clock::duration>(
          order_server_cfg.global_sp_cache_refresh_interval());
  if (global_sp_cache_refresh_interval < std::chrono::minutes{10}) {
    global_sp_cache_refresh_interval =
        std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::minutes{10});
  }

  next_refresh_global_product_sp_cache_timepoint_ =
      atfw::util::time::time_utility::sys_now() + global_sp_cache_refresh_interval;

  if (market_db_load_finish_ && product_calculate_pool_db_load_finish_) {
    for (auto& market_cfg_pair : excel::get_ExcelTradeMarket_all_of_id()) {
      auto market_cfg = market_cfg_pair.second;
      if (!market_cfg) continue;

      auto top_sale_invoke_result = rpc::async_invoke(
          ctx, "global_order_manager.refresh_global_top_sale_and_top_premium_product_info",
          [market_id = market_cfg->id()](rpc::context& child_ctx) -> rpc::result_code_type {
            RPC_AWAIT_IGNORE_VOID(global_order_manager::me()->refresh_global_top_sale_and_top_premium_product_info(
                child_ctx, 0, market_id));

            RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
          });

      if (top_sale_invoke_result.is_error()) {
        FWLOGERROR(
            "area_code:{} market_id:{} refresh_global_top_sale_and_top_premium_product_info, res: "
            "{}({})",
            0, market_cfg->id(), *top_sale_invoke_result.get_error(),
            protobuf_mini_dumper_get_error_msg(*top_sale_invoke_result.get_error()));
      }
    }
  }
}

void global_order_manager::tick_refresh_pool_calculate_heartbeat(rpc::context& ctx) {
  auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();

  std::chrono::system_clock::duration global_calculate_pool_hearbeat_interval =
      protobuf_to_chrono_duration<std::chrono::system_clock::duration>(
          order_server_cfg.global_calculate_pool_hearbeat_interval());
  if (global_calculate_pool_hearbeat_interval < std::chrono::seconds{10}) {
    global_calculate_pool_hearbeat_interval =
        std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds{10});
  }

  next_refresh_pool_calculate_heartbeat_timepoint_ =
      atfw::util::time::time_utility::sys_now() + global_calculate_pool_hearbeat_interval;
  if (market_db_load_finish_ && product_calculate_pool_db_load_finish_) {
    FWLOGINFO("{}", "start check_pool_cycle_heartbeat");
    int32_t area_code = 0;
    check_pool_cycle_heartbeat(ctx, area_code);
  }
}

std::shared_ptr<global_order_manager::metrics_market_data> global_order_manager::mutable_market_metrics_data(
    int32_t area_code, int32_t order_type, int32_t market_id) {
  std::shared_ptr<metrics_market_data> ret;
  do {
    // 先上读锁，大部分情况下读锁是不会冲突的。除非交易行ID切换或区域变化
    auto iter_area = metrics_data_.area_metric_data.find(area_code);
    if (iter_area == metrics_data_.area_metric_data.end() || !iter_area->second) {
      break;
    }

    auto iter_order_type = iter_area->second->order_type_metric.find(order_type);
    if (iter_order_type == iter_area->second->order_type_metric.end() || !iter_order_type->second) {
      break;
    }

    auto iter_market = iter_order_type->second->market_metric.find(market_id);
    if (iter_market == iter_order_type->second->market_metric.end()) {
      break;
    }

    ret = iter_market->second;
    if (ret) {
      return ret;
    }
  } while (false);

  // 如果不存在创建后上写锁添加
  ret = atfw::memory::object_allocator::make_shared<metrics_market_data>();
  if (!ret) {
    return ret;
  }
  ret->index_view_hit_count.store(0, std::memory_order_release);
  ret->index_view_miss_count.store(0, std::memory_order_release);
  ret->index_view_zero_page_hit_count.store(0, std::memory_order_release);
  ret->index_view_zero_page_miss_count.store(0, std::memory_order_release);
  ret->search_index_view_cost_cpu_time_us.store(0, std::memory_order_release);
  ret->search_fallback_index_cost_cpu_time_us.store(0, std::memory_order_release);
  ret->search_recommend_index_cost_cpu_time_us.store(0, std::memory_order_release);
  ret->update_global_index_cost_cpu_time_us.store(0, std::memory_order_release);
  ret->update_index_view_cost_cpu_time_us.store(0, std::memory_order_release);
  ret->update_recommend_index_cost_cpu_time_us.store(0, std::memory_order_release);
  ret->order_ticket_count.store(0, std::memory_order_release);
  ret->index_view_count.store(0, std::memory_order_release);

  do {
    // 先上写锁
    auto& area_data = metrics_data_.area_metric_data[area_code];
    if (!area_data) {
      area_data = atfw::memory::object_allocator::make_shared<metrics_area_data>();
    }
    if (!area_data) {
      break;
    }

    auto& order_type_data = area_data->order_type_metric[order_type];
    if (!order_type_data) {
      order_type_data = atfw::memory::object_allocator::make_shared<metrics_order_type_data>();
    }
    if (!order_type_data) {
      break;
    }

    order_type_data->market_metric[market_id] = ret;
  } while (false);

  return ret;
}

std::shared_ptr<global_order_manager::metrics_sp_data> global_order_manager::mutable_sp_price_count_metrics_data(
    int32_t area_code, int32_t market_id, int32_t product_id, bool is_sale_main_slot) {
  std::shared_ptr<metrics_sp_data> ret;
  do {
    // 先上读锁，大部分情况下读锁是不会冲突的。除非交易行ID切换或区域变化
    auto iter_area = metrics_data_.area_sp_price_count_metric_data.find(area_code);
    if (iter_area == metrics_data_.area_sp_price_count_metric_data.end() || !iter_area->second) {
      break;
    }

    auto iter_market = iter_area->second->market_sp_metric.find(market_id);
    if (iter_market == iter_area->second->market_sp_metric.end() || !iter_market->second) {
      break;
    }

    auto iter_product = iter_market->second->product_sp_metric.find(product_id);
    if (iter_product == iter_market->second->product_sp_metric.end()) {
      break;
    }

    ret = iter_product->second;
    if (ret) {
      if (ret->is_sale_main_slot != is_sale_main_slot) {
        ret->is_sale_main_slot = is_sale_main_slot;
      }
      return ret;
    }
  } while (false);

  // 如果不存在创建后上写锁添加
  ret = atfw::memory::object_allocator::make_shared<metrics_sp_data>();
  if (!ret) {
    return ret;
  }
  ret->is_sale_main_slot = is_sale_main_slot;
  // 获取稀有度
  int32_t rarity = 0;

  auto group = ::excel::config_manager::me()->get_current_config_group();
  if (group) {
    auto commodity_row = excel::get_ExcelTradeCommodity_by_id_market_id(product_id, market_id);
    if (commodity_row) {
      auto item_id = commodity_row->item_id();
      auto ItemTemplate = excel::get_ExcelItemType_by_type_id(group, item_id);
      if (ItemTemplate) {
        auto ue_item_row = excel::get_UESourceItemType_by_type_id(group, ItemTemplate->ue_source_type_id());
        if (ue_item_row) {
          rarity = ue_item_row->rarity();
        }
      }
    }
  }
  ret->rarity = rarity;  // 稀有度
  ret->sp.store(0, std::memory_order_release);

  do {
    // 先上写锁
    auto& area_data = metrics_data_.area_sp_price_count_metric_data[area_code];
    if (!area_data) {
      area_data = atfw::memory::object_allocator::make_shared<metrics_area_sp_data>();
    }
    if (!area_data) {
      break;
    }

    auto& market_data = area_data->market_sp_metric[market_id];
    if (!market_data) {
      market_data = atfw::memory::object_allocator::make_shared<metrics_market_sp_data>();
    }
    if (!market_data) {
      break;
    }

    market_data->product_sp_metric[product_id] = ret;
  } while (false);

  return ret;
}

void global_order_manager::process_global_index_leak_recycle(
    rpc::context& ctx, std::pair<atfw::util::memory::strong_rc_ptr<order_ticket>, std::string>& order_ticket_info) {
  if (!order_ticket_info.first) {
    return;
  }
  FWLOGWARNING("{} global index leak, reason {}. state {}, we will try to remove it", *order_ticket_info.first,
               order_ticket_info.second, static_cast<int32_t>(order_ticket_info.first->get_state()));
  // Global索引内删除
  auto previous_current_price_index = order_ticket_info.first->get_stored_global_current_price_index();
  if (previous_current_price_index.is_valid()) {
    internal_algorithm_for_order_ticket_price::remove_global_current_price_index(
        ctx, *this, previous_current_price_index, order_ticket_info.first);

    order_ticket::manager_accessor::set_stored_global_current_price_index(*order_ticket_info.first,
                                                                          order_ticket::get_invalid_price_index());

    // OSS日志
    send_global_index_leak_oss_log(ctx, order_ticket_info);
  }
  auto previous_fixed_price_index = order_ticket_info.first->get_stored_global_fixed_price_index();
  if (previous_fixed_price_index.is_valid()) {
    internal_algorithm_for_order_ticket_price::remove_global_fixed_price_index(ctx, *this, previous_fixed_price_index,
                                                                               order_ticket_info.first);

    order_ticket::manager_accessor::set_stored_global_fixed_price_index(*order_ticket_info.first,
                                                                        order_ticket::get_invalid_price_index());
  }

  // 移除推荐索引
  internal_algorithm_for_order_ticket_recommend_score::update_order_ticket_global_recommend_index(
      ctx, *this, order_ticket_info.first);
}

void global_order_manager::send_index_leak_oss_log(
    rpc::context& ctx, std::pair<atfw::util::memory::strong_rc_ptr<order_ticket>, std::string>& order_ticket_info,
    std::string& index_name) {
  if (!order_ticket_info.first) {
    return;
  }

  rpc::context::message_holder<tdr2pb::oss::TradeOrderIndexLeak> oss_log{ctx};
  auto order_ticket_ptr = order_ticket_info.first;
  auto previous_current_price_index = order_ticket_ptr->get_stored_global_current_price_index();
  oss_log->set_areaid(order_ticket_ptr->get_area_code());
  oss_log->set_marketid(order_ticket_ptr->get_trade_market_id());
  oss_log->set_productid(order_ticket_ptr->get_product_key().trade_product_id());
  oss_log->set_slotid(order_ticket_ptr->get_slot_id());
  oss_log->set_tradeorderticketid(order_ticket_ptr->get_ticket_key().trade_order_ticket_id());
  oss_log->set_indexname(index_name);
  oss_log->set_type(order_ticket_ptr->get_order_type());
  oss_log->set_status(order_ticket_ptr->get_state());
  oss_log->set_price(previous_current_price_index.price);
  oss_log->set_leakreason(order_ticket_info.second);

  telemetry_oss_player_information user;
  telemetry::oss::send_tradeorderindexleak(ctx, user, std::move(*oss_log));
  // FWLOGDEBUG("send_index_leak_oss_log {}", oss_log->ShortDebugString());
}

void global_order_manager::send_global_index_leak_oss_log(
    rpc::context& ctx, std::pair<atfw::util::memory::strong_rc_ptr<order_ticket>, std::string>& order_ticket_info) {
  static std::string index_name_ = "GlobalIndex";
  send_index_leak_oss_log(ctx, order_ticket_info, index_name_);
}

void global_order_manager::send_order_type_id_product_index_leak_oss_log(
    rpc::context& ctx, std::pair<atfw::util::memory::strong_rc_ptr<order_ticket>, std::string>& order_ticket_info) {
  static std::string index_name_ = "TypeIdProductIndex";
  send_index_leak_oss_log(ctx, order_ticket_info, index_name_);
}

void global_order_manager::send_not_ticket_index_leak_oss_log(rpc::context& ctx, int32_t area_code, int32_t market_id,
                                                              int32_t product_id, int32_t order_type, int32_t major,
                                                              int32_t minor, int32_t rarity, int32_t wearing_type,
                                                              time_t publish_time, std::string& reason) {
  static std::string index_name_ = "GlobalIndexNoTicket";

  rpc::context::message_holder<tdr2pb::oss::TradeOrderIndexLeak> oss_log{ctx};
  oss_log->set_areaid(area_code);
  oss_log->set_marketid(market_id);
  oss_log->set_productid(product_id);
  oss_log->set_slotid(0);
  oss_log->set_tradeorderticketid(0);
  oss_log->set_indexname(index_name_);
  oss_log->set_type(order_type);
  oss_log->set_leakreason(reason);
  oss_log->set_major(major);
  oss_log->set_minor(minor);
  oss_log->set_rarity(rarity);
  oss_log->set_wearingtype(wearing_type);
  oss_log->set_publishtime(static_cast<uint64_t>(publish_time));

  telemetry_oss_player_information user;
  telemetry::oss::send_tradeorderindexleak(ctx, user, std::move(*oss_log));
  // FWLOGDEBUG("LEAKCHECKING send_not_ticket_index_leak_oss_log {}", oss_log->ShortDebugString());
}

void global_order_manager::insert_slot_timer(
    const atfw::util::memory::strong_rc_ptr<slot_data_group_type>& lifetime_ref, slot_data_set_type& slot_data) {
  // 有已到期未执行定时器，则跳过
  if (slot_data.has_pending_timer_action) {
    return;
  }

  std::pair<time_t, gsl::string_view> delta_tick = next_slot_timer_tick(slot_data);
  // 不需要定时器则跳过
  if (delta_tick.first <= 0) {
    // 有正在运行的io_task会返回0,并且在io_task完成后会重新执行定时器流程，此时不能清理
    if (task_type_trait::empty(slot_data.io_task)) {
      process_slot_data_cleanup(slot_data);
    }
    return;
  }

  // 定时器只会拉近，不会拉远
  time_t absolute_tick = timers_.get_last_tick() + delta_tick.first;
  if (slot_data.nearest_timer_tick > timers_.get_last_tick() && absolute_tick >= slot_data.nearest_timer_tick) {
    return;
  }

  auto old_timer = slot_data.timer_handle.lock();
  if (old_timer) {
    slot_timer_type::remove_timer(*old_timer);
  }

  FWLOGDEBUG("slot {}:{}({}) insert timer for {} tick(s), type = {}", slot_data.area_code, slot_data.slot_id,
             reinterpret_cast<const void*>(&slot_data), delta_tick.first, delta_tick.second);

  slot_data.nearest_timer_tick = absolute_tick;
  atfw::util::memory::strong_rc_ptr<slot_data_group_type> lifetime = lifetime_ref;
  timers_.add_timer(
      delta_tick.first,
      [lifetime](time_t, const slot_timer_type::timer_t& timer_inst) {
        slot_data_set_type* slot_data_ptr =
            reinterpret_cast<slot_data_set_type*>(slot_timer_type::get_timer_private_data(timer_inst));
        if (slot_data_ptr == nullptr) {
          return;
        }

        FWLOGDEBUG("slot {}:{}({}) active timer", slot_data_ptr->area_code, slot_data_ptr->slot_id,
                   reinterpret_cast<const void*>(slot_data_ptr));

        if (!global_order_manager::is_instance_destroyed()) {
          global_order_manager::me()->schedule_slot_timer(lifetime, *slot_data_ptr);
        }
      },
      &slot_data, &slot_data.timer_handle);
}

void global_order_manager::schedule_slot_timer(atfw::util::memory::strong_rc_ptr<slot_data_group_type> lifetime,
                                               slot_data_set_type& slot_data) {
  if (!lifetime) {
    return;
  }

  if (slot_data.has_pending_timer_action) {
    return;
  }

  slot_data.has_pending_timer_action = true;
  slot_data.nearest_timer_tick = 0;

  slot_data_set_type* slot_data_ptr = &slot_data;
  pending_timer_actions_.push_back([lifetime = std::move(lifetime), slot_data_ptr](rpc::context& child_ctx) {
    slot_data_ptr->has_pending_timer_action = false;

    global_order_manager::me()->process_slot_timer(child_ctx, lifetime, *slot_data_ptr);
  });
}

bool global_order_manager::could_be_writable(const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr,
                                             slot_data_set_type& slot_data) {
  if (order_ticket_ptr->is_purchase_order()) {
    return could_slot_local_purchase_slot_writable(slot_data);
  } else if (order_ticket_ptr->is_sales_order()) {
    return could_slot_local_sales_slot_writable(slot_data);
  } else if (order_ticket_ptr->is_auction_order()) {
    return could_slot_local_auction_slot_writable(slot_data);
  }

  return false;
}

bool global_order_manager::could_be_writable(rpc::context& ctx,
                                             const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
  if (!order_ticket_ptr) {
    return false;
  }

  if (order_ticket_ptr->get_slot_id() <= 0) {
    return false;
  }

  atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
  slot_data_set_type* slot_data = nullptr;
  mutable_slot_data(ctx, order_ticket_ptr->get_area_code(), order_ticket_ptr->get_slot_id(), false, slot_group,
                    slot_data);
  if (!slot_group || !slot_data) {
    return false;
  }

  return could_be_writable(order_ticket_ptr, *slot_data);
}

void global_order_manager::setup_order_ticket_timer_and_price_index(
    rpc::context& ctx, const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr,
    bool refresh_visit_time) {
  if (!order_ticket_ptr) {
    return;
  }

  if (order_ticket_ptr->get_slot_id() <= 0) {
    return;
  }

  atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
  slot_data_set_type* slot_data = nullptr;
  mutable_slot_data(ctx, order_ticket_ptr->get_area_code(), order_ticket_ptr->get_slot_id(), refresh_visit_time,
                    slot_group, slot_data);
  if (!slot_group || !slot_data) {
    return;
  }

  bool could_make_writable = could_be_writable(order_ticket_ptr, *slot_data);
  // 非move out时且writable，先tick一下
  if (could_make_writable && order_ticket_ptr->is_writeable()) {
    order_ticket_ptr->refresh_feature_limit(ctx);
  }

  time_t now_sec = atfw::util::time::time_utility::get_now();
  auto effective_timepoint = order_ticket_ptr->get_effective_timepoint();
  auto expire_timepoint = order_ticket_ptr->get_expire_timepoint();
  auto lock_timeout_timepoint = order_ticket_ptr->get_lock_timeout();
  auto next_confirmation_checkpoint = order_ticket_ptr->get_next_confirmation_checkpoint();
  bool db_is_dirty = order_ticket_ptr->is_db_dirty();
  bool need_db_operation = false;

  do {
    // move out时段不需要改变订单状态，其他节点会再处理
    if (!could_make_writable) {
      break;
    }

    if (!order_ticket_ptr->is_finished() && !order_ticket_ptr->is_not_found()) {
      if (order_ticket_ptr->auto_confirm_trading(ctx)) {
        mark_need_broadcast(order_ticket_ptr);
        db_is_dirty = order_ticket_ptr->is_db_dirty();
      } else if (now_sec >= expire_timepoint.first && order_ticket_ptr->is_writeable()) {
        if (order_ticket_ptr->is_auction_order()) {
          order_ticket_ptr->confirm_trading(ctx);
        } else {
          order_ticket_ptr->close_trading(ctx, atfw::trade::EN_TRADE_ORDER_TICKET_STATE_EXPIRATION);
        }
        mark_need_broadcast(order_ticket_ptr);
        db_is_dirty = order_ticket_ptr->is_db_dirty();
      } else if (could_make_writable && !order_ticket_ptr->is_writeable()) {
        need_db_operation = true;
      }
    }

    // 生效状态切换
    if (order_ticket_ptr->get_state() <= atfw::trade::EN_TRADE_ORDER_TICKET_STATE_INEFFECTIVE &&
        !order_ticket_ptr->is_pending() && !order_ticket_ptr->is_not_found()) {
      if (order_ticket_ptr->is_writeable()) {
        if (order_ticket_ptr->start_trading(ctx)) {
          mark_need_broadcast(order_ticket_ptr);
          db_is_dirty = order_ticket_ptr->is_db_dirty();
        }
      } else if (could_make_writable) {
        need_db_operation = true;
      }
    }
  } while (false);

  // 有数据库操作或有待写出数据一定要设置定时器（最少是下一次重试时间）
  bool need_next_timer = need_db_operation || (order_ticket_ptr->is_writeable() && db_is_dirty);
  // 本节点管理该订单且订单未结束，必须有定时器
  if (!order_ticket_ptr->is_final_finished() && !order_ticket_ptr->is_not_found() && could_make_writable) {
    need_next_timer = true;
  }

  // 如果未结束则需要插入下一个定时器
  bool has_timer = false;
  std::pair<time_t, int64_t> timeout = {0, 0};
  gsl::string_view timer_type_name = "UNKNOWN";

  if (need_next_timer) {
    // 生效时间
    if (effective_timepoint.first > now_sec) {
      std::tie(has_timer, timeout) = std::make_pair(true, effective_timepoint);
      timer_type_name = "effective";
    }
    // 失效时间
    if (expire_timepoint.first > now_sec && (!has_timer || expire_timepoint.first < timeout.first)) {
      std::tie(has_timer, timeout) = std::make_pair(true, expire_timepoint);
      timer_type_name = "expired";
    }
    // 解锁时间
    if (lock_timeout_timepoint.first > now_sec && (!has_timer || lock_timeout_timepoint.first < timeout.first)) {
      std::tie(has_timer, timeout) = std::make_pair(true, lock_timeout_timepoint);
      timer_type_name = "lock_timeout";
    }
    // 确认订单时间
    if (next_confirmation_checkpoint.first > now_sec &&
        (!has_timer || next_confirmation_checkpoint.first < timeout.first)) {
      std::tie(has_timer, timeout) = std::make_pair(true, next_confirmation_checkpoint);
      timer_type_name = "confirmation_checkpoint";
    }
  }

  // 标脏的定时间隔存储，如auction bid
  if (order_ticket_ptr->is_writeable() && order_ticket_ptr->is_db_save_interval_dirty()) {
    auto db_interval_save_timepoint = order_ticket_ptr->get_db_save_interval_dirty_timeout();
    if (db_interval_save_timepoint.first > now_sec &&
        (!has_timer || db_interval_save_timepoint.first < timeout.first)) {
      std::tie(has_timer, timeout) = std::make_pair(true, db_interval_save_timepoint);
      timer_type_name = "db_save_interval";
    } else if (db_interval_save_timepoint.first <= now_sec) {
      FCTXLOGDEBUG(ctx, "slot {}:{} {} dirty save", order_ticket_ptr->get_area_code(), order_ticket_ptr->get_slot_id(),
                   *order_ticket_ptr);
      need_db_operation = true;
      db_is_dirty = true;
    }
  }

  // Move out时也要触发保存
  if (need_next_timer && !could_make_writable) {
    need_db_operation = true;
  }

  // DB操作优先
  if (need_db_operation) {
    auto db_operation_protect_timepoint = order_ticket_ptr->get_db_operation_protect_timepoint();
    if (db_operation_protect_timepoint.first <= now_sec) {
      time_t retry_interval =
          logic_config::me()->get_server_cfg().tradesvr().order().order_ticket_db_retry_interval_base().seconds();
      time_t retry_random =
          logic_config::me()->get_server_cfg().tradesvr().order().order_ticket_db_retry_interval_random().seconds();
      if (retry_interval <= 0) {
        retry_interval = 5;
      }
      if (retry_random <= 0) {
        retry_random = 5;
      }
      retry_interval += atfw::util::random_engine::fast_random_between<time_t>(0, retry_random + 1);

      if (!order_ticket_ptr->is_writeable()) {
        if (is_slot_order_type_running(*slot_data, order_ticket_ptr->get_order_type())) {
          // slot写保护后再mutable订单，否则会失败报错
          async_mutable_writeable_order_ticket(ctx, order_ticket_ptr);
        }
        order_ticket::manager_accessor::set_db_operation_protect_timepoint(*order_ticket_ptr, now_sec + retry_interval);
      } else if (db_is_dirty || !could_make_writable) {  // 有数据脏或要move out则必须保存
        async_save_order_ticket(ctx, order_ticket_ptr);
        order_ticket::manager_accessor::set_db_operation_protect_timepoint(*order_ticket_ptr, now_sec + retry_interval);
      }
      if (!has_timer || (now_sec + retry_interval) < timeout.first) {
        // 数据库重试定时器
        std::tie(has_timer, timeout) = std::make_pair(true, db_operation_protect_timepoint);
        if (!order_ticket_ptr->is_writeable()) {
          timer_type_name = "db_operation:retry_make_writable";
        } else if (db_is_dirty) {
          timer_type_name = "db_operation:retry_save";
        } else {
          timer_type_name = "db_operation:retry";
        }
        timeout.first = now_sec + retry_interval;
      }
    } else {
      // 如果未writable，则优先拉成writable
      if (!order_ticket_ptr->is_writeable()) {
        std::tie(has_timer, timeout) = std::make_pair(true, db_operation_protect_timepoint);
        timer_type_name = "db_retry:make_writable";
      } else if (!has_timer || db_operation_protect_timepoint.first < timeout.first) {
        // 否则也需要保存数据库时也应该save
        std::tie(has_timer, timeout) = std::make_pair(true, db_operation_protect_timepoint);
        timer_type_name = "db_retry:save";
      }
    }
  }

  if (!has_timer && need_next_timer) {
    FCTXLOGWARNING(ctx,
                   "{} lost next timer, db_is_dirty={}, could_be_writable={}, db_operation_protect_timepoint={}, "
                   "effective_timepoint={}, expire_timepoint={}, lock_timeout_timepoint={}, now_sec {}, state {}",
                   *order_ticket_ptr, (db_is_dirty ? "yes" : "no"), (could_make_writable ? "yes" : "no"),
                   order_ticket_ptr->get_db_operation_protect_timepoint().first, effective_timepoint.first,
                   expire_timepoint.first, lock_timeout_timepoint.first, now_sec,
                   static_cast<int32_t>(order_ticket_ptr->get_state()));
    time_t leak_recover_timer =
        logic_config::me()->get_server_cfg().tradesvr().order().order_ticket_leak_recover_timer().seconds();
    if (leak_recover_timer <= 0) {
      leak_recover_timer = 900;
    }
    timeout = {now_sec + leak_recover_timer, order_ticket_ptr->get_order_ticket_id()};
  }

  // 计划更新索引
  schedule_update_order_index(order_ticket_ptr);

  // 更新定时器
  if (need_next_timer) {
    // 关闭时加速定时器
    if (closing_) {
      auto order_ticket_close_max_timer_interval =
          logic_config::me()->get_server_cfg().tradesvr().order().order_ticket_close_max_timer_interval().seconds();
      if (order_ticket_close_max_timer_interval <= 0) {
        order_ticket_close_max_timer_interval = 5;
      }
      order_ticket_close_max_timer_interval += now_sec;

      if (timeout.first > order_ticket_close_max_timer_interval) {
        timeout.first = order_ticket_close_max_timer_interval;
      }
    }

    auto old_timeout = order_ticket_ptr->get_stored_slot_timer();
    if (old_timeout.first > 0 && old_timeout.first <= timeout.first) {
#ifdef PROJECT_TRADE_DEBUG_TRACE_ORDER
      FWLOGINFO("{} ignore timer({}) timeout {}, because there is a nearer one: {}", *order_ticket_ptr, timer_type_name,
                timeout.first, old_timeout.first);
#else
      FWLOGDEBUG("{} ignore timer({}) timeout {}, because there is a nearer one: {}", *order_ticket_ptr,
                 timer_type_name, timeout.first, old_timeout.first);
#endif
      return;
    } else if (old_timeout.first > 0 && old_timeout.first > timeout.first) {
#ifdef PROJECT_TRADE_DEBUG_TRACE_ORDER
      FWLOGINFO("{} insert timer({}) timeout {}, replace old timeout: {}", *order_ticket_ptr, timer_type_name,
                timeout.first, old_timeout.first);
#else
      FWLOGDEBUG("{} insert timer({}) timeout {}, replace old timeout: {}", *order_ticket_ptr, timer_type_name,
                 timeout.first, old_timeout.first);
#endif
      slot_data->slot_order_ticket_timer.erase(old_timeout);
    } else {
#ifdef PROJECT_TRADE_DEBUG_TRACE_ORDER
      FWLOGINFO("{} insert timer({}) timeout {}", *order_ticket_ptr, timer_type_name, timeout.first);
#else
      FWLOGDEBUG("{} insert timer({}) timeout {}", *order_ticket_ptr, timer_type_name, timeout.first);
#endif
    }

    slot_data->slot_order_ticket_timer[timeout] = order_ticket_ptr;
    order_ticket::manager_accessor::set_stored_slot_timer(*order_ticket_ptr, timeout);

    insert_slot_timer(slot_group, *slot_data);
  } else {
    process_recycle_order_ticket(ctx, order_ticket_ptr, closing_);
  }
}

void global_order_manager::update_order_ticket_slot_price_index(
    rpc::context& /*ctx*/, const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr,
    slot_data_set_type& slot_data) {
  if (!order_ticket_ptr) {
    return;
  }
  FWLOGDEBUG("{} update_order_ticket_slot_price_index", *order_ticket_ptr);

  // slot price允许只读数据，用于撮合拉取，无需判定标签
  auto previous_current_price_index = order_ticket_ptr->get_stored_slot_price_index();
  auto current_price_index = order_ticket_ptr->get_current_price_index();
  auto previous_fixed_price_index = order_ticket_ptr->get_stored_slot_fixed_price_index();
  auto fixed_price_index = order_ticket_ptr->get_fixed_price_index();
  bool is_trading = order_ticket_ptr->is_trading();

  if (!is_trading) {
    current_price_index = order_ticket::get_invalid_price_index();
    fixed_price_index = order_ticket::get_invalid_price_index();
  }

  if (previous_current_price_index == current_price_index) {
    return;
  }

  order_ticket_price_map_type *price_index = nullptr, *mode_price_index = nullptr;
  auto& order_type_index_map = slot_data.slot_order_type_ticket_price_index[order_ticket_ptr->get_order_type()];
  auto index_iter = order_type_index_map.find(order_ticket_ptr->get_product_key());
  if (index_iter != order_type_index_map.end()) {
    if (!index_iter->second) {
      index_iter->second.reset(new order_ticket_price_map_type());
    }
    price_index = index_iter->second.get();
  } else {
    price_index =
        order_type_index_map
            .insert_or_assign(order_ticket_ptr->get_product_key(), gsl::make_unique<order_ticket_price_map_type>())
            .first->second.get();
  }

  if (nullptr != price_index) {
    if (previous_current_price_index.is_valid()) {
// 从老价格索引移除
#ifdef PROJECT_TRADE_DEBUG_TRACE_ORDER
      if (price_index->erase(previous_current_price_index) > 0) {
        FWLOGDEBUG("{} remove from slot price index: {}", *order_ticket_ptr, previous_current_price_index);
      } else {
        FWLOGDEBUG("{} already removed from slot price index: {}", *order_ticket_ptr, previous_current_price_index);
      }
#else
      price_index->erase(previous_current_price_index);
#endif
    }
    if (is_trading) {
      // 添加到新价格索引移除
      price_index->insert_or_assign(current_price_index, order_ticket_ptr);
#ifdef PROJECT_TRADE_DEBUG_TRACE_ORDER
      FWLOGDEBUG("{} add into slot price index: {}", *order_ticket_ptr, current_price_index);
#endif
      mark_need_broadcast(order_ticket_ptr);
    }
  }

  atfw::trade::EnTradePriceMode price_mode = atfw::trade::EN_TRADE_PRICE_MODE_CURRENT;
  if (fixed_price_index.is_valid()) {
    price_mode = atfw::trade::EN_TRADE_PRICE_MODE_FIXED;
  }
  auto& price_mode_index_map = slot_data.slot_price_mode_price_index[price_mode];
  auto mode_index_iter = price_mode_index_map.find(order_ticket_ptr->get_product_key());
  if (mode_index_iter != price_mode_index_map.end()) {
    if (!mode_index_iter->second) {
      mode_index_iter->second.reset(new order_ticket_price_map_type());
    }
    mode_price_index = mode_index_iter->second.get();
  } else {
    mode_price_index =
        price_mode_index_map
            .insert_or_assign(order_ticket_ptr->get_product_key(), gsl::make_unique<order_ticket_price_map_type>())
            .first->second.get();
  }

  if (nullptr != mode_price_index) {
    if (price_mode == atfw::trade::EN_TRADE_PRICE_MODE_CURRENT) {
      if (previous_current_price_index.is_valid()) {
// 从老价格索引移除
#ifdef PROJECT_TRADE_DEBUG_TRACE_ORDER
        if (mode_price_index->erase(previous_current_price_index) > 0) {
          FWLOGDEBUG("{} remove from slot price index: {}", *order_ticket_ptr, previous_current_price_index);
        } else {
          FWLOGDEBUG("{} already removed from slot price index: {}", *order_ticket_ptr, previous_current_price_index);
        }
#else
        mode_price_index->erase(previous_current_price_index);
#endif
      }
    } else {
      if (previous_fixed_price_index.is_valid()) {
// 从老价格索引移除
#ifdef PROJECT_TRADE_DEBUG_TRACE_ORDER
        if (mode_price_index->erase(previous_fixed_price_index) > 0) {
          FWLOGDEBUG("{} remove from slot price index: {}", *order_ticket_ptr, previous_fixed_price_index);
        } else {
          FWLOGDEBUG("{} already removed from slot price index: {}", *order_ticket_ptr, previous_fixed_price_index);
        }
#else
        mode_price_index->erase(previous_fixed_price_index);
#endif
      }
    }
    if (is_trading) {
      // 添加到新价格索引移除
      if (price_mode == atfw::trade::EN_TRADE_PRICE_MODE_CURRENT) {
        mode_price_index->insert_or_assign(current_price_index, order_ticket_ptr);
#ifdef PROJECT_TRADE_DEBUG_TRACE_ORDER
        FWLOGDEBUG("{} add into slot price index: {}", *order_ticket_ptr, current_price_index);
#endif
      } else {
        mode_price_index->insert_or_assign(fixed_price_index, order_ticket_ptr);
        order_ticket::manager_accessor::set_stored_slot_fixed_price_index(*order_ticket_ptr, fixed_price_index);
#ifdef PROJECT_TRADE_DEBUG_TRACE_ORDER
        FWLOGDEBUG("{} add into slot price index: {}", *order_ticket_ptr, fixed_price_index);
#endif
      }
    }
    auto& product_price_info = slot_data.local_slot_product_onsale_ticket_index[order_ticket_ptr->get_product_key()]
                                   .product_single_price_info[price_mode];
    // 更新完上架后，更新特定价格统计（最低价等）
    do {
      int64_t new_min_price = 0;
      do {
        if (mode_price_index->empty()) {
          break;
        }
        new_min_price = mode_price_index->begin()->first.price;
      } while (false);

      // 低价不变
      if (product_price_info.min_price() == new_min_price) {
        break;
      }
      product_price_info.set_min_price(new_min_price);

    } while (false);
  }
  order_ticket::manager_accessor::set_stored_slot_price_index(*order_ticket_ptr, current_price_index);
}

void global_order_manager::update_order_ticket_global_price_index(
    rpc::context& ctx, const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr,
    slot_data_set_type& slot_data) {
  if (!order_ticket_ptr) {
    return;
  }

  auto previous_current_price_index = order_ticket_ptr->get_stored_global_current_price_index();
  auto current_price_index = order_ticket_ptr->get_current_price_index();
  auto previous_fixed_price_index = order_ticket_ptr->get_stored_global_fixed_price_index();
  auto fixed_price_index = order_ticket_ptr->get_fixed_price_index();

  // Labels are in writable data
  bool is_trading = order_ticket_ptr->is_trading() && order_ticket_ptr->is_writeable();
  if (!is_trading) {
    current_price_index = order_ticket::get_invalid_price_index();
  }
  if (previous_current_price_index == current_price_index) {
    return;
  }

  // 全局索引更新
  if (previous_current_price_index.is_valid()) {
    internal_algorithm_for_order_ticket_price::remove_global_current_price_index(
        ctx, *this, previous_current_price_index, order_ticket_ptr);
  }
  if (previous_fixed_price_index.is_valid()) {
    internal_algorithm_for_order_ticket_price::remove_global_fixed_price_index(ctx, *this, previous_fixed_price_index,
                                                                               order_ticket_ptr);
  }
  if (is_trading) {
    internal_algorithm_for_order_ticket_price::add_global_current_price_index(ctx, *this, current_price_index,
                                                                              order_ticket_ptr);
    if (fixed_price_index.is_valid()) {
      internal_algorithm_for_order_ticket_price::add_global_fixed_price_index(ctx, *this, fixed_price_index,
                                                                              order_ticket_ptr);
    }
  }

  order_ticket::manager_accessor::set_stored_global_current_price_index(*order_ticket_ptr, current_price_index);
  order_ticket::manager_accessor::set_stored_global_fixed_price_index(*order_ticket_ptr, fixed_price_index);

  // sp on sale metrics
  if (order_ticket_ptr->is_trading() && order_ticket_ptr->is_sales_order()) {
    auto& key = order_ticket_ptr->get_product_key();
    auto sale_price = order_ticket_ptr->get_current_price();
    bool is_sale_main_slot = check_product_is_in_sale_main_slot(key, slot_data);
    std::shared_ptr<metrics_sp_data> sp_metrics_data = mutable_sp_price_count_metrics_data(
        key.area_code(), key.trade_market_id(), key.trade_product_id(), is_sale_main_slot);
    if (sp_metrics_data) {
      if (sp_metrics_data->price_count_map.find(sale_price) == sp_metrics_data->price_count_map.end()) {
        sp_metrics_data->price_count_map[sale_price] =
            atfw::memory::object_allocator::make_shared<std::atomic<int64_t>>(0);
      }

      sp_metrics_data->total_count += 1;
      *sp_metrics_data->price_count_map[sale_price] += 1;
    }
  }
}

global_order_manager::global_type_index_data_type* global_order_manager::get_global_type_index_set(
    global_area_index_data_type& data_set, int32_t area_code, int32_t order_type) {
  if (area_code < 0) {
    return nullptr;
  }

  auto area_iter = data_set.area_index.find(area_code);
  if (area_iter == data_set.area_index.end()) {
    return nullptr;
  }

  if (!area_iter->second) {
    return nullptr;
  }

  auto type_iter = area_iter->second->find(order_type);
  if (type_iter == area_iter->second->end()) {
    return nullptr;
  }

  return &type_iter->second;
}

global_order_manager::global_type_index_data_type* global_order_manager::mutable_global_type_index_set(
    global_area_index_data_type& data_set, int32_t area_code, int32_t order_type) {
  if (area_code < 0) {
    return nullptr;
  }

  auto& area_ptr = data_set.area_index[area_code];
  if (!area_ptr) {
    area_ptr.reset(new global_market_index_map_type());
  }
  if (!area_ptr) {
    return nullptr;
  }

  auto& type_ptr = (*area_ptr)[order_type];
  return &type_ptr;
}

global_order_manager::global_market_index_data_type* global_order_manager::get_global_market_index_set(
    global_type_index_data_type& data_set, int32_t trade_market_id) {
  auto market_iter = data_set.market_index.find(trade_market_id);
  if (market_iter == data_set.market_index.end()) {
    return nullptr;
  }

  return market_iter->second.get();
}

void global_order_manager::cleanup_global_market_index_set(global_type_index_data_type& data_set,
                                                           int32_t trade_market_id) {
  auto market_iter = data_set.market_index.find(trade_market_id);
  if (market_iter == data_set.market_index.end()) {
    return;
  }

  auto& current_price_index =
      market_iter->second->price_mode_price_index[atfw::trade::EN_TRADE_PRICE_MODE_CURRENT].price_index;
  if (current_price_index.empty() && market_iter->second->recommend_score_index.empty()) {
    data_set.market_index.erase(market_iter);
  }
}

global_order_manager::global_market_index_data_type* global_order_manager::mutable_global_market_index_set(
    global_type_index_data_type& data_set, int32_t trade_market_id) {
  auto& market_ptr = data_set.market_index[trade_market_id];
  if (!market_ptr) {
    market_ptr.reset(new global_market_index_data_type());
  }

  return market_ptr.get();
}

global_order_manager::global_market_index_data_type* global_order_manager::get_global_market_index_set(
    global_area_index_data_type& data_set, int32_t area_code, int32_t order_type, int32_t trade_market_id) {
  auto type_ptr = get_global_type_index_set(data_set, area_code, order_type);
  if (nullptr == type_ptr) {
    return nullptr;
  }

  return get_global_market_index_set(*type_ptr, trade_market_id);
}

global_order_manager::global_market_index_data_type* global_order_manager::mutable_global_market_index_set(
    global_area_index_data_type& data_set, int32_t area_code, int32_t order_type, int32_t trade_market_id) {
  auto type_ptr = mutable_global_type_index_set(data_set, area_code, order_type);
  if (nullptr == type_ptr) {
    return nullptr;
  }

  return mutable_global_market_index_set(*type_ptr, trade_market_id);
}

namespace {

template <class Value, class Hasher, class EqualTo, class TOption, class Allocator>
static void internal_maybe_gc_global_index(
    atfw::util::time::time_utility::raw_time_t now, int32_t area_code, int32_t order_type, bool& has_remove,
    atfw::util::memory::lru_map<atfw::trade_api::product_label_view_key, Value, Hasher, EqualTo, TOption, Allocator>&
        index_view) {
  while (!index_view.empty()) {
    if (!index_view.front().second) {
      index_view.erase(index_view.begin());
      has_remove = true;
      continue;
    }

    bool need_remove_first = false;
    if (now > index_view.front().second->expired_timepoint) {
      uint32_t index_view_cache_min_count =
          logic_config::me()->get_server_cfg().tradesvr().order().index_view_cache_min_count();
      if (index_view_cache_min_count <= 0) {
        index_view_cache_min_count = 4;
      }
      if (index_view.size() > index_view_cache_min_count) {
        need_remove_first = true;
      }
    } else {
      uint32_t index_view_cache_max_count =
          logic_config::me()->get_server_cfg().tradesvr().order().index_view_cache_max_count();
      if (index_view_cache_max_count <= 0) {
        index_view_cache_max_count = 64;
      }
      if (index_view.size() > index_view_cache_max_count) {
        need_remove_first = true;
      }
    }

    if (!need_remove_first) {
      break;
    }

    {
      auto& key = index_view.begin()->first;
      FWLOGDEBUG(
          "index view (area_code={}, order_type={}, market_id={}, major_type={}, minor_type={}) cache in global "
          "index with {} indexes is removed",
          area_code, order_type, key.get_search_rule().trade_market_id(),
          static_cast<int32_t>(key.get_search_rule().major_index_type()),
          static_cast<int32_t>(key.get_search_rule().minor_index_type()),
          index_view.begin()->second->view_index.size());
    }
    index_view.erase(index_view.begin());
    has_remove = true;
  }
}
}  // namespace

void global_order_manager::maybe_gc_global_index(int32_t area_code, int32_t order_type,
                                                 global_type_index_data_type& global_index_data,
                                                 const std::shared_ptr<metrics_market_data>& metrics_data) {
  if (global_index_data.index_view_price_index.empty() && global_index_data.index_view_recommend_score_index.empty()) {
    return;
  }

  auto now = atfw::util::time::time_utility::now();
  bool has_remove = false;
  internal_maybe_gc_global_index(now, area_code, order_type, has_remove, global_index_data.index_view_price_index);
  internal_maybe_gc_global_index(now, area_code, order_type, has_remove,
                                 global_index_data.index_view_recommend_score_index);

  if (has_remove && metrics_data) {
    metrics_data->index_view_count.store(
        static_cast<int64_t>(global_index_data.index_view_price_index.size() +
                             global_index_data.index_view_recommend_score_index.size()),
        std::memory_order_release);
  }
}

void global_order_manager::process_recycle_order_ticket(
    rpc::context& ctx, atfw::util::memory::strong_rc_ptr<order_ticket> order_ticket_ptr, bool force_remove) {
  if (!order_ticket_ptr) {
    return;
  }

  if (order_ticket_ptr->get_slot_id() <= 0) {
    FWLOGERROR("slot {}:{} process_recycle_order_ticket order id {} slot_id <= 0. return",
               order_ticket_ptr->get_area_code(), order_ticket_ptr->get_slot_id(),
               order_ticket_ptr->get_order_ticket_id());
    return;
  }
  order_ticket::manager_accessor::downgrade_to_readable(ctx, *order_ticket_ptr);

  atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
  slot_data_set_type* slot_data = nullptr;
  mutable_slot_data(ctx, order_ticket_ptr->get_area_code(), order_ticket_ptr->get_slot_id(), false, slot_group,
                    slot_data);
  if (!slot_group || !slot_data) {
    FWLOGERROR("slot {}:{} process_recycle_order_ticket order id {} !slot_group || !slot_data. return",
               order_ticket_ptr->get_area_code(), order_ticket_ptr->get_slot_id(),
               order_ticket_ptr->get_order_ticket_id());
    return;
  }

  // FWLOGDEBUG("{} process_recycle_order_ticket order id force_remove {}", *order_ticket_ptr, force_remove);

  // 移动到Recycle队列
  do {
    remove_from_slot(*slot_data, order_ticket_ptr->get_order_ticket_id(), force_remove, closing_);

    // 注册广播
    mark_need_broadcast(order_ticket_ptr);
  } while (false);

  // 移除Slot价格索引
  {
    auto price_index_key = order_ticket_ptr->get_stored_slot_price_index();

    auto& order_type_index_map = slot_data->slot_order_type_ticket_price_index[order_ticket_ptr->get_order_type()];
    auto price_index_set = order_type_index_map.find(order_ticket_ptr->get_product_key());
    if (price_index_set != order_type_index_map.end()) {
      if (price_index_set->second) {
        price_index_set->second->erase(price_index_key);
      }

      if (!price_index_set->second || price_index_set->second->empty()) {
        order_type_index_map.erase(price_index_set);
      }
    }

    auto& price_mode_index_map = slot_data->slot_price_mode_price_index[atfw::trade::EN_TRADE_PRICE_MODE_CURRENT];
    price_index_set = price_mode_index_map.find(order_ticket_ptr->get_product_key());
    if (price_index_set != price_mode_index_map.end()) {
      if (price_index_set->second) {
        price_index_set->second->erase(price_index_key);
      }

      if (!price_index_set->second || price_index_set->second->empty()) {
        price_mode_index_map.erase(price_index_set);
      }
    }

    order_ticket::manager_accessor::set_stored_slot_price_index(*order_ticket_ptr,
                                                                order_ticket::get_invalid_price_index());
  }

  {
    auto price_index_key = order_ticket_ptr->get_stored_slot_fixed_price_index();
    auto& price_mode_index_map = slot_data->slot_price_mode_price_index[atfw::trade::EN_TRADE_PRICE_MODE_FIXED];
    auto price_index_set = price_mode_index_map.find(order_ticket_ptr->get_product_key());
    if (price_index_set != price_mode_index_map.end()) {
      if (price_index_set->second) {
        price_index_set->second->erase(price_index_key);
      }

      if (!price_index_set->second || price_index_set->second->empty()) {
        price_mode_index_map.erase(price_index_set);
      }
    }
    order_ticket::manager_accessor::set_stored_slot_fixed_price_index(*order_ticket_ptr,
                                                                      order_ticket::get_invalid_price_index());
  }

  // 移除Global价格索引
  {
    auto price_index_key = order_ticket_ptr->get_stored_global_current_price_index();

    if (price_index_key.is_valid()) {
      internal_algorithm_for_order_ticket_price::remove_global_current_price_index(ctx, *this, price_index_key,
                                                                                   order_ticket_ptr);

      order_ticket::manager_accessor::set_stored_global_current_price_index(*order_ticket_ptr,
                                                                            order_ticket::get_invalid_price_index());
    }

    auto previous_fixed_price_index = order_ticket_ptr->get_stored_global_fixed_price_index();
    if (previous_fixed_price_index.is_valid()) {
      internal_algorithm_for_order_ticket_price::remove_global_fixed_price_index(ctx, *this, previous_fixed_price_index,
                                                                                 order_ticket_ptr);

      order_ticket::manager_accessor::set_stored_global_fixed_price_index(*order_ticket_ptr,
                                                                          order_ticket::get_invalid_price_index());
    }
  }
  // 移除推荐索引
  internal_algorithm_for_order_ticket_recommend_score::update_order_ticket_global_recommend_index(ctx, *this,
                                                                                                  order_ticket_ptr);
}

void global_order_manager::process_restore_order_ticket(
    rpc::context& ctx, atfw::util::memory::strong_rc_ptr<order_ticket> order_ticket_ptr) {
  if (!order_ticket_ptr) {
    return;
  }

  if (!order_ticket_ptr->is_readable()) {
    return;
  }

  if (order_ticket_ptr->get_slot_id() <= 0 || order_ticket_ptr->get_order_ticket_id() <= 0) {
    return;
  }

  if (order_ticket_ptr->is_final_finished()) {
    return;
  }

  atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
  slot_data_set_type* slot_data = nullptr;
  mutable_slot_data(ctx, order_ticket_ptr->get_area_code(), order_ticket_ptr->get_slot_id(), false, slot_group,
                    slot_data);
  if (!slot_group || !slot_data) {
    return;
  }

#ifdef PROJECT_TRADE_DEBUG_TRACE_ORDER
  FWLOGINFO("{} restore from recycle bin", *order_ticket_ptr);
#else
  FWLOGDEBUG("{} restore from recycle bin", *order_ticket_ptr);
#endif
  insert_or_update_into_slot(*slot_data, order_ticket_ptr);

  setup_order_ticket_timer_and_price_index(ctx, order_ticket_ptr, false);
  insert_slot_timer(slot_group, *slot_data);
}

void global_order_manager::fetch_area_slots_with_cache(std::unique_ptr<area_slots_index_type>& out) {
  if (out) {
    return;
  }

  out.reset(new area_slots_index_type(area_slots_));
}

namespace {
template <class Value, class Hasher, class EqualTo, class TOption, class Allocator>
static atfw::util::memory::strong_rc_ptr<Value> internal_get_index_view_cache(
    atfw::util::memory::lru_map<atfw::trade_api::product_label_view_key, Value, Hasher, EqualTo, TOption, Allocator>&
        index_view,
    const atfw::trade_api::product_label_view_key& view_key,
    std::chrono::system_clock::time_point next_expired_timepoint) {
  auto index_view_iter = index_view.find(view_key, true);
  if (index_view_iter == index_view.end()) {
    return nullptr;
  }

  // 命中视图索引时，之前的搜索数量必须大于等于本次
  if (index_view_iter->second) {
    index_view_iter->second->expired_timepoint = next_expired_timepoint;

    return index_view_iter->second;
  }

  index_view.erase(index_view_iter);
  return nullptr;
}

template <class Value, class Hasher, class EqualTo, class TOption, class Allocator>
std::pair<bool, atfw::util::memory::strong_rc_ptr<Value>> internal_mutable_index_view_price_index(
    bool& has_changed,
    atfw::util::memory::lru_map<atfw::trade_api::product_label_view_key, Value, Hasher, EqualTo, TOption, Allocator>&
        index_view,
    const atfw::trade_api::product_label_view_key& view_key,
    std::chrono::system_clock::time_point next_expired_timepoint) {
  bool is_new_index_view_cache = false;
  auto index_view_iter = index_view.find(view_key, true);
  atfw::util::memory::strong_rc_ptr<Value> index_view_cache;
  if (index_view_iter == index_view.end()) {
    index_view_cache = atfw::memory::object_allocator::make_strong_rc<Value>();
    index_view.insert_key_value(view_key, index_view_cache);
    is_new_index_view_cache = true;
    has_changed = true;
  } else {
    if (!index_view_iter->second) {
      index_view.erase(index_view_iter);
      has_changed = true;
    } else {
      index_view_cache = index_view_iter->second;
    }
    if (!index_view_cache) {
      index_view_cache = atfw::memory::object_allocator::make_strong_rc<Value>();
      index_view.insert_key_value(view_key, index_view_cache);
      is_new_index_view_cache = true;
      has_changed = true;
    }
  }

  if (index_view_cache) {
    index_view_cache->expired_timepoint = next_expired_timepoint;

    if (is_new_index_view_cache) {
      index_view_cache->more_data = true;
    }
  }

  return {is_new_index_view_cache, index_view_cache};
}
}  // namespace

atfw::util::memory::strong_rc_ptr<global_order_manager::index_view_price_cache_type>
global_order_manager::get_index_view_price_index(global_type_index_data_type& global_index,
                                                 const atfw::trade_api::product_label_view_key& view_key,
                                                 std::chrono::system_clock::time_point next_expired_timepoint) {
  return internal_get_index_view_cache(global_index.index_view_price_index, view_key, next_expired_timepoint);
}

std::pair<bool, atfw::util::memory::strong_rc_ptr<global_order_manager::index_view_price_cache_type>>
global_order_manager::mutable_index_view_price_index(global_type_index_data_type& global_index,
                                                     const atfw::trade_api::product_label_view_key& view_key,
                                                     std::chrono::system_clock::time_point next_expired_timepoint,
                                                     const std::shared_ptr<metrics_market_data>& metrics_data) {
  bool has_change = false;
  auto ret = internal_mutable_index_view_price_index(has_change, global_index.index_view_price_index, view_key,
                                                     next_expired_timepoint);

  if (has_change && metrics_data) {
    metrics_data->index_view_count.store(static_cast<int64_t>(global_index.index_view_price_index.size() +
                                                              global_index.index_view_recommend_score_index.size()),
                                         std::memory_order_release);
  }

  return ret;
}

atfw::util::memory::strong_rc_ptr<global_order_manager::index_view_recommend_score_cache_type>
global_order_manager::get_index_view_recommend_score_index(
    global_type_index_data_type& global_index, const atfw::trade_api::product_label_view_key& view_key,
    std::chrono::system_clock::time_point next_expired_timepoint) {
  return internal_get_index_view_cache(global_index.index_view_recommend_score_index, view_key, next_expired_timepoint);
}

std::pair<bool, atfw::util::memory::strong_rc_ptr<global_order_manager::index_view_recommend_score_cache_type>>
global_order_manager::mutable_index_view_recommend_score_index(
    global_type_index_data_type& global_index, const atfw::trade_api::product_label_view_key& view_key,
    std::chrono::system_clock::time_point next_expired_timepoint,
    const std::shared_ptr<metrics_market_data>& metrics_data) {
  bool has_change = false;
  auto ret = internal_mutable_index_view_price_index(has_change, global_index.index_view_recommend_score_index,
                                                     view_key, next_expired_timepoint);

  if (has_change && metrics_data) {
    metrics_data->index_view_count.store(static_cast<int64_t>(global_index.index_view_price_index.size() +
                                                              global_index.index_view_recommend_score_index.size()),
                                         std::memory_order_release);
  }

  return ret;
}

void global_order_manager::fetch_lock_foreach_forward(
    const order_ticket_price_map_type& data_source,
    const PROJECT_NAMESPACE_ID::atfw::trade::SSTradeOrderPriceIdBoundUnit& price_unit,
    const atfw::trade::trade_order_fetch_lock_data& lock_data, bool check_transaction_lock,
    std::unordered_set<int64_t>* selected_order_ids,
    atfw::util::nostd::function_ref<bool(const atfw::util::memory::strong_rc_ptr<order_ticket>&)> fn) {
  time_t now = atfw::util::time::time_utility::get_now();

  // lower_bound
  auto order_iter = data_source.begin();
  atfw::trade::EnTradePriceMode price_mode = atfw::trade::EN_TRADE_PRICE_MODE_CURRENT;
  if (order_iter != data_source.end()) {
    price_mode = order_iter->first.price_type;
  }
  if (price_unit.bound_min().price() > 0 || price_unit.bound_min().trade_order_ticket_id() > 0) {
    order_iter = data_source.lower_bound(trade_order_ticket_price_index_key{
        price_mode, price_unit.bound_min().price(), price_unit.bound_min().trade_order_ticket_id()});
  }
  if (order_iter == data_source.end()) {
    return;
  }

  // upper_bound
  int64_t bound_max_price = std::numeric_limits<int64_t>::max();
  int64_t bound_max_order_ticket_id = std::numeric_limits<int64_t>::max();
  if (price_unit.has_bound_max()) {
    if (price_unit.bound_max().price() > 0) {
      bound_max_price = price_unit.bound_max().price();
    }
    if (price_unit.bound_max().trade_order_ticket_id() > 0) {
      bound_max_order_ticket_id = price_unit.bound_max().trade_order_ticket_id();
    }
  }

  int64_t finish_skip_counter = 0;
  int64_t unlockable_skip_counter = 0;

  for (; order_iter != data_source.end(); ++order_iter) {
    if (!(order_iter->second)) {
      continue;
    }

    // 到上限跳过
    if (order_iter->first >=
        trade_order_ticket_price_index_key{price_mode, bound_max_price, bound_max_order_ticket_id}) {
      break;
    }

    // 跳过已锁住的委托单
    if (check_transaction_lock && !order_iter->second->lockable()) {
      continue;
    }

    // 定时器可能延迟触发，跳过已过期商品
    if (order_iter->second->is_finished() || now >= order_iter->second->get_expire_timepoint().first) {
      ++finish_skip_counter;
      continue;
    }

    // Fetch锁抢占检查
    if (!order_iter->second->fetch_lockable(lock_data.lock_by_server_id(), lock_data.lock_by_server_name(),
                                            lock_data.lock_type())) {
      ++unlockable_skip_counter;
      continue;
    }

    if (nullptr != selected_order_ids) {
      if (selected_order_ids->end() != selected_order_ids->find(order_iter->second->get_order_ticket_id())) {
        continue;
      }
      selected_order_ids->insert(order_iter->second->get_order_ticket_id());
    }

    if (!fn(order_iter->second)) {
      break;
    }
  }

  if (finish_skip_counter > 0) {
    metrics_data_.order_ticket_fetch_lock_fetch_finish_skip_counter.fetch_add(finish_skip_counter,
                                                                              std::memory_order_release);
  }

  if (unlockable_skip_counter > 0) {
    metrics_data_.order_ticket_fetch_lock_fetch_unlockable_skip_counter.fetch_add(unlockable_skip_counter,
                                                                                  std::memory_order_release);
  }
}

void global_order_manager::fetch_lock_foreach_backward(
    const order_ticket_price_map_type& data_source,
    const PROJECT_NAMESPACE_ID::atfw::trade::SSTradeOrderPriceIdBoundUnit& price_unit,
    const atfw::trade::trade_order_fetch_lock_data& lock_data, bool check_transaction_lock,
    std::unordered_set<int64_t>* selected_order_ids,
    atfw::util::nostd::function_ref<bool(const atfw::util::memory::strong_rc_ptr<order_ticket>&)> fn) {
  time_t now = atfw::util::time::time_utility::get_now();

  int64_t bound_min_price = price_unit.bound_min().price();
  int64_t bound_min_order_ticket_id = price_unit.bound_min().trade_order_ticket_id();

  // FWLOGDEBUG("{}:{}:{} slot_id {} bound_min_price {}", req.product_key().area_code(),
  //            req.product_key().trade_market_id(), req.product_key().trade_product_id(), slot_id,
  //            bound_min_price);

  // upper_bound
  order_ticket_price_map_type::const_iterator order_iter = data_source.end();
  atfw::trade::EnTradePriceMode price_mode = atfw::trade::EN_TRADE_PRICE_MODE_CURRENT;
  if (order_iter != data_source.end()) {
    price_mode = order_iter->first.price_type;
  }
  if (price_unit.bound_max().price() > 0 || price_unit.bound_max().trade_order_ticket_id() > 0) {
    int64_t bound_max_price = std::numeric_limits<int64_t>::max();
    if (price_unit.bound_max().price() > 0) {
      bound_max_price = price_unit.bound_max().price();
    }
    order_iter = data_source.lower_bound(trade_order_ticket_price_index_key{
        price_mode, bound_max_price, price_unit.bound_max().trade_order_ticket_id()});

    // 第一个就超出范围
    if (order_iter == data_source.begin()) {
      return;
    }

    if (order_iter != data_source.end()) {
      --order_iter;
    }
  }

  // 未限制或所有订单都低于最高限制，则取最后一个
  if (order_iter == data_source.end()) {
    order_iter = data_source.lower_bound(data_source.rbegin()->first);
  }

  if (order_iter == data_source.end()) {
    return;
  }

  int64_t finish_skip_counter = 0;
  int64_t unlockable_skip_counter = 0;

  while (true) {
    if (!order_iter->second) {
      if (order_iter == data_source.begin()) {
        break;
      } else {
        --order_iter;
      }
      continue;
    }

    // 跳过已锁住的委托单
    if (check_transaction_lock && !order_iter->second->lockable()) {
      if (order_iter == data_source.begin()) {
        break;
      } else {
        --order_iter;
      }
      continue;
    }

    // 到下限跳过
    if (order_iter->first <
        trade_order_ticket_price_index_key{price_mode, bound_min_price, bound_min_order_ticket_id}) {
      // FWLOGDEBUG("{}:{}:{} slot_id {} order_iter price {} < bound_min_price {}.break",
      //            req.product_key().area_code(), req.product_key().trade_market_id(),
      //            req.product_key().trade_product_id(), slot_id, order_iter->first.first, bound_min_price);
      break;
    }

    // 定时器可能延迟触发，跳过已过期商品
    if (order_iter->second->is_finished() || now >= order_iter->second->get_expire_timepoint().first) {
      if (order_iter == data_source.begin()) {
        break;
      } else {
        --order_iter;
      }

      ++finish_skip_counter;
      continue;
    }

    // Fetch锁抢占检查
    if (!order_iter->second->fetch_lockable(lock_data.lock_by_server_id(), lock_data.lock_by_server_name(),
                                            lock_data.lock_type())) {
      // FWLOGDEBUG("{}:{}:{} slot_id {} !fetch_lockable.continue", req.product_key().area_code(),
      //            req.product_key().trade_market_id(), req.product_key().trade_product_id(), slot_id);

      if (order_iter == data_source.begin()) {
        break;
      } else {
        --order_iter;
      }
      ++unlockable_skip_counter;
      continue;
    }

    if (nullptr != selected_order_ids) {
      if (selected_order_ids->end() != selected_order_ids->find(order_iter->second->get_order_ticket_id())) {
        if (order_iter == data_source.begin()) {
          break;
        } else {
          --order_iter;
          continue;
        }
      }
      selected_order_ids->insert(order_iter->second->get_order_ticket_id());
    }

    if (!fn(order_iter->second)) {
      break;
    }

    if (order_iter == data_source.begin()) {
      break;
    } else {
      --order_iter;
    }
  }

  if (finish_skip_counter > 0) {
    metrics_data_.order_ticket_fetch_lock_fetch_finish_skip_counter.fetch_add(finish_skip_counter,
                                                                              std::memory_order_release);
  }

  if (unlockable_skip_counter > 0) {
    metrics_data_.order_ticket_fetch_lock_fetch_unlockable_skip_counter.fetch_add(unlockable_skip_counter,
                                                                                  std::memory_order_release);
  }
}

void global_order_manager::trade_slot_transfer_notify(
    rpc::context& ctx,
    const ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeOrderSlotTransferSync>& transfer_data) {
  for (auto& data : transfer_data) {
    FWLOGDEBUG(
        "slot {}:{} order_type {} etcd_revision {} slot_distribute_etcd_current_revision_ {}, "
        "slot_distribute_etcd_next_revision_ {}",
        data.area_code(), data.slot_id(), data.order_type(), data.etcd_revision(),
        slot_distribute_etcd_current_revision_, slot_distribute_etcd_next_revision_);
    if (data.etcd_revision() > slot_distribute_etcd_next_revision_) {
      // 当前节点的ectd版本已经落后，目前先丢弃对应的transfer_notify消息，防止来回转发
      FWLOGWARNING(
          "data.etcd_revision {} bigger than current slot_distribute_etcd_next_revision_ {}. drop "
          "trade_slot_transfer_notify message",
          data.etcd_revision(), slot_distribute_etcd_next_revision_);
      continue;
    }
    switch (data.order_type()) {
      case atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder: {
        auto server_node = atfw::trade_api::get_server_node_of_purchase_slot(data.area_code(), data.slot_id());
        if (!server_node || server_node->get_discovery_info().id() != logic_config::me()->get_local_server_id()) {
          protobuf_copy_message(*pending_notify_transfer_.Add(), data);
        } else {
          atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
          slot_data_set_type* slot_data = nullptr;
          mutable_slot_data(ctx, data.area_code(), data.slot_id(), false, slot_group, slot_data);
          if (!slot_group || !slot_data) {
            continue;
          }
          slot_data->purchase_db_data.writable_timepoint = std::chrono::system_clock::from_time_t(0);

          schedule_slot_timer(slot_group, *slot_data);
        }
        break;
      }
      case atfw::trade::DTradeOrderTicketMeta::kSalesOrder: {
        auto server_node = atfw::trade_api::get_server_node_of_sales_slot(data.area_code(), data.slot_id());
        if (!server_node || server_node->get_discovery_info().id() != logic_config::me()->get_local_server_id()) {
          protobuf_copy_message(*pending_notify_transfer_.Add(), data);
        } else {
          atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
          slot_data_set_type* slot_data = nullptr;
          mutable_slot_data(ctx, data.area_code(), data.slot_id(), false, slot_group, slot_data);
          if (!slot_group || !slot_data) {
            continue;
          }
          slot_data->sales_db_data.writable_timepoint = std::chrono::system_clock::from_time_t(0);

          schedule_slot_timer(slot_group, *slot_data);
        }
        break;
      }
      case atfw::trade::DTradeOrderTicketMeta::kAuctionOrder: {
        auto server_node = atfw::trade_api::get_server_node_of_auction_slot(data.area_code(), data.slot_id());
        if (!server_node || server_node->get_discovery_info().id() != logic_config::me()->get_local_server_id()) {
          protobuf_copy_message(*pending_notify_transfer_.Add(), data);
        } else {
          atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
          slot_data_set_type* slot_data = nullptr;
          mutable_slot_data(ctx, data.area_code(), data.slot_id(), false, slot_group, slot_data);
          if (!slot_group || !slot_data) {
            continue;
          }
          slot_data->auction_db_data.writable_timepoint = std::chrono::system_clock::from_time_t(0);

          schedule_slot_timer(slot_group, *slot_data);
        }
        break;
      }
      default: {
        break;
      }
    }
  }
}

void global_order_manager::setup_metrics() {
  // 一秒内IO数
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_order", {"trade_order_second_max_io_count", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }
        metrics_global_data& metrics_data = global_order_manager::me()->metrics_data_;
        int64_t value = metrics_data.second_max_io_count.load(std::memory_order_acquire);
        metrics_data.second_max_io_count.store(metrics_data.second_current_max_io_count, std::memory_order_release);
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(result, value);
      });

  // 一分钟内IO数
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_order", {"trade_order_minute_max_io_count", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }

        metrics_global_data& metrics_data = global_order_manager::me()->metrics_data_;
        int64_t value = metrics_data.minute_max_io_count.load(std::memory_order_acquire);
        metrics_data.minute_max_io_count.store(metrics_data.minute_current_max_io_count, std::memory_order_release);
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(result, value);
      });

  // order ticket DB read 重试计数
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_order",
      {"trade_order_ticket_db_retry_read_counter", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }
        metrics_global_data& metrics_data = global_order_manager::me()->metrics_data_;
        int64_t value = metrics_data.order_ticket_db_retry_read_counter.load(std::memory_order_acquire);
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(result, value);
      });

  // cache order ticket counter
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_order",
      {"trade_order_ticket_id_in_onsale_cache_counter", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }
        metrics_global_data& metrics_data = global_order_manager::me()->metrics_data_;
        int64_t value = metrics_data.onsale_order_ticket_id_cache_counter.load(std::memory_order_acquire);
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(result, value);
      });

  // order ticket DB write 重试计数
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_order",
      {"trade_order_ticket_db_retry_write_counter", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }
        metrics_global_data& metrics_data = global_order_manager::me()->metrics_data_;
        int64_t value = metrics_data.order_ticket_db_retry_write_counter.load(std::memory_order_acquire);
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(result, value);
      });

  // Fetch 订单成功
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_order",
      {"order_ticket_fetch_lock_fetch_return_counter", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }
        metrics_global_data& metrics_data = global_order_manager::me()->metrics_data_;
        int64_t value =
            metrics_data.order_ticket_fetch_lock_fetch_return_counter.exchange(0, std::memory_order_acq_rel);
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(result, value);
      });

  // Fetch 订单跳过（锁冲突）
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_order",
      {"order_ticket_fetch_lock_fetch_unlockable_skip_counter", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }
        metrics_global_data& metrics_data = global_order_manager::me()->metrics_data_;
        int64_t value =
            metrics_data.order_ticket_fetch_lock_fetch_unlockable_skip_counter.exchange(0, std::memory_order_acq_rel);
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(result, value);
      });

  // Fetch 订单跳过（已完成）
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_order",
      {"order_ticket_fetch_lock_fetch_finish_skip_counter", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }
        metrics_global_data& metrics_data = global_order_manager::me()->metrics_data_;
        int64_t value =
            metrics_data.order_ticket_fetch_lock_fetch_finish_skip_counter.exchange(0, std::memory_order_acq_rel);
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(result, value);
      });

  // Fetch Lock 请求
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_order", {"order_ticket_fetch_lock_req_counter", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }
        metrics_global_data& metrics_data = global_order_manager::me()->metrics_data_;
        int64_t value = metrics_data.order_ticket_fetch_lock_req_counter.exchange(0, std::memory_order_acq_rel);
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(result, value);
      });

  // Fetch Lock 订单成功
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_order",
      {"order_ticket_fetch_lock_lock_success_counter", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }
        metrics_global_data& metrics_data = global_order_manager::me()->metrics_data_;
        int64_t value =
            metrics_data.order_ticket_fetch_lock_lock_success_counter.exchange(0, std::memory_order_acq_rel);
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(result, value);
      });

  // Fetch Lock 订单失败(锁冲突或已结束)
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_order",
      {"order_ticket_fetch_lock_lock_failed_counter", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }
        metrics_global_data& metrics_data = global_order_manager::me()->metrics_data_;
        int64_t value = metrics_data.order_ticket_fetch_lock_lock_failed_counter.exchange(0, std::memory_order_acq_rel);
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(result, value);
      });

  // Fetch Unlock 订单成功
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_order",
      {"order_ticket_fetch_lock_unlock_success_counter", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }
        metrics_global_data& metrics_data = global_order_manager::me()->metrics_data_;
        int64_t value =
            metrics_data.order_ticket_fetch_lock_unlock_success_counter.exchange(0, std::memory_order_acq_rel);
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(result, value);
      });

  // Fetch Unlock 订单失败(锁冲突或已结束)
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_order",
      {"order_ticket_fetch_lock_unlock_failed_counter", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }
        metrics_global_data& metrics_data = global_order_manager::me()->metrics_data_;
        int64_t value =
            metrics_data.order_ticket_fetch_lock_unlock_failed_counter.exchange(0, std::memory_order_acq_rel);
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(result, value);
      });

  // Fetch 订单Meta计数
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_order",
      {"order_ticket_fetch_order_ticket_meta_counter", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }
        metrics_global_data& metrics_data = global_order_manager::me()->metrics_data_;
        int64_t value =
            metrics_data.order_ticket_fetch_order_ticket_meta_counter.exchange(0, std::memory_order_acq_rel);
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(result, value);
      });

  // Fetch 订单Details计数
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_order",
      {"order_ticket_fetch_order_ticket_details_counter", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }
        metrics_global_data& metrics_data = global_order_manager::me()->metrics_data_;
        int64_t value =
            metrics_data.order_ticket_fetch_order_ticket_details_counter.exchange(0, std::memory_order_acq_rel);
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(result, value);
      });

  // Dump 订单 Snapshot 计数
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_order",
      {"order_ticket_dump_order_ticket_wal_snapshot_counter", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }
        metrics_global_data& metrics_data = global_order_manager::me()->metrics_data_;
        int64_t value =
            metrics_data.order_ticket_dump_order_ticket_wal_snapshot_counter.exchange(0, std::memory_order_acq_rel);
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record(result, value);
      });

  // order ticket 构造函数调用计数
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kCounter, "trade_order",
      {"trade_order_order_ticket_constructor_counter", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }
        std::shared_ptr<::rpc::telemetry::group_type> lifetime;

        metrics_global_data& metrics_data = global_order_manager::me()->metrics_data_;
        int64_t value = metrics_data.order_ticket_constructor_counter_sales.load(std::memory_order_acquire);
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
            result, value, lifetime,
            {{"trade_order_type", static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kSalesOrder)}});

        value = metrics_data.order_ticket_constructor_counter_purchase.load(std::memory_order_acquire);
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
            result, value, lifetime,
            {{"trade_order_type", static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder)}});

        value = metrics_data.order_ticket_constructor_counter_auction.load(std::memory_order_acquire);
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
            result, value, lifetime,
            {{"trade_order_type", static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kAuctionOrder)}});
      });

  // order ticket 析构函数调用计数
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kCounter, "trade_order",
      {"trade_order_order_ticket_destructor_counter", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }
        std::shared_ptr<::rpc::telemetry::group_type> lifetime;

        metrics_global_data& metrics_data = global_order_manager::me()->metrics_data_;
        int64_t value = metrics_data.order_ticket_destructor_counter_sales.load(std::memory_order_acquire);
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
            result, value,
            {{"trade_order_type", static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kSalesOrder)}});

        value = metrics_data.order_ticket_destructor_counter_purchase.load(std::memory_order_acquire);
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
            result, value,
            {{"trade_order_type", static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder)}});

        value = metrics_data.order_ticket_destructor_counter_auction.load(std::memory_order_acquire);
        rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
            result, value,
            {{"trade_order_type", static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kAuctionOrder)}});
      });

  // 更新视图索引索引CPU消耗
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_order", {"trade_order_slot_distribution", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }

        std::shared_ptr<::rpc::telemetry::group_type> lifetime;

        for (auto& area_data : global_order_manager::me()->metrics_data_.area_metric_data) {
          if (!area_data.second) {
            continue;
          }
          for (auto& order_type_data : area_data.second->order_type_metric) {
            if (!order_type_data.second) {
              continue;
            }

            for (auto& slot_dist : order_type_data.second->slot_distribution) {
              rpc::telemetry::trace_attribute_pair_type internal_attributes[] = {
                  {"trade_area_code", area_data.first},
                  {"trade_order_type", order_type_data.first},
                  {"trade_order_slot_id", slot_dist}};

              rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
                  result, 1, lifetime, internal_attributes);
            }
          }
        }
      });

  // 在售商品数
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kCounter, "trade_order", {"trade_order_order_ticket_count", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }

        std::shared_ptr<::rpc::telemetry::group_type> lifetime;
        for (auto& area_data : global_order_manager::me()->metrics_data_.area_metric_data) {
          if (!area_data.second) {
            continue;
          }
          for (auto& order_type_data : area_data.second->order_type_metric) {
            if (!order_type_data.second) {
              continue;
            }

            for (auto& market_data : order_type_data.second->market_metric) {
              if (!market_data.second) {
                continue;
              }

              rpc::telemetry::trace_attribute_pair_type internal_attributes[] = {
                  {"trade_area_code", area_data.first},
                  {"trade_order_type", order_type_data.first},
                  {"trade_market_id", market_data.first}};
              rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
                  result, static_cast<int64_t>(market_data.second->order_ticket_count.load(std::memory_order_acquire)),
                  lifetime, internal_attributes);
            }
          }
        }
      });

  // 索引视图数
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kCounter, "trade_order", {"trade_order_index_view_count", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }

        std::shared_ptr<::rpc::telemetry::group_type> lifetime;
        for (auto& area_data : global_order_manager::me()->metrics_data_.area_metric_data) {
          if (!area_data.second) {
            continue;
          }
          for (auto& order_type_data : area_data.second->order_type_metric) {
            if (!order_type_data.second) {
              continue;
            }

            for (auto& market_data : order_type_data.second->market_metric) {
              if (!market_data.second) {
                continue;
              }

              rpc::telemetry::trace_attribute_pair_type internal_attributes[] = {
                  {"trade_area_code", area_data.first},
                  {"trade_order_type", order_type_data.first},
                  {"trade_market_id", market_data.first}};

              rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
                  result, static_cast<int64_t>(market_data.second->index_view_count.load(std::memory_order_acquire)),
                  lifetime, internal_attributes);
            }
          }
        }
      });

  // 视图索引命中数
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kCounter, "trade_order", {"trade_order_index_view_hit_count", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }

        std::shared_ptr<::rpc::telemetry::group_type> lifetime;
        for (auto& area_data : global_order_manager::me()->metrics_data_.area_metric_data) {
          if (!area_data.second) {
            continue;
          }
          for (auto& order_type_data : area_data.second->order_type_metric) {
            if (!order_type_data.second) {
              continue;
            }

            for (auto& market_data : order_type_data.second->market_metric) {
              if (!market_data.second) {
                continue;
              }

              rpc::telemetry::trace_attribute_pair_type internal_attributes[] = {
                  {"trade_area_code", area_data.first},
                  {"trade_order_type", order_type_data.first},
                  {"trade_market_id", market_data.first}};

              rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
                  result,
                  static_cast<int64_t>(market_data.second->index_view_hit_count.load(std::memory_order_acquire)),
                  lifetime, internal_attributes);
            }
          }
        }
      });

  // 视图索引Miss数
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kCounter, "trade_order", {"trade_order_index_view_miss_count", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }

        std::shared_ptr<::rpc::telemetry::group_type> lifetime;

        for (auto& area_data : global_order_manager::me()->metrics_data_.area_metric_data) {
          if (!area_data.second) {
            continue;
          }
          for (auto& order_type_data : area_data.second->order_type_metric) {
            if (!order_type_data.second) {
              continue;
            }

            for (auto& market_data : order_type_data.second->market_metric) {
              if (!market_data.second) {
                continue;
              }

              rpc::telemetry::trace_attribute_pair_type internal_attributes[] = {
                  {"trade_area_code", area_data.first},
                  {"trade_order_type", order_type_data.first},
                  {"trade_market_id", market_data.first}};

              rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
                  result,
                  static_cast<int64_t>(market_data.second->index_view_miss_count.load(std::memory_order_acquire)),
                  lifetime, internal_attributes);
            }
          }
        }
      });

  // 视图零页索引命中数
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kCounter, "trade_order",
      {"trade_order_index_view_zero_page_hit_count", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }

        std::shared_ptr<::rpc::telemetry::group_type> lifetime;

        for (auto& area_data : global_order_manager::me()->metrics_data_.area_metric_data) {
          if (!area_data.second) {
            continue;
          }
          for (auto& order_type_data : area_data.second->order_type_metric) {
            if (!order_type_data.second) {
              continue;
            }

            for (auto& market_data : order_type_data.second->market_metric) {
              if (!market_data.second) {
                continue;
              }

              rpc::telemetry::trace_attribute_pair_type internal_attributes[] = {
                  {"trade_area_code", area_data.first},
                  {"trade_order_type", order_type_data.first},
                  {"trade_market_id", market_data.first}};

              rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
                  result,
                  static_cast<int64_t>(
                      market_data.second->index_view_zero_page_hit_count.load(std::memory_order_acquire)),
                  lifetime, internal_attributes);
            }
          }
        }
      });

  // 视图零页索引Miss数
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kCounter, "trade_order",
      {"trade_order_index_view_zero_page_miss_count", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }

        std::shared_ptr<::rpc::telemetry::group_type> lifetime;

        for (auto& area_data : global_order_manager::me()->metrics_data_.area_metric_data) {
          if (!area_data.second) {
            continue;
          }
          for (auto& order_type_data : area_data.second->order_type_metric) {
            if (!order_type_data.second) {
              continue;
            }

            for (auto& market_data : order_type_data.second->market_metric) {
              if (!market_data.second) {
                continue;
              }

              rpc::telemetry::trace_attribute_pair_type internal_attributes[] = {
                  {"trade_area_code", area_data.first},
                  {"trade_order_type", order_type_data.first},
                  {"trade_market_id", market_data.first}};

              rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
                  result,
                  static_cast<int64_t>(
                      market_data.second->index_view_zero_page_miss_count.load(std::memory_order_acquire)),
                  lifetime, internal_attributes);
            }
          }
        }
      });

  // Fallback固定索引CPU消耗
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kCounter, "trade_order",
      {"trade_order_search_fallback_index_cost_cpu_time", "", "us"},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }

        std::shared_ptr<::rpc::telemetry::group_type> lifetime;

        for (auto& area_data : global_order_manager::me()->metrics_data_.area_metric_data) {
          if (!area_data.second) {
            continue;
          }
          for (auto& order_type_data : area_data.second->order_type_metric) {
            if (!order_type_data.second) {
              continue;
            }

            for (auto& market_data : order_type_data.second->market_metric) {
              if (!market_data.second) {
                continue;
              }

              rpc::telemetry::trace_attribute_pair_type internal_attributes[] = {
                  {"trade_area_code", area_data.first},
                  {"trade_order_type", order_type_data.first},
                  {"trade_market_id", market_data.first}};

              rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
                  result,
                  static_cast<int64_t>(
                      market_data.second->search_fallback_index_cost_cpu_time_us.load(std::memory_order_acquire)),
                  lifetime, internal_attributes);
            }
          }
        }
      });

  // 推荐搜索CPU消耗
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kCounter, "trade_order",
      {"trade_order_search_recommend_index_cost_cpu_time", "", "us"},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }

        std::shared_ptr<::rpc::telemetry::group_type> lifetime;

        for (auto& area_data : global_order_manager::me()->metrics_data_.area_metric_data) {
          if (!area_data.second) {
            continue;
          }
          for (auto& order_type_data : area_data.second->order_type_metric) {
            if (!order_type_data.second) {
              continue;
            }

            for (auto& market_data : order_type_data.second->market_metric) {
              if (!market_data.second) {
                continue;
              }

              rpc::telemetry::trace_attribute_pair_type internal_attributes[] = {
                  {"trade_area_code", area_data.first},
                  {"trade_order_type", order_type_data.first},
                  {"trade_market_id", market_data.first}};

              rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
                  result,
                  static_cast<int64_t>(
                      market_data.second->search_recommend_index_cost_cpu_time_us.load(std::memory_order_acquire)),
                  lifetime, internal_attributes);
            }
          }
        }
      });

  // 视图索引CPU消耗
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kCounter, "trade_order",
      {"trade_order_search_index_view_cost_cpu_time", "", "us"},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }

        std::shared_ptr<::rpc::telemetry::group_type> lifetime;

        for (auto& area_data : global_order_manager::me()->metrics_data_.area_metric_data) {
          if (!area_data.second) {
            continue;
          }
          for (auto& order_type_data : area_data.second->order_type_metric) {
            if (!order_type_data.second) {
              continue;
            }

            for (auto& market_data : order_type_data.second->market_metric) {
              if (!market_data.second) {
                continue;
              }

              rpc::telemetry::trace_attribute_pair_type internal_attributes[] = {
                  {"trade_area_code", area_data.first},
                  {"trade_order_type", order_type_data.first},
                  {"trade_market_id", market_data.first}};

              rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
                  result,
                  static_cast<int64_t>(
                      market_data.second->search_index_view_cost_cpu_time_us.load(std::memory_order_acquire)),
                  lifetime, internal_attributes);
            }
          }
        }
      });

  // 更新全局索引索引CPU消耗
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kCounter, "trade_order",
      {"trade_order_update_global_index_cost_cpu_time", "", "us"},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }

        std::shared_ptr<::rpc::telemetry::group_type> lifetime;

        for (auto& area_data : global_order_manager::me()->metrics_data_.area_metric_data) {
          if (!area_data.second) {
            continue;
          }
          for (auto& order_type_data : area_data.second->order_type_metric) {
            if (!order_type_data.second) {
              continue;
            }

            for (auto& market_data : order_type_data.second->market_metric) {
              if (!market_data.second) {
                continue;
              }

              rpc::telemetry::trace_attribute_pair_type internal_attributes[] = {
                  {"trade_area_code", area_data.first},
                  {"trade_order_type", order_type_data.first},
                  {"trade_market_id", market_data.first}};

              rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
                  result,
                  static_cast<int64_t>(
                      market_data.second->update_global_index_cost_cpu_time_us.load(std::memory_order_acquire)),
                  lifetime, internal_attributes);
            }
          }
        }
      });

  // 更新视图索引索引CPU消耗
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kCounter, "trade_order",
      {"trade_order_update_index_view_cost_cpu_time", "", "us"},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }

        std::shared_ptr<::rpc::telemetry::group_type> lifetime;

        for (auto& area_data : global_order_manager::me()->metrics_data_.area_metric_data) {
          if (!area_data.second) {
            continue;
          }
          for (auto& order_type_data : area_data.second->order_type_metric) {
            if (!order_type_data.second) {
              continue;
            }

            for (auto& market_data : order_type_data.second->market_metric) {
              if (!market_data.second) {
                continue;
              }

              rpc::telemetry::trace_attribute_pair_type internal_attributes[] = {
                  {"trade_area_code", area_data.first},
                  {"trade_order_type", order_type_data.first},
                  {"trade_market_id", market_data.first}};

              rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
                  result,
                  static_cast<int64_t>(
                      market_data.second->update_index_view_cost_cpu_time_us.load(std::memory_order_acquire)),
                  lifetime, internal_attributes);
            }
          }
        }
      });

  // 更新推荐索引CPU消耗
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kCounter, "trade_order",
      {"trade_order_update_recommend_index_cost_cpu_time", "", "us"},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }

        std::shared_ptr<::rpc::telemetry::group_type> lifetime;

        for (auto& area_data : global_order_manager::me()->metrics_data_.area_metric_data) {
          if (!area_data.second) {
            continue;
          }
          for (auto& order_type_data : area_data.second->order_type_metric) {
            if (!order_type_data.second) {
              continue;
            }

            for (auto& market_data : order_type_data.second->market_metric) {
              if (!market_data.second) {
                continue;
              }

              rpc::telemetry::trace_attribute_pair_type internal_attributes[] = {
                  {"trade_area_code", area_data.first},
                  {"trade_order_type", order_type_data.first},
                  {"trade_market_id", market_data.first}};

              rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
                  result,
                  static_cast<int64_t>(
                      market_data.second->update_recommend_index_cost_cpu_time_us.load(std::memory_order_acquire)),
                  lifetime, internal_attributes);
            }
          }
        }
      });

  // sp
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_order", {"trade_order_product_sp", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }

        std::shared_ptr<::rpc::telemetry::group_type> lifetime;

        for (auto& area_data : global_order_manager::me()->metrics_data_.area_sp_price_count_metric_data) {
          if (!area_data.second) {
            continue;
          }

          for (auto& market_data : area_data.second->market_sp_metric) {
            if (!market_data.second) {
              continue;
            }

            for (auto& product_data : market_data.second->product_sp_metric) {
              if (!product_data.second) {
                continue;
              }

              // 跳过非main_slot
              if (!product_data.second->is_sale_main_slot) {
                continue;
              }

              rpc::telemetry::trace_attribute_pair_type internal_attributes[] = {
                  {"trade_area_code", area_data.first},
                  {"trade_market_id", market_data.first},
                  {"trade_product_id", product_data.first},
                  {"rarity", product_data.second->rarity}};

              rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
                  result, static_cast<int64_t>(product_data.second->sp.load(std::memory_order_acquire)), lifetime,
                  internal_attributes);
            }
          }
        }
      });

  // sp on sale metrics
  // product total_count
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_order",
      {"trade_order_onsale_product_total_count", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }

        std::shared_ptr<::rpc::telemetry::group_type> lifetime;

        for (auto& area_data : global_order_manager::me()->metrics_data_.area_sp_price_count_metric_data) {
          if (!area_data.second) {
            continue;
          }

          for (auto& market_data : area_data.second->market_sp_metric) {
            if (!market_data.second) {
              continue;
            }

            for (auto& product_data : market_data.second->product_sp_metric) {
              if (!product_data.second) {
                continue;
              }

              rpc::telemetry::trace_attribute_pair_type internal_attributes[] = {
                  {"trade_area_code", area_data.first},
                  {"trade_market_id", market_data.first},
                  {"trade_product_id", product_data.first},
                  {"rarity", product_data.second->rarity}};

              rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
                  result, static_cast<int64_t>(product_data.second->total_count.load(std::memory_order_acquire)),
                  lifetime, internal_attributes);
            }
          }
        }
      });

  // sp on sale metrics
  // product price count
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kCounter, "trade_order",
      {"trade_order_onsale_product_price_count", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }

        std::shared_ptr<::rpc::telemetry::group_type> lifetime;

        for (auto& area_data : global_order_manager::me()->metrics_data_.area_sp_price_count_metric_data) {
          if (!area_data.second) {
            continue;
          }

          for (auto& market_data : area_data.second->market_sp_metric) {
            if (!market_data.second) {
              continue;
            }

            for (auto& product_data : market_data.second->product_sp_metric) {
              if (!product_data.second) {
                continue;
              }

              auto sp = product_data.second->sp.load(std::memory_order_acquire);
              if (sp <= 0) {
                // sp暂时没有更新，不进行上报，待更新后上报
                continue;
              }

              // 细分价格
              for (auto& price_count : product_data.second->price_count_map) {
                // 相对于sp的价格
                auto price = price_count.first - sp;
                auto count = price_count.second->load(std::memory_order_acquire);
                if (count <= 0) {
                  continue;
                }
                rpc::telemetry::trace_attribute_pair_type internal_attributes[] = {
                    {"trade_area_code", area_data.first},
                    {"trade_market_id", market_data.first},
                    {"trade_product_id", product_data.first},
                    {"rarity", product_data.second->rarity},
                    {"trade_product_price", price}};

                rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
                    result, static_cast<int64_t>(count), lifetime, internal_attributes);
              }
            }
          }
        }
      });

  // 商品转态时间metrics
  // 商品过期数量
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kCounter, "trade_order", {"trade_order_ticket_expired_count", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }

        std::shared_ptr<::rpc::telemetry::group_type> lifetime;

        for (auto& area_data : global_order_manager::me()->metrics_data_.area_metric_data) {
          if (!area_data.second) {
            continue;
          }
          for (auto& order_type_data : area_data.second->order_type_metric) {
            if (!order_type_data.second) {
              continue;
            }

            for (auto& market_data : order_type_data.second->market_metric) {
              if (!market_data.second) {
                continue;
              }

              absl::node_hash_map<int32_t, std::shared_ptr<metrics_product_time_histogram>>
                  product_histogram_metric_copy;
              {
                product_histogram_metric_copy = market_data.second->product_histogram_metric;
              }

              for (auto& product_data : product_histogram_metric_copy) {
                if (!product_data.second) {
                  continue;
                }

                rpc::telemetry::trace_attribute_pair_type internal_attributes[] = {
                    {"trade_area_code", area_data.first},
                    // {"trade_order_type", product_data.second->order_type_str},
                    {"trade_order_type", order_type_data.first},
                    {"trade_market_id", market_data.first},
                    {"trade_product_id", product_data.first},
                    {"rarity", product_data.second->rarity}};

                rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
                    result, static_cast<int64_t>(product_data.second->expired_count.load(std::memory_order_acquire)),
                    lifetime, internal_attributes);
              }
            }
          }
        }
      });

  // 商品成交时间分段数量
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kCounter, "trade_order",
      {"trade_order_ticket_confirmation_bucket_count", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }

        std::shared_ptr<::rpc::telemetry::group_type> lifetime;

        // 每次上报所有商品的全部分段的1个分段
        if (global_order_manager::me()->last_push_bucket_index_ >=
            global_order_manager::me()->metrics_order_ticket_time_histogram_bucket_count_) {
          global_order_manager::me()->last_push_bucket_index_ = 0;
        }

        for (auto& area_data : global_order_manager::me()->metrics_data_.area_metric_data) {
          if (!area_data.second) {
            continue;
          }
          for (auto& order_type_data : area_data.second->order_type_metric) {
            if (!order_type_data.second) {
              continue;
            }

            for (auto& market_data : order_type_data.second->market_metric) {
              if (!market_data.second) {
                continue;
              }

              for (auto& product_data : market_data.second->product_histogram_metric) {
                if (!product_data.second) {
                  continue;
                }

                // 批量上报，每次报metrics_order_ticket_time_histogram_push_product_count个

                absl::node_hash_map<uint32_t, std::shared_ptr<confirmation_bucket_metircs_data>>
                    confirmation_bucket_data_count_copy;
                {
                  auto histogram_data = product_data.second->confirmation_bucket_data_count.find(
                      global_order_manager::me()->last_push_bucket_index_);
                  if (histogram_data != product_data.second->confirmation_bucket_data_count.end()) {
                    if (!histogram_data->second) {
                      continue;
                    }
                  }
                  confirmation_bucket_data_count_copy[histogram_data->first] = histogram_data->second;
                }
                for (auto& histogram_data : confirmation_bucket_data_count_copy) {
                  rpc::telemetry::trace_attribute_pair_type internal_attributes[] = {
                      {"trade_area_code", area_data.first},
                      // {"trade_order_type", product_data.second->order_type_str},
                      {"trade_order_type", order_type_data.first},
                      {"trade_market_id", market_data.first},
                      {"trade_product_id", product_data.first},
                      {"trade_confirmation_time_bucket", histogram_data.second->bucket_info},
                      {"rarity", product_data.second->rarity}};

                  rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
                      result, static_cast<int64_t>(histogram_data.second->count->load(std::memory_order_acquire)),
                      lifetime, internal_attributes);
                }
              }
            }
          }
        }
        global_order_manager::me()->last_push_bucket_index_++;
      });
}

void global_order_manager::global_metrics_increase_io_counter() {
  ++stats_slot_io_rpc_counter_;
  ++metrics_data_.second_current_max_io_count;
  ++metrics_data_.minute_current_max_io_count;

  if (metrics_data_.second_max_io_count.load(std::memory_order_acquire) < metrics_data_.second_current_max_io_count) {
    metrics_data_.second_max_io_count.store(metrics_data_.second_current_max_io_count, std::memory_order_release);
  }

  if (metrics_data_.minute_max_io_count.load(std::memory_order_acquire) < metrics_data_.minute_current_max_io_count) {
    metrics_data_.minute_max_io_count.store(metrics_data_.minute_current_max_io_count, std::memory_order_release);
  }
}

int32_t global_order_manager::get_calculate_pool_id_by_market_id(int32_t market_id) const {
  auto market_cfg = excel::get_ExcelTradeMarket_by_id(market_id);
  if (!market_cfg) {
    FWLOGERROR("excel::get_ExcelTradeMarket_by_id failed by trade_market_id:{}", market_id);
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  return market_cfg->calculate_pool_id();
}

int32_t global_order_manager::get_product_sp_calculate_duration_ts_by_calculate_pool_id(
    int32_t calculate_pool_id) const {
  auto product_sp_config = excel::get_ExcelTradeStandardPrice_by_id(calculate_pool_id);
  if (!product_sp_config) {
    FWLOGERROR("excel::get_ExcelTradeStandardPrice_by_id failed by calculate_pool_id:{}", calculate_pool_id);
    return kProductSPCalculateFallbackDuration;
  }

  if (product_sp_config->update_interval().seconds() <= 0) {
    FWLOGERROR("excel::get_ExcelTradeStandardPrice_by_id not set by calculate_pool_id:{}", calculate_pool_id);
    return kProductSPCalculateFallbackDuration;
  }

  return static_cast<int32_t>(product_sp_config->update_interval().seconds());
}

global_order_manager::product_sp_cycle_type
global_order_manager::get_current_product_sp_calculate_cycle_ts_by_calculate_pool_id(int32_t area_code,
                                                                                     int32_t calculate_pool_id) const {
  product_sp_cycle_type current_cycle_ts = 0;
  do {
    auto it_find = global_trade_market_sp_calculate_cycle_history_.find(std::make_pair(area_code, calculate_pool_id));
    if (it_find == global_trade_market_sp_calculate_cycle_history_.end()) {
      break;
    }

    auto& calculate_cycle_index_set = it_find->second.calculate_cycle_idx_list;
    if (calculate_cycle_index_set.empty()) {
      break;
    }
    current_cycle_ts = *(calculate_cycle_index_set.rbegin());
  } while (0);

  if (current_cycle_ts <= 0) {
    auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();
    product_sp_cycle_type product_start_calculate_ts =
        static_cast<product_sp_cycle_type>(order_server_cfg.global_sp_calculate_cycle_start_time_point());
    // 首次以赛季起始时间往后推
    auto current_ts = atfw::util::time::time_utility::get_now();
    int32_t calculate_interval_ts = get_product_sp_calculate_duration_ts_by_calculate_pool_id(calculate_pool_id);
    if (product_start_calculate_ts + calculate_interval_ts <= current_ts) {
      current_cycle_ts = product_start_calculate_ts +
                         ((current_ts - product_start_calculate_ts) / calculate_interval_ts) * calculate_interval_ts;
    } else {
      current_cycle_ts = product_start_calculate_ts;
    }
  }

  return current_cycle_ts;
}

global_order_manager::product_sp_cycle_type
global_order_manager::get_next_product_sp_calculate_cycle_ts_by_calculate_pool_id(int32_t area_code,
                                                                                  int32_t calculate_pool_id) {
  int32_t calculate_duration_ts = get_product_sp_calculate_duration_ts_by_calculate_pool_id(calculate_pool_id);
  if (calculate_duration_ts < 0) {
    return calculate_duration_ts;
  }

  return get_current_product_sp_calculate_cycle_ts_by_calculate_pool_id(area_code, calculate_pool_id) +
         calculate_duration_ts;
}

atfw::util::memory::strong_rc_ptr<atfw::trade::trade_product_standard_price_summary>
global_order_manager::get_current_product_sp_info_by_product_key(
    const atfw::trade::DTradeMarketProductKey& product_key) {
  if (!atfw::trade_api::product_key_is_valid(product_key)) {
    FWLOGWARNING("Invalid product_key by:{}:{}:{}", product_key.area_code(), product_key.trade_market_id(),
                 product_key.trade_product_id());
    return nullptr;
  }

  int32_t calculate_pool_id = get_calculate_pool_id_by_market_id(product_key.trade_market_id());
  atfw::trade::DTradeStandardPriceKey price_key;
  price_key.set_area_code(product_key.area_code());
  price_key.set_price_pool_id(calculate_pool_id);
  price_key.set_trade_product_id(product_key.trade_product_id());

  return get_mutable_current_product_sp_info_by_price_key(price_key);
}

atfw::util::memory::strong_rc_ptr<atfw::trade::trade_product_standard_price_summary>
global_order_manager::get_mutable_current_product_sp_info_by_price_key(
    const atfw::trade::DTradeStandardPriceKey& price_key) {
  if (!atfw::trade_api::price_key_is_valid(price_key)) {
    FWLOGWARNING("Invalid price_key by:{}:{}:{}", price_key.area_code(), price_key.price_pool_id(),
                 price_key.trade_product_id());
    return nullptr;
  }

  atfw::util::memory::strong_rc_ptr<atfw::trade::trade_product_standard_price_summary> sp_summary_ptr = nullptr;

  do {
    auto it_find = global_calculate_pool_sp_history_.find(price_key);
    if (it_find == global_calculate_pool_sp_history_.end()) break;

    auto& sp_info_map = it_find->second;
    if (sp_info_map.empty()) break;

    sp_summary_ptr = sp_info_map.rbegin()->second;
  } while (false);

  if (sp_summary_ptr == nullptr) {
    auto product_config = excel::get_trade_product_cfg_by_calculate_pool_id_and_product_id(
        price_key.price_pool_id(), price_key.trade_product_id());
    if (!product_config) {
      FWLOGERROR(
          "excel::get_trade_product_cfg_by_calculate_pool_id_and_product_id failed by calculate_pool_id:{} "
          "product_id:{}",
          price_key.price_pool_id(), price_key.trade_product_id());
      return nullptr;
    }

    auto current_cycle_ts = get_current_product_sp_calculate_cycle_ts_by_calculate_pool_id(price_key.area_code(),
                                                                                           price_key.price_pool_id());
    auto& sp_info_set = global_calculate_pool_sp_history_[price_key];
    sp_summary_ptr =
        atfw::memory::object_allocator::make_strong_rc<atfw::trade::trade_product_standard_price_summary>();
    if (!sp_summary_ptr) {
      FWLOGERROR(
          "atfw::memory::object_allocator::make_strong_rc<atfw::trade::trade_product_standard_price_summary>()"
          "failed.");
      return nullptr;
    }

    if (!init_trade_product_sp_info_summary(price_key, *sp_summary_ptr, product_config->price_def(),
                                            current_cycle_ts)) {
      return nullptr;
    }
    sp_info_set[current_cycle_ts] = sp_summary_ptr;
  }

  return sp_summary_ptr;
}

bool global_order_manager::init_trade_product_sp_info_summary(
    const atfw::trade::DTradeStandardPriceKey& price_key,
    atfw::trade::trade_product_standard_price_summary& out_sp_summary, int64_t sp, product_sp_cycle_type cycle_idx) {
  FWLOGDEBUG("init_trade_product_sp_info_summary by price_key:{}:{}:{} sp:{} cycle_idx:{}", price_key.area_code(),
             price_key.price_pool_id(), price_key.trade_product_id(), sp, cycle_idx);
  auto sharing_market_vec = excel::get_trade_product_sharing_market_by_calculate_pool_id_and_product_id(
      price_key.price_pool_id(), price_key.trade_product_id());
  if (nullptr == sharing_market_vec) {
    FWLOGERROR(
        "excel::get_trade_product_sharing_market_by_calculate_pool_id_and_product_id failed by "
        "calculate_pool_id:{} "
        "product_id:{}",
        price_key.price_pool_id(), price_key.trade_product_id());
    return false;
  }

  auto mute_total_sp_info = out_sp_summary.mutable_total_sp_info();
  mute_total_sp_info->set_standard_price(sp);
  mute_total_sp_info->mutable_timestamp()->set_seconds(cycle_idx);
  out_sp_summary.set_version(1);

  for (const auto& market_id : *sharing_market_vec) {
    atfw::trade::DTradeMarketProductKey product_key;
    product_key.set_area_code(price_key.area_code());
    product_key.set_trade_market_id(market_id);
    product_key.set_trade_product_id(price_key.trade_product_id());
    // 遍历该product_key 下的所有词条套装的当前sp数据
    atfw::trade_api::foreach_product_data_require_key_list(
        product_key, [&out_sp_summary, &product_key, sp,
                      cycle_idx](const PROJECT_NAMESPACE_ID::product_data_require_key& require_key) {
          auto out_sp_stat_ptr = atfw::trade_api::get_mutable_product_sp_by_product_key_and_data_require_key(
              product_key, require_key, *out_sp_summary.mutable_product_group_sp_list());
          if (nullptr == out_sp_stat_ptr) {
            FWLOGERROR("get_mutable_product_sp_by_product_key_and_data_require_key failed by product_key:{}:{}:{}",
                       product_key.area_code(), product_key.trade_market_id(), product_key.trade_product_id());
            return;
          }

          out_sp_stat_ptr->set_standard_price(sp);
          out_sp_stat_ptr->mutable_timestamp()->set_seconds(cycle_idx);
        });
  }

  return true;
}

rpc::result_code_type global_order_manager::save_product_sp_info_to_db(
    rpc::context& ctx, const atfw::trade::DTradeMarketProductKey& key, product_sp_cycle_type product_calculate_start_ts,
    int32_t order_type, const atfw::trade::trade_product_statistics_detail_by_cycle& stats_info) {
  auto deployment_environment = static_cast<std::string>(logic_config::me()->get_deployment_environment_name());
  rpc::shared_message<::tdr2pb::local::TABLE_TRADE_PRODUCT_HISTOGRAM> db_table{ctx};
  db_table->set_deployment_environment(deployment_environment);
  db_table->set_area_code(key.area_code());
  db_table->set_trade_market_id(key.trade_market_id());
  db_table->set_trade_product_id(key.trade_product_id());
  // 设置商品的周期起始时间(商品的价格周期)
  db_table->set_timestamp(product_calculate_start_ts);
  db_table->set_order_type(order_type);

  auto blob_data = db_table->mutable_product_metric_blob_data();
  if (nullptr == blob_data) {
    FWLOGERROR("malloc product_metric_blob_data failed");
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_MALLOC);
  }

  protobuf_copy_message(*(blob_data->mutable_product_key()), key);
  protobuf_copy_message(*(blob_data->mutable_stats_info()), stats_info);
  // blob_data->mutable_stats_info()->clear_order_price_stat_list();

  global_order_manager::me()->global_metrics_increase_io_counter();
  int32_t db_record_version = 0;
  int res = RPC_AWAIT_CODE_RESULT(
      rpc::db::TABLE_TRADE_PRODUCT_HISTOGRAM::replace(ctx, std::move(db_table), &db_record_version));
  if (res < 0) {
    if (res == PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT || res == PROJECT_NAMESPACE_ID::EN_ERR_TIMEOUT) {
      global_order_manager::me()->add_io_event_busy();
    }

    FWLOGERROR("product {}:{}:{} save product to db failed, result: {}({})", key.area_code(), key.trade_market_id(),
               key.trade_product_id(), res, protobuf_mini_dumper_get_error_msg(res));

    if (res == PROJECT_NAMESPACE_ID::err::EN_DB_OLD_VERSION) {
      // 重置版本号，触发重拉数据
      // TODO
    }
    RPC_RETURN_CODE(res);
  }

  RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}

bool global_order_manager::check_local_service_is_product_calculate_pool_controller(
    const atfw::trade::DTradeStandardPriceKey& price_key) const {
  auto sharing_market_vec = excel::get_trade_product_sharing_market_by_calculate_pool_id_and_product_id(
      price_key.price_pool_id(), price_key.trade_product_id());
  if (nullptr == sharing_market_vec) {
    FWLOGERROR(
        "excel::get_trade_product_sharing_market_by_calculate_pool_id_and_product_id failed by "
        "calculate_pool_id:{} "
        "product_id:{}",
        price_key.price_pool_id(), price_key.trade_product_id());
    return false;
  }

  if (sharing_market_vec->empty()) {
    FWLOGERROR(
        "excel::get_trade_product_sharing_market_by_calculate_pool_id_and_product_id empty by calculate_pool_id:{} "
        "product_id:{}",
        price_key.price_pool_id(), price_key.trade_product_id());
    return false;
  }

  atfw::trade::DTradeMarketProductKey key;
  key.set_area_code(price_key.area_code());
  key.set_trade_market_id(*sharing_market_vec->begin());
  key.set_trade_product_id(price_key.trade_product_id());

  int32_t slot_id = atfw::trade_api::get_sp_controller_slot_id(key);
  auto controller_server_node = atfw::trade_api::get_server_node_of_sp_controller_slot(price_key.area_code(), slot_id);
  if (!controller_server_node) {
    FWLOGERROR("get_server_node_of_sp_controller_slot failed by area_code:{} slot_id:{}", price_key.area_code(),
               slot_id);
    return false;
  }

  if (controller_server_node->get_discovery_info().id() != logic_config::me()->get_local_server_id()) {
    return false;
  }

  return true;
}

int32_t global_order_manager::get_main_slot_id_by_product_key(const atfw::trade::DTradeMarketProductKey& key,
                                                              int32_t order_type) const {
  switch (order_type) {
    case atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder: {
      return atfw::trade_api::get_purchase_slot_id(key, 0);
    } break;
    case atfw::trade::DTradeOrderTicketMeta::kSalesOrder: {
      return atfw::trade_api::get_sales_slot_id(key, 0);
    } break;
    case atfw::trade::DTradeOrderTicketMeta::kAuctionOrder: {
      return atfw::trade_api::get_auction_slot_id(key, 0);
    } break;
    default: {
      FWLOGERROR("Invalid order_type:{}", order_type);
      return -1;
    } break;
  }

  return -1;
}

atfw::util::memory::strong_rc_ptr<atfw::atapp::etcd_discovery_node>
global_order_manager::get_server_node_by_product_key_and_slot_id(const atfw::trade::DTradeMarketProductKey& key,
                                                                 int32_t slot_id, int32_t order_type) {
  switch (order_type) {
    case atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder: {
      return atfw::trade_api::get_server_node_of_purchase_slot(key.area_code(), slot_id);
    } break;
    case atfw::trade::DTradeOrderTicketMeta::kSalesOrder: {
      return atfw::trade_api::get_server_node_of_sales_slot(key.area_code(), slot_id);
    } break;
    case atfw::trade::DTradeOrderTicketMeta::kAuctionOrder: {
      return atfw::trade_api::get_server_node_of_auction_slot(key.area_code(), slot_id);
    } break;
    default: {
      FWLOGERROR("Invalid order_type:{}", order_type);
    } break;
  }

  return nullptr;
}

atfw::util::memory::strong_rc_ptr<atfw::atapp::etcd_discovery_node>
global_order_manager::get_main_server_node_by_product_key(const atfw::trade::DTradeMarketProductKey& key,
                                                          int32_t order_type) {
  int32_t main_slot_id = get_main_slot_id_by_product_key(key, order_type);
  return get_server_node_by_product_key_and_slot_id(key, main_slot_id, order_type);
}

rpc::result_code_type global_order_manager::calculate_product_sp_by_pool_id(
    rpc::context& ctx, product_sp_cycle_type calculate_cycle_ts, const atfw::trade::DTradeStandardPriceKey& price_key) {
  FWLOGINFO("calculate_product_sp_by_pool_id by calculate_cycle_ts:{} price_key:{}:{}:{}", calculate_cycle_ts,
            price_key.area_code(), price_key.price_pool_id(), price_key.trade_product_id());

  auto sharing_market_vec = excel::get_trade_product_sharing_market_by_calculate_pool_id_and_product_id(
      price_key.price_pool_id(), price_key.trade_product_id());
  if (nullptr == sharing_market_vec) {
    FWLOGERROR(
        "excel::get_trade_product_sharing_market_by_calculate_pool_id_and_product_id failed by "
        "calculate_pool_id:{} "
        "product_id:{}",
        price_key.price_pool_id(), price_key.trade_product_id());
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM);
  }

  if (!check_local_service_is_product_calculate_pool_controller(price_key)) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM);
  }

  atfw::trade::trade_product_standard_price_summary product_sp_info;
  std::vector<PROJECT_NAMESPACE_ID::SSTradeMarketSPCalculateCollectReq*> order_requests;
  std::vector<PROJECT_NAMESPACE_ID::SSTradeMarketSPCalculateCollectRsp*> order_responses;
  std::unordered_set<dispatcher_await_options> rpc_waiters;
  std::unordered_map<uint64_t, atframework::SSMsg> received_message;

  order_requests.reserve(sharing_market_vec->size());
  order_responses.reserve(sharing_market_vec->size());
  rpc_waiters.reserve(sharing_market_vec->size());

  auto shared_market_vec = *sharing_market_vec;
  for (const auto& market_id : shared_market_vec) {
    auto market_cfg = excel::get_ExcelTradeMarket_by_id(market_id);
    if (!market_cfg) {
      FWLOGERROR("excel::get_ExcelTradeMarket_by_id failed by market_id:{}", market_id);
      continue;
    }

    atfw::trade::DTradeMarketProductKey key;
    key.set_area_code(price_key.area_code());
    key.set_trade_market_id(market_id);
    key.set_trade_product_id(price_key.trade_product_id());
    // 1. sp 计算相关数据
    // 2. 拍卖统计，同质化交易统计 （最大溢价比例， 成交单数）
    int32_t order_type = 0;
    if (market_cfg->market_type() == PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS) {
      order_type = static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
    } else if (market_cfg->market_type() == PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_AUCTION) {
      order_type = static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kAuctionOrder);
    }

    int32_t slot_id = get_main_slot_id_by_product_key(key, order_type);
    auto server_node = get_main_server_node_by_product_key(key, order_type);
    if (!server_node) {
      FWLOGERROR("get_main_server_node_by_product_key failed by area_code:{} slot_id:{} order_type:{}", key.area_code(),
                 slot_id, order_type);
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM);
    }

    auto config = excel::get_ExcelTradeCommodity_by_id_market_id(key.trade_product_id(), key.trade_market_id());
    if (!config) {
      FWLOGERROR("excel::get_ExcelTradeCommodity_by_id_market_id failed by product_id:{} market_id:{}",
                 key.trade_product_id(), key.trade_market_id());
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM);
    }

    auto request_body = ctx.create<PROJECT_NAMESPACE_ID::SSTradeMarketSPCalculateCollectReq>();
    auto response_body = ctx.create<PROJECT_NAMESPACE_ID::SSTradeMarketSPCalculateCollectRsp>();
    if (request_body == nullptr || response_body == nullptr) {
      continue;
    }

    order_requests.push_back(request_body);
    order_responses.push_back(response_body);
    request_body->set_slot_id(slot_id);
    request_body->set_calculate_sp_ts(static_cast<int32_t>(calculate_cycle_ts));
    protobuf_copy_message(*request_body->mutable_product_key(), key);

    dispatcher_await_options await_option = dispatcher_make_default<dispatcher_await_options>();
    int32_t ret = RPC_AWAIT_CODE_RESULT(rpc::trade::collect_sp_calculate_stat_by_market(
        ctx, server_node->get_discovery_info().id(), *request_body, *response_body, false, &await_option));
    if (ret != 0) {
      FWLOGERROR("collect_sp_calculate_stat_by_market failed by product:{}:{}:{}", key.area_code(),
                 key.trade_market_id(), key.trade_product_id());
      RPC_RETURN_CODE(ret);
    } else {
      rpc_waiters.insert(await_option);
    }
  }

  int32_t ret = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, rpc_waiters, received_message));
  if (ret < 0) {
    FCTXLOGWARNING(ctx, "rpc::wait for collect_sp_calculate_stat_by_market failed by price_key:{}:{}:{} ret:{}",
                   price_key.area_code(), price_key.price_pool_id(), price_key.trade_product_id(), ret);
    RPC_RETURN_CODE(ret);
  }

  for (auto& ss_msg : received_message) {
    if (ss_msg.second.body_bin().empty()) {
      FCTXLOGERROR(ctx, "collect_sp_calculate_stat_by_market response from: {:#x}, sequence={}",
                   ss_msg.second.head().node_id(), ss_msg.first);
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM);
    }

    rpc::context::message_holder<PROJECT_NAMESPACE_ID::SSTradeMarketSPCalculateCollectRsp> response_body{ctx};
    if (!rpc::trade::packer::unpack_collect_sp_calculate_stat_by_market(ss_msg.second.body_bin(), *response_body)) {
      FCTXLOGERROR(ctx, "unpack_collect_sp_calculate_stat_by_market failed");
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM);
    }

    auto& key = response_body->product_key();
    auto config = excel::get_ExcelTradeCommodity_by_id_market_id(key.trade_product_id(), key.trade_market_id());
    if (!config) {
      FWLOGERROR("excel::get_ExcelTradeCommodity_by_id_market_id failed by product_id:{} market_id:{}",
                 key.trade_product_id(), key.trade_market_id());
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM);
    }

    auto market_cfg = excel::get_ExcelTradeMarket_by_id(key.trade_market_id());
    if (!market_cfg) {
      FWLOGERROR("excel::get_ExcelTradeMarket_by_id failed by market_id:{}", key.trade_market_id());
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM);
    }

    if (0 != response_body->error_code()) {
      FWLOGWARNING("SSTradeMarketSPCalculateCollectRsp error_code:{} by product:{}:{}:{}", response_body->error_code(),
                   key.area_code(), key.trade_market_id(), key.trade_product_id());
      RPC_RETURN_CODE(response_body->error_code());
    }

    int32_t order_type = 0;
    if (market_cfg->market_type() == PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS) {
      order_type = static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
    } else if (market_cfg->market_type() == PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_AUCTION) {
      order_type = static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kAuctionOrder);
    }

    auto it_find = response_body->out_stat_info().local_deal_summary().find(order_type);
    if (it_find != response_body->out_stat_info().local_deal_summary().end()) {
      auto& out_stat_by_order_type = it_find->second;
      // 聚合参与sp结算的各个交易行的该商品交易数据
      sum_of_sp_calculate_stat_info(key, out_stat_by_order_type, config->is_calculate_sp(), product_sp_info);
    } else {
      FWLOGWARNING(
          "response_body->out_stat_info().local_deal_summary() not exist data by product:{}:{}:{} order_type:{} ",
          key.area_code(), key.trade_market_id(), key.trade_product_id(), order_type);
    }
  }

  auto product_config = excel::get_trade_product_cfg_by_calculate_pool_id_and_product_id(price_key.price_pool_id(),
                                                                                         price_key.trade_product_id());
  if (!product_config) {
    FWLOGERROR("excel::get_ExcelTradeCommodity_by_id_market_id failed by product_id:{} calculate_pool_id:{}",
               price_key.trade_product_id(), price_key.price_pool_id());
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
  }

  auto current_sp_ptr = get_current_product_sp_info_by_price_key(price_key);
  if (!current_sp_ptr) {
    FWLOGERROR("get_current_product_sp_info_by_price_key failed by price_key:{}:{}:{}", price_key.area_code(),
               price_key.trade_product_id(), price_key.price_pool_id());
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_UNKNOWN);
  }

  // 所有分组sp 计算
  ret = calculate_product_pool_sp_by_group_summary(ctx, price_key, *current_sp_ptr, product_sp_info, calculate_cycle_ts,
                                                   product_config, true);
  if (ret != 0) {
    FWLOGERROR("calculate_product_pool_sp_by_group_summary failed by price_key:{}:{}:{}", price_key.area_code(),
               price_key.trade_product_id(), price_key.price_pool_id());
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_UNKNOWN);
  }

  // oss
  {
    rpc::context::message_holder<tdr2pb::oss::TradePoolSPCalculateStat> oss_log{ctx};
    oss_log->set_areaid(price_key.area_code());
    oss_log->set_poolid(price_key.price_pool_id());
    oss_log->set_productid(price_key.trade_product_id());
    oss_log->set_newcyclets(static_cast<int32_t>(calculate_cycle_ts));
    oss_log->set_newsp(static_cast<int32_t>(product_sp_info.total_sp_info().standard_price()));
    oss_log->set_totalprice(static_cast<int64_t>(product_sp_info.total_sp_info().total_price()));
    oss_log->set_totalcount(static_cast<int64_t>(product_sp_info.total_sp_info().total_count()));
    oss_log->set_presp(static_cast<int32_t>(current_sp_ptr->total_sp_info().standard_price()));
    oss_log->set_maxunitprice(static_cast<int32_t>(product_sp_info.total_sp_info().max_price()));
    oss_log->set_minunitprice(static_cast<int32_t>(product_sp_info.total_sp_info().min_price()));

    telemetry_oss_player_information user;
    telemetry::oss::send_tradepoolspcalculatestat(ctx, user, std::move(*oss_log));
  }

  // 完成sp计算 并同步到该商品所在的所有交易行
  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(set_calculate_pool_sp(ctx, price_key, product_sp_info)));
}

void global_order_manager::sum_of_sp_calculate_stat_info(
    const atfw::trade::DTradeMarketProductKey& product_key,
    const atfw::trade::trade_product_deal_statistics_summary& in_stats, bool is_calculate_sp,
    atfw::trade::trade_product_standard_price_summary& out_sp_summary) {
  // 是否参与sp计算只控制总sp  不控制分组sp计算
  if (is_calculate_sp) {
    // 总统计数据-汇总
    auto& out_total_sp_info = *out_sp_summary.mutable_total_sp_info();
    SUM_OF_PRODUCT_STAT(in_stats.local_deal_info(), out_total_sp_info);
  }

  // 分组统计数据-汇总
  auto& data_require_sp_info_list = *out_sp_summary.mutable_product_group_sp_list();
  auto it_find =
      std::find_if(data_require_sp_info_list.begin(), data_require_sp_info_list.end(),
                   [&product_key](PROJECT_NAMESPACE_ID::product_sp_by_data_require_key_set& sp_info_set) -> bool {
                     return atfw::trade_api::product_key_equal_type()(sp_info_set.product_key(), product_key);
                   });

  if (it_find == data_require_sp_info_list.end()) {
    // 新增
    auto& new_out_product_sp_set = *data_require_sp_info_list.Add();
    protobuf_copy_message(*new_out_product_sp_set.mutable_product_key(), product_key);
    for (auto& require_stat : in_stats.data_require_list()) {
      // 分组key 下的统计数据
      auto& out_require_sp_info = *new_out_product_sp_set.add_group_sp_set();
      protobuf_copy_message(*out_require_sp_info.mutable_group_key(), require_stat.group_key());
      // 分组统计数据-汇总
      auto& sp_info = *out_require_sp_info.mutable_sp_info();
      SUM_OF_PRODUCT_STAT(require_stat.local_deal_info(), sp_info);
    }
  } else {
    // 更新并合并数据
    auto& update_out_product_sp_list = *(it_find->mutable_group_sp_set());
    // 合并分组的统计数据
    for (auto& require_stat : in_stats.data_require_list()) {
      auto group_it_find = std::find_if(
          update_out_product_sp_list.begin(), update_out_product_sp_list.end(),
          [group_key = require_stat.group_key()](
              const PROJECT_NAMESPACE_ID::product_sp_by_data_require_key& require_key) -> bool {
            return atfw::trade_api::product_data_require_key_equal_type()(group_key, require_key.group_key());
          });

      if (group_it_find == update_out_product_sp_list.end()) {
        // 新增
        auto& new_out_data_require_sp = *update_out_product_sp_list.Add();
        protobuf_copy_message(*new_out_data_require_sp.mutable_group_key(), require_stat.group_key());
        auto& new_out_sp_info = *new_out_data_require_sp.mutable_sp_info();
        SUM_OF_PRODUCT_STAT(require_stat.local_deal_info(), new_out_sp_info);
      } else {
        // 更新
        auto& update_out_sp_info = *group_it_find->mutable_sp_info();
        SUM_OF_PRODUCT_STAT(require_stat.local_deal_info(), update_out_sp_info);
      }
    }
  }
}

rpc::result_code_type global_order_manager::collect_calculate_product_sp_info_by_market(
    rpc::context& ctx, int32_t slot_id, const atfw::trade::DTradeMarketProductKey& key,
    product_sp_cycle_type calculate_cycle_ts, atfw::trade::trade_product_statistics_detail_by_cycle& total_stats_data) {
  atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
  slot_data_set_type* slot_data = nullptr;
  mutable_slot_data(ctx, key.area_code(), slot_id, false, slot_group, slot_data);
  if (!slot_group || !slot_data) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM);
  }

  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(
      collect_calculate_product_sp_info_by_market(ctx, *slot_data, key, calculate_cycle_ts, total_stats_data)));
}

rpc::result_code_type global_order_manager::collect_calculate_product_sp_info_by_market(
    rpc::context& ctx, slot_data_set_type& slot_data, const atfw::trade::DTradeMarketProductKey& key,
    product_sp_cycle_type calculate_cycle_ts, atfw::trade::trade_product_statistics_detail_by_cycle& total_stats_data) {
  FWLOGINFO("collect_calculate_product_sp_info_by_market by product:{}:{}:{} slot_id:{} calculate_cycle_ts:{}",
            key.area_code(), key.trade_market_id(), key.trade_product_id(), slot_data.slot_id, calculate_cycle_ts);

  auto market_cfg = excel::get_ExcelTradeMarket_by_id(key.trade_market_id());
  if (!market_cfg) {
    FWLOGERROR("excel::get_ExcelTradeMarket_by_id failed by market_id:{}", key.trade_market_id());
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM);
  }

  if (market_cfg->market_type() == PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS) {
    if (!is_slot_local_sales_slot_running(slot_data)) {
      FWLOGWARNING("is_slot_local_sales_slot_running by slot_id:{}", slot_data.slot_id);
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_ORDER_SLOT_MOVE_OUT_SAVE_WAIT);
    }
  } else if (market_cfg->market_type() == PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_AUCTION) {
    if (!is_slot_local_auction_slot_running(slot_data)) {
      FWLOGWARNING("is_slot_local_auction_slot_running by slot_id:{}", slot_data.slot_id);
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_ORDER_SLOT_MOVE_OUT_SAVE_WAIT);
    }
  } else {
    FWLOGERROR("Invalid maket_type:{} by market_id:{}", static_cast<int32_t>(market_cfg->market_type()),
               key.trade_market_id());
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM);
  }

  auto product_config = excel::get_ExcelTradeCommodity_by_id_market_id(key.trade_product_id(), key.trade_market_id());
  if (!product_config) {
    FWLOGERROR("excel::get_ExcelTradeCommodity_by_id_market_id failed by product_id:{} trade_market_id:{}",
               key.trade_product_id(), key.trade_market_id());
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
  }

  if (calculate_cycle_ts <= 0) {
    FWLOGERROR("calculate_cycle_ts:{} by product_key:{}:{}:{} invalid!", calculate_cycle_ts, key.area_code(),
               key.trade_market_id(), key.trade_product_id());
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM);
  }

  // rpc 拉取product 的所有slot local数据  进行聚合计算 然后存档
  if (market_cfg->market_type() == PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS) {
    // 卖单统计数据聚合
    auto ret = RPC_AWAIT_CODE_RESULT(collect_product_stats_info_and_save_db(
        ctx, key, calculate_cycle_ts, static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kSalesOrder),
        total_stats_data, true));

    if (ret != 0) RPC_RETURN_CODE(ret);
    // 买单统计数据聚合
    atfw::trade::trade_product_statistics_detail_by_cycle purchase_stats_data;
    ret = RPC_AWAIT_CODE_RESULT(collect_product_stats_info_and_save_db(
        ctx, key, calculate_cycle_ts, static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder),
        purchase_stats_data, true));

    if (ret != 0) RPC_RETURN_CODE(ret);
  } else if (market_cfg->market_type() == PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_AUCTION) {
    auto ret = RPC_AWAIT_CODE_RESULT(collect_product_stats_info_and_save_db(
        ctx, key, calculate_cycle_ts, static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kAuctionOrder),
        total_stats_data, true));

    if (ret != 0) RPC_RETURN_CODE(ret);
  }

  RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}

rpc::result_code_type global_order_manager::collect_product_stats_info_and_save_db(
    rpc::context& ctx, const atfw::trade::DTradeMarketProductKey& key, product_sp_cycle_type calculate_cycle_ts,
    int32_t order_type, atfw::trade::trade_product_statistics_detail_by_cycle& out_stats, bool need_clear_stat) {
  auto collect_result = RPC_AWAIT_CODE_RESULT(
      collect_product_deal_and_onsale_info(ctx, key, calculate_cycle_ts, order_type, out_stats, need_clear_stat));
  if (collect_result != 0) {
    FWLOGERROR("collect_product_deal_and_onsale_info failed by product: {}:{}:{} order_type:{} cycle_idx:{}",
               key.area_code(), key.trade_market_id(), key.trade_product_id(), order_type,
               static_cast<int32_t>(calculate_cycle_ts));
    RPC_RETURN_CODE(collect_result);
  }

  // 统计数据相关已经完成聚合，热销数据已完成聚合 存档统计数据
  out_stats.mutable_timestamp()->set_seconds(calculate_cycle_ts);
  int res = RPC_AWAIT_CODE_RESULT(save_product_sp_info_to_db(ctx, key, calculate_cycle_ts, order_type, out_stats));
  if (res != 0) {
    RPC_RETURN_CODE(res);
  }

  if (out_stats.has_recovery_data() && !out_stats.recovery_data().failed_slot_ids().empty()) {
    // 如果slot 数据聚合失败 则终止sp结算 等待重试
    FWLOGWARNING("collect_product_deal_and_onsale_info failed by product_key:{}:{}:{}", key.area_code(),
                 key.trade_market_id(), key.trade_product_id());
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_CALL);
  }

  // for debug
  FWLOGDEBUG("collect_product_stats_info_and_save_db total_stats_data result:{} by product:{}:{}:{}",
             out_stats.Utf8DebugString().c_str(), key.area_code(), key.trade_market_id(), key.trade_product_id());

  RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}

int32_t global_order_manager::set_product_sp(rpc::context& ctx, const atfw::trade::DTradeMarketProductKey& key,
                                             slot_data_set_type& slot_data,
                                             const atfw::trade::trade_product_standard_price_summary& sp_summary_info,
                                             int32_t order_type) {
  FWLOGDEBUG("set_product_sp by product_id:{} market_id:{} slot_id:{} sp_summary_info:{} order_type:{}",
             key.trade_product_id(), key.trade_market_id(), slot_data.slot_id,
             sp_summary_info.Utf8DebugString().c_str(), order_type);

  auto calculate_sp_ts = sp_summary_info.total_sp_info().timestamp().seconds();
  auto new_product_sp = sp_summary_info.total_sp_info().standard_price();
  // 主动同步数据到index service
  // product_sp_info_sync_to_index_service(ctx, key, slot_data, sp_info);
  make_product_stat_sync_dirty(slot_data, {order_type, true, key});
  {
    // oss
    rpc::context::message_holder<tdr2pb::oss::TradeSPCalculateStat> oss_log{ctx};
    oss_log->set_areaid(key.area_code());
    oss_log->set_marketid(key.trade_market_id());
    oss_log->set_productid(key.trade_product_id());
    oss_log->set_slotid(slot_data.slot_id);
    oss_log->set_newcyclets(static_cast<int32_t>(calculate_sp_ts));
    oss_log->set_newsp(static_cast<int32_t>(new_product_sp));
    oss_log->set_totalprice(static_cast<int64_t>(sp_summary_info.total_sp_info().total_price()));
    oss_log->set_totalcount(static_cast<int64_t>(sp_summary_info.total_sp_info().total_count()));
    oss_log->set_maxunitprice(static_cast<int32_t>(sp_summary_info.total_sp_info().max_price()));
    oss_log->set_minunitprice(static_cast<int32_t>(sp_summary_info.total_sp_info().min_price()));
    oss_log->set_ordertype(order_type);
    auto trade_market_config = excel::get_ExcelTradeMarket_by_id(key.trade_market_id());
    if (trade_market_config) oss_log->set_poolid(trade_market_config->calculate_pool_id());

    telemetry_oss_player_information user;
    telemetry::oss::send_tradespcalculatestat(ctx, user, std::move(*oss_log));
  }

  // sp metrics
  {
    bool is_sale_main_slot = check_product_is_in_sale_main_slot(key, slot_data);
    if (is_sale_main_slot) {
      std::shared_ptr<metrics_sp_data> sp_metrics_data = mutable_sp_price_count_metrics_data(
          key.area_code(), key.trade_market_id(), key.trade_product_id(), is_sale_main_slot);
      if (sp_metrics_data) {
        sp_metrics_data->sp = new_product_sp;
      }
    }
  }

  return 0;
}

rpc::result_code_type global_order_manager::save_calculate_pool_product_sp_to_db(
    rpc::context& ctx, const atfw::trade::DTradeStandardPriceKey& key,
    const atfw::trade::trade_product_standard_price_summary& sp_info) {
  auto deployment_environment = static_cast<std::string>(logic_config::me()->get_deployment_environment_name());
  rpc::shared_message<::tdr2pb::local::TABLE_PRODUCT_CALCULATE_POOL> db_table{ctx};
  db_table->set_deployment_environment(deployment_environment);
  db_table->set_area_code(key.area_code());
  db_table->set_calculate_pool_id(key.price_pool_id());
  db_table->set_trade_product_id(key.trade_product_id());
  // 设置商品的周期起始时间(商品的价格周期)
  db_table->set_timestamp(sp_info.total_sp_info().timestamp().seconds());

  auto blob_data = db_table->mutable_product_metric_blob_data();
  if (nullptr == blob_data) {
    FWLOGERROR("malloc product_metric_blob_data failed");
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_MALLOC);
  }

  protobuf_copy_message(*(blob_data->mutable_price_key()), key);
  protobuf_copy_message(*(blob_data->mutable_product_sp_summary()), sp_info);

  int32_t db_record_version = 0;
  global_order_manager::me()->global_metrics_increase_io_counter();
  int res = RPC_AWAIT_CODE_RESULT(
      rpc::db::TABLE_PRODUCT_CALCULATE_POOL::replace(ctx, std::move(db_table), &db_record_version));
  if (res < 0) {
    if (res == PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT || res == PROJECT_NAMESPACE_ID::EN_ERR_TIMEOUT) {
      global_order_manager::me()->add_io_event_busy();
    }
    FWLOGERROR("price calcaulte_pool: {}:{}:{} save product calculate pool to db failed, result: {}({})",
               key.area_code(), key.price_pool_id(), key.trade_product_id(), res,
               protobuf_mini_dumper_get_error_msg(res));
    RPC_RETURN_CODE(res);
  }

  RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}

rpc::result_code_type global_order_manager::set_calculate_pool_sp(
    rpc::context& ctx, const atfw::trade::DTradeStandardPriceKey& key,
    const atfw::trade::trade_product_standard_price_summary& sp_info) {
  FWLOGDEBUG("set_calculate_pool_sp by price_key:{}:{}:{} cur_sp:{} sp_str_info:{}", key.area_code(),
             key.price_pool_id(), key.trade_product_id(), sp_info.total_sp_info().standard_price(),
             sp_info.Utf8DebugString().c_str());

  auto calculate_sp_ts = sp_info.total_sp_info().timestamp().seconds();
  // auto sp = sp_info.total_sp_info().standard_price();
  // 结算池存档
  int32_t ret = RPC_AWAIT_CODE_RESULT(save_calculate_pool_product_sp_to_db(ctx, key, sp_info));
  if (ret < 0) {
    FWLOGERROR("save_calculate_pool_product_sp_to_db failed by price_key:{}:{}:{} calculate_cycle_idx:{}",
               key.area_code(), key.price_pool_id(), key.trade_product_id(), static_cast<int32_t>(calculate_sp_ts));
    RPC_RETURN_CODE(ret);
  }

  ret = RPC_AWAIT_CODE_RESULT(sync_pool_sp_info_to_all_service(ctx, key, sp_info));
  if (ret != 0) RPC_RETURN_CODE(ret);

  RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}

rpc::result_code_type global_order_manager::sync_pool_sp_info_to_all_service(
    rpc::context& ctx, const atfw::trade::DTradeStandardPriceKey& key,
    const atfw::trade::trade_product_standard_price_summary& sp_info) {
  // 1.sp同步到所有order节点 2. 更新到各个交易行
  // 2. 更新到各个order服节点
  auto calculate_sp_ts = sp_info.total_sp_info().timestamp().seconds();
  auto sp = sp_info.total_sp_info().standard_price();

  std::shared_ptr<tsf4g_migrate_tbuspp> tbuspp_mod = tsf4g_migrate_get_tbupp_handle();
  if (!tbuspp_mod) {
    FWLOGERROR("tbuspp module unavailable now.");
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_TBUSPP_INST_NOT_FOUND);
  }

  int32_t ret = 0;
  const atapp::protocol::atapp_metadata* metadata =
      logic_hpa_discovery_select(PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber);

  auto& service_nodes = tbuspp_mod->get_discovery_of_type_sorted_nodes(
      atframe::component::logic_service_type::EN_LST_TRADESVR_ORDER, metadata);
  if (service_nodes.empty()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_TBUSPP_INST_NOT_FOUND);
  }

  std::vector<PROJECT_NAMESPACE_ID::SSTradeCalculatePoolPriceSyncReq*> order_requests;
  std::vector<PROJECT_NAMESPACE_ID::SSTradeCalculatePoolPriceSyncRsp*> order_responses;
  std::unordered_set<dispatcher_await_options> rpc_waiters;
  std::unordered_map<uint64_t, atframework::SSMsg> received_message;

  order_requests.reserve(service_nodes.size());
  order_responses.reserve(service_nodes.size());
  rpc_waiters.reserve(service_nodes.size());

  for (auto& node : service_nodes) {
    auto request_body = ctx.create<PROJECT_NAMESPACE_ID::SSTradeCalculatePoolPriceSyncReq>();
    auto response_body = ctx.create<PROJECT_NAMESPACE_ID::SSTradeCalculatePoolPriceSyncRsp>();
    if (request_body == nullptr || response_body == nullptr) {
      continue;
    }

    order_requests.push_back(request_body);
    order_responses.push_back(response_body);

    protobuf_copy_message(*(request_body->mutable_price_key()), key);
    protobuf_copy_message(*(request_body->mutable_sp_info()), sp_info);

    dispatcher_await_options await_option = dispatcher_make_default<dispatcher_await_options>();
    ret = RPC_AWAIT_CODE_RESULT(rpc::trade::calculate_pool_sp_sync(ctx, node->get_discovery_info().id(), *request_body,
                                                                   *response_body, false, &await_option));
    if (ret != 0) {
      FWLOGERROR("calculate_pool_sp_sync failed by server_id:{} product:{}:{}:{} ret:{}",
                 node->get_discovery_info().id(), key.area_code(), key.price_pool_id(), key.trade_product_id(), ret);
      RPC_RETURN_CODE(ret);
    } else {
      rpc_waiters.insert(await_option);
    }
  }

  ret = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, rpc_waiters, received_message));
  if (ret < 0) {
    FCTXLOGWARNING(ctx, "wait for SSTradeCalculatePoolPriceSyncRsp failed by ret:{}", ret);
    RPC_RETURN_CODE(ret);
  }

  for (auto& ss_msg : received_message) {
    if (ss_msg.second.body_bin().empty()) {
      FCTXLOGWARNING(ctx, "calculate_pool_sp_sync response from: {:#x}, sequence={}", ss_msg.second.head().node_id(),
                     ss_msg.first);
      continue;
    }

    rpc::context::message_holder<PROJECT_NAMESPACE_ID::SSTradeCalculatePoolPriceSyncRsp> response_body{ctx};
    if (rpc::trade::packer::unpack_calculate_pool_sp_sync(ss_msg.second.body_bin(), *response_body)) {
      if (response_body->error_code() != 0) {
        FWLOGWARNING("SSTradeCalculatePoolPriceSyncRsp error_code:{}", response_body->error_code());
      }
    }
  }

  // oss
  {
    rpc::context::message_holder<tdr2pb::oss::TradePoolSPSetStat> oss_log{ctx};
    oss_log->set_areaid(key.area_code());
    oss_log->set_poolid(key.price_pool_id());
    oss_log->set_productid(key.trade_product_id());
    oss_log->set_newcyclets(static_cast<int32_t>(calculate_sp_ts));
    oss_log->set_newsp(static_cast<int32_t>(sp));

    telemetry_oss_player_information user;
    telemetry::oss::send_tradepoolspsetstat(ctx, user, std::move(*oss_log));
  }

  RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}

void global_order_manager::do_local_product_sp_sync(rpc::context& ctx, int32_t slot_id,
                                                    const atfw::trade::DTradeMarketProductKey& key,
                                                    const atfw::trade::trade_product_standard_price_summary& sp_info,
                                                    int32_t order_type) {
  atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
  slot_data_set_type* slot_data = nullptr;
  mutable_slot_data(ctx, key.area_code(), slot_id, false, slot_group, slot_data);
  if (!slot_group || !slot_data) {
    return;
  }

  // 设置各个交易行的商品sp
  int32_t ret = set_product_sp(ctx, key, *slot_data, sp_info, order_type);
  if (ret != 0) {
    FWLOGERROR("set_product_sp failed by slot_id:{} product:{}:{}:{} ret:{}", slot_data->slot_id, key.area_code(),
               key.trade_market_id(), key.trade_product_id(), ret);
  }
}

int32_t global_order_manager::on_calculate_pool_price_update(
    rpc::context& ctx, const PROJECT_NAMESPACE_ID::SSTradeCalculatePoolPriceSyncReq& sync,
    PROJECT_NAMESPACE_ID::SSTradeCalculatePoolPriceSyncRsp& rsp) {
  FWLOGDEBUG("on_calculate_pool_price_update by sync_info:{}", sync.Utf8DebugString().c_str());

  auto& price_key = sync.price_key();
  protobuf_copy_message(*rsp.mutable_req(), sync);
  // 更新本地缓存
  update_calculate_pool_price_info(sync.price_key(), sync.sp_info());
  // 发布到各个交易行
  auto sharing_market_vec = excel::get_trade_product_sharing_market_by_calculate_pool_id_and_product_id(
      price_key.price_pool_id(), price_key.trade_product_id());
  if (nullptr == sharing_market_vec) {
    FWLOGERROR(
        "excel::get_trade_product_sharing_market_by_calculate_pool_id_and_product_id failed by "
        "calculate_pool_id:{} "
        "product_id:{}",
        price_key.price_pool_id(), price_key.trade_product_id());
    rsp.set_error_code(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM);
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  std::map<uint64_t, std::vector<product_sp_sync_key>> sort_list;
  for (const auto& market_id : *sharing_market_vec) {
    atfw::trade::DTradeMarketProductKey key;
    key.set_area_code(price_key.area_code());
    key.set_trade_market_id(market_id);
    key.set_trade_product_id(price_key.trade_product_id());

    auto market_cfg = excel::get_ExcelTradeMarket_by_id(market_id);
    if (!market_cfg) {
      FWLOGWARNING("excel::get_ExcelTradeMarket_by_id failed by market_id:{}", market_id);
      continue;
    }

    if (market_cfg->market_type() == PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_AUCTION) {
      size_t count = atfw::trade_api::get_auction_slot_count(key);

      for (size_t i = 0; i < count; ++i) {
        int32_t slot_id = atfw::trade_api::get_auction_slot_id(key, i);
        auto server_node = atfw::trade_api::get_server_node_of_auction_slot(key.area_code(), slot_id);
        if (!server_node) continue;

        int32_t order_type = static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kAuctionOrder);
        if (server_node->get_discovery_info().id() == logic_config::me()->get_local_server_id()) {
          do_local_product_sp_sync(ctx, slot_id, key, sync.sp_info(), order_type);
        } else {
          sort_list[server_node->get_discovery_info().id()].emplace_back(slot_id, order_type, key);
        }
      }
    } else if (market_cfg->market_type() == PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS) {
      // 买单主从节点分布
      size_t purchase_count = atfw::trade_api::get_purchase_slot_count(key);
      for (size_t i = 0; i < purchase_count; ++i) {
        int32_t slot_id = atfw::trade_api::get_purchase_slot_id(key, i);
        auto server_node = atfw::trade_api::get_server_node_of_purchase_slot(key.area_code(), slot_id);
        if (!server_node) continue;

        int32_t order_type = static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder);
        if (server_node->get_discovery_info().id() == logic_config::me()->get_local_server_id()) {
          do_local_product_sp_sync(ctx, slot_id, key, sync.sp_info(), order_type);
        } else {
          sort_list[server_node->get_discovery_info().id()].emplace_back(slot_id, order_type, key);
        }
      }
      // 卖单主从节点分布
      size_t sales_count = atfw::trade_api::get_sales_slot_count(key);
      for (size_t i = 0; i < sales_count; ++i) {
        int32_t slot_id = atfw::trade_api::get_sales_slot_id(key, i);
        auto server_node = atfw::trade_api::get_server_node_of_sales_slot(key.area_code(), slot_id);
        if (!server_node) continue;

        int32_t order_type = static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
        if (server_node->get_discovery_info().id() == logic_config::me()->get_local_server_id()) {
          do_local_product_sp_sync(ctx, slot_id, key, sync.sp_info(), order_type);
        } else {
          sort_list[server_node->get_discovery_info().id()].emplace_back(slot_id, order_type, key);
        }
      }
    } else {
      FWLOGERROR("Invalid market_type:{} by market_id:{}", static_cast<int32_t>(market_cfg->market_type()),
                 market_cfg->id());
    }
  }

  // sync by merge unit to remote service
  for (auto& server_pair : sort_list) {
    atfw::trade::SSTradeOrderProductStandardPriceSync sp_sync;
    auto sid = server_pair.first;
    for (auto& sync_idx : server_pair.second) {
      auto one_product_sp = sp_sync.add_product_sp_list();
      one_product_sp->set_slot_id(sync_idx.slot_id);
      one_product_sp->set_order_type(sync_idx.order_type);
      protobuf_copy_message(*one_product_sp->mutable_product_key(), sync_idx.key);
      protobuf_copy_message(*one_product_sp->mutable_sp_info(), sync.sp_info());
    }

    int32_t ret = rpc::trade::product_sp_sync(ctx, sid, sp_sync);
    if (ret != 0) {
      FWLOGERROR("rpc::trade::product_sp_sync failed by sid:{}", sid);
    }
  }

  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t global_order_manager::set_product_sp(rpc::context& ctx,
                                             const atfw::trade::SSTradeOrderProductStandardPriceSync& sync) {
  for (auto& one_product_sp : sync.product_sp_list()) {
    auto& key = one_product_sp.product_key();
    int32_t slot_id = one_product_sp.slot_id();
    atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
    slot_data_set_type* slot_data = nullptr;
    mutable_slot_data(ctx, key.area_code(), slot_id, false, slot_group, slot_data);
    if (!slot_group || !slot_data) {
      continue;
    }

    auto ret = global_order_manager::me()->set_product_sp(ctx, key, *slot_data, one_product_sp.sp_info(),
                                                          one_product_sp.order_type());
    if (ret != 0) {
      FWLOGERROR("global_order_manager::me()->set_product_sp failed by ret:{}", ret);
    }
  }

  return 0;
}

void global_order_manager::make_product_stat_sync_dirty(slot_data_set_type& slot_data,
                                                        const distribution_order_idx& order_idx) {
  auto& key = order_idx.key;
  auto market_cfg = excel::get_ExcelTradeMarket_by_id(key.trade_market_id());
  if (!market_cfg) return;

  if (!item_trade::check_order_type(*market_cfg, order_idx.order_type)) {
    return;
  }

  FWLOGDEBUG("ORDER_SYNC make_product_stat_sync_dirty area_code {} slot_id {} {} {} {}", slot_data.area_code,
             slot_data.slot_id, order_idx.key.ShortDebugString(), order_idx.need_sp_info, order_idx.order_type);

  auto& pending_key_vector =
      global_pending_sync_product_stat_by_slot_[std::make_pair(slot_data.area_code, slot_data.slot_id)];
  if (pending_key_vector.empty()) {
    pending_key_vector.reserve(500);
  }

  auto it_find = std::find_if(pending_key_vector.begin(), pending_key_vector.end(),
                              [&order_idx](const distribution_order_idx& order_idx_v) -> bool {
                                return atfw::trade_api::product_key_equal_type()(order_idx.key, order_idx_v.key) &&
                                       order_idx.order_type == order_idx_v.order_type;
                              });

  if (it_find != pending_key_vector.end()) return;
  pending_key_vector.emplace_back(order_idx);
}

void global_order_manager::save_product_stat_info(slot_data_set_type& slot_data,
                                                  const distribution_order_idx& order_idx,
                                                  atfw::trade::trade_product_distribution_order_detail& out_stat,
                                                  int64_t cycle_id /*= 0*/) {
  auto& key = order_idx.key;
  out_stat.set_order_type(order_idx.order_type);
  protobuf_copy_message(*out_stat.mutable_product_key(), key);
  // 取之前要先判断是否存在，不存在(version=0)需要重置version
  auto& local_stat_data = slot_data.local_slot_product_price_stat_index[key];
  if (local_stat_data.version() == 0) {
    local_stat_data.set_version(atfw::util::time::time_utility::get_sys_now() * 1000000 +
                                atfw::util::time::time_utility::get_now_usec());
    mark_slot_order_type_dirty(slot_data, order_idx.order_type);
  }
  out_stat.set_order_slot_id(slot_data.slot_id);
  out_stat.set_order_slot_data_version(local_stat_data.version());

  int32_t calculate_pool_id = get_calculate_pool_id_by_market_id(key.trade_market_id());
  // 指定周期ID，不指定则是拉取最新周期
  if (cycle_id == 0) {
    auto current_cycle_idx = get_current_product_sp_calculate_cycle_ts(key);
    auto next_cycle_idx =
        get_next_product_sp_calculate_cycle_ts_by_calculate_pool_id(key.area_code(), calculate_pool_id);
    out_stat.set_cycle_id(current_cycle_idx);
    out_stat.mutable_cycle_begin_time()->set_seconds(current_cycle_idx);
    out_stat.mutable_cycle_end_time()->set_seconds(next_cycle_idx);
  } else {
    out_stat.set_cycle_id(cycle_id);
    out_stat.mutable_cycle_begin_time()->set_seconds(cycle_id);
    out_stat.mutable_cycle_end_time()->set_seconds(
        cycle_id + get_product_sp_calculate_duration_ts_by_calculate_pool_id(calculate_pool_id));
  }

  // 成交数据统计
  auto stat_find_it = local_stat_data.local_deal_summary().find(order_idx.order_type);
  if (stat_find_it != local_stat_data.local_deal_summary().end()) {
    auto& deal_info = stat_find_it->second.deal_stats_info();
    protobuf_copy_message(*out_stat.mutable_order_deal_stat(), deal_info);
  }

  // 档位数据
  save_order_price_stat_brief(slot_data, key, order_idx.order_type, *out_stat.mutable_order_order_price_stat(),
                              out_stat.mutable_order_single_price_stat());

  // 价格池数据
  if (order_idx.need_sp_info) {
    auto sp_ptr = get_current_product_sp_info_by_product_key(key);
    if (sp_ptr) {
      protobuf_copy_message(*out_stat.mutable_price_pool(), *sp_ptr);
      out_stat.mutable_price_pool()->mutable_total_sp_info()->set_next_calculate_ts(
          out_stat.price_pool().total_sp_info().timestamp().seconds() +
          get_product_sp_calculate_duration_ts_by_calculate_pool_id(calculate_pool_id));
    }
  }

  // 确定指定周期idx 指定的是sp info(优先级最高)
  if (cycle_id > 0) {
    atfw::trade::DTradeStandardPriceKey price_key;
    price_key.set_area_code(key.area_code());
    price_key.set_price_pool_id(get_calculate_pool_id_by_market_id(key.trade_market_id()));
    price_key.set_trade_product_id(key.trade_product_id());

    auto sp_it_find = global_calculate_pool_sp_history_.find(price_key);
    if (sp_it_find != global_calculate_pool_sp_history_.end()) {
      auto& sp_info_map = sp_it_find->second;
      auto cycle_it_find = sp_info_map.find(cycle_id);
      if (cycle_it_find != sp_info_map.end()) {
        auto sp_info_by_cycle = cycle_it_find->second;
        if (sp_info_by_cycle) {
          protobuf_copy_message(*out_stat.mutable_price_pool(), *sp_info_by_cycle);
          out_stat.mutable_price_pool()->mutable_total_sp_info()->set_next_calculate_ts(
              out_stat.price_pool().total_sp_info().timestamp().seconds() +
              get_product_sp_calculate_duration_ts_by_calculate_pool_id(calculate_pool_id));
        }
      }
    }
  }
}

bool global_order_manager::check_product_sale_main_slot_is_local_service(
    const atfw::trade::DTradeMarketProductKey& key) const {
  // 先找出这个key的 主 sale slot id
  size_t sale_count = atfw::trade_api::get_sales_slot_count(key);
  if (sale_count <= 0) {
    FWLOGERROR("get_sales_slot_count failed by product: {}:{}:{}", key.area_code(), key.trade_market_id(),
               key.trade_product_id());
    return false;
  }

  int32_t slot_id = atfw::trade_api::get_sales_slot_id(key, 0);
  auto server_node = atfw::trade_api::get_server_node_of_sales_slot(key.area_code(), slot_id);
  if (!server_node) {
    FWLOGERROR("get_sales_slot_id failed by area_code:{} slot_id:{}", key.area_code(), slot_id);
    return false;
  }

  if (server_node->get_discovery_info().id() != logic_config::me()->get_local_server_id()) {
    return false;
  }

  return true;
}

int32_t global_order_manager::get_product_sale_main_slot_id(const atfw::trade::DTradeMarketProductKey& key) const {
  size_t sale_count = atfw::trade_api::get_sales_slot_count(key);
  if (sale_count <= 0) {
    FWLOGERROR("get_sales_slot_count failed by product: {}:{}:{}", key.area_code(), key.trade_market_id(),
               key.trade_product_id());
    return -1;
  }

  return atfw::trade_api::get_sales_slot_id(key, 0);
}

void global_order_manager::update_product_deal_info(rpc::context& ctx, int32_t area_id, int32_t slot_id,
                                                    const order_ticket::ptr_type& order_ticket_ptr, int32_t total_price,
                                                    int32_t total_count, uint32_t unit_price,
                                                    int32_t premium_rate /*= 0*/) {
  auto& key = order_ticket_ptr->get_product_key();
  auto current_cycle_ts = get_current_product_sp_calculate_cycle_ts(key);
  if (current_cycle_ts < 0) {
    FWLOGERROR("get_current_product_sp_calculate_cycle_ts failed by product:{}:{}:{}", key.area_code(),
               key.trade_market_id(), key.trade_product_id());
    return;
  }

  FWLOGDEBUG(
      "update_product_deal_info by slot_id:{} total_price:{} total_count:{} product:{}:{}:{} current_cycle_ts:{} "
      "unit_price:{} premium_rate:{} order_ticket_id:{}",
      slot_id, total_price, total_count, key.area_code(), key.trade_market_id(), key.trade_product_id(),
      current_cycle_ts, unit_price, premium_rate, order_ticket_ptr->get_order_ticket_id());

  atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
  slot_data_set_type* slot_data = nullptr;
  mutable_slot_data(ctx, area_id, slot_id, false, slot_group, slot_data);

  if (!slot_group || !slot_data) {
    return;
  }

  if (!check_slot_readyable_by_order_type(*slot_data, order_ticket_ptr->get_order_type())) {
    FWLOGWARNING("check_slot_readyable_by_order_type failed by slot_id:{} order_type:{}", slot_id,
                 order_ticket_ptr->get_order_type());
    return;
  }
  auto& product_stats_info = slot_data->local_slot_product_price_stat_index[key];
  auto& local_summary_info = (*product_stats_info.mutable_local_deal_summary())[order_ticket_ptr->get_order_type()];
  auto local_stat_info = local_summary_info.mutable_local_deal_info();

  local_stat_info->set_total_price(local_stat_info->total_price() + static_cast<uint64_t>(total_price));
  local_stat_info->set_total_count(local_stat_info->total_count() + static_cast<uint64_t>(total_count));
  if (unit_price > local_stat_info->max_price()) {
    local_stat_info->set_max_price(unit_price);
  }

  if (unit_price > 0 && (0 == local_stat_info->min_price() || unit_price < local_stat_info->min_price())) {
    local_stat_info->set_min_price(unit_price);
  }

  if (!product_stats_info.has_timestamp()) {
    product_stats_info.mutable_timestamp()->set_seconds(current_cycle_ts);
  }

  increase_local_slot_stat_version(*slot_data, key);
  // 成交单数
  auto sales_stats_info = local_summary_info.mutable_deal_stats_info();
  sales_stats_info->set_deal_count(sales_stats_info->deal_count() + 1);
  // 最大溢价比例 (同质化交易 不存在溢价比例)
  if (premium_rate > sales_stats_info->max_premium_price_rate()) {
    sales_stats_info->set_max_premium_price_rate(premium_rate);
  }

  // 细分分组统计
  auto& product_stats_map = slot_data->local_slot_product_stat_by_data_require_index[key];
  on_stat_product_require_data_increase(ctx, static_cast<int32_t>(current_cycle_ts), slot_id, order_ticket_ptr,
                                        total_price, total_count, unit_price, premium_rate, product_stats_map);
  mark_slot_order_type_dirty(*slot_data, order_ticket_ptr->get_order_type());
  make_product_stat_sync_dirty(*slot_data, {order_ticket_ptr->get_order_type(), false, key});
  {
    // oss
    rpc::context::message_holder<tdr2pb::oss::TradeSPDealStat> oss_log{ctx};
    oss_log->set_areaid(key.area_code());
    oss_log->set_marketid(key.trade_market_id());
    oss_log->set_productid(key.trade_product_id());
    oss_log->set_slotid(slot_data->slot_id);
    oss_log->set_cyclets(static_cast<int32_t>(current_cycle_ts));
    oss_log->set_price(total_price);
    oss_log->set_count(total_count);
    oss_log->set_totalprice(static_cast<int64_t>(local_stat_info->total_price()));
    oss_log->set_totalcount(static_cast<int64_t>(local_stat_info->total_count()));
    oss_log->set_unitprice(static_cast<int32_t>(unit_price));
    oss_log->set_version(get_local_slot_stat_version(*slot_data, key));
    oss_log->set_ticketid(order_ticket_ptr->get_order_ticket_id());
    oss_log->set_ordertype(order_ticket_ptr->get_order_type());
    telemetry_oss_player_information user;
    telemetry::oss::send_tradespdealstat(ctx, user, std::move(*oss_log));
  }

  return;
}

bool global_order_manager::check_slot_readyable_by_order_type(slot_data_set_type& slot_data, int32_t order_type) {
  switch (order_type) {
    case atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder: {
      if (!could_slot_local_purchase_slot_writable(slot_data)) {
        FWLOGWARNING("local slot:{} can not writable!", slot_data.slot_id);
        return false;
      }
    } break;
    case atfw::trade::DTradeOrderTicketMeta::kSalesOrder: {
      if (!could_slot_local_sales_slot_writable(slot_data)) {
        FWLOGWARNING("local slot:{} can not writable!", slot_data.slot_id);
        return false;
      }
    } break;
    case atfw::trade::DTradeOrderTicketMeta::kAuctionOrder: {
      if (!could_slot_local_auction_slot_writable(slot_data)) {
        FWLOGWARNING("local slot:{} can not writable!", slot_data.slot_id);
        return false;
      }
    } break;
    default: {
      FWLOGERROR("invalid order_type:{}", order_type);
      return false;
    } break;
  }

  return true;
}

int32_t global_order_manager::get_product_stat_info(rpc::context& ctx,
                                                    const atfw::trade::SSTradeOrderGetProductStatisticsReq& req,
                                                    atfw::trade::SSTradeOrderGetProductStatisticsRsp& rsp) {
  auto& key = req.product_key();
  int32_t slot_id = req.slot_id(), order_type = req.order_type();
  product_sp_cycle_type calculate_cycle_ts = req.calculate_cycle_idx();
  bool need_clear_cache = req.need_clear_cache();

  protobuf_copy_message(*rsp.mutable_ss_req(), req);
  auto& out_stat = *rsp.mutable_stat_info();
  auto& out_summary_stat = (*out_stat.mutable_local_deal_summary())[order_type];

  int32_t ret = 0;
  do {
    auto server_node = get_server_node_by_product_key_and_slot_id(key, slot_id, order_type);
    if (!server_node) {
      FWLOGERROR("get_server_node_by_product_key_and_slot_id failed by area_id:{} slot_id:{} order_type:{}",
                 key.area_code(), slot_id, order_type);
      ret = PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
      break;
    }

    if (server_node->get_discovery_info().id() != logic_config::me()->get_local_server_id()) {
      FWLOGERROR("get_discovery_info id:{} get_local_server_id:{} not match!", server_node->get_discovery_info().id(),
                 logic_config::me()->get_local_server_id());
      ret = PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
      break;
    }

    atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
    slot_data_set_type* slot_data = nullptr;
    mutable_slot_data(ctx, key.area_code(), slot_id, false, slot_group, slot_data);
    if (!slot_group || !slot_data) {
      ret = PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
      break;
    }

    if (!check_slot_readyable_by_order_type(*slot_data, order_type)) {
      ret = PROJECT_NAMESPACE_ID::err::EN_ORDER_SLOT_MOVE_OUT_SAVE_WAIT;
      break;
    }

    auto& local_stat_info = slot_data->local_slot_product_price_stat_index[key];
    auto& local_stat_summary = (*local_stat_info.mutable_local_deal_summary())[order_type];
    // 非必要冗余数据裁剪
    // 交易单价格统计数据
    protobuf_copy_message(*(out_summary_stat.mutable_local_deal_info()), local_stat_summary.local_deal_info());
    // 交易单单数，溢价率统计数据
    protobuf_copy_message(*(out_summary_stat.mutable_deal_stats_info()), local_stat_summary.deal_stats_info());
    // 统计数据也拉取，但只拉取汇总数据，索引不拉去
    auto& out_order_stat = (*out_stat.mutable_order_price_stat_list())[order_type];
    out_order_stat.set_order_type(order_type);
    save_order_price_stat_brief(*slot_data, key, order_type, *out_order_stat.mutable_order_price_stat(), nullptr);

    {
      // oss for success
      auto& local_deal_info = local_stat_summary.local_deal_info();
      rpc::context::message_holder<tdr2pb::oss::TradeSPSlotCollectStat> oss_log{ctx};
      oss_log->set_areaid(key.area_code());
      oss_log->set_marketid(key.trade_market_id());
      oss_log->set_productid(key.trade_product_id());
      oss_log->set_slotid(slot_id);
      oss_log->set_cyclets(static_cast<int32_t>(calculate_cycle_ts));
      oss_log->set_totalprice(static_cast<int32_t>(local_deal_info.total_price()));
      oss_log->set_totalcount(static_cast<int32_t>(local_deal_info.total_count()));
      oss_log->set_collectstate(0);
      oss_log->set_maxunitprice(static_cast<int32_t>(local_deal_info.max_price()));
      oss_log->set_minunitprice(static_cast<int32_t>(local_deal_info.min_price()));
      oss_log->set_version(local_stat_info.version());
      oss_log->set_ordertype(order_type);
      telemetry_oss_player_information user;
      telemetry::oss::send_tradespslotcollectstat(ctx, user, std::move(*oss_log));
    }

    if (need_clear_cache) {
      local_stat_info.set_version(local_stat_info.version() + 1);
      local_stat_info.clear_timestamp();
      local_stat_info.clear_recovery_data();

      local_stat_summary.clear_local_deal_info();
      local_stat_summary.clear_deal_stats_info();
      // 清理细分分组交易统计信息
      local_stat_summary.clear_data_require_list();
      // 不能清理拍卖行的交易统计数据 由交易行的单独统计接口来处理
      // 保留继承挂单数据 on_sale_info_list
    }

    // 清理细分分组cache
    auto& data_require_info = *out_summary_stat.mutable_data_require_list();
    get_product_data_require_stat_info(ctx, calculate_cycle_ts, *slot_data, key, order_type, data_require_info,
                                       need_clear_cache);
    // save to db
    mark_slot_order_type_dirty(*slot_data, order_type);
  } while (false);

  if (ret != 0) rsp.set_error_code(ret);

  return ret;
}

void global_order_manager::get_product_data_require_stat_info(
    rpc::context& ctx, product_sp_cycle_type cycle_idx, slot_data_set_type& slot_data,
    const atfw::trade::DTradeMarketProductKey& key, int32_t order_type,
    ::google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::product_data_require_key_stat>& out_stat,
    bool need_clear_cache) {
  auto key_it_find = slot_data.local_slot_product_stat_by_data_require_index.find(key);
  if (key_it_find == slot_data.local_slot_product_stat_by_data_require_index.end()) return;

  auto& sort_by_key_map = key_it_find->second;
  auto order_type_it_find = sort_by_key_map.find(order_type);
  if (order_type_it_find == sort_by_key_map.end()) return;

  auto& product_data_require_list = order_type_it_find->second;
  for (auto& pair : product_data_require_list) {
    protobuf_copy_message(*out_stat.Add(), pair.second);
    // oss for success
    {
      auto& stat_by_key = pair.second;
      rpc::context::message_holder<tdr2pb::oss::TradeDataRequireSPSlotCollectStat> oss_log{ctx};
      oss_log->set_areaid(key.area_code());
      oss_log->set_marketid(key.trade_market_id());
      oss_log->set_productid(key.trade_product_id());
      oss_log->set_slotid(slot_data.slot_id);
      oss_log->set_cyclets(static_cast<int32_t>(cycle_idx));

      oss_log->set_tagtype(static_cast<int32_t>(pair.first.tag_type()));
      oss_log->set_tagvalue(static_cast<int32_t>(pair.first.tag_value()));
      oss_log->set_totalprice(static_cast<int32_t>(stat_by_key.local_deal_info().total_price()));
      oss_log->set_totalcount(static_cast<int32_t>(stat_by_key.local_deal_info().total_count()));
      oss_log->set_maxunitprice(static_cast<int32_t>(stat_by_key.local_deal_info().max_price()));
      oss_log->set_minunitprice(static_cast<int32_t>(stat_by_key.local_deal_info().min_price()));
      oss_log->set_version(get_local_slot_stat_version(slot_data, key));
      oss_log->set_ordertype(order_type);
      telemetry_oss_player_information user;
      telemetry::oss::send_tradedatarequirespslotcollectstat(ctx, user, std::move(*oss_log));
    }
  }

  if (need_clear_cache) {
    product_data_require_list.clear();
  }
}

void global_order_manager::calculate_product_sp_by_slot(rpc::context& ctx, int32_t area_code, int32_t slot_id,
                                                        int32_t calculate_pool_id, int32_t calculate_sp_ts,
                                                        const ::google::protobuf::RepeatedField<int32_t>& product_ids) {
  FWLOGINFO("calculate_product_sp_by_slot by slot_id:{} calculate_pool_id:{} calculate_sp_ts:{}", slot_id,
            calculate_pool_id, calculate_sp_ts);
  for (const auto& product_id : product_ids) {
    auto async_ret = rpc::async_invoke(
        ctx, "global_order_manager::calculate_product_sp_by_pool_id",
        [product_id, area_code, calculate_sp_ts, calculate_pool_id](rpc::context& child_ctx) -> rpc::result_code_type {
          atfw::trade::DTradeStandardPriceKey price_key;
          price_key.set_area_code(area_code);
          price_key.set_price_pool_id(calculate_pool_id);
          price_key.set_trade_product_id(product_id);

          auto res = RPC_AWAIT_CODE_RESULT(
              global_order_manager::me()->calculate_product_sp_by_pool_id(child_ctx, calculate_sp_ts, price_key));
          if (res != 0) {
            FWLOGWARNING(
                "calculate_product_sp_by_pool_id failed res:{} by calculate_sp_ts:{} area_code:{} "
                "calculate_pool_id:{} "
                "product_id:{}",
                res, calculate_sp_ts, area_code, calculate_pool_id, product_id);
          }
          RPC_RETURN_CODE(res);
        });
  }
}

bool global_order_manager::check_trade_market_calculate_service(int32_t area_code, int32_t calculate_pool_id) {
  auto server_node = atfw::trade_api::get_server_node_of_market_controller(area_code, calculate_pool_id);
  if (nullptr != server_node && (server_node->get_discovery_info().id() == logic_config::me()->get_local_server_id())) {
    return true;
  }

  if (server_node) {
    FWLOGDEBUG(
        "check_trade_market_calculate_service by area_code:{} calculate_pool_id:{} controller_sid:{} "
        "local_sid:{}",
        area_code, calculate_pool_id, server_node->get_discovery_info().id(),
        logic_config::me()->get_local_server_id());
  }
  // 自己不是计算节点，
  last_calculate_sid_interrupt_times_map_[std::make_pair(area_code, calculate_pool_id)] = 0;
  return false;
}

rpc::result_void_type global_order_manager::check_and_calculate_trade_market_pool(rpc::context& ctx, int32_t area_code,
                                                                                  int32_t calculate_pool_id) {
  auto& calculate_cycle_st =
      global_trade_market_sp_calculate_cycle_history_[std::make_pair(area_code, calculate_pool_id)];

  auto& calculate_cycle_list = calculate_cycle_st.calculate_cycle_idx_list;
  product_sp_cycle_type notify_calculate_cycle_idx = 0,
                        new_calculate_cycle_ts = calculate_cycle_list.empty()
                                                     ? get_current_product_sp_calculate_cycle_ts_by_calculate_pool_id(
                                                           area_code, calculate_pool_id)
                                                     : get_next_product_sp_calculate_cycle_ts_by_calculate_pool_id(
                                                           area_code, calculate_pool_id);
  if (new_calculate_cycle_ts < 0) {
    FWLOGERROR("Invlid new_calculate_cycle_ts:{} by area_code:{} calculate_pool_id:{}", new_calculate_cycle_ts,
               area_code, calculate_pool_id);
    RPC_RETURN_VOID;
  }

  // 是否需要切换下一周期，要么切换，要么check retry 检查并进行重新通知
  bool is_new_calculate_cycle = false;
  if (atfw::util::time::time_utility::get_now() < new_calculate_cycle_ts) {
    if (calculate_cycle_list.empty() || calculate_cycle_st.unfinish_product_ids.empty()) RPC_RETURN_VOID;

    notify_calculate_cycle_idx = *(calculate_cycle_list.rbegin());
    FWLOGINFO("Retry product sp calculate for calculate_pool_id:{} cycle_idx:{}", calculate_pool_id,
              notify_calculate_cycle_idx);

    int32_t ret = RPC_AWAIT_CODE_RESULT(
        check_and_update_unfinished_products_by_last_calculate_cycle(ctx, area_code, calculate_pool_id));
    if (ret != 0) {
      FWLOGERROR(
          "check_and_update_unfinished_products_by_last_calculate_cycle failed by area_code:{} calculate_pool_id:{} "
          "ret:{}",
          area_code, calculate_pool_id, ret);
      RPC_RETURN_VOID;
    }
  } else {
    FWLOGINFO("Do calculate cycle by area_code:{} calculate_pool_id:{} calculate_cycle_index:{}", area_code,
              calculate_pool_id, new_calculate_cycle_ts);
    uint64_t last_calculate_sid = 0;
    int32_t check_ret = RPC_AWAIT_CODE_RESULT(has_pool_complete_calculate_by_cycle(
        ctx, area_code, calculate_pool_id, new_calculate_cycle_ts, last_calculate_sid));

    if (0 == check_ret) {
      // 1.阻止启动服务器时多节点竞争重复执行结算 2.若上次结算db落地超时到导致流程中断则保证缓存数据落后的更新后
      // 续接同步流程
      if (0 == last_calculate_sid) {
        RPC_RETURN_VOID;
      }

      // 如果最近结算节点不是本节点(则等待结算节点状态更新同步，阻止启动服务器时多节点竞争重复执行结算)
      if (last_calculate_sid != logic_config::me()->get_local_server_id() &&
          last_calculate_sid_interrupt_times_map_[std::make_pair(area_code, calculate_pool_id)] < 5) {
        last_calculate_sid_interrupt_times_map_[std::make_pair(area_code, calculate_pool_id)]++;
        FWLOGINFO("Calculate node is in other node! wait for state sync");
        RPC_RETURN_VOID;
      }

      // 如果最近结算节点是本节点(结算状态中db落地超时导致则进行状态同步重试)
      FWLOGINFO("Continue do calculate cycle by area_code:{} calculate_pool_id:{} calculate_cycle_index:{}", area_code,
                calculate_pool_id, new_calculate_cycle_ts);
    } else if ((check_ret != PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND) &&
               (check_ret != PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND)) {
      FWLOGERROR("has_pool_complete_calculate_by_cycle failed by check_ret:{}", check_ret);
      RPC_RETURN_VOID;
    }

    // 根据结算池id 拉取所有商品ID 然后进行统一处理
    auto product_ids_config = excel::get_trade_product_id_by_calculate_pool_id(calculate_pool_id);
    if (nullptr == product_ids_config) {
      FWLOGERROR("excel::get_trade_product_id_by_calculate_pool_id failed by calculate_pool_id:{}", calculate_pool_id);
      RPC_RETURN_VOID;
    }

    check_ret = RPC_AWAIT_CODE_RESULT(
        check_and_update_unfinished_products_by_last_calculate_cycle(ctx, area_code, calculate_pool_id));
    if (check_ret != 0) {
      FWLOGERROR(
          "check_and_update_unfinished_products_by_last_calculate_cycle failed by area_code:{} calculate_pool_id:{} "
          "ret:{}",
          area_code, calculate_pool_id, check_ret);
      RPC_RETURN_VOID;
    }

    auto& cycle_info_st = global_trade_market_sp_calculate_cycle_history_[std::make_pair(area_code, calculate_pool_id)];
    cycle_info_st.calculate_cycle_idx_list.insert(new_calculate_cycle_ts);
    // oss
    {
      rpc::context::message_holder<tdr2pb::oss::TradePoolCycleSetStat> oss_log{ctx};
      oss_log->set_areaid(area_code);
      oss_log->set_poolid(calculate_pool_id);
      oss_log->set_newcyclets(static_cast<int32_t>(new_calculate_cycle_ts));
      oss_log->set_unfinishproductsize(static_cast<int32_t>(cycle_info_st.unfinish_product_ids.size()));
      oss_log->set_unfinishproductids(absl::StrJoin(cycle_info_st.unfinish_product_ids, ";"));
      telemetry_oss_player_information user;
      telemetry::oss::send_tradepoolcyclesetstat(ctx, user, std::move(*oss_log));
    }

    cycle_info_st.unfinish_product_ids.clear();
    cycle_info_st.unfinish_product_ids.insert(product_ids_config->begin(), product_ids_config->end());
    notify_calculate_cycle_idx = new_calculate_cycle_ts;
    is_new_calculate_cycle = true;
  }

  // save to db
  int32_t ret = RPC_AWAIT_CODE_RESULT(save_calculate_pool_cycle_to_db(ctx, area_code, calculate_pool_id));
  if (ret != 0) {
    FWLOGERROR("save_calculate_pool_cycle_to_db failed by ret:{}", ret);
    if (is_new_calculate_cycle) {
      auto& cycle_info_st =
          global_trade_market_sp_calculate_cycle_history_[std::make_pair(area_code, calculate_pool_id)];
      cycle_info_st.calculate_cycle_idx_list.erase(notify_calculate_cycle_idx);
      cycle_info_st.unfinish_product_ids.clear();
    }

    RPC_RETURN_VOID;
  }

  sync_trade_market_calculate_cycle_index(ctx, area_code, calculate_pool_id, notify_calculate_cycle_idx);

  RPC_RETURN_VOID;
}

rpc::result_code_type global_order_manager::check_and_update_unfinished_products_by_last_calculate_cycle(
    rpc::context& ctx, int32_t area_code, int32_t calculate_pool_id) {
  auto& calculate_cycle_st =
      global_trade_market_sp_calculate_cycle_history_[std::make_pair(area_code, calculate_pool_id)];
  auto& calculate_cycle_list = calculate_cycle_st.calculate_cycle_idx_list;

  if (calculate_cycle_list.empty() || calculate_cycle_st.unfinish_product_ids.empty()) {
    RPC_RETURN_CODE(0);
  }

  auto current_calculate_cycle = *(calculate_cycle_list.rbegin());
  // 已有记录的product从重试队列中移除
  std::vector<rpc::shared_message<tdr2pb::local::TABLE_PRODUCT_CALCULATE_POOL>> out;
  std::vector<rpc::db::TABLE_PRODUCT_CALCULATE_POOL::table_key_t> keys;
  std::vector<gsl::string_view> fileds_names;
  auto deployment_environment = static_cast<std::string>(logic_config::me()->get_deployment_environment_name());

  for (const auto& product_id : calculate_cycle_st.unfinish_product_ids) {
    keys.emplace_back(rpc::db::TABLE_PRODUCT_CALCULATE_POOL::table_key_t(
        deployment_environment, area_code, calculate_pool_id, product_id, current_calculate_cycle));
  }

  global_metrics_increase_io_counter();
  int32_t ret = RPC_AWAIT_CODE_RESULT(rpc::db::TABLE_PRODUCT_CALCULATE_POOL::batch_get(ctx, keys, out, fileds_names));
  if (ret < 0 && ret != PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND) {
    if (ret == PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT || ret == PROJECT_NAMESPACE_ID::EN_ERR_TIMEOUT) {
      global_order_manager::me()->add_io_event_busy();
    }
    FWLOGERROR("recover_load batch_recover rpc::db::TABLE_PRODUCT_CALCULATE_POOL::batch_get failed, ret:{}", ret);
    RPC_RETURN_CODE(ret);
  }

  auto& unfinish_product_ids =
      global_trade_market_sp_calculate_cycle_history_[std::make_pair(area_code, calculate_pool_id)]
          .unfinish_product_ids;
  size_t before_counter = unfinish_product_ids.size();

  for (auto& db_table : out) {
    auto& price_key = db_table->product_metric_blob_data().price_key();
    auto product_it = unfinish_product_ids.find(price_key.trade_product_id());
    if (product_it != unfinish_product_ids.end()) {
      unfinish_product_ids.erase(product_it);
      // 版本号比对
      compare_and_update_sp_info_version_in_cache(ctx, price_key, db_table->product_metric_blob_data());
    }
  }

  FWLOGDEBUG(
      "check_and_update_unfinished_products_by_last_calculate_cycle which not finished before_count:{} "
      "after_count:{} "
      "by area_code:{} "
      "calculate_pool_id:{} "
      "current_cycle_index:{}",
      before_counter, unfinish_product_ids.size(), area_code, calculate_pool_id, current_calculate_cycle);
  RPC_RETURN_CODE(0);
}

void global_order_manager::compare_and_update_sp_info_version_in_cache(
    rpc::context& ctx, const atfw::trade::DTradeStandardPriceKey& price_key,
    const atfw::trade::table_trade_product_calculate_pool_blob_data& db_blob) {
  // 比较db 与 缓存中的 version 如果db的版本高于cache 版本则需要跳过写db 重试跨节点数据同步
  bool need_retry_notify = false;
  atfw::trade::trade_product_standard_price_summary notify_sp_summary;
  protobuf_copy_message(notify_sp_summary, db_blob.product_sp_summary());

  do {
    // 向上兼容老db数据
    if (db_blob.has_product_sp_info()) {
      need_retry_notify = true;
      auto& sp_info = db_blob.product_sp_info();
      init_trade_product_sp_info_summary(price_key, notify_sp_summary, sp_info.standard_price(),
                                         static_cast<product_sp_cycle_type>(sp_info.timestamp().seconds()));
      FWLOGDEBUG("Retry sync_pool_sp_info_to_all_service old data");
      break;
    }

    auto current_sp_summary_ptr = get_current_product_sp_info_by_price_key(price_key);
    if (!current_sp_summary_ptr) {
      need_retry_notify = true;
      FWLOGDEBUG("Retry sync_pool_sp_info_to_all_service not exist sp");
      break;
    }

    if (notify_sp_summary.total_sp_info().timestamp().seconds() >
        current_sp_summary_ptr->total_sp_info().timestamp().seconds()) {
      need_retry_notify = true;
      FWLOGDEBUG("Retry sync_pool_sp_info_to_all_service beyond calculate cycle_idx");
      break;
    }

    if (db_blob.product_sp_summary().version() > current_sp_summary_ptr->version()) {
      need_retry_notify = true;
      FWLOGDEBUG("Retry sync_pool_sp_info_to_all_service old version");
      break;
    }
  } while (false);

  if (!need_retry_notify) return;
  // 重新同步
  FWLOGINFO("Retry sync_pool_sp_info_to_all_service by price_key:{}:{}:{} cycle_idx:{} sp:{}", price_key.area_code(),
            price_key.price_pool_id(), price_key.trade_product_id(), notify_sp_summary.total_sp_info().standard_price(),
            notify_sp_summary.total_sp_info().timestamp().seconds());

  auto async_ret = rpc::async_invoke(
      ctx, "global_order_manager::sync_pool_sp_info_to_all_service",
      [&price_key, &notify_sp_summary](rpc::context& child_ctx) -> rpc::result_code_type {
        auto res = RPC_AWAIT_CODE_RESULT(
            global_order_manager::me()->sync_pool_sp_info_to_all_service(child_ctx, price_key, notify_sp_summary));
        if (res != 0) {
          FWLOGWARNING("sync_pool_sp_info_to_all_service failed res:{} price_key:{}:{}:{}", res, price_key.area_code(),
                       price_key.price_pool_id(), price_key.trade_product_id());
        }
        RPC_RETURN_CODE(res);
      });

  return;
}

rpc::result_code_type global_order_manager::save_calculate_pool_cycle_to_db(rpc::context& ctx, int32_t area_code,
                                                                            int32_t calculate_pool_id) {
  auto it_find = global_trade_market_sp_calculate_cycle_history_.find(std::make_pair(area_code, calculate_pool_id));
  if (it_find == global_trade_market_sp_calculate_cycle_history_.end()) RPC_RETURN_CODE(0);

  auto& cycle_info_st = it_find->second;
  auto deployment_environment = static_cast<std::string>(logic_config::me()->get_deployment_environment_name());

  rpc::shared_message<::tdr2pb::local::TABLE_TRADE_CALCULATE_POOL> db_table{ctx};
  db_table->set_deployment_environment(deployment_environment);
  db_table->set_area_code(area_code);
  db_table->set_calculate_pool_id(calculate_pool_id);
  auto blob_data = db_table->mutable_calculate_pool_blob_data();

  if (nullptr == blob_data) {
    FWLOGERROR("malloc product_metric_blob_data failed");
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_MALLOC);
  }

  blob_data->set_last_calculate_sid(logic_config::me()->get_local_server_id());
  auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();
  auto mutable_detail_info = blob_data->mutable_calculate_pool_detail_info();
  uint32_t limit_counter = order_server_cfg.calculate_pool_cycle_idx_cache_limit();
  // 只保留最近limit_counter 个结算周期，防止数据膨胀，其余淘汰
  auto& calculate_cycle_list = cycle_info_st.calculate_cycle_idx_list;
  size_t counter = 0, eliminate_count =
                          calculate_cycle_list.size() > limit_counter ? calculate_cycle_list.size() - limit_counter : 0;
  for (auto it = calculate_cycle_list.begin(); it != calculate_cycle_list.end();) {
    if (eliminate_count > 0 && ++counter <= eliminate_count) {
      it = calculate_cycle_list.erase(it);
    } else {
      mutable_detail_info->add_calculate_cycle_ts_list(static_cast<int32_t>(*it));
      ++it;
    }
  }

  mutable_detail_info->mutable_unfinish_product_ids()->Assign(cycle_info_st.unfinish_product_ids.begin(),
                                                              cycle_info_st.unfinish_product_ids.end());

  global_metrics_increase_io_counter();
  int32_t res = RPC_AWAIT_CODE_RESULT(rpc::db::TABLE_TRADE_CALCULATE_POOL::replace(ctx, std::move(db_table)));
  if (res < 0) {
    if (res == PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT || res == PROJECT_NAMESPACE_ID::EN_ERR_TIMEOUT) {
      add_io_event_busy();
    }

    FWLOGERROR("trade market {}:{} save product to db failed, result: {}({})", area_code, calculate_pool_id, res,
               protobuf_mini_dumper_get_error_msg(res));
    RPC_RETURN_CODE(res);
  }

  RPC_RETURN_CODE(0);
}

void global_order_manager::check_pool_cycle_heartbeat(rpc::context& ctx, int32_t area_code) {
  FWLOGDEBUG("check_pool_cycle_heartbeat by area_code:{}", area_code);

  std::unordered_map<uint64_t, std::vector<std::pair<int32_t, int32_t>>> sort_sids;
  for (auto& pair : global_trade_market_sp_calculate_cycle_history_) {
    auto& pool_pair = pair.first;
    auto server_node = atfw::trade_api::get_server_node_of_market_controller(pool_pair.first, pool_pair.second);
    if (nullptr == server_node ||
        (server_node->get_discovery_info().id() == logic_config::me()->get_local_server_id())) {
      continue;
    }

    sort_sids[server_node->get_discovery_info().id()].emplace_back(pool_pair);
  }

  for (auto& sid_pair : sort_sids) {
    auto& pool_vec = sid_pair.second;
    auto async_ret = rpc::async_invoke(
        ctx, "global_order_manager::check_pool_cycle_heartbeat",
        [sid = sid_pair.first, pool_vec = std::move(pool_vec)](rpc::context& child_ctx) -> rpc::result_code_type {
          PROJECT_NAMESPACE_ID::SSTradePoolCycleHeartBeatReq req;
          PROJECT_NAMESPACE_ID::SSTradePoolCycleHeartBeatRsp rsp;
          for (auto& pair : pool_vec) {
            auto mute_idx = req.add_pool_idxs();
            mute_idx->set_area_code(pair.first);
            mute_idx->set_pool_id(pair.second);
          }

          auto result = RPC_AWAIT_CODE_RESULT(rpc::trade::pool_cycle_heartbeat(child_ctx, sid, req, rsp));
          if (result != 0) {
            FWLOGERROR("trade_market_calculate_sync failed by dest_server_id:{}", sid);
            RPC_RETURN_CODE(result);
          }

          RPC_AWAIT_IGNORE_VOID(global_order_manager::me()->update_pool_cycle_heartbeat(child_ctx, rsp));

          RPC_RETURN_CODE(result);
        });

    if (async_ret.is_error()) {
      FWLOGERROR("async_invoke pool_cycle_heartbeat failed res:{}({})", *async_ret.get_error(),
                 protobuf_mini_dumper_get_error_msg(*async_ret.get_error()));
    }
  }
}

rpc::result_code_type global_order_manager::on_pool_cycle_heartbeat(
    rpc::context& /*ctx*/, const PROJECT_NAMESPACE_ID::SSTradePoolCycleHeartBeatReq& req,
    PROJECT_NAMESPACE_ID::SSTradePoolCycleHeartBeatRsp& rsp) {
  for (auto& pool_idx : req.pool_idxs()) {
    auto server_node = atfw::trade_api::get_server_node_of_market_controller(pool_idx.area_code(), pool_idx.pool_id());
    if (nullptr == server_node ||
        (server_node->get_discovery_info().id() != logic_config::me()->get_local_server_id())) {
      continue;
    }

    FWLOGDEBUG("on_pool_cycle_heartbeat by area_code:{} pool_id:{}", pool_idx.area_code(), pool_idx.pool_id());
    auto cycle_idx =
        get_current_product_sp_calculate_cycle_ts_by_calculate_pool_id(pool_idx.area_code(), pool_idx.pool_id());
    if (cycle_idx <= 0) {
      FWLOGERROR("get_current_product_sp_calculate_cycle_ts_by_calculate_pool_id failed by area_code:{} pool_id:{}",
                 pool_idx.area_code(), pool_idx.pool_id());
      continue;
    }

    auto mute_pool_cycle_unit = rsp.add_pool_cycle_list();
    mute_pool_cycle_unit->set_area_code(pool_idx.area_code());
    mute_pool_cycle_unit->set_pool_id(pool_idx.pool_id());
    mute_pool_cycle_unit->set_current_cycle_index(static_cast<int32_t>(cycle_idx));
  }

  RPC_RETURN_CODE(0);
}

rpc::result_void_type global_order_manager::update_pool_cycle_heartbeat(
    rpc::context& ctx, const PROJECT_NAMESPACE_ID::SSTradePoolCycleHeartBeatRsp& rsp) {
  for (auto& unit : rsp.pool_cycle_list()) {
    FWLOGDEBUG("update_pool_cycle_heartbeat by area_code:{} pool_id:{} cycle_index:{}", unit.area_code(),
               unit.pool_id(), unit.current_cycle_index());
    auto current_local_cycle_idx =
        get_current_product_sp_calculate_cycle_ts_by_calculate_pool_id(unit.area_code(), unit.pool_id());
    if (current_local_cycle_idx < unit.current_cycle_index()) {
      FWLOGINFO(
          "on update_pool_cycle_heartbeat current_local_cycle_idx:{} is lower than main_cycle_idx:{}, now try to "
          "update cache and do calculate trade market.",
          current_local_cycle_idx, unit.current_cycle_index());

      auto& cycle_idx_st =
          global_trade_market_sp_calculate_cycle_history_[std::make_pair(unit.area_code(), unit.pool_id())];
      cycle_idx_st.calculate_cycle_idx_list.insert(unit.current_cycle_index());

      auto product_ids_config = excel::get_trade_product_id_by_calculate_pool_id(unit.pool_id());
      if (nullptr == product_ids_config) {
        FWLOGERROR("excel::get_trade_product_id_by_calculate_pool_id failed by calculate_pool_id:{}", unit.pool_id());
        RPC_RETURN_VOID;
      }

      cycle_idx_st.unfinish_product_ids.insert(product_ids_config->begin(), product_ids_config->end());
      // 同质化交易行的sp 结算周期切换 检测
      auto async_ret =
          rpc::async_invoke(ctx, "global_order_manager::check_and_calculate_trade_market_pool",
                            [&unit](rpc::context& child_ctx) -> rpc::result_code_type {
                              RPC_AWAIT_IGNORE_VOID(global_order_manager::me()->check_and_calculate_trade_market_pool(
                                  child_ctx, unit.area_code(), unit.pool_id()));

                              RPC_RETURN_CODE(0);
                            });

      if (async_ret.is_error()) {
        FWLOGERROR("async_invoke check_and_calculate_trade_market_pool failed res:{}({})", *async_ret.get_error(),
                   protobuf_mini_dumper_get_error_msg(*async_ret.get_error()));
      }
      // RPC_AWAIT_IGNORE_VOID(check_and_calculate_trade_market_pool(ctx, unit.area_code(), unit.pool_id()));
    }
  }

  RPC_RETURN_VOID;
}

rpc::result_code_type global_order_manager::has_pool_complete_calculate_by_cycle(rpc::context& ctx, int32_t area_code,
                                                                                 int32_t calculate_pool_id,
                                                                                 product_sp_cycle_type cycle_idx,
                                                                                 uint64_t& out_calculate_sid) {
  rpc::shared_message<::tdr2pb::local::TABLE_TRADE_CALCULATE_POOL> db_table{ctx};
  global_metrics_increase_io_counter();
  auto deployment_environment = static_cast<std::string>(logic_config::me()->get_deployment_environment_name());
  int32_t res = RPC_AWAIT_CODE_RESULT(
      rpc::db::TABLE_TRADE_CALCULATE_POOL::get(ctx, deployment_environment, area_code, calculate_pool_id, db_table));
  if (res == 0) {
    out_calculate_sid = db_table->calculate_pool_blob_data().last_calculate_sid();
    auto& detail_info = db_table->calculate_pool_blob_data().calculate_pool_detail_info();

    if (0 == detail_info.calculate_cycle_ts_list_size()) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    }

    // 结算周期数组本身为逻辑有序 只需要比较最后一个值即可
    int32_t newest_cycle_idx =
        detail_info.calculate_cycle_ts_list().Get(detail_info.calculate_cycle_ts_list_size() - 1);
    if (static_cast<int32_t>(cycle_idx) <= newest_cycle_idx) {
      FWLOGDEBUG("Already exist cycle_idx:{}", static_cast<int32_t>(cycle_idx));
      RPC_RETURN_CODE(0);
    } else {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    }
  } else {
    if (res == PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT || res == PROJECT_NAMESPACE_ID::EN_ERR_TIMEOUT) {
      global_order_manager::me()->add_io_event_busy();
    }
  }

  RPC_RETURN_CODE(res);
}

void global_order_manager::sync_trade_market_calculate_cycle_index(rpc::context& ctx, int32_t area_code,
                                                                   int32_t calculate_pool_id,
                                                                   product_sp_cycle_type calculate_cycle_index) {
  auto it_find = global_trade_market_sp_calculate_cycle_history_.find(std::make_pair(area_code, calculate_pool_id));
  if (it_find == global_trade_market_sp_calculate_cycle_history_.end()) return;

  auto& calculate_cycle_info_st = it_find->second;
  if (calculate_cycle_info_st.unfinish_product_ids.empty() || calculate_cycle_index <= 0) return;

  FWLOGDEBUG(
      "sync_trade_market_calculate_cycle_index by area_code:{} calculate_pool_id:{} calculate_cycle_index:{} "
      "pending_product_ids size:{}",
      area_code, calculate_pool_id, calculate_cycle_index, calculate_cycle_info_st.unfinish_product_ids.size());
  // 聚合商品的节点分布
  std::unordered_map<uint64_t, std::map<int32_t, std::set<int32_t>>> server_nodes;
  for (auto& product_id : calculate_cycle_info_st.unfinish_product_ids) {
    auto sharing_market_vec =
        excel::get_trade_product_sharing_market_by_calculate_pool_id_and_product_id(calculate_pool_id, product_id);
    if (nullptr == sharing_market_vec) continue;
    if (sharing_market_vec->empty()) continue;
    // 归纳主控节点by product id
    atfw::trade::DTradeMarketProductKey product_key;
    product_key.set_area_code(area_code);
    product_key.set_trade_product_id(product_id);
    product_key.set_trade_market_id(*sharing_market_vec->begin());

    int32_t controller_slot_id = atfw::trade_api::get_sp_controller_slot_id(product_key);
    auto controller_server_node = atfw::trade_api::get_server_node_of_sp_controller_slot(area_code, controller_slot_id);
    if (nullptr == controller_server_node) {
      FWLOGERROR("get_server_node_of_sp_controller_slot failed by product:{}:{}:{}", product_key.area_code(),
                 product_key.trade_market_id(), product_key.trade_product_id());
      continue;
    }

    auto& product_ids_by_slot = server_nodes[controller_server_node->get_discovery_info().id()];
    auto& product_id_set = product_ids_by_slot[controller_slot_id];
    auto product_it_find = product_id_set.find(product_id);

    if (product_it_find == product_id_set.end()) {
      product_id_set.insert(product_id);
    }
  }

  // sync to all slots for sales service
  PROJECT_NAMESPACE_ID::SSTradeMarketCalculateSync sync;
  sync.set_area_id(area_code);
  sync.set_calculate_pool_id(calculate_pool_id);
  sync.set_calculate_sp_ts(static_cast<int32_t>(calculate_cycle_index));
  for (auto& pair : server_nodes) {
    sync.clear_slot_ids();
    uint64_t server_id = pair.first;
    auto& slot_ids_by_sid = pair.second;
    for (auto& slot_pair : slot_ids_by_sid) {
      auto mute_one_slot_info = sync.add_slot_ids();
      if (mute_one_slot_info) {
        mute_one_slot_info->set_slot_id(slot_pair.first);
        mute_one_slot_info->mutable_product_ids()->Assign(slot_pair.second.begin(), slot_pair.second.end());
      }
    }
    auto result = rpc::trade::trade_market_calculate_sync(ctx, server_id, sync);
    if (result != 0) {
      FWLOGERROR("trade_market_calculate_sync failed by dest_server_id:{}", server_id);
    }
  }
}

int32_t global_order_manager::update_trade_market_calculate_cycle(
    rpc::context& ctx, const PROJECT_NAMESPACE_ID::SSTradeMarketCalculateSync& sync) {
  FWLOGDEBUG("update_trade_market_calculate_cycle info:{}", sync.Utf8DebugString().c_str());

  auto& cycle_info_list =
      global_trade_market_sp_calculate_cycle_history_[std::make_pair(sync.area_id(), sync.calculate_pool_id())]
          .calculate_cycle_idx_list;
  auto it_find = cycle_info_list.find(sync.calculate_sp_ts());
  if (it_find == cycle_info_list.end()) {
    cycle_info_list.insert(sync.calculate_sp_ts());
  }

  for (auto& one_slot_info : sync.slot_ids()) {
    atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
    slot_data_set_type* slot_data = nullptr;
    mutable_slot_data(ctx, sync.area_id(), one_slot_info.slot_id(), false, slot_group, slot_data);
    if (!slot_group || !slot_data) {
      continue;
    }

    auto& pending_by_cycle_idx = global_pending_calculate_products_[sync.calculate_sp_ts()];
    auto& pending_info = pending_by_cycle_idx[std::make_pair(sync.area_id(), one_slot_info.slot_id())];
    pending_info.clear();

    pending_info.calculate_pool_id = sync.calculate_pool_id();
    pending_info.calculate_sp_cycle_idx = sync.calculate_sp_ts();
    for (const auto& id : one_slot_info.product_ids()) {
      pending_info.product_ids.push(id);
    }
  }

  return 0;
}

void global_order_manager::handle_pending_calculate_product(rpc::context& ctx) {
  if (global_pending_calculate_products_.empty()) return;

  auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();
  uint32_t limit_count_by_pre_frame = order_server_cfg.calculate_product_limit_count_per_frame();
  size_t counter = 0;
  size_t total_counter = 0;

  for (auto iter = global_pending_calculate_products_.begin(); iter != global_pending_calculate_products_.end();) {
    if (counter >= limit_count_by_pre_frame) break;

    auto& pending_info_by_cycle = iter->second;
    for (auto it = pending_info_by_cycle.begin(); it != pending_info_by_cycle.end();) {
      if (counter >= limit_count_by_pre_frame) break;

      total_counter += it->second.product_ids.size();
      int32_t area_id = it->first.first;
      int32_t slot_id = it->first.second;
      atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
      slot_data_set_type* slot_data = nullptr;
      mutable_slot_data(ctx, area_id, slot_id, false, slot_group, slot_data);

      if (!slot_group || !slot_data) {
        it = pending_info_by_cycle.erase(it);
        continue;
      }

      auto& product_info_by_slot = it->second;
      ::google::protobuf::RepeatedField<int32_t> product_ids;
      while (!product_info_by_slot.product_ids.empty()) {
        if (++counter > limit_count_by_pre_frame) break;

        int32_t product_id = product_info_by_slot.product_ids.front();
        product_ids.Add(product_id);
        product_info_by_slot.product_ids.pop();
      }

      if (!product_ids.empty()) {
        calculate_product_sp_by_slot(ctx, area_id, slot_id, product_info_by_slot.calculate_pool_id,
                                     product_info_by_slot.calculate_sp_cycle_idx, product_ids);
      }

      if (product_info_by_slot.product_ids.empty()) {
        it = pending_info_by_cycle.erase(it);
        continue;
      }
      ++it;
    }

    if (pending_info_by_cycle.empty()) {
      iter = global_pending_calculate_products_.erase(iter);
    } else {
      ++iter;
    }
  }

  FWLOGDEBUG(
      "handle_pending_calculate_product handle product total_count:{} count:{} calculate_cycle_idx size:{} by one "
      "frame!",
      total_counter, counter, global_pending_calculate_products_.size());
}

void global_order_manager::update_calculate_pool_price_info(
    const atfw::trade::DTradeStandardPriceKey& price_key,
    const atfw::trade::trade_product_standard_price_summary& sp_summary, bool opt_sp_cache /*= true*/) {
  FWLOGDEBUG("update_calculate_pool_price_info by price_key:{}:{}:{} sp_summary:{}", price_key.area_code(),
             price_key.price_pool_id(), price_key.trade_product_id(), sp_summary.Utf8DebugString().c_str());

  auto& sp_info = sp_summary.total_sp_info();
  auto& sp_info_map = global_calculate_pool_sp_history_[price_key];
  auto it_find = sp_info_map.find(sp_info.timestamp().seconds());
  if (it_find == sp_info_map.end()) {
    sp_info_map[sp_info.timestamp().seconds()] =
        atfw::memory::object_allocator::make_strong_rc<atfw::trade::trade_product_standard_price_summary>();
  }

  auto current_sp_info_ptr = sp_info_map[sp_info.timestamp().seconds()];
  if (!current_sp_info_ptr) {
    FWLOGERROR("current_sp_info_ptr is nullptr by calculate_cycle:{} price_key:{}:{}:{}", sp_info.timestamp().seconds(),
               price_key.area_code(), price_key.price_pool_id(), price_key.trade_product_id());
    return;
  }

  protobuf_copy_message(*current_sp_info_ptr, sp_summary);

  if (opt_sp_cache) {
    check_and_eliminate_trade_pool_sp_info(price_key);
  }
}

void global_order_manager::check_and_eliminate_trade_pool_sp_info(
    const atfw::trade::DTradeStandardPriceKey& price_key) {
  auto it_find = global_calculate_pool_sp_history_.find(price_key);
  if (it_find == global_calculate_pool_sp_history_.end()) return;

  auto& sp_info_map = it_find->second;
  // 只最多缓存最近10条sp info记录 防止缓存信息膨胀
  auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();
  while (true) {
    if (sp_info_map.size() <= static_cast<size_t>(order_server_cfg.max_slot_cache_product_sp_info_records())) break;

    if (sp_info_map.empty()) break;

    auto& sp_info = sp_info_map.begin()->second->total_sp_info();
    FWLOGINFO("eliminate price_key:{}:{}:{} by cycle_idx:{} sp:{}", price_key.area_code(), price_key.price_pool_id(),
              price_key.trade_product_id(), static_cast<int32_t>(sp_info_map.begin()->first), sp_info.standard_price());
    sp_info_map.erase(sp_info_map.begin());
  }
}

void global_order_manager::construction_trade_pool_sp_info(const atfw::trade::DTradeStandardPriceKey& price_key) {
  auto it_find = global_calculate_pool_sp_history_.find(price_key);
  if (it_find == global_calculate_pool_sp_history_.end()) {
    return;
  }

  auto& all_sp_info_map = it_find->second;
  // 删除重复sp 至少叠加3次以上才删除重复值
  if (all_sp_info_map.size() <= 3) return;
  // <dest_cycle_id, src_cycle_id>
  std::map<product_sp_cycle_type, product_sp_cycle_type> need_construct_sp_list;
  std::pair<product_sp_cycle_type, int32_t> last_cycle_sp_info = {0, 0};

  for (auto& pair : all_sp_info_map) {
    auto sp_info_ptr = pair.second;
    if (last_cycle_sp_info.first != 0 && last_cycle_sp_info.second != 0) {
      auto duration_ts = get_product_sp_calculate_duration_ts_by_calculate_pool_id(price_key.price_pool_id());
      int32_t counter = 1;
      while (pair.first - counter * duration_ts > last_cycle_sp_info.first) {
        if (sp_info_ptr->total_sp_info().standard_price() != last_cycle_sp_info.second) {
          FWLOGWARNING("Verify sp not matched by price_key:{}:{}:{} begin_cycle_sp_pair:{}:{} end_cycle_sp_pair:{}:{}",
                       price_key.area_code(), price_key.price_pool_id(), price_key.trade_product_id(),
                       last_cycle_sp_info.first, last_cycle_sp_info.second, pair.first,
                       sp_info_ptr->total_sp_info().standard_price());
        }

        need_construct_sp_list.insert(std::make_pair(pair.first - counter * duration_ts, last_cycle_sp_info.first));
        ++counter;
      }
    }

    last_cycle_sp_info = std::make_pair(pair.first, sp_info_ptr->total_sp_info().standard_price());
  }

  // 补全
  for (auto& pair : need_construct_sp_list) {
    auto src_it_find = all_sp_info_map.find(pair.second);
    if (src_it_find == all_sp_info_map.end()) {
      FWLOGERROR("Not exist sp_summary_info by cycle_id:{}", pair.second);
      continue;
    }

    auto src_sp_summary_ptr = src_it_find->second;
    if (!src_sp_summary_ptr) continue;

    auto sp_ptr = atfw::memory::object_allocator::make_strong_rc<atfw::trade::trade_product_standard_price_summary>();
    if (!sp_ptr) {
      FWLOGERROR("make_strong_rc failed");
      continue;
    }

    protobuf_copy_message(*sp_ptr, *src_sp_summary_ptr);
    // 更新时间戳
    auto dest_cycle_id = pair.first;
    sp_ptr->mutable_total_sp_info()->mutable_timestamp()->set_seconds(dest_cycle_id);
    for (auto& sp_set : *sp_ptr->mutable_product_group_sp_list()) {
      for (auto& sp_val : *sp_set.mutable_group_sp_set()) {
        auto mute_sp_info = sp_val.mutable_sp_info();
        mute_sp_info->mutable_timestamp()->set_seconds(dest_cycle_id);
      }
    }

    auto ret = all_sp_info_map.insert(std::make_pair(dest_cycle_id, sp_ptr)).second;
    if (!ret) {
      FWLOGERROR("Insert failed by cycle:{} sp:{}", dest_cycle_id, sp_ptr->total_sp_info().standard_price());
      continue;
    }
    FWLOGDEBUG("construction_trade_pool_sp_info by price_key:{}:{}:{} cycle_idx:{} sp:{}", price_key.area_code(),
               price_key.price_pool_id(), price_key.trade_product_id(), dest_cycle_id,
               sp_ptr->total_sp_info().standard_price());
  }

  check_and_eliminate_trade_pool_sp_info(price_key);
}

rpc::result_void_type global_order_manager::load_all_product_sp_by_sales_slot(rpc::context& ctx,
                                                                              slot_data_set_type& slot_data) {
  int32_t market_type = static_cast<int32_t>(PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS);
  auto market_info_list = excel::get_ExcelTradeMarket_by_market_type(market_type);
  if (!market_info_list) {
    FWLOGERROR("excel::get_ExcelTradeMarket_by_market_type failed by market_type:{}", market_type);
    RPC_RETURN_VOID;
  }

  auto market_info_list_val = *market_info_list;
  for (const auto& market_info : market_info_list_val) {
    if (!market_info) continue;

    auto all_id_vector = excel::get_ExcelTradeCommodity_by_market_id(market_info->id());
    if (!all_id_vector) {
      FWLOGERROR("excel::get_ExcelTradeCommodity_by_market_id failed by market_id:{}", market_info->id());
      RPC_RETURN_VOID;
    }

    auto all_id_vector_val = *all_id_vector;
    for (auto& item : all_id_vector_val) {
      if (!item) continue;
      atfw::trade::DTradeMarketProductKey key;
      key.set_trade_market_id(item->market_id());
      key.set_trade_product_id(item->id());

      if (!global_order_manager::me()->check_product_is_in_sale_slot(key, slot_data)) {
        continue;
      }

      int32_t res = RPC_AWAIT_CODE_RESULT(process_slot_load_product(ctx, nullptr, slot_data, key));
      if (res != 0) {
        FWLOGERROR("process_slot_load_product failed by product: {} : {} : {}", key.area_code(), key.trade_market_id(),
                   key.trade_product_id());
        continue;
      } else {
        // // 校正商品锁定sp
        // RPC_AWAIT_IGNORE_VOID(
        //     global_order_manager::me()->check_and_update_trade_product_sp_lock_by_product(ctx, slot_data,
        //     key));
      }
    }
  }

  RPC_RETURN_VOID;
}

bool global_order_manager::check_product_is_in_sale_slot(const atfw::trade::DTradeMarketProductKey& key,
                                                         slot_data_set_type& slot_data) const {
  if (slot_data.area_code != key.area_code()) return false;

  size_t slot_count = atfw::trade_api::get_sales_slot_count(key);
  if (slot_count <= 0) {
    FWLOGERROR("get_sales_slot_count failed by proudct: {} : {} : {}", key.area_code(), key.trade_market_id(),
               key.trade_product_id());
    return false;
  }

  for (size_t i = 0; i < slot_count; ++i) {
    if (atfw::trade_api::get_sales_slot_id(key, i) == slot_data.slot_id) {
      return true;
    }
  }

  return false;
}

bool global_order_manager::check_product_is_in_sale_main_slot(const atfw::trade::DTradeMarketProductKey& key,
                                                              slot_data_set_type& slot_data) const {
  if (key.area_code() != slot_data.area_code) return false;

  size_t slot_count = atfw::trade_api::get_sales_slot_count(key);
  if (slot_count <= 0) {
    FWLOGERROR("get_sales_slot_count failed by proudct: {} : {} : {}", key.area_code(), key.trade_market_id(),
               key.trade_product_id());
    return false;
  }

  if (!global_order_manager::me()->is_slot_local_sales_slot_running(slot_data)) return false;

  int32_t sale_main_slot_id = atfw::trade_api::get_sales_slot_id(key, 0);
  auto server_node = atfw::trade_api::get_server_node_of_sales_slot(key.area_code(), sale_main_slot_id);
  if (!server_node) {
    FWLOGERROR("get_server_node_of_sales_slot failed by area_code:{} slot_id:{}", key.area_code(), sale_main_slot_id);
    return false;
  }

  if (server_node->get_discovery_info().id() != logic_config::me()->get_local_server_id()) return false;

  return atfw::trade_api::get_sales_slot_id(key, 0) == slot_data.slot_id;
}

void global_order_manager::increase_local_slot_stat_version(slot_data_set_type& slot_data,
                                                            const atfw::trade::DTradeMarketProductKey& key) {
  auto& local_stat_data = slot_data.local_slot_product_price_stat_index[key];
  local_stat_data.set_version(local_stat_data.version() + 1);
}

int64_t global_order_manager::get_local_slot_stat_version(const slot_data_set_type& slot_data,
                                                          const atfw::trade::DTradeMarketProductKey& key) {
  auto it_find = slot_data.local_slot_product_price_stat_index.find(key);
  if (it_find == slot_data.local_slot_product_price_stat_index.end()) return 0;

  auto& local_stat_info = it_find->second;
  return local_stat_info.version();
}

bool global_order_manager::foreach_local_slot_product_onsale_stat_info(const slot_data_set_type& slot_data,
                                                                       const atfw::trade::DTradeMarketProductKey& key,
                                                                       int32_t order_type,
                                                                       const foreach_onsale_stat_info_cb fn) {
  auto it_find = slot_data.local_slot_product_onsale_ticket_index.find(key);
  if (it_find == slot_data.local_slot_product_onsale_ticket_index.end()) return false;

  auto& stat_summary_info = it_find->second.onsale_summary_stat;
  auto order_it_find = stat_summary_info.find(order_type);
  if (order_it_find == stat_summary_info.end()) return false;

  auto& stat_by_pirce_info = order_it_find->second.order_price_stat;
  for (auto& pair : stat_by_pirce_info) {
    if (!fn(pair.first, order_type, pair.second)) return false;
  }

  return true;
}

bool global_order_manager::foreach_local_slot_product_onsale_stat_info(const slot_data_set_type& slot_data,
                                                                       const atfw::trade::DTradeMarketProductKey& key,
                                                                       const foreach_onsale_stat_info_cb fn) {
  auto it_find = slot_data.local_slot_product_onsale_ticket_index.find(key);
  if (it_find == slot_data.local_slot_product_onsale_ticket_index.end()) return false;

  auto& stat_summary_info = it_find->second.onsale_summary_stat;
  for (auto& pair : stat_summary_info) {
    int32_t order_type = pair.first;
    auto& stat_by_price_info = pair.second.order_price_stat;
    for (auto& price_pair : stat_by_price_info) {
      if (!fn(price_pair.first, order_type, price_pair.second)) return false;
    }
  }

  return true;
}

void global_order_manager::update_product_onsale_info(
    rpc::context& ctx, const order_ticket::ptr_type& order_ticket_ptr,
    EnProductOnSaleUpdateType type /*= EnProductOnSaleUpdateType::kAdd*/) {
  FWLOGDEBUG("update_product_onsale_info by product:{}:{}:{} type:{} order_ticket_id:{}",
             order_ticket_ptr->get_product_key().area_code(), order_ticket_ptr->get_product_key().trade_market_id(),
             order_ticket_ptr->get_product_key().trade_product_id(), static_cast<int32_t>(type),
             order_ticket_ptr->get_order_ticket_id());
  atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
  slot_data_set_type* slot_data = nullptr;
  mutable_slot_data(ctx, order_ticket_ptr->get_area_code(), order_ticket_ptr->get_slot_id(), false, slot_group,
                    slot_data);
  if (!slot_group || !slot_data) {
    FWLOGERROR("mutable_slot_data failed by area_code:{} slot_id:{}", order_ticket_ptr->get_area_code(),
               order_ticket_ptr->get_slot_id());
    return;
  }

  // 这里不能做slot 状态检查 slot 迁入迁出状态时  订单数据触发onsale 缓存更新 符合预期
  // if (!check_slot_readyable_by_order_type(*slot_data, order_ticket_ptr->get_order_type())) {
  //   FWLOGWARNING("check_slot_readyable_by_order_type failed by slot_id:{} order_type:{}",
  //                order_ticket_ptr->get_slot_id(), order_ticket_ptr->get_order_type());
  //   return;
  // }

  auto onsale_info = order_ticket_ptr->get_onsale_price();
  auto sale_price = onsale_info.first;
  if (sale_price <= 0) return;

  int32_t order_type = static_cast<int32_t>(order_ticket_ptr->get_order_type());
  auto& product_stats_info = slot_data->local_slot_product_onsale_ticket_index[order_ticket_ptr->get_product_key()];
  // 订单分布
  auto& ticket_stat_by_order_type = product_stats_info.onsale_ticket_stat[order_type];
  // 汇总数据
  auto& order_ticket_summary_by_order_type = product_stats_info.onsale_summary_stat[order_type];
  // 最近一次价格索引
  auto& last_price_index_map = product_stats_info.last_onsale_price_index;
  if (order_ticket_summary_by_order_type.order_type <= 0) {
    order_ticket_summary_by_order_type.order_type = order_type;
  }

  auto& onsale_info_map_summary = order_ticket_summary_by_order_type.order_price_stat;
  int32_t total_item_count = 0, total_ticket_count = 0;
  switch (type) {
    case EnProductOnSaleUpdateType::kDel: {
      // 先找最近一次的价格索引
      auto last_price_it_find = last_price_index_map.find(order_ticket_ptr->get_order_ticket_id());
      if (last_price_it_find == last_price_index_map.end()) return;

      int64_t last_price = last_price_it_find->second;
      // 找到订单分布
      auto price_it_find = ticket_stat_by_order_type.find(last_price);
      if (price_it_find != ticket_stat_by_order_type.end()) {
        auto& all_order_id_map = price_it_find->second;
        auto order_it_find = all_order_id_map.find(order_ticket_ptr->get_order_ticket_id());

        if (order_it_find != all_order_id_map.end()) {
          auto& onsale_stat_info = onsale_info_map_summary[last_price];
          // 总道具数量更新
          total_item_count = onsale_stat_info.item_count() - order_it_find->second;
          onsale_stat_info.set_item_count(total_item_count);
          // 委托单ticket id删除
          all_order_id_map.erase(order_it_find);
          // 总委托单数量更新
          total_ticket_count = static_cast<int32_t>(all_order_id_map.size());
          onsale_stat_info.set_order_ticket_count(total_ticket_count);
          // 指标计数-1
          global_metrics_decrease_product_onsale_ticket_counter();
        }
        // 删除旧价格统计（假如已空）
        if (all_order_id_map.empty()) {
          ticket_stat_by_order_type.erase(price_it_find);
          onsale_info_map_summary.erase(last_price);
        }
      }

      // 删除价格索引
      last_price_index_map.erase(order_ticket_ptr->get_order_ticket_id());
    } break;
    case EnProductOnSaleUpdateType::kAdd:
    case EnProductOnSaleUpdateType::kUpdate: {
      // 先找最近一次的价格索引
      auto last_price_it_find = last_price_index_map.find(order_ticket_ptr->get_order_ticket_id());
      if (last_price_it_find != last_price_index_map.end()) {
        // 对旧价格档位的统计进行数据删除
        int64_t last_price = last_price_it_find->second;
        // 找到订单分布
        auto price_it_find = ticket_stat_by_order_type.find(last_price);
        if (price_it_find != ticket_stat_by_order_type.end()) {
          auto& all_order_id_map = price_it_find->second;
          auto order_it_find = all_order_id_map.find(order_ticket_ptr->get_order_ticket_id());
          if (order_it_find != all_order_id_map.end()) {
            auto& onsale_stat_info = onsale_info_map_summary[last_price];
            // 总道具数量更新
            total_item_count = onsale_stat_info.item_count() - order_it_find->second;
            onsale_stat_info.set_item_count(total_item_count);
            // 委托单ticket id删除
            all_order_id_map.erase(order_it_find);
            // 总委托单数量更新
            onsale_stat_info.set_order_ticket_count(static_cast<int32_t>(all_order_id_map.size()));
            // 指标计数-1
            global_metrics_decrease_product_onsale_ticket_counter();
          }
          // 删除旧价格统计（假如已空）
          if (all_order_id_map.empty()) {
            ticket_stat_by_order_type.erase(price_it_find);
            onsale_info_map_summary.erase(last_price);
          }
        }
      }

      // 插入新价格统计
      auto& new_order_ticket_stat = ticket_stat_by_order_type[sale_price];
      auto order_it_find = new_order_ticket_stat.find(order_ticket_ptr->get_order_ticket_id());
      if (order_it_find != new_order_ticket_stat.end()) return;

      // 订单分布更新
      new_order_ticket_stat[order_ticket_ptr->get_order_ticket_id()] = onsale_info.second;
      // 更新价格索引
      last_price_index_map[order_ticket_ptr->get_order_ticket_id()] = sale_price;
      // 更新汇总统计数据
      auto& new_onsale_stat_summary = order_ticket_summary_by_order_type.order_price_stat[sale_price];
      total_item_count = new_onsale_stat_summary.item_count() + onsale_info.second;
      new_onsale_stat_summary.set_item_count(total_item_count);
      total_ticket_count = static_cast<int32_t>(new_order_ticket_stat.size());
      new_onsale_stat_summary.set_order_ticket_count(total_ticket_count);
      // 指标计数+1
      global_metrics_increase_product_onsale_ticket_counter();
    } break;
    default: {
      FWLOGERROR("Invaled EnProductOnSaleUpdateType:{}", static_cast<int32_t>(type));
      return;
    } break;
  }

  increase_local_slot_stat_version(*slot_data, order_ticket_ptr->get_product_key());
  FWLOGDEBUG("update_product_onsale_info by product:{}:{}:{} order_count:{} item_count:{}",
             order_ticket_ptr->get_product_key().area_code(), order_ticket_ptr->get_product_key().trade_market_id(),
             order_ticket_ptr->get_product_key().trade_product_id(), total_ticket_count, total_item_count);

  make_product_stat_sync_dirty(*slot_data, {order_type, false, order_ticket_ptr->get_product_key()});
  mark_slot_order_type_dirty(*slot_data, order_type);
  // oss
  {
    auto& key = order_ticket_ptr->get_product_key();
    rpc::context::message_holder<tdr2pb::oss::TradeSPOnSaleStat> oss_log{ctx};
    oss_log->set_areaid(key.area_code());
    oss_log->set_marketid(key.trade_market_id());
    oss_log->set_productid(key.trade_product_id());
    oss_log->set_slotid(slot_data->slot_id);
    oss_log->set_cyclets(static_cast<decltype(oss_log->cyclets())>(get_current_product_sp_calculate_cycle_ts(key)));
    oss_log->set_price(static_cast<decltype(oss_log->price())>(sale_price));
    oss_log->set_ordercount(total_ticket_count);
    oss_log->set_itemcount(onsale_info.second);
    oss_log->set_increase(static_cast<int32_t>(type));
    oss_log->set_ticketid(order_ticket_ptr->get_order_ticket_id());
    oss_log->set_orderticketcount(total_ticket_count);
    oss_log->set_orderticketitemcount(total_item_count);
    oss_log->set_ordertype(order_type);
    oss_log->set_version(get_local_slot_stat_version(*slot_data, order_ticket_ptr->get_product_key()));

    telemetry_oss_player_information user;
    telemetry::oss::send_tradesponsalestat(ctx, user, std::move(*oss_log));
  }

  return;
}

void global_order_manager::update_order_single_price_info(rpc::context& ctx,
                                                          const order_ticket::ptr_type& order_ticket_ptr,
                                                          order_ticket_price_map_type& /*price_index*/,
                                                          atfw::trade::EnTradePriceMode /* price_mode*/) {
  // 目前仅使用了最低价，后续如果增加均价等信息，直接在下方计算即可
  if (!order_ticket_ptr) {
    return;
  }

  atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
  slot_data_set_type* slot_data = nullptr;
  mutable_slot_data(ctx, order_ticket_ptr->get_area_code(), order_ticket_ptr->get_slot_id(), false, slot_group,
                    slot_data);
  if (!slot_group || !slot_data) {
    FWLOGERROR("mutable_slot_data failed by area_code:{} slot_id:{}", order_ticket_ptr->get_area_code(),
               order_ticket_ptr->get_slot_id());
    return;
  }

  int32_t order_type = static_cast<int32_t>(order_ticket_ptr->get_order_type());
  //   auto& product_price_info = slot_data->local_slot_product_onsale_ticket_index[order_ticket_ptr->get_product_key()]
  //                                  .product_single_price_info[price_mode];
  //   // 更新完上架后，更新特定价格统计（最低价等）
  //   do {
  //     int64_t new_min_price = 0;
  //     do {
  //       if (price_index.empty()) {
  //         break;
  //       }
  //       new_min_price = price_index.begin()->first.price;
  //     } while (false);

  // #if PROJECT_TRADE_DEBUG_TRACE_ORDER
  //     FWLOGDEBUG("{} update_order_single_price_info old min_price {} new min_price {}", *order_ticket_ptr,
  //                product_price_info.min_price(), new_min_price);
  // #endif

  //     // 低价不变
  //     if (product_price_info.min_price() == new_min_price) {
  //       break;
  //     }
  //     product_price_info.set_min_price(new_min_price);
  // #if PROJECT_TRADE_DEBUG_TRACE_ORDER
  //     FWLOGDEBUG("update_order_single_price_info {} min_price {}", *order_ticket_ptr,
  //     product_price_info.min_price());
  // #endif
  //   } while (false);

  increase_local_slot_stat_version(*slot_data, order_ticket_ptr->get_product_key());
  make_product_stat_sync_dirty(*slot_data, {order_type, false, order_ticket_ptr->get_product_key()});
}

rpc::result_code_type global_order_manager::get_product_sp_calculate_cycle_info_from_db(
    rpc::context& ctx, const atfw::trade::DTradeMarketProductKey& key, product_sp_cycle_type cycle_ts,
    int32_t order_type, atfw::trade::trade_product_statistics_detail_by_cycle& out_data) {
  rpc::shared_message<::tdr2pb::local::TABLE_TRADE_PRODUCT_HISTOGRAM> db_table{ctx};
  global_metrics_increase_io_counter();
  auto deployment_environment = static_cast<std::string>(logic_config::me()->get_deployment_environment_name());
  int32_t res = RPC_AWAIT_CODE_RESULT(
      rpc::db::TABLE_TRADE_PRODUCT_HISTOGRAM::get(ctx, deployment_environment, key.area_code(), key.trade_market_id(),
                                                  key.trade_product_id(), cycle_ts, order_type, db_table));
  if (res == 0) {
    protobuf_copy_message(out_data, db_table->product_metric_blob_data().stats_info());
  } else {
    if (res == PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT || res == PROJECT_NAMESPACE_ID::EN_ERR_TIMEOUT) {
      global_order_manager::me()->add_io_event_busy();
    }
  }

  RPC_RETURN_CODE(res);
}

std::vector<int32_t> global_order_manager::get_slot_id_by_product_key(const atfw::trade::DTradeMarketProductKey& key,
                                                                      int32_t order_type) {
  std::vector<int32_t> slot_ids;
  switch (order_type) {
    case atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder: {
      for (size_t i = 0; i < atfw::trade_api::get_purchase_slot_count(key); ++i) {
        slot_ids.emplace_back(atfw::trade_api::get_purchase_slot_id(key, i));
      }
    } break;
    case atfw::trade::DTradeOrderTicketMeta::kSalesOrder: {
      for (size_t i = 0; i < atfw::trade_api::get_sales_slot_count(key); ++i) {
        slot_ids.emplace_back(atfw::trade_api::get_sales_slot_id(key, i));
      }
    } break;
    case atfw::trade::DTradeOrderTicketMeta::kAuctionOrder: {
      for (size_t i = 0; i < atfw::trade_api::get_auction_slot_count(key); ++i) {
        slot_ids.emplace_back(atfw::trade_api::get_auction_slot_id(key, i));
      }
    } break;
    default: {
      FWLOGERROR("Invalid order_type:{}", order_type);
    } break;
  }

  return slot_ids;
}

rpc::result_code_type global_order_manager::collect_product_deal_and_onsale_info(
    rpc::context& ctx, const atfw::trade::DTradeMarketProductKey& key, product_sp_cycle_type product_calculate_start_ts,
    int32_t order_type, atfw::trade::trade_product_statistics_detail_by_cycle& out_stats, bool is_sp_calculate) {
  FWLOGINFO("collect_product_deal_and_onsale_info by product_key:{}:{}:{} cycle_idx:{} order_type:{}", key.area_code(),
            key.trade_market_id(), key.trade_product_id(), static_cast<int32_t>(product_calculate_start_ts),
            order_type);

  RPC_AWAIT_CODE_RESULT(
      get_product_sp_calculate_cycle_info_from_db(ctx, key, product_calculate_start_ts, order_type, out_stats));
  // 聚合商品分布在各个slot分片的本地统计数据
  // 若节点未收集齐则进行重试 并暂存 (如果存在未完成的数据收集，则进行数据恢复)
  std::vector<int32_t> slot_ids;
  auto slot_ids_vec = get_slot_id_by_product_key(key, order_type);
  for (const auto& slot_id : slot_ids_vec) {
    auto& finished_slot_map = out_stats.recovery_data().finished_slot_ids();
    auto it_find = finished_slot_map.find(slot_id);
    if (it_find != finished_slot_map.end()) continue;

    slot_ids.emplace_back(slot_id);
  }

  if (slot_ids.empty()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
  }

  std::vector<int32_t> failed_slots;
  std::vector<atfw::trade::SSTradeOrderGetProductStatisticsReq*> order_requests;
  std::vector<atfw::trade::SSTradeOrderGetProductStatisticsRsp*> order_responses;
  std::unordered_set<dispatcher_await_options> rpc_waiters;
  std::unordered_map<uint64_t, atframework::SSMsg> received_message;

  order_requests.reserve(slot_ids.size());
  order_responses.reserve(slot_ids.size());
  rpc_waiters.reserve(slot_ids.size());

  for (const auto& slot_id : slot_ids) {
    bool success = true;
    int32_t ret = 0;
    do {
      auto server_node = get_server_node_by_product_key_and_slot_id(key, slot_id, order_type);
      if (!server_node) {
        FWLOGERROR("get_server_node_by_product_key_and_slot_id failed by area_code:{} slot_id:{} order_type:{}",
                   key.area_code(), slot_id, order_type);
        success = false;
        break;
      }

      auto request_body = ctx.create<atfw::trade::SSTradeOrderGetProductStatisticsReq>();
      auto response_body = ctx.create<atfw::trade::SSTradeOrderGetProductStatisticsRsp>();

      if (request_body == nullptr || response_body == nullptr) {
        FWLOGERROR("ctx.create msg of SSTradeGetProductStatInfoReq failed");
        success = false;
        break;
      }

      order_requests.push_back(request_body);
      order_responses.push_back(response_body);

      protobuf_copy_message(*request_body->mutable_product_key(), key);
      request_body->set_need_clear_cache(is_sp_calculate);
      request_body->set_slot_id(slot_id);
      request_body->set_calculate_cycle_idx(static_cast<int32_t>(product_calculate_start_ts));
      request_body->set_order_type(order_type);

      dispatcher_await_options await_option = dispatcher_make_default<dispatcher_await_options>();
      ret = RPC_AWAIT_CODE_RESULT(rpc::trade::get_product_stat_info(
          ctx, server_node->get_discovery_info().id(), *request_body, *response_body, false, &await_option));
      if (ret != 0) {
        FWLOGERROR("get_product_stat_info product:{}:{}:{} failed by dest_server_id:{}", key.area_code(),
                   key.trade_market_id(), key.trade_product_id(), server_node->get_discovery_info().id());
        success = false;
        break;
      } else {
        rpc_waiters.insert(await_option);
      }
    } while (0);

    if (!success) {
      // 收集失败slot
      failed_slots.emplace_back(slot_id);
      FWLOGWARNING("get_product_stat_info failed by slot_id:{} product:{}:{}:{}", slot_id, key.area_code(),
                   key.trade_market_id(), key.trade_product_id());
      // oss for failed
      rpc::context::message_holder<tdr2pb::oss::TradeSPSlotCollectStat> oss_log{ctx};
      oss_log->set_areaid(key.area_code());
      oss_log->set_marketid(key.trade_market_id());
      oss_log->set_productid(key.trade_product_id());
      oss_log->set_slotid(slot_id);
      oss_log->set_cyclets(static_cast<int32_t>(product_calculate_start_ts));
      oss_log->set_collectstate(ret);
      telemetry_oss_player_information user;
      telemetry::oss::send_tradespslotcollectstat(ctx, user, std::move(*oss_log));
    }
  }

  int32_t ret = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, rpc_waiters, received_message));
  if (ret < 0) {
    FCTXLOGWARNING(ctx, "rpc::wait for get_product_stat_info failed by product_key:{}:{}:{} order_type:{} ret:{}",
                   key.area_code(), key.trade_market_id(), key.trade_product_id(), order_type, ret);
    RPC_RETURN_CODE(ret);
  }

  for (auto& ss_msg : received_message) {
    if (ss_msg.second.body_bin().empty()) {
      FCTXLOGERROR(ctx, "get_product_stat_info got empty response from: {:#x}, sequence={}",
                   ss_msg.second.head().node_id(), ss_msg.first);
      continue;
    }

    rpc::context::message_holder<atfw::trade::SSTradeOrderGetProductStatisticsRsp> response_body{ctx};
    if (!rpc::trade::packer::unpack_get_product_stat_info(ss_msg.second.body_bin(), *response_body)) {
      FCTXLOGERROR(ctx, "unpack_get_product_stat_info failed from: {:#x}, sequence={}", ss_msg.second.head().node_id(),
                   ss_msg.first);
      continue;
    }

    if (response_body->error_code() != 0) {
      failed_slots.emplace_back(response_body->ss_req().slot_id());
      FCTXLOGWARNING(ctx, "get_product_stat_info failed by slot_id:{} product_id:{}:{}:{} ret:{}",
                     response_body->ss_req().slot_id(), key.area_code(), key.trade_market_id(), key.trade_product_id(),
                     response_body->error_code());
      continue;
    }

    sum_of_product_local_deal_stat(order_type, response_body->stat_info(), out_stats);
    auto mute_recovery_data = out_stats.mutable_recovery_data();
    (*mute_recovery_data->mutable_finished_slot_ids())[response_body->ss_req().slot_id()] = 0;
  }

  // 失败数据存档
  if (!failed_slots.empty()) {
    auto mute_recovery_data = out_stats.mutable_recovery_data();
    mute_recovery_data->clear_failed_slot_ids();
    mute_recovery_data->mutable_failed_slot_ids()->Assign(failed_slots.begin(), failed_slots.end());
    auto& out_stat_summary = (*out_stats.mutable_local_deal_summary())[order_type];
    // oss
    rpc::context::message_holder<tdr2pb::oss::TradeSPSlotCollectFailedStat> oss_log{ctx};
    oss_log->set_areaid(key.area_code());
    oss_log->set_marketid(key.trade_market_id());
    oss_log->set_productid(key.trade_product_id());
    oss_log->set_cyclets(static_cast<int32_t>(product_calculate_start_ts));
    oss_log->set_totalprice(static_cast<int64_t>(out_stat_summary.local_deal_info().total_price()));
    oss_log->set_totalcount(static_cast<int64_t>(out_stat_summary.local_deal_info().total_count()));
    oss_log->set_failed_slot_ids(absl::StrJoin(failed_slots, ";"));
    oss_log->set_ordertype(order_type);
    telemetry_oss_player_information user;
    telemetry::oss::send_tradespslotcollectfailedstat(ctx, user, std::move(*oss_log));
  } else {
    out_stats.mutable_recovery_data()->clear_failed_slot_ids();
    FCTXLOGWARNING(ctx, "Finished recovery data by product_id:{}:{}:{} cycle_idx:{} order_type:{} clear_stat:{}",
                   key.area_code(), key.trade_market_id(), key.trade_product_id(),
                   static_cast<int32_t>(product_calculate_start_ts), order_type, is_sp_calculate);
  }

  FWLOGDEBUG(
      "collect_product_deal_and_onsale_info by product:{}:{}:{} order_type:{} cycle_idx:{} slot_id_list:{} "
      "failed_slots:{} "
      "out_stat:{}",
      key.area_code(), key.trade_market_id(), key.trade_product_id(), order_type,
      static_cast<int32_t>(product_calculate_start_ts), absl::StrJoin(slot_ids, ";").c_str(),
      absl::StrJoin(failed_slots, ";").c_str(), out_stats.Utf8DebugString().c_str());
  RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}

void global_order_manager::sum_of_product_local_deal_stat(
    int32_t order_type, const atfw::trade::trade_product_statistics_detail_by_cycle& in_stats,
    atfw::trade::trade_product_statistics_detail_by_cycle& out_stats) {
  auto local_stat_it = in_stats.local_deal_summary().find(order_type);
  if (local_stat_it == in_stats.local_deal_summary().end()) return;

  auto& deal_summary = local_stat_it->second;
  auto& out_deal_summary = (*out_stats.mutable_local_deal_summary())[order_type];
  // 总-交易数据
  auto& out_local_deal_info = *out_deal_summary.mutable_local_deal_info();
  SUM_OF_LOCAL_DEAL_STAT(out_local_deal_info, deal_summary.local_deal_info());
  // 总-溢价数据
  auto& out_deal_data = *out_deal_summary.mutable_deal_stats_info();
  SUM_OF_LOCAL_DEAL_RATE_STAT(out_deal_data, deal_summary.deal_stats_info());

  // 聚合: 分组-交易数据
  product_data_require_key_map_type merge_require_key_stat_map;
  for (auto& data : out_deal_summary.data_require_list()) {
    merge_require_key_stat_map[data.group_key()] = data;
  }

  for (auto& data : deal_summary.data_require_list()) {
    auto it_find = merge_require_key_stat_map.find(data.group_key());
    if (it_find == merge_require_key_stat_map.end()) {
      merge_require_key_stat_map[data.group_key()] = data;
    } else {
      auto& out_data_require_stat = it_find->second;
      // 分组-交易数据
      auto& local_deal_info_by_data_require = *out_data_require_stat.mutable_local_deal_info();
      SUM_OF_LOCAL_DEAL_STAT(local_deal_info_by_data_require, data.local_deal_info());
      // 分组-溢价数据
      auto& local_rate_deal_info_by_data_require = *out_data_require_stat.mutable_deal_stats_info();
      SUM_OF_LOCAL_DEAL_RATE_STAT(local_rate_deal_info_by_data_require, data.deal_stats_info());
    }
  }

  // 合并分组交易数据 清理数组里的旧数据 添加新统计数据
  out_deal_summary.clear_data_require_list();
  for (auto& pair : merge_require_key_stat_map) {
    protobuf_copy_message(*out_deal_summary.add_data_require_list(), pair.second);
  }

  // 挂单数据
  auto order_it_find = in_stats.order_price_stat_list().find(order_type);
  if (order_it_find != in_stats.order_price_stat_list().end()) {
    auto& out_order_ticket_stat = (*out_stats.mutable_order_price_stat_list())[order_type];
    merge_order_price_stat_brief(order_it_find->second, out_order_ticket_stat);
  }
}

int32_t global_order_manager::on_product_heartbeat(rpc::context& ctx,
                                                   const atfw::trade::SSTradeOrderProductHeartbeatSync& req) {
  for (auto& heartbeat_key : req.product_hearteat()) {
    auto& order_key = heartbeat_key.product_order_key();
    auto& key = order_key.product_key();

    if (!atfw::trade_api::product_key_is_valid(key)) {
      continue;
    }

    atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
    slot_data_set_type* slot_data = nullptr;
    mutable_slot_data(ctx, key.area_code(), order_key.order_slot_id(), false, slot_group, slot_data);
    if (!slot_group || !slot_data) continue;

    if (order_key.order_type() == atfw::trade::DTradeOrderTicketMeta::kSalesOrder) {
      if (!is_slot_local_sales_slot_running(*slot_data)) continue;
    } else if (order_key.order_type() == atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder) {
      if (!is_slot_local_purchase_slot_running(*slot_data)) continue;
    } else if (order_key.order_type() == atfw::trade::DTradeOrderTicketMeta::kAuctionOrder) {
      if (!is_slot_local_auction_slot_running(*slot_data)) continue;
    } else {
      continue;
    }

    auto cur_cycle_idx = get_current_product_sp_calculate_cycle_ts(key);
    if (cur_cycle_idx < 0) continue;

    auto it_find = slot_data->local_slot_product_price_stat_index.find(key);
    if (it_find == slot_data->local_slot_product_price_stat_index.end()) continue;

    auto& local_stat_info = it_find->second;
    if (cur_cycle_idx > heartbeat_key.price_pool_cycle_id() ||
        local_stat_info.version() > heartbeat_key.order_slot_data_version()) {
      bool need_sp_info = cur_cycle_idx > heartbeat_key.price_pool_cycle_id();
      // sync to index
      make_product_stat_sync_dirty(*slot_data, {order_key.order_type(), need_sp_info, key});

      FWLOGDEBUG("ORDER_SYNC Product slot_id {} local cycle {} version {}. sync cycle {} version {}",
                 slot_data->slot_id, cur_cycle_idx, local_stat_info.version(), heartbeat_key.price_pool_cycle_id(),
                 heartbeat_key.order_slot_data_version());
    }
  }

  return 0;
}

rpc::result_code_type global_order_manager::on_gm_set_price_key_sp(
    rpc::context& ctx,
    const google::protobuf::RepeatedPtrField<atfw::trade::DTradeOrderGmSetProductStandardPirce_OneProductSP>&
        key_list) {
  for (auto& key_info : key_list) {
    auto& key = key_info.key();
    int32_t sp_val = key_info.price();

    if (!check_local_service_is_product_calculate_pool_controller(key))
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);

    FWLOGINFO("{}", "check_local_service_is_product_calculate_pool_controller is main service !");
    auto current_sp_info_ptr = get_mutable_current_product_sp_info_by_price_key(key);
    if (!current_sp_info_ptr) {
      FWLOGERROR("get_mutable_current_product_sp_info_by_price_key failed by price_key:{}:{}:{}", key.area_code(),
                 key.price_pool_id(), key.trade_product_id());
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM);
    }

    current_sp_info_ptr->set_version(current_sp_info_ptr->version() + 1);
    current_sp_info_ptr->mutable_total_sp_info()->set_standard_price(sp_val);
    // 细分分组sp 同时也设置为 主sp
    for (auto& mute_product_group : *current_sp_info_ptr->mutable_product_group_sp_list()) {
      for (auto& mute_data_require_sp : *mute_product_group.mutable_group_sp_set()) {
        mute_data_require_sp.mutable_sp_info()->set_standard_price(sp_val);
      }
    }

    int32_t result = RPC_AWAIT_CODE_RESULT(set_calculate_pool_sp(ctx, key, *current_sp_info_ptr));
    if (result != 0) {
      FWLOGERROR("gm on_gm_set_price_key_sp failed by price_key:{}:{}:{} sp:{}", key.area_code(), key.price_pool_id(),
                 key.trade_product_id(), sp_val);
    }
  }

  RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}

rpc::result_code_type global_order_manager::on_gm_get_price_key_sp(
    rpc::context& /*ctx*/, const atfw::trade::DTradeStandardPriceKey& price_key,
    atfw::trade::trade_product_standard_price_by_price_key& info) {
  auto sp_info_ptr = get_current_product_sp_info_by_price_key(price_key);
  if (!sp_info_ptr) {
    FWLOGWARNING("get_current_product_sp_info_by_price_key failed by price_key:{}:{}:{}", price_key.area_code(),
                 price_key.price_pool_id(), price_key.trade_product_id());
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM);
  }

  protobuf_copy_message(*info.mutable_price_key(), price_key);
  protobuf_copy_message(*info.mutable_sp_info(), sp_info_ptr->total_sp_info());

  RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}

void global_order_manager::on_stat_product_auction_order_deal(rpc::context& ctx, int32_t area_id, int32_t slot_id,
                                                              const order_ticket::ptr_type& order_ticket_ptr,
                                                              const atfw::trade::DTradeAuctionMeta& auction_ticket,
                                                              int32_t total_price, int32_t total_count,
                                                              uint32_t unit_price) {
  auto& key = order_ticket_ptr->get_product_key();
  FWLOGDEBUG(
      "on_stat_product_auction_order_deal by slot_id:{} total_price:{} total_count:{} product:{}:{}:{} "
      "order_ticket_id:{}"
      "unit_price:{}",
      slot_id, total_price, total_count, key.area_code(), key.trade_market_id(), key.trade_product_id(),
      order_ticket_ptr->get_order_ticket_id(), unit_price);
  // 抬价率
  int32_t premium_rate =
      auction_ticket.auction_order_meta().origin_price() != 0
          ? (auction_ticket.bid_order_meta().price() - auction_ticket.auction_order_meta().origin_price()) /
                auction_ticket.auction_order_meta().origin_price()
          : 0;

  update_product_deal_info(ctx, area_id, slot_id, order_ticket_ptr, total_price, total_count, unit_price, premium_rate);
}

void global_order_manager::on_stat_product_require_data_increase(
    rpc::context& ctx, int32_t cycle_idx, int32_t slot_id, const order_ticket::ptr_type& order_ticket_ptr,
    int32_t total_price, int32_t total_count, uint32_t unit_price, int32_t premium_rate,
    atfw::memory::stl::unordered_map<int32_t, product_data_require_key_map_type>& out_product_stats_map) {
  if (!order_ticket_ptr) return;

  atfw::trade_api::foreach_data_require_group(
      order_ticket_ptr->get_label(),
      [&out_product_stats_map, order_ticket_ptr, total_price, total_count, unit_price, premium_rate, cycle_idx, slot_id,
       &ctx](const PROJECT_NAMESPACE_ID::product_data_require_key& product_require_data_key) {
        auto& key = order_ticket_ptr->get_product_key();
        auto& stat_by_order_type_map = out_product_stats_map[order_ticket_ptr->get_order_type()];
        auto& require_data_info = stat_by_order_type_map[product_require_data_key];

        if (!require_data_info.has_group_key()) {
          protobuf_copy_message(*require_data_info.mutable_group_key(), product_require_data_key);
        }
        // 交易数据
        auto mute_deal_info = require_data_info.mutable_local_deal_info();
        mute_deal_info->set_total_price(mute_deal_info->total_price() + static_cast<uint64_t>(total_price));
        mute_deal_info->set_total_count(mute_deal_info->total_count() + static_cast<uint64_t>(total_count));
        if (unit_price > mute_deal_info->max_price()) {
          mute_deal_info->set_max_price(unit_price);
        }

        if (unit_price > 0 && (0 == mute_deal_info->min_price() || unit_price < mute_deal_info->min_price())) {
          mute_deal_info->set_min_price(unit_price);
        }
        // 成交统计
        auto mute_stat_info = require_data_info.mutable_deal_stats_info();
        mute_stat_info->set_deal_count(mute_stat_info->deal_count() + 1);
        // 最大溢价比例 (同质化交易 不存在溢价比例)
        if (premium_rate > mute_stat_info->max_premium_price_rate()) {
          mute_stat_info->set_max_premium_price_rate(premium_rate);
        }
        // oss log
        rpc::context::message_holder<tdr2pb::oss::TradeRequireDataSPDealStat> oss_log{ctx};
        oss_log->set_areaid(key.area_code());
        oss_log->set_marketid(key.trade_market_id());
        oss_log->set_productid(key.trade_product_id());
        oss_log->set_slotid(slot_id);
        oss_log->set_cyclets(static_cast<int32_t>(cycle_idx));
        oss_log->set_tagtype(static_cast<int32_t>(product_require_data_key.tag_type()));
        oss_log->set_tagvalue(product_require_data_key.tag_value());
        oss_log->set_price(total_price);
        oss_log->set_count(total_count);
        oss_log->set_totalprice(static_cast<int64_t>(total_price));
        oss_log->set_totalcount(static_cast<int64_t>(total_count));
        oss_log->set_unitprice(static_cast<int32_t>(unit_price));
        oss_log->set_ticketid(order_ticket_ptr->get_order_ticket_id());
        oss_log->set_ordertype(order_ticket_ptr->get_order_type());
        telemetry_oss_player_information user;
        telemetry::oss::send_traderequiredataspdealstat(ctx, user, std::move(*oss_log));
      });
}

int32_t global_order_manager::get_top_sale_and_top_premium_product_by_last_calculate_cycle(
    rpc::context&, int32_t area_code, int32_t market_id, atfw::trade::DTradeOrderTicketMeta::TypeCase order_type,
    size_t sale_top_n, size_t premium_top_n,
    ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeMarketProductKey>* sale_out_ptr,
    ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeMarketProductKey>* premium_out_ptr) const {
  // 热销数据
  if (nullptr != sale_out_ptr) {
    auto it_find = global_top_sale_product_info_.find(std::make_pair(area_code, market_id));
    if (it_find != global_top_sale_product_info_.end()) {
      auto& sort_top_sale_by_order_type = it_find->second;
      auto order_type_it = sort_top_sale_by_order_type.find(order_type);

      if (order_type_it != sort_top_sale_by_order_type.end()) {
        size_t sale_counter = 0;
        auto& sort_top_sale_by_market_id = order_type_it->second;
        for (auto& sale_list_pair : sort_top_sale_by_market_id) {
          auto& sale_list = sale_list_pair.second;
          for (auto& key : sale_list) {
            if (sale_counter++ > sale_top_n) break;
            protobuf_copy_message(*sale_out_ptr->Add(), key);
          }
          if (sale_counter >= sale_top_n) break;
        }
      }
    }
  }

  // 溢价数据
  if (nullptr != premium_out_ptr) {
    auto it_find = global_top_premium_product_info_.find(std::make_pair(area_code, market_id));
    if (it_find != global_top_premium_product_info_.end()) {
      auto& sort_top_premium_by_order_type = it_find->second;
      auto order_type_it = sort_top_premium_by_order_type.find(order_type);
      if (order_type_it != sort_top_premium_by_order_type.end()) {
        size_t premium_counter = 0;
        auto& sort_top_premium_by_market_id = order_type_it->second;

        for (auto& premium_list_pair : sort_top_premium_by_market_id) {
          auto& premium_list = premium_list_pair.second;
          for (auto& key : premium_list) {
            if (premium_counter++ > premium_top_n) break;
            protobuf_copy_message(*premium_out_ptr->Add(), key);
          }
          if (premium_counter >= premium_top_n) break;
        }
      }
    }
  }
  return 0;
}

rpc::result_code_type global_order_manager::get_current_calculate_cycle_from_db_by_market_id(rpc::context& ctx,
                                                                                             int32_t area_code,
                                                                                             int32_t market_id,
                                                                                             int32_t* out_cycle) const {
  if (nullptr == out_cycle) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM);
  }

  int32_t calculate_pool_id = get_calculate_pool_id_by_market_id(market_id);
  rpc::shared_message<::tdr2pb::local::TABLE_TRADE_CALCULATE_POOL> db_table{ctx};
  auto deployment_environment = static_cast<std::string>(logic_config::me()->get_deployment_environment_name());
  global_order_manager::me()->global_metrics_increase_io_counter();
  int32_t res = RPC_AWAIT_CODE_RESULT(
      rpc::db::TABLE_TRADE_CALCULATE_POOL::get(ctx, deployment_environment, area_code, calculate_pool_id, db_table));

  if (res == PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND || res == PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND) {
    *out_cycle = static_cast<int32_t>(
        get_current_product_sp_calculate_cycle_ts_by_calculate_pool_id(area_code, calculate_pool_id));
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
  } else {
    if (res < 0) {
      if (res == PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT || res == PROJECT_NAMESPACE_ID::EN_ERR_TIMEOUT) {
        global_order_manager::me()->add_io_event_busy();
      }
      FWLOGERROR("trade market {}:{} load from db failed, result: {}({})", area_code, calculate_pool_id, res,
                 protobuf_mini_dumper_get_error_msg(res));
      RPC_RETURN_CODE(res);
    }
  }

  std::set<int32_t> cycle_list;
  for (auto& cycle_index :
       db_table->calculate_pool_blob_data().calculate_pool_detail_info().calculate_cycle_ts_list()) {
    cycle_list.insert(cycle_index);
  }

  if (cycle_list.empty()) {
    FWLOGERROR("cycle_list is empty by area_id:{} trade_market_id:{}", area_code, market_id);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM);
  }

  *out_cycle = *cycle_list.rbegin();
  RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}

void global_order_manager::add_io_event_busy() noexcept {
  if (last_process_slot_timepoint_ == io_events_protect_current_tick_) {
    return;
  }
  io_events_protect_current_tick_ = last_process_slot_timepoint_;

  auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();
  size_t io_events_per_tick_min = order_server_cfg.io_events_per_tick_min();
  if (io_events_per_tick_min <= 0) {
    io_events_per_tick_min = 2;
  }

  if (io_events_per_tick_current_ <= io_events_per_tick_min) {
    return;
  }

  if ((io_events_per_tick_current_ / 2) > io_events_per_tick_min) {
    io_events_per_tick_current_ /= 2;
  } else {
    io_events_per_tick_current_ = io_events_per_tick_min;
  }

  std::chrono::system_clock::duration resume_interval =
      convert_to_system_clock_duration(order_server_cfg.io_events_protect_interval());
  if (resume_interval <= std::chrono::milliseconds{0}) {
    resume_interval = std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds{1});
  }

  io_events_protect_resume_timepoint_ = atfw::util::time::time_utility::sys_now() + resume_interval;
}

void global_order_manager::resume_io_event_busy() noexcept {
  if (atfw::util::time::time_utility::sys_now() < io_events_protect_resume_timepoint_) {
    return;
  }

  auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();
  std::chrono::system_clock::duration resume_interval =
      convert_to_system_clock_duration(order_server_cfg.io_events_protect_interval());
  if (resume_interval <= std::chrono::milliseconds{0}) {
    resume_interval = std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds{1});
  }

  io_events_protect_resume_timepoint_ = atfw::util::time::time_utility::sys_now() + resume_interval;

  size_t io_events_per_tick_max = order_server_cfg.io_events_per_tick_max();
  if (io_events_per_tick_max <= 0) {
    io_events_per_tick_max = 256;
  }

  if (io_events_per_tick_current_ >= io_events_per_tick_max) {
    io_events_protect_resume_timepoint_ =
        atfw::util::time::time_utility::sys_now() +
        std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds{86400});
    return;
  }

  if (io_events_per_tick_current_ * 2 >= io_events_per_tick_max) {
    io_events_per_tick_current_ = io_events_per_tick_max;
  } else {
    io_events_per_tick_current_ *= 2;
    if (io_events_per_tick_current_ <= 0) {
      io_events_per_tick_current_ = 1;
    }
  }
}

rpc::result_void_type global_order_manager::refresh_global_top_sale_and_top_premium_product_info(rpc::context& ctx,
                                                                                                 int32_t area_code,
                                                                                                 int32_t market_id) {
  FWLOGDEBUG("refresh_global_top_sale_and_top_premium_product_info by area_code:{} market_id:{}", area_code, market_id);
  auto market_cfg = excel::get_ExcelTradeMarket_by_id(market_id);
  if (!market_cfg) {
    FWLOGERROR("excel::get_ExcelTradeMarket_by_id failed by market_id:{}", market_id);
    RPC_RETURN_VOID;
  }

  int32_t order_type = 0;
  if (market_cfg->market_type() == PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS) {
    order_type = static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
  } else if (market_cfg->market_type() == PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_AUCTION) {
    order_type = static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kAuctionOrder);
  }

  auto all_id_vector = excel::get_ExcelTradeCommodity_by_market_id(market_id);
  if (!all_id_vector) {
    FWLOGERROR("excel::get_ExcelTradeCommodity_by_market_id failed by market_id:{}", market_id);
    RPC_RETURN_VOID;
  }
  // 1. 拉取当前商品行的结算周期
  int32_t last_calculate_cycle_index = 0;
  int32_t ret = RPC_AWAIT_CODE_RESULT(
      get_current_calculate_cycle_from_db_by_market_id(ctx, area_code, market_id, &last_calculate_cycle_index));
  if (ret < 0) {
    FWLOGERROR("trade market {}:{} load from db failed, result: {}({})", area_code, market_id, ret,
               protobuf_mini_dumper_get_error_msg(ret));
    RPC_RETURN_VOID;
  }

  // 2. 拉取指定制定商品的db 统计数据
  {
    std::vector<rpc::shared_message<tdr2pb::local::TABLE_TRADE_PRODUCT_HISTOGRAM>> out;
    std::vector<rpc::db::TABLE_TRADE_PRODUCT_HISTOGRAM::table_key_t> keys;
    std::vector<gsl::string_view> fileds_names;

    for (auto& item : *all_id_vector) {
      if (!item) continue;

      auto deployment_environment = static_cast<std::string>(logic_config::me()->get_deployment_environment_name());
      keys.emplace_back(rpc::db::TABLE_TRADE_PRODUCT_HISTOGRAM::table_key_t(
          deployment_environment, area_code, market_id, item->id(), last_calculate_cycle_index, order_type));
    }

    global_metrics_increase_io_counter();
    ret = RPC_AWAIT_CODE_RESULT(rpc::db::TABLE_TRADE_PRODUCT_HISTOGRAM::batch_get(ctx, keys, out, fileds_names));
    if (ret < 0 && ret != PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND) {
      if (ret == PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT || ret == PROJECT_NAMESPACE_ID::EN_ERR_TIMEOUT) {
        global_order_manager::me()->add_io_event_busy();
      }

      FWLOGERROR("recover_load batch_recover rpc::db::TABLE_TRADE_PRODUCT_HISTOGRAM::batch_get failed, ret:{}", ret);
      RPC_RETURN_VOID;
    }

    global_top_sale_product_info_.clear();
    global_top_premium_product_info_.clear();

    for (auto& db_table : out) {
      auto& key = db_table->product_metric_blob_data().product_key();
      auto summary_it = db_table->product_metric_blob_data().stats_info().local_deal_summary().find(order_type);
      if (summary_it == db_table->product_metric_blob_data().stats_info().local_deal_summary().end()) {
        continue;
      }

      auto& auction_stat = summary_it->second.deal_stats_info();
      auto& sort_top_sale_by_market_id_map = global_top_sale_product_info_[std::make_pair(area_code, market_id)];
      auto& sort_top_sale_by_market_id_list = sort_top_sale_by_market_id_map[order_type];
      sort_top_sale_by_market_id_list[auction_stat.deal_count()].emplace_back(key);

      auto& sort_top_premium_by_market_id_map = global_top_premium_product_info_[std::make_pair(area_code, market_id)];
      auto& sort_top_premium_by_market_id_list = sort_top_premium_by_market_id_map[order_type];
      sort_top_premium_by_market_id_list[auction_stat.max_premium_price_rate()].emplace_back(key);
    }
  }

  RPC_RETURN_VOID;
}

int32_t global_order_manager::foreach_market_id_by_market_type(int32_t market_type,
                                                               const foreach_market_id_cb& cb) const {
  auto market_info_list = excel::get_ExcelTradeMarket_by_market_type(market_type);
  if (!market_info_list) {
    FWLOGERROR("excel::get_ExcelTradeMarket_by_market_type failed by market_type:{}", market_type);
    return -1;
  }

  int32_t ret = 0;
  auto market_info_list_val = *market_info_list;
  for (const auto& market_info : market_info_list_val) {
    if (!market_info) continue;

    ret = cb(market_info->id());
    if (ret < 0) break;
  }

  return ret;
}

rpc::result_void_type global_order_manager::check_and_update_trade_product_sp_lock_by_local_service(rpc::context& ctx,
                                                                                                    int32_t area_code) {
  FWLOGDEBUG("check_and_update_trade_product_sp_lock_by_local_service");

  auto& market_calculate_pool_map = excel::get_ExcelTradeMarket_all_of_calculate_pool_id();
  for (auto& pool_cfg_pair : market_calculate_pool_map) {
    int32_t calculate_pool_id = std::get<0>(pool_cfg_pair.first);
    auto sharing_market_info = excel::get_trade_product_sharing_makert_by_calculate_pool_id(calculate_pool_id);
    if (!sharing_market_info) {
      FWLOGERROR("excel::get_trade_product_sharing_makert_by_calculate_pool_id failed by calculate_pool_id:{}",
                 calculate_pool_id);
      continue;
    }

    for (auto& product_pair : *sharing_market_info) {
      int32_t product_id = product_pair.first;
      atfw::trade::DTradeStandardPriceKey price_key;
      price_key.set_area_code(area_code);
      price_key.set_price_pool_id(calculate_pool_id);
      price_key.set_trade_product_id(product_id);

      RPC_AWAIT_IGNORE_VOID(check_and_update_trade_product_sp_lock_by_calculate_pool(ctx, price_key));
    }
  }

  RPC_RETURN_VOID;
}

rpc::result_void_type global_order_manager::check_and_update_trade_product_sp_lock_by_calculate_pool(
    rpc::context& ctx, const atfw::trade::DTradeStandardPriceKey& key) {
  FWLOGDEBUG("check_and_update_trade_product_sp_lock_by_calculate_pool by price_key:{}:{}:{}", key.area_code(),
             key.price_pool_id(), key.trade_product_id());

  auto product_cfg =
      excel::get_trade_product_cfg_by_calculate_pool_id_and_product_id(key.price_pool_id(), key.trade_product_id());
  if (!product_cfg) {
    FWLOGERROR("get_trade_product_cfg_by_calculate_pool_id_and_product_id failed by calculate_pool_id:{} product_id:{}",
               key.price_pool_id(), key.trade_product_id());
    RPC_RETURN_VOID;
  }

  if (!check_local_service_is_product_calculate_pool_controller(key)) {
    RPC_RETURN_VOID;
  }

  FWLOGDEBUG("Do update_trade_sp_lock by price_key:{}:{}:{}", key.area_code(), key.price_pool_id(),
             key.trade_product_id());
  auto current_sp_info_ptr = get_mutable_current_product_sp_info_by_price_key(key);
  if (!current_sp_info_ptr) {
    FWLOGERROR("get_mutable_current_product_sp_info_by_price_key faield by price_key:{}:{}:{}", key.area_code(),
               key.price_pool_id(), key.trade_product_id());
    RPC_RETURN_VOID;
  }

  // 校正sp 时不需要重新计算
  atfw::trade::trade_product_standard_price_summary new_product_sp_summary;
  int32_t ret = calculate_product_pool_sp_by_group_summary(ctx, key, *current_sp_info_ptr, new_product_sp_summary,
                                                           current_sp_info_ptr->total_sp_info().timestamp().seconds(),
                                                           product_cfg, false);
  if (ret != 0) {
    FWLOGERROR("calculate_product_pool_sp_by_group_summary failed by  price_key:{}:{}:{}", key.area_code(),
               key.price_pool_id(), key.trade_product_id());
    RPC_RETURN_VOID;
  }

  if (new_product_sp_summary.total_sp_info().standard_price() < 0 ||
      current_sp_info_ptr->total_sp_info().standard_price() == new_product_sp_summary.total_sp_info().standard_price())
    RPC_RETURN_VOID;

  protobuf_copy_message(*current_sp_info_ptr, new_product_sp_summary);

  ret = RPC_AWAIT_CODE_RESULT(set_calculate_pool_sp(ctx, key, new_product_sp_summary));
  if (ret != 0) {
    FWLOGERROR("set_calculate_pool_sp failed by price_key:{}:{}:{} price:{}", key.area_code(), key.price_pool_id(),
               key.trade_product_id(), new_product_sp_summary.total_sp_info().standard_price());
  }

  RPC_RETURN_VOID;
}

int32_t global_order_manager::calculate_product_pool_sp_by_group_summary(
    rpc::context& ctx, const atfw::trade::DTradeStandardPriceKey& price_key,
    const atfw::trade::trade_product_standard_price_summary& in_summary,
    atfw::trade::trade_product_standard_price_summary& out_summary, product_sp_cycle_type cycle_ts,
    const ::excel::excel_config_type_traits::shared_ptr<const PROJECT_NAMESPACE_ID::config::ExcelTradeCommodity>&
        product_config,
    bool auto_calculate) {
  FWLOGDEBUG("calculate_product_pool_sp_by_group_summary by price_key:{}:{}:{} pre_sp:{}", price_key.area_code(),
             price_key.price_pool_id(), price_key.trade_product_id(), in_summary.total_sp_info().standard_price());
  if (!product_config) {
    FWLOGERROR("product_config is nullptr");
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  auto sharing_market_vec = excel::get_trade_product_sharing_market_by_calculate_pool_id_and_product_id(
      price_key.price_pool_id(), price_key.trade_product_id());
  if (nullptr == sharing_market_vec) {
    FWLOGERROR(
        "excel::get_trade_product_sharing_market_by_calculate_pool_id_and_product_id failed by "
        "calculate_pool_id:{} "
        "product_id:{}",
        price_key.price_pool_id(), price_key.trade_product_id());
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  // 汇总sp计算
  auto& out_total_sp_info = *out_summary.mutable_total_sp_info();
  auto& in_total_sp_info = in_summary.total_sp_info();
  int64_t pre_total_sp = in_total_sp_info.standard_price();
  if (pre_total_sp <= 0) {
    pre_total_sp = product_config->price_def();
    FWLOGWARNING("Update sp:{} by product config by price_key:{}:{}:{}", product_config->price_def(),
                 price_key.area_code(), price_key.price_pool_id(), price_key.trade_product_id());
  }

  int64_t new_total_product_sp =
      calculate_product_pool_sp(pre_total_sp, product_config, auto_calculate ? &out_total_sp_info : nullptr);
  if (new_total_product_sp < 0) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  out_total_sp_info.set_standard_price(new_total_product_sp);
  out_total_sp_info.mutable_timestamp()->set_seconds(cycle_ts);
  out_summary.set_version(out_summary.version() + 1);
  // 计算词条分组sp
  for (const auto& market_id : *sharing_market_vec) {
    atfw::trade::DTradeMarketProductKey product_key;
    product_key.set_area_code(price_key.area_code());
    product_key.set_trade_market_id(market_id);
    product_key.set_trade_product_id(price_key.trade_product_id());

    atfw::trade_api::foreach_product_data_require_key_list(
        product_key, [&](const PROJECT_NAMESPACE_ID::product_data_require_key& require_key) {
          // 遍历该product_key 下的所有词条套装的当前sp数据
          auto pre_sp_ptr = atfw::trade_api::get_product_sp_by_product_key_and_data_require_key(
              product_key, require_key, in_summary.product_group_sp_list());
          // 如果找不到该词条的当前sp信息 则直接使用该词条所属商品的 配置sp作为细分词条sp计算的基础值
          int64_t pre_group_sp = pre_sp_ptr ? pre_sp_ptr->standard_price() : product_config->price_def();
          auto out_sp_stat_ptr = atfw::trade_api::get_mutable_product_sp_by_product_key_and_data_require_key(
              product_key, require_key, *out_summary.mutable_product_group_sp_list());

          if (nullptr == out_sp_stat_ptr) {
            FWLOGERROR("get_mutable_product_sp_by_product_key_and_data_require_key failed by product_key:{}:{}:{}",
                       product_key.area_code(), product_key.trade_market_id(), product_key.trade_product_id());
            return;
          }

          // 如果当前词条的本周期统计数据为空（未产生词条统计数据）则 直接传空（取当前sp取前置）
          int64_t new_group_sp =
              calculate_product_pool_sp(pre_group_sp, product_config, auto_calculate ? out_sp_stat_ptr : nullptr);
          if (new_group_sp < 0) {
            FWLOGERROR("calculate_product_pool_sp failed");
            return;
          }

          // 更新当前词条的细分sp
          out_sp_stat_ptr->set_standard_price(new_group_sp);
          out_sp_stat_ptr->mutable_timestamp()->set_seconds(cycle_ts);
          // oss
          {
            rpc::context::message_holder<tdr2pb::oss::TradeDataRequireSPSetStat> oss_log{ctx};
            oss_log->set_areaid(product_key.area_code());
            oss_log->set_marketid(product_key.trade_market_id());
            oss_log->set_productid(product_key.trade_product_id());
            oss_log->set_tagtype(static_cast<int32_t>(require_key.tag_type()));
            oss_log->set_tagvalue(require_key.tag_value());
            oss_log->set_newcyclets(static_cast<int32_t>(cycle_ts));
            oss_log->set_newsp(static_cast<int32_t>(new_group_sp));
            oss_log->set_totalprice(static_cast<int64_t>(out_sp_stat_ptr->total_price()));
            oss_log->set_totalcount(static_cast<int64_t>(out_sp_stat_ptr->total_count()));
            oss_log->set_presp(static_cast<int32_t>(pre_group_sp));
            oss_log->set_maxunitprice(static_cast<int32_t>(out_sp_stat_ptr->max_price()));
            oss_log->set_minunitprice(static_cast<int32_t>(out_sp_stat_ptr->min_price()));
            telemetry_oss_player_information user;
            telemetry::oss::send_tradedatarequirespsetstat(ctx, user, std::move(*oss_log));
          }
        });
  }

  return 0;
}

int64_t global_order_manager::calculate_product_pool_sp(
    int64_t current_product_sp,
    const ::excel::excel_config_type_traits::shared_ptr<const PROJECT_NAMESPACE_ID::config::ExcelTradeCommodity>&
        product_config,
    const atfw::trade::trade_product_standard_price_info* sp_info_ptr) {
  if (!product_config) {
    FWLOGERROR("product_config is nullptr, please check it!");
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  int64_t new_product_sp = 0;
  // 计算sp 1.动态调整 2. 锁定 3. 锁定为指定值
  switch (product_config->price_method()) {
    case PROJECT_NAMESPACE_ID::config::EN_TRADE_PRICE_METHOD_AUTO: {
      if (sp_info_ptr != nullptr) {
        int32_t average_price = 0;
        if (sp_info_ptr->total_count() > 0) {
          average_price = static_cast<int32_t>(sp_info_ptr->total_price() / sp_info_ptr->total_count());
        }

        int32_t amount_coefficient = excel::trade_market_index_get_trade_amount_coefficient(
            product_config->trade_amount_coefficient(), static_cast<int32_t>(sp_info_ptr->total_count()));
        if (0 == average_price || amount_coefficient == 0) {
          new_product_sp = current_product_sp;
        } else {
          new_product_sp = current_product_sp + (average_price - current_product_sp) * amount_coefficient / 100;
          if (new_product_sp > current_product_sp) {
            new_product_sp =
                std::min(new_product_sp, (100 + product_config->increse_percentage_limit()) * current_product_sp / 100);
          } else if (new_product_sp < current_product_sp) {
            new_product_sp = std::max(new_product_sp,
                                      (100 - product_config->decrease_percentage_limit()) * current_product_sp / 100);
          }
        }
      } else {
        new_product_sp = current_product_sp;
      }
    } break;
    case PROJECT_NAMESPACE_ID::config::EN_TRADE_PRICE_METHOD_LOCK: {
      new_product_sp = current_product_sp;
    } break;
    case PROJECT_NAMESPACE_ID::config::EN_TRADE_PRICE_METHOD_LOCK_BY_CONFIG: {
      new_product_sp = static_cast<int64_t>(product_config->price_locked());
    } break;
    default: {
      FWLOGWARNING("Invalid price_method:{} by product_id:{}", static_cast<int32_t>(product_config->price_method()),
                   product_config->id());
      return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
    } break;
  }

  return new_product_sp;
}

void global_order_manager::handle_pending_product_stat_info(rpc::context& ctx) {
  next_global_product_onsale_stat_sync_timepoint_ =
      atfw::util::time::time_utility::sys_now() +
      std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds{1});

  std::map<uint64_t, std::pair<int32_t, PROJECT_NAMESPACE_ID::SSTradeProductDistributionOrderSlotChangeSync>> sync_list;
  auto& order_server_cfg = logic_config::me()->get_server_cfg().tradesvr().order();
  int32_t limit_unit_counter = order_server_cfg.max_product_distribution_order_unit_limit();

  for (auto iter = global_pending_sync_product_stat_by_slot_.begin();
       iter != global_pending_sync_product_stat_by_slot_.end();) {
    auto& slot_key = iter->first;
    atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
    slot_data_set_type* slot_data_ptr = nullptr;
    mutable_slot_data(ctx, slot_key.first, slot_key.second, false, slot_group, slot_data_ptr);

    if (!slot_group || !slot_data_ptr) {
      iter = global_pending_sync_product_stat_by_slot_.erase(iter);
      continue;
    }

    slot_data_set_type& slot_data = *slot_data_ptr;
    auto& pending_product_key_list = iter->second;
    for (auto key_it = pending_product_key_list.begin(); key_it != pending_product_key_list.end();) {
      auto& distribution_order = *key_it;
      auto& key = distribution_order.key;
      do {
        int32_t main_index_slot_id = atfw::trade_api::get_index_main_slot(key);
        if (main_index_slot_id <= 0) break;

        auto index_server_node = atfw::trade_api::get_server_node_of_index_slot(
            key.area_code(), main_index_slot_id, logic_hpa_discovery_select_mode::kReady);
        if (!index_server_node) break;

        auto& sync_pair = sync_list[index_server_node->get_discovery_info().id()];
        auto& sync = sync_pair.second;

        save_product_stat_info(slot_data, distribution_order, *sync.add_product_order_slot());

        // 超限的先发出去
        if (++sync_pair.first >= limit_unit_counter) {
          auto result =
              rpc::trade::sync_product_distribution_order_slot(ctx, index_server_node->get_discovery_info().id(), sync);
          if (result != 0) {
            FWLOGERROR("sync_product_distribution_order_slot failed by dest_server_id:{}",
                       index_server_node->get_discovery_info().id());
          }

          sync_pair.first = 0;
          sync.Clear();
        }
      } while (false);

      key_it = pending_product_key_list.erase(key_it);
    }

    if (pending_product_key_list.capacity() >= 2 * pending_product_key_list.size()) {
      pending_product_key_list.shrink_to_fit();
    }

    ++iter;
  }

  // 发送剩余包
  for (auto& pair : sync_list) {
    uint64_t sid = pair.first;
    auto& sync_pair = pair.second;
    auto& sync = sync_pair.second;
    if (sync_pair.first > 0) {
      auto result = rpc::trade::sync_product_distribution_order_slot(ctx, sid, sync);
      if (result != 0) {
        FWLOGERROR("sync_product_distribution_order_slot failed by dest_server_id:{}", sid);
      }
    }
  }
}

global_order_manager::distribution_order_idx::distribution_order_idx(
    int32_t type, bool need_sp, const atfw::trade::DTradeMarketProductKey& product_key)
    : order_type(type), need_sp_info(need_sp) {
  protobuf_copy_message(key, product_key);
}

global_order_manager::product_sp_sync_key::product_sp_sync_key(int32_t slot_idx, int32_t type,
                                                               const atfw::trade::DTradeMarketProductKey& product_key)
    : slot_id(slot_idx), order_type(type) {
  protobuf_copy_message(key, product_key);
}

void global_order_manager::show_all_slot_status(bool log_ticket_id) {
  auto sys_now = atfw::util::time::time_utility::sys_now();
  if (sys_now < show_all_slot_status_timepoint_) {
    return;
  }
  int32_t max_log_count = 50;
  int32_t current_log_count = 0;

  // 每10分钟输出一次
  show_all_slot_status_timepoint_ =
      sys_now + std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds{600});
  for (const auto& area_slot : area_slots_) {
    if (!area_slot.second) {
      continue;
    }
    auto area_code = area_slot.first;
    const auto& slot_data_group = *area_slot.second;
    for (int32_t i = 0; i < atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE; ++i) {
      auto& slot_data = slot_data_group.slots[i];
      auto slot_id = slot_data.slot_id;

      // 当前周期的slot价格信息local_slot_product_price_stat_index
      for (const auto& product_price_stat : slot_data.local_slot_product_price_stat_index) {
        auto cycle_id = product_price_stat.second.timestamp().seconds();
        foreach_local_slot_product_onsale_stat_info(
            slot_data, product_price_stat.first,
            [key = product_price_stat.first, &current_log_count, max_log_count, slot_id, cycle_id](
                int64_t price, int32_t order_type,
                const atfw::trade::trade_product_onsale_price_statistics& stat_info) {
              auto order_ticket_count = stat_info.order_ticket_count();
              if (order_ticket_count > 0) {
                FWLOGDEBUG("STATUS {}:{}:{}(type={}) slot_id {} cycle_id {} price {} count {}", key.area_code(),
                           key.trade_market_id(), key.trade_product_id(), order_type, slot_id, cycle_id, price,
                           order_ticket_count);

                current_log_count++;
                if (current_log_count > max_log_count) {
                  return false;
                }
              }
              return true;
            });
      }

      // 有效订单数据slot_order_ticket_type_id_index
      if (log_ticket_id) {
        for (const auto& order_type_cycle : slot_data.slot_order_ticket_type_id_index) {
          auto order_type = order_type_cycle.first;
          for (const auto& proudct_data : order_type_cycle.second.product_index) {
            auto market_id = proudct_data.first.trade_market_id();
            auto product_id = proudct_data.first.trade_product_id();
            for (const auto& ticket : proudct_data.second) {
              if (!ticket.second) {
                continue;
              }
              auto ticket_id = ticket.first;
              FWLOGDEBUG("STATUS {}:{}:{}(type={}) slot_id {} ticket_id {} state {} (12=TRADING) price {}", area_code,
                         market_id, product_id, static_cast<int32_t>(order_type), slot_id, ticket_id,
                         static_cast<int32_t>(ticket.second->get_state()), ticket.second->get_current_price());

              current_log_count++;
              if (current_log_count > max_log_count) {
                return;
              }
            }
          }
        }
      }
    }
  }
}

global_order_manager::slot_product_sales_order_count_map_type
global_order_manager::get_current_slot_product_sales_count() {
  // for log
  for (auto& slot_info : slot_product_sales_order_count_) {
    for (auto& count_info : slot_info.second) {
      FWLOGDEBUG("[HPA]: product sales order count. slot_id {} {}:{}:{} count {}", slot_info.first,
                 count_info.first.area_code(), count_info.first.trade_market_id(), count_info.first.trade_product_id(),
                 count_info.second);
    }
  }

  // 走copy返回
  return slot_product_sales_order_count_;
}

void global_order_manager::global_metrics_increase_order_ticket_db_read_retry_counter() {
  metrics_data_.order_ticket_db_retry_read_counter.fetch_add(1, std::memory_order_release);
}

void global_order_manager::global_metrics_increase_product_onsale_ticket_counter() {
  metrics_data_.onsale_order_ticket_id_cache_counter.fetch_add(1, std::memory_order_release);
}

void global_order_manager::global_metrics_decrease_product_onsale_ticket_counter() {
  metrics_data_.onsale_order_ticket_id_cache_counter.fetch_sub(1, std::memory_order_release);
}

void global_order_manager::global_metrics_increase_order_ticket_db_save_retry_counter() {
  metrics_data_.order_ticket_db_retry_write_counter.fetch_add(1, std::memory_order_release);
}

void global_order_manager::global_metrics_increase_order_ticket_fetch_meta_counter(int64_t offset) {
  metrics_data_.order_ticket_fetch_order_ticket_meta_counter.fetch_add(offset, std::memory_order_release);
}

void global_order_manager::global_metrics_increase_order_ticket_fetch_details_counter(int64_t offset) {
  metrics_data_.order_ticket_fetch_order_ticket_details_counter.fetch_add(offset, std::memory_order_release);
}

void global_order_manager::global_metrics_increase_order_ticket_dump_wal_snapshot_counter(int64_t offset) {
  metrics_data_.order_ticket_dump_order_ticket_wal_snapshot_counter.fetch_add(offset, std::memory_order_release);
}

void global_order_manager::update_hpa_product_sales_count_in_tick() {
  int32_t current_tick_slot_count = 0;
  // 每次遍历each_tick_product_sales_order_count_slot_count_个slot的数据
  while (current_tick_slot_count < each_tick_product_sales_order_count_slot_count_) {
    if (last_product_sales_order_count_slot_index_ >= atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE) {
      last_product_sales_order_count_slot_index_ = 0;
    }
    // 遍历到的slot先将已有计数清零，但是不能删除product_key
    auto& product_sales_order_count = slot_product_sales_order_count_[last_product_sales_order_count_slot_index_];
    for (auto& count_info : product_sales_order_count) {
      count_info.second = 0;
    }

    for (auto& area_data : area_slots_) {
      if (!area_data.second) {
        continue;
      }
      auto& slot_data = area_data.second->slots[last_product_sales_order_count_slot_index_];
      auto order_type_iter =
          slot_data.slot_order_ticket_type_id_index.find(atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
      if (order_type_iter == slot_data.slot_order_ticket_type_id_index.end()) {
        continue;
      }
      for (auto& product_data : order_type_iter->second.product_index) {
        if (product_data.first.trade_product_id() == 0) {
          continue;
        }
        product_sales_order_count[product_data.first] = product_data.second.size();
        FWLOGDEBUG("[HPA]: slot_id {} product {}:{}:{} count {}", last_product_sales_order_count_slot_index_,
                   product_data.first.area_code(), product_data.first.trade_market_id(),
                   product_data.first.trade_product_id(), product_data.second.size());
      }
    }
    current_tick_slot_count++;
    last_product_sales_order_count_slot_index_++;
  }
}

void global_order_manager::global_metrics_increase_order_ticket_constructor_counter(
    atfw::trade::DTradeOrderTicketMeta::TypeCase order_type) {
  switch (order_type) {
    case atfw::trade::DTradeOrderTicketMeta::kSalesOrder:
      metrics_data_.order_ticket_constructor_counter_sales.fetch_add(1, std::memory_order_release);
      break;
    case atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder:
      metrics_data_.order_ticket_constructor_counter_purchase.fetch_add(1, std::memory_order_release);
      break;
    // case atfw::trade::DTradeOrderTicketMeta::kAuctionOrder:
    default:
      metrics_data_.order_ticket_constructor_counter_auction.fetch_add(1, std::memory_order_release);
      break;
  }
}

void global_order_manager::global_metrics_increase_order_ticket_destructor_counter(
    atfw::trade::DTradeOrderTicketMeta::TypeCase order_type) {
  switch (order_type) {
    case atfw::trade::DTradeOrderTicketMeta::kSalesOrder:
      metrics_data_.order_ticket_destructor_counter_sales.fetch_add(1, std::memory_order_release);
      break;
    case atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder:
      metrics_data_.order_ticket_destructor_counter_purchase.fetch_add(1, std::memory_order_release);
      break;
    // case atfw::trade::DTradeOrderTicketMeta::kAuctionOrder:
    default:
      metrics_data_.order_ticket_destructor_counter_auction.fetch_add(1, std::memory_order_release);
      break;
  }
}

void global_order_manager::setup_hpa_policy() {
  logic_server_common_module* logic_module = logic_server_last_common_module();
  if (!logic_module) {
    FWLOGERROR("[HPA]: fail to logic_server_last_common_module.return");
    return;
  }
  auto hpa_controller = logic_module->get_hpa_controller();
  if (!hpa_controller) {
    FWLOGERROR("[HPA]: fail to get_hpa_controller.return");
    return;
  }
  hpa_controller->set_on_setup_custom_policy(
      "product_sales_order", [](logic_hpa_controller&, std::shared_ptr<logic_hpa_policy> custom_policy) {
        custom_policy->add_observer_custom(
            logic_hpa_policy::custom_observer_register_type::kInt64,
            [](logic_hpa_policy&, logic_hpa_observer& observer) {
              // 上报每个product_id对应的同质化卖单数量
              global_order_manager::slot_product_sales_order_count_map_type slot_product_sales_order_count =
                  global_order_manager::me()->get_current_slot_product_sales_count();

              for (auto& slot_info : slot_product_sales_order_count) {
                for (auto& count_info : slot_info.second) {
                  if (count_info.first.trade_product_id() == 0) {
                    continue;
                  }
                  std::pair<gsl::string_view, opentelemetry::common::AttributeValue> attributes[] = {
                      {"area_code", count_info.first.area_code()},
                      {"market_id", count_info.first.trade_market_id()},
                      {"product_id", count_info.first.trade_product_id()},
                      {"slot_id", static_cast<int32_t>(slot_info.first) + 1}};

                  observer.observe(static_cast<int64_t>(count_info.second), attributes);
                }
              }
            });
      });
}

std::string global_order_manager::cmd_show_order_lock_status(int32_t product_id, int32_t order_type) {
  std::string info = "";
  if (order_type != 11 && order_type != 12) {
    return "Wrong order_type";
  }
  int32_t area_code = 0;
  auto iter = area_slots_.find(area_code);
  if (iter == area_slots_.end()) {
    return "Fail to get area_code 0 in area_slots_";
  }
  if (!iter->second) {
    return "Get nullptr for area_code 0 in area_slots_";
  }

  atfw::trade::DTradeMarketProductKey product_key;
  product_key.set_area_code(0);
  product_key.set_trade_market_id(1);
  product_key.set_trade_product_id(product_id);

  int32_t order_size = 0;
  int32_t locked_order_size = 0;
  int64_t min_price = -1;
  int64_t max_price = 0;
  auto lifetime = iter->second;
  time_t now = atfw::util::time::time_utility::get_now();
  int64_t max_lock_seconds = 0;
  if (order_type == 11) {
    info = "Sales ";
  } else {
    info = "Purchase ";
  }
  for (int i = 0; i < atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE; i++) {
    auto& slot_data = lifetime->slots[i];
    if (order_type == 11) {
      if (!is_slot_local_sales_slot_running(slot_data)) {
        continue;
      }
      auto& order_type_index = slot_data.slot_order_type_ticket_price_index[order_type];

      auto product_iter = order_type_index.find(product_key);
      if (product_iter == order_type_index.end()) {
        continue;
      }
      if (!product_iter->second) {
        continue;
      }
      if (product_iter->second->empty()) {
        continue;
      }
      for (auto& price_ticket : *product_iter->second) {
        auto ticket = price_ticket.second;
        if (!ticket) {
          continue;
        }
        if (ticket->is_finished() || now >= ticket->get_expire_timepoint().first) {
          continue;
        }
        if (min_price == -1 || ticket->get_current_price() < min_price) {
          min_price = ticket->get_current_price();
        }
        if (ticket->get_current_price() > max_price) {
          max_price = ticket->get_current_price();
        }
        order_size++;
        if (!ticket->fetch_lockable()) {
          locked_order_size++;

          auto lock_seconds = ticket->get_fetch_lock_seconds();
          if (lock_seconds > max_lock_seconds) {
            max_lock_seconds = lock_seconds;
          }
        }
      }
    }
    if (order_type == 12) {
      if (!is_slot_local_purchase_slot_running(slot_data)) {
        continue;
      }
      auto& order_type_index = slot_data.slot_order_type_ticket_price_index[order_type];
      auto product_iter = order_type_index.find(product_key);
      if (product_iter == order_type_index.end()) {
        continue;
      }
      if (!product_iter->second) {
        continue;
      }
      if (product_iter->second->empty()) {
        continue;
      }
      for (auto& price_ticket : *product_iter->second) {
        auto ticket = price_ticket.second;
        if (!ticket) {
          continue;
        }
        if (ticket->is_finished() || now >= ticket->get_expire_timepoint().first) {
          continue;
        }
        if (min_price == -1 || ticket->get_current_price() < min_price) {
          min_price = ticket->get_current_price();
        }
        if (ticket->get_current_price() > max_price) {
          max_price = ticket->get_current_price();
        }
        order_size++;
        if (!ticket->fetch_lockable()) {
          locked_order_size++;

          auto lock_seconds = ticket->get_fetch_lock_seconds();
          if (lock_seconds > max_lock_seconds) {
            max_lock_seconds = lock_seconds;
          }
        }
      }
    }
    if (order_type == 13) {
      if (!is_slot_local_sales_slot_running(slot_data)) {
        continue;
      }
      auto& order_type_index = slot_data.slot_order_type_ticket_price_index[order_type];
      auto product_iter = order_type_index.find(product_key);
      if (product_iter == order_type_index.end()) {
        continue;
      }
      if (!product_iter->second) {
        continue;
      }
      if (product_iter->second->empty()) {
        continue;
      }
      for (auto& price_ticket : *product_iter->second) {
        auto ticket = price_ticket.second;
        if (!ticket) {
          continue;
        }
        if (ticket->is_finished() || now >= ticket->get_expire_timepoint().first) {
          continue;
        }
        if (min_price == -1 || ticket->get_current_price() < min_price) {
          min_price = ticket->get_current_price();
        }
        if (ticket->get_current_price() > max_price) {
          max_price = ticket->get_current_price();
        }
        order_size++;
        if (!ticket->fetch_lockable()) {
          locked_order_size++;

          auto lock_seconds = ticket->get_fetch_lock_seconds();
          if (lock_seconds > max_lock_seconds) {
            max_lock_seconds = lock_seconds;
          }
        }
      }
    }
  }
  info += atfw::util::log::format("OrderSize: {} LockedOrderSize: {} max_lock_seconds: {}  min_price: {} max_price: {}",
                                  order_size, locked_order_size, max_lock_seconds, min_price, max_price);
  return info;
}

void global_order_manager::force_trigger_leak_checking() {
  rpc::context ctx{rpc::context::create_without_task()};
  if (global_index_leak_checking_handle_) {
    global_index_leak_checking_handle_->start_new_leak_checking();
  }
  process_slot_data_set_leak_checking(ctx);
}

std::string global_order_manager::show_non_ticket_memory_count_info() {
  // 返回全部不涉及到订单结构的内部元素数量
  size_t count = 0;
  std::string info = "Info\n";
  // slot_timer_type timers_
  count = timers_.size();
  info += atfw::util::log::format("timers_ {}\n", count);

  // std::list<std::function<void(rpc::context&)>> pending_timer_actions_;
  count = pending_timer_actions_.size();
  info += atfw::util::log::format("pending_timer_actions_ {}\n", count);

  // ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeOrderSlotTransferSync> pending_notify_transfer_;
  count = static_cast<size_t>(pending_notify_transfer_.size());
  info += atfw::util::log::format("pending_notify_transfer_ {}\n", count);

  // std::unordered_map<int64_t, atfw::util::memory::strong_rc_ptr<order_ticket>> broadcast_trigger_
  info += atfw::util::log::format("broadcast_trigger_ size {} bucket_count {}\n", broadcast_trigger_.size(),
                                  broadcast_trigger_.bucket_count());

  // std::unordered_map<const order_ticket*, atfw::util::memory::strong_rc_ptr<order_ticket>>
  // pending_refresh_index_orders_
  info += atfw::util::log::format("pending_refresh_index_orders_ size {} bucket_count {}\n",
                                  pending_refresh_index_orders_.size(), pending_refresh_index_orders_.bucket_count());

  // global_pending_calculate_product_list_type global_pending_calculate_products_;
  for (auto& data : global_pending_calculate_products_) {
    for (auto& inner : data.second) {
      count += inner.second.product_ids.size();
    }
  }
  info += atfw::util::log::format("global_pending_calculate_products_ {}\n", count);

  // global_calculate_pool_standard_price_map_type global_calculate_pool_sp_history_;
  count = 0;
  for (auto& data : global_calculate_pool_sp_history_) {
    count += data.second.size();
  }
  info += atfw::util::log::format("global_calculate_pool_sp_history_ {}\n", count);

  // global_top_sale_product_map_type global_top_sale_product_info_;
  count = 0;
  for (auto& data : global_top_sale_product_info_) {
    for (auto& inner : data.second) {
      for (auto& inner_inner : inner.second) {
        count += inner_inner.second.size();
      }
    }
  }
  info += atfw::util::log::format("global_top_sale_product_info_ {}\n", count);

  // global_top_premium_product_map_type global_top_premium_product_info_;
  count = 0;
  for (auto& data : global_top_premium_product_info_) {
    for (auto& inner : data.second) {
      for (auto& inner_inner : inner.second) {
        count += inner_inner.second.size();
      }
    }
  }
  info += atfw::util::log::format("global_top_premium_product_info_ {}\n", count);

  // trade_market_sp_calculate_cycle_history_map_type global_trade_market_sp_calculate_cycle_history_;
  count = 0;
  for (auto& data : global_trade_market_sp_calculate_cycle_history_) {
    count += data.second.calculate_cycle_idx_list.size();
    count += data.second.unfinish_product_ids.size();
  }
  info += atfw::util::log::format("global_trade_market_sp_calculate_cycle_history_ {}\n", count);

  // global_pending_sync_product_list_type global_pending_sync_product_stat_by_slot_;
  count = 0;
  for (auto& data : global_pending_sync_product_stat_by_slot_) {
    count += data.second.size();
  }
  info += atfw::util::log::format("global_pending_sync_product_stat_by_slot_ {}\n", count);

  // slot_product_sales_order_count_map_type slot_product_sales_order_count_;
  count = 0;
  for (auto& data : slot_product_sales_order_count_) {
    count += data.second.size();
  }
  info += atfw::util::log::format("slot_product_sales_order_count_ {}\n", count);

  // area_slots_index_type area_slots_
  for (auto& area_data : area_slots_) {
    if (!area_data.second) {
      continue;
    }
    for (int32_t i = 0; i < atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE; i++) {
      auto& slot_data = area_data.second->slots[i];
      auto area_code = slot_data.area_code;
      auto slot_id = slot_data.slot_id;

      // slot_data_order_type_db_data purchase_db_data
      count = 0;
      if (slot_data.purchase_db_data.current_loading_slot_slices) {
        count += slot_data.purchase_db_data.current_loading_slot_slices->data_slice.size();
      }
      if (slot_data.purchase_db_data.current_saving_slot_slices) {
        count += slot_data.purchase_db_data.current_saving_slot_slices->data_slice.size();
      }
      if (count > 0) {
        info += atfw::util::log::format("area_slots_ {}:{}\tpurchase_db_data {} capacity {}\n", area_code, slot_id,
                                        count, slot_data.purchase_db_data.moving_out_cache.capacity());
      }

      // slot_data_order_type_db_data sales_db_data
      count = 0;
      if (slot_data.sales_db_data.current_loading_slot_slices) {
        count += slot_data.sales_db_data.current_loading_slot_slices->data_slice.size();
      }
      if (slot_data.sales_db_data.current_saving_slot_slices) {
        count += slot_data.sales_db_data.current_saving_slot_slices->data_slice.size();
      }
      if (count > 0) {
        info += atfw::util::log::format("area_slots_ {}:{}\tsales_db_data {} capacity {}\n", area_code, slot_id, count,
                                        slot_data.sales_db_data.moving_out_cache.capacity());
      }

      // slot_data_order_type_db_data auction_db_data
      count = 0;
      if (slot_data.auction_db_data.current_loading_slot_slices) {
        count += slot_data.auction_db_data.current_loading_slot_slices->data_slice.size();
      }
      if (slot_data.auction_db_data.current_saving_slot_slices) {
        count += slot_data.auction_db_data.current_saving_slot_slices->data_slice.size();
      }
      if (count > 0) {
        info += atfw::util::log::format("area_slots_ {}:{}\tauction_db_data {} capacity {}\n", area_code, slot_id,
                                        count, slot_data.auction_db_data.moving_out_cache.capacity());
      }

      // order_ticket_id_map_type slot_order_ticket_id_index;
      info += atfw::util::log::format("area_slots_ {}:{}\tslot_order_ticket_id_index {} capacity {}\n", area_code,
                                      slot_id, slot_data.slot_order_ticket_id_index.size(),
                                      slot_data.slot_order_ticket_id_index.capacity());

      // absl::node_hash_map<int32_t, order_ticket_type_product_map_type> slot_order_ticket_type_id_index;
      info += atfw::util::log::format("area_slots_ {}:{}\tslot_order_ticket_type_id_index {} capacity {}\n", area_code,
                                      slot_id, slot_data.slot_order_ticket_type_id_index.size(),
                                      slot_data.slot_order_ticket_type_id_index.capacity());
      for (auto& data : slot_data.slot_order_ticket_type_id_index) {
        // id_index
        info += atfw::util::log::format("\t\tslot_order_ticket_type_id_index.id_index {} capacity {}\n",
                                        data.second.id_index.size(), data.second.id_index.capacity());
        // product_index
        info += atfw::util::log::format("\t\tslot_order_ticket_type_id_index.product_index {} capacity {}\n",
                                        data.second.product_index.size(), data.second.product_index.capacity());
        for (auto& inner : data.second.product_index) {
          info +=
              atfw::util::log::format("\t\t\tslot_order_ticket_type_id_index.product_index.element {} capacity {}\n",
                                      inner.second.size(), inner.second.capacity());
        }
      }

      // order_ticket_recycle_id_map_type slot_order_ticket_recycle_id_index;
      info += atfw::util::log::format("area_slots_ {}:{}\tslot_order_ticket_recycle_id_index {} capacity {}\n",
                                      area_code, slot_id, slot_data.slot_order_ticket_recycle_id_index.size(),
                                      slot_data.slot_order_ticket_recycle_id_index.capacity());

      // order_ticket_product_price_map_type slot_order_ticket_sales_price_index;
      info += atfw::util::log::format(
          "area_slots_ {}:{}\tslot_order_ticket_sales_price_index {} capacity {}\n", area_code, slot_id,
          slot_data.slot_order_type_ticket_price_index[atfw::trade::DTradeOrderTicketMeta::kSalesOrder].size(),
          slot_data.slot_order_type_ticket_price_index[atfw::trade::DTradeOrderTicketMeta::kSalesOrder].capacity());

      // order_ticket_product_price_map_type slot_order_ticket_auction_price_index;
      info += atfw::util::log::format(
          "area_slots_ {}:{}\tslot_order_ticket_auction_price_index {} capacity {}\n", area_code, slot_id,
          slot_data.slot_order_type_ticket_price_index[atfw::trade::DTradeOrderTicketMeta::kAuctionOrder].size(),
          slot_data.slot_order_type_ticket_price_index[atfw::trade::DTradeOrderTicketMeta::kAuctionOrder].capacity());

      // order_ticket_product_price_map_type slot_order_ticket_purchase_price_index;
      info += atfw::util::log::format(
          "area_slots_ {}:{}\tslot_order_ticket_purchase_price_index {} capacity {}\n", area_code, slot_id,
          slot_data.slot_order_type_ticket_price_index[atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder].size(),
          slot_data.slot_order_type_ticket_price_index[atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder].capacity());

      //  product_standard_price_time_map_type local_slot_product_price_stat_index;
      count = 0;
      for (auto& data : slot_data.local_slot_product_price_stat_index) {
        // product_stats_detail_info_by_cycle
        // order_price_stat_list
        // for (auto& stat : data.second.order_price_stat_list()) {
        //   for (auto& on_sale : stat.second.order_price_stat()) {
        //     count += static_cast<size_t>(on_sale.second.order_tick_list_size());
        //   }
        // }
        // // last_on_sale_price_index
        // count += static_cast<size_t>(data.second.last_on_sale_price_index_size());
        // recovery_data
        count += static_cast<size_t>(data.second.recovery_data().failed_slot_ids_size());
        count += static_cast<size_t>(data.second.recovery_data().finished_slot_ids_size());

        // TODO(supercwang) local_deal_summary
      }
      if (count > 0) {
        info += atfw::util::log::format("area_slots_ {}:{}\tlocal_slot_product_price_stat_index {}\n", area_code,
                                        slot_id, count);
      }

      // product order cache
      count = 0;
      for (auto& data : slot_data.local_slot_product_onsale_ticket_index) {
        auto& onsale_ticket_stat = data.second.onsale_ticket_stat;
        for (auto& pair : onsale_ticket_stat) {
          auto& sort_by_price = pair.second;
          for (auto& price_pair : sort_by_price) {
            count += static_cast<size_t>(price_pair.second.size());
          }
        }
      }

      if (count > 0) {
        info += atfw::util::log::format("area_slots_ {}:{}\tlocal_slot_product_onsale_ticket_index {}\n", area_code,
                                        slot_id, count);
      }

      // product_inner_group_stat_map_type local_slot_product_stat_by_data_require_index
      count = 0;
      for (auto& data : slot_data.local_slot_product_stat_by_data_require_index) {
        for (auto& inner : data.second) {
          count += inner.second.size();
          // info +=
          //     atfw::util::log::format("area_slots_ {}:{}\t\tlocal_slot_product_stat_by_data_require_index
          //     bucket_count
          //     {}\n",
          //                       area_code, slot_id, inner.second.bucket_count());
        }
      }
      if (count > 0) {
        info += atfw::util::log::format("area_slots_ {}:{}\tlocal_slot_product_stat_by_data_require_index {}\n",
                                        area_code, slot_id, count);
      }
    }
  }

  // global_area_index_data_type global_index_;
  info += atfw::util::log::format("global_index_.id_index {} capacity {}\n", global_index_.id_index.size(),
                                  global_index_.id_index.capacity());

  info += atfw::util::log::format("global_index_.area_index {} capacity {}\n", global_index_.area_index.size(),
                                  global_index_.area_index.capacity());

  for (auto& data : global_index_.area_index) {
    for (auto& inner : *data.second.get()) {
      auto& type_data = inner.second;
      if (type_data.id_index.size() > 0 || type_data.id_index.capacity() > 0) {
        info += atfw::util::log::format("\t\ttype_data.id_index {} capacity {}\n", type_data.id_index.size(),
                                        type_data.id_index.capacity());
      }

      if (type_data.market_index.size() > 0 || type_data.market_index.capacity() > 0) {
        info += atfw::util::log::format("\t\ttype_data.market_index {} capacity {}\n", type_data.market_index.size(),
                                        type_data.market_index.capacity());
      }
      for (auto& market_data : type_data.market_index) {
        if (!market_data.second) {
          continue;
        }
        auto& market_index_data = *market_data.second.get();
        if (market_index_data.price_mode_price_index.find(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT) ==
            market_index_data.price_mode_price_index.end()) {
          continue;
        }

        auto& market_price_mode_index =
            market_data.second->price_mode_price_index[atfw::trade::EN_TRADE_PRICE_MODE_CURRENT];
        // TODO(supercwang) fixed price

        // order_ticket_label_one_type_price_map_type major_index_type_current_price_index;
        if (market_price_mode_index.major_index_type_price_index.size() > 0 ||
            market_price_mode_index.major_index_type_price_index.capacity() > 0) {
          info += atfw::util::log::format("\t\t\tmarket_data.major_index_type_current_price_index {} capacity {}\n",
                                          market_price_mode_index.major_index_type_price_index.size(),
                                          market_price_mode_index.major_index_type_price_index.capacity());
        }

        // order_ticket_label_one_type_price_map_type minor_index_type_current_price_index;
        if (market_price_mode_index.minor_index_type_price_index.size() > 0 ||
            market_price_mode_index.minor_index_type_price_index.capacity() > 0) {
          info += atfw::util::log::format("\t\t\tmarket_data.minor_index_type_current_price_index {} capacity {}\n",
                                          market_price_mode_index.minor_index_type_price_index.size(),
                                          market_price_mode_index.minor_index_type_price_index.capacity());
        }

        // order_ticket_label_one_type_price_map_type rarity_index_type_current_price_index;
        if (market_price_mode_index.rarity_index_type_price_index.size() > 0 ||
            market_price_mode_index.rarity_index_type_price_index.capacity() > 0) {
          info += atfw::util::log::format("\t\t\tmarket_data.rarity_index_type_current_price_index {} capacity {}\n",
                                          market_price_mode_index.rarity_index_type_price_index.size(),
                                          market_price_mode_index.rarity_index_type_price_index.capacity());
        }

        // order_ticket_label_two_types_price_map_type rarity_wearing_part_current_price_index;
        if (market_price_mode_index.rarity_wearing_part_price_index.size() > 0 ||
            market_price_mode_index.rarity_wearing_part_price_index.capacity() > 0) {
          info += atfw::util::log::format("\t\t\tmarket_data.rarity_wearing_part_current_price_index {} capacity {}\n",
                                          market_price_mode_index.rarity_wearing_part_price_index.size(),
                                          market_price_mode_index.rarity_wearing_part_price_index.capacity());
        }

        // order_ticket_label_one_type_recommend_score_map_type recommend_rarity_sp_index;
        if (market_index_data.recommend_rarity_sp_index.size() > 0 ||
            market_index_data.recommend_rarity_sp_index.capacity() > 0) {
          info += atfw::util::log::format("\t\t\tmarket_data.recommend_rarity_sp_index {} capacity {}\n",
                                          market_index_data.recommend_rarity_sp_index.size(),
                                          market_index_data.recommend_rarity_sp_index.capacity());
        }

        // order_ticket_label_two_types_recommend_score_map_type recommend_rarity_wearing_part_sp_index;
        if (market_index_data.recommend_rarity_wearing_part_sp_index.size() > 0 ||
            market_index_data.recommend_rarity_wearing_part_sp_index.capacity() > 0) {
          info += atfw::util::log::format("\t\t\tmarket_data.recommend_rarity_wearing_part_sp_index {} capacity {}\n",
                                          market_index_data.recommend_rarity_wearing_part_sp_index.size(),
                                          market_index_data.recommend_rarity_wearing_part_sp_index.capacity());
        }
      }

      // order_ticket_product_price_map_type product_current_price_index;
      if (type_data.price_mode_price_index.find(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT) !=
          type_data.price_mode_price_index.end()) {
        auto& type_price_mode_data = type_data.price_mode_price_index[atfw::trade::EN_TRADE_PRICE_MODE_CURRENT];
        if (type_price_mode_data.size() > 0 || type_price_mode_data.capacity() > 0) {
          info += atfw::util::log::format("\t\ttype_data.product_current_price_index {} capacity {}\n",
                                          type_price_mode_data.size(), type_price_mode_data.capacity());
        }
      }

      // order_ticket_product_recommend_score_map_type product_recommend_score_index;
      if (type_data.product_recommend_score_index.size() > 0 ||
          type_data.product_recommend_score_index.capacity() > 0) {
        info += atfw::util::log::format("\t\ttype_data.product_recommend_score_index {} capacity {}\n",
                                        type_data.product_recommend_score_index.size(),
                                        type_data.product_recommend_score_index.capacity());
      }

      // order_ticket_product_price_map_type product_fixed_price_index;
      if (type_data.price_mode_price_index.find(atfw::trade::EN_TRADE_PRICE_MODE_FIXED) !=
          type_data.price_mode_price_index.end()) {
        auto& type_price_mode_data = type_data.price_mode_price_index[atfw::trade::EN_TRADE_PRICE_MODE_FIXED];
        if (type_price_mode_data.size() > 0 || type_price_mode_data.capacity() > 0) {
          info += atfw::util::log::format("\t\ttype_data.product_fixed_price_index {} capacity {}\n",
                                          type_price_mode_data.size(), type_price_mode_data.capacity());
        }
      }
    }
  }

  return info;
}
