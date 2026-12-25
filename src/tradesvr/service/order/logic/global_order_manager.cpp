// Copyright 2026 atframework
// Created by owent on 2026-11-30

#include "logic/global_order_manager.h"

#include <opentelemetry/semconv/incubating/rpc_attributes.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <google/protobuf/duration.pb.h>
#include <protocol/common/svr.trade.common.pb.h>
#include <protocol/config/com.const.config.pb.h>
#include <protocol/config/com.struct.trade.config.pb.h>
#include <protocol/config/trade_order.config.pb.h>
#include <protocol/pbdesc/com.const.pb.h>
#include <protocol/pbdesc/com.struct.trade.pb.h>
#include <protocol/pbdesc/svr.const.err.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <atframe/modules/etcd_module.h>

#include <utility/random_engine.h>

#include <absl/strings/str_join.h>

#include <config/excel/config_easy_api.h>
#include <config/excel/config_manager.h>
#include <config/excel_config_const_index.h>
#include <config/excel_config_trade_market_index.h>
#include <config/logic_config.h>

#include <dispatcher/task_manager.h>

#include <atframe/modules/service_discovery_module.h>

#include <rpc/db/local_db_interface.atfw.gen.h>
#include <rpc/rpc_async_invoke.h>
#include <rpc/rpc_common_types.h>
#include <rpc/rpc_utils.h>
#include <rpc/trade_index/tradeindexservice.atfw.gen.h>
#include <rpc/trade_order/tradeorderservice.atfw.gen.h>

#include <utility/protobuf_mini_dumper.h>

#include <trade/sharding.h>
#include <trade_order_fetch_lock.h>

#include <memory/object_allocator.h>

#include <config/server_frame_build_feature.h>
#include <data/order_ticket.h>
#include <log/log_wrapper.h>
#include <logic/hpa/logic_hpa_controller.h>
#include <logic/hpa/logic_hpa_observer.h>
#include <logic/hpa/logic_hpa_policy.h>
#include <logic/logic_server_setup.h>
#include <protocol/pbdesc/trade_order_service.pb.h>
#include <rpc/telemetry/opentelemetry_utility.h>
#include <rpc/telemetry/rpc_global_service.h>
#include <time/time_utility.h>

#include <algorithm>
#include <chrono>
#include <iterator>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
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

#ifdef max
#  undef max
#endif

#ifdef min
#  undef min
#endif

namespace {

static constexpr const int32_t kProductStandardPriceCalculateFallbackDuration =
    2 * atfw::util::time::time_utility::HOUR_SECONDS;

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

static int64_t add_deal_stat(int64_t current, int64_t delta) {
  if (delta > 0 && current > std::numeric_limits<int64_t>::max() - delta) {
    return std::numeric_limits<int64_t>::max();
  }
  if (delta < 0 && current < std::numeric_limits<int64_t>::min() - delta) {
    return std::numeric_limits<int64_t>::min();
  }
  return current + delta;
}

template <class Rep, class Period>
static std::chrono::system_clock::duration random_duration(const ::google::protobuf::Duration& l,
                                                           const ::google::protobuf::Duration& rand_add,
                                                           std::chrono::duration<Rep, Period> min_value) {
  int64_t offset = (rand_add.seconds() * 1000000) + (rand_add.nanos() / 1000);
  std::chrono::system_clock::duration ret;
  if (offset <= 0) {
    ret = protobuf_to_system_clock(l);
  } else {
    ret = std::chrono::duration_cast<std::chrono::system_clock::duration>(
        protobuf_to_system_clock(l) +
        std::chrono::microseconds{atfw::component::random_engine::fast_random_between<int64_t>(0, offset + 1)});
  }

  if (ret < min_value) {
    ret = std::chrono::duration_cast<std::chrono::system_clock::duration>(min_value);
  }

  return ret;
}

}  // namespace

struct global_order_manager::slot_data_order_type_db_slice_set {
  std::list<PROJECT_NAMESPACE_ID::table_trade_order_ticket_slot> data_slice;
  order_ticket_id_map_type previous_orders;
};

#define DEBUG_STANDARD_PRICE_CACHE_INFO(price_key, info_map)                                                         \
  do {                                                                                                               \
    FWLOGDEBUG("DEBUG--price_key:{}:{}:{} info in cache---", (price_key).area_code(), (price_key).price_pool_id(),   \
               (price_key).trade_product_id());                                                                      \
    for (auto& pair : (info_map)) {                                                                                  \
      FWLOGDEBUG("cycle_idx:{} standard_price:{}", static_cast<int32_t>(pair.first), pair.second->standard_price()); \
    }                                                                                                                \
  } while (false);

#define SUM_OF_LOCAL_DEAL_STAT(out_stat, in_stat)                                                 \
  do {                                                                                            \
    (out_stat).set_total_price(add_deal_stat((out_stat).total_price(), (in_stat).total_price())); \
    (out_stat).set_total_count(add_deal_stat((out_stat).total_count(), (in_stat).total_count())); \
    if ((in_stat).max_price() > (out_stat).max_price()) {                                         \
      (out_stat).set_max_price((in_stat).max_price());                                            \
    }                                                                                             \
    if ((in_stat).min_price() > 0 &&                                                              \
        (0 == (out_stat).min_price() || (in_stat).min_price() < (out_stat).min_price())) {        \
      (out_stat).set_min_price((in_stat).min_price());                                            \
    }                                                                                             \
  } while (false);

#define SUM_OF_LOCAL_DEAL_RATE_STAT(out_stat, in_stat)                                         \
  do {                                                                                         \
    (out_stat).set_deal_count(add_deal_stat((out_stat).deal_count(), (in_stat).deal_count())); \
    if ((in_stat).max_premium_price_rate() > (out_stat).max_premium_price_rate()) {            \
      (out_stat).set_max_premium_price_rate((in_stat).max_premium_price_rate());               \
    }                                                                                          \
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
                   sys_now > next_global_product_onsale_stat_sync_timepoint_;

  // internal 链路跟踪
  rpc::telemetry::tracer tick_tracer;
  rpc::telemetry::trace_attribute_pair_type tracer_attributes[] = {
      {opentelemetry::semconv::rpc::kRpcSystemName, "internal"},
      {opentelemetry::semconv::rpc::kRpcMethod, "global_order_manager/tick"},
  };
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
  const auto& order_server_cfg = tradesvr_order_get_service_cfg();
  std::chrono::system_clock::duration cpu_time_per_tick =
      protobuf_to_chrono_duration<std::chrono::system_clock::duration>(order_server_cfg.cpu_time_per_tick());
  if (cpu_time_per_tick < std::chrono::milliseconds{4}) {
    cpu_time_per_tick = std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::milliseconds{4});
  }

  // 准备IO操作统计(IO消峰用)
  bool is_task_system_busy = tick_stats_io();
  size_t io_events_per_tick = io_events_per_tick_current_;
  if (!is_task_system_busy) {
    if (!failed_db_load_price_key_.empty() && sys_now >= next_price_pool_load_retry_) {
      db_load_failed_product_calculate_pool();
      next_price_pool_load_retry_ = sys_now + std::chrono::minutes{1};
    }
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
  if (!is_task_system_busy && !onsale_leak_check_areas_.empty()) {
    tick_slot_onsale_leak_checking(std::max<uint32_t>(500, order_server_cfg.global_index_leak_checking_round_count()));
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

  // pending product stats sync to index
  if (atfw::util::time::time_utility::sys_now() > next_global_product_onsale_stat_sync_timepoint_) {
    // FWLOGINFO("{}", "start check slot product pending onsale stats to sync!");
    handle_pending_product_stat_info(ctx);
  }

  if (!closing_ && !is_task_system_busy && sys_now >= next_product_histogram_refresh_) {
    auto interval = protobuf_to_chrono_duration<std::chrono::system_clock::duration>(
        order_server_cfg.global_standard_price_cache_refresh_interval());
    next_product_histogram_refresh_ =
        sys_now + std::max<std::chrono::system_clock::duration>(interval, std::chrono::minutes{10});
    for (const auto& market : excel::get_ExcelTradeMarket_all_of_id()) {
      if (!market.second) {
        continue;
      }
      pending_timer_actions_.emplace_back([market_id = market.second->id()](rpc::context& child_ctx) {
        auto result = rpc::async_invoke(
            child_ctx, "global_order_manager.refresh_global_top_sale_and_top_premium_product_info",
            [market_id](rpc::context& load_ctx) -> rpc::result_code_type {
              RPC_AWAIT_IGNORE_VOID(global_order_manager::me()->refresh_global_top_sale_and_top_premium_product_info(
                  load_ctx, 0, market_id));
              RPC_RETURN_CODE(0);
            });
        if (result.is_error()) {
          FCTXLOGERROR(child_ctx, "schedule histogram load for market {} failed: {}", market_id, *result.get_error());
        }
      });
    }
  }

  update_hpa_product_sales_count_in_tick();

  rpc::telemetry::trace_finish_option finish_option;
  finish_option.attributes = tracer_attributes;
  finish_option.result_code = 0;
  tick_tracer.finish(std::move(finish_option));

  show_all_slot_status(true);

  return ret;
}

int global_order_manager::init() {
  const auto& order_server_cfg = tradesvr_order_get_service_cfg();

  next_global_index_leak_check_timepoint_ = std::chrono::system_clock::from_time_t(0);
  slot_distribute_version_ =
      (atfw::util::time::time_utility::get_sys_now() * 1000000) + atfw::util::time::time_utility::get_now_usec();
  slot_distribute_etcd_current_revision_ = 0;
  slot_distribute_etcd_current_revision_action_sequence_ = 0;
  slot_distribute_etcd_next_revision_ = 0;
  slot_distribute_etcd_next_revision_action_sequence_ = 0;
  slot_distribute_etcd_next_update_time_ =
      atfw::util::time::time_utility::sys_now() +
      protobuf_to_system_clock(tradesvr_order_get_service_cfg().shared_setting().order_slot_stabilization_window());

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
                                        protobuf_to_system_clock(order_server_cfg.io_events_protect_interval());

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

const order_onsale_price_statistics::price_rules& global_order_manager::get_onsale_price_rules(int32_t market_id) {
  return excel::get_valid_price_rules(market_onsale_price_rules_, market_id);
}

order_onsale_price_statistics::resolved_range global_order_manager::lookup_onsale_price_range(int32_t market_id,
                                                                                              int64_t price) {
  return excel::find_valid_price_range(get_onsale_price_rules(market_id), price);
}

void global_order_manager::reload_onsale_price_rules() {
  const auto changed = excel::reload_valid_price_rules(market_onsale_price_rules_);
  if (changed.empty()) {
    return;
  }

  // 已汇总的档位不能反推订单价格，仅按受影响市场的原始挂单重新归档。
  for (auto& area : area_slots_) {
    if (!area.second) {
      continue;
    }
    for (auto& slot : area.second->slots) {
      for (auto& product : slot.local_slot_product_onsale_ticket_index) {
        const auto market_id = product.first.trade_market_id();
        if (product.second.onsale.ticket_count() == 0 || changed.count(market_id) == 0) {
          continue;
        }
        product.second.onsale.reload_price_rules(get_onsale_price_rules(market_id));
        mark_onsale_stat_dirty(slot, product.first);
      }
    }
  }
}

int global_order_manager::reload() {
  reload_onsale_price_rules();
  metrics_order_ticket_time_histogram_bucket_count_ =
      tradesvr_order_get_service_cfg().metrics_order_ticket_time_histogram_bucket_count();
  last_push_bucket_index_ = 0;

  const auto& order_server_cfg = tradesvr_order_get_service_cfg();
  io_events_per_tick_current_ = order_server_cfg.io_events_per_tick_max();
  if (io_events_per_tick_current_ <= 0) {
    io_events_per_tick_current_ = 256;
  }
  io_events_protect_current_tick_ = last_process_slot_timepoint_;
  io_events_protect_resume_timepoint_ = atfw::util::time::time_utility::sys_now() +
                                        protobuf_to_system_clock(order_server_cfg.io_events_protect_interval());

  open_pressure_test_ = order_server_cfg.open_pressure_test();

  std::chrono::system_clock::duration global_index_leak_check_interval =
      std::chrono::duration_cast<std::chrono::system_clock::duration>(
          std::chrono::seconds(order_server_cfg.global_index_leak_check_interval().seconds()) +
          std::chrono::nanoseconds{order_server_cfg.global_index_leak_check_interval().nanos()});
  if (global_index_leak_check_interval < std::chrono::minutes{1}) {
    global_index_leak_check_interval =
        std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::minutes{5});
  }
  next_global_index_leak_check_timepoint_ =
      atfw::util::time::time_utility::sys_now() + global_index_leak_check_interval;

  const auto& calculate_pool_map = excel::get_ExcelTradeMarket_all_of_calculate_pool_id();

  auto removed_price_keys = finished_db_load_price_key_;
  removed_price_keys.insert(failed_db_load_price_key_.begin(), failed_db_load_price_key_.end());
  for (const auto& pending : pending_db_load_price_key_) {
    removed_price_keys.insert(pending.first);
  }
  for (const auto& history : global_calculate_pool_standard_price_history_) {
    removed_price_keys.insert(history.first);
  }
  for (const auto& pool_pair : calculate_pool_map) {
    int32_t calculate_pool_id = std::get<0>(pool_pair.first);
    const auto* sharing_market_product_map =
        excel::get_trade_product_sharing_makert_by_calculate_pool_id(calculate_pool_id);
    if (sharing_market_product_map == nullptr) {
      continue;
    }

    for (const auto& sharing_product_pair : *sharing_market_product_map) {
      for (const auto area_code : logic_config::me()->get_logic_cfg().trade().available_area_code()) {
        if (area_code < 0) {
          continue;
        }
        atfw::trade::DTradeStandardPriceKey price_key;
        price_key.set_area_code(area_code);
        price_key.set_price_pool_id(calculate_pool_id);
        price_key.set_trade_product_id(sharing_product_pair.first);
        removed_price_keys.erase(price_key);
        if (pending_db_load_price_key_.find(price_key) == pending_db_load_price_key_.end() &&
            finished_db_load_price_key_.find(price_key) == finished_db_load_price_key_.end() &&
            failed_db_load_price_key_.find(price_key) == failed_db_load_price_key_.end()) {
          pending_db_load_price_key_.emplace(price_key, 0);
          pending_timer_actions_.emplace_back([price_key](rpc::context& child_ctx) {
            global_order_manager::me()->async_load_trade_market_calculate_pool_standard_price_db(child_ctx, price_key);
          });
        }
      }
    }
  }
  // 移除配置时一并取消重试并释放历史价格，重新启用后必须重新读库。
  for (const auto& price_key : removed_price_keys) {
    pending_db_load_price_key_.erase(price_key);
    failed_db_load_price_key_.erase(price_key);
    finished_db_load_price_key_.erase(price_key);
    global_calculate_pool_standard_price_history_.erase(price_key);
  }

  return 0;
}

void global_order_manager::ready() {
  ready_ = true;

  setup_metrics();
  setup_hpa_policy();

  logic_server_common_module* common_mod = logic_server_last_common_module();
  if (nullptr == common_mod) {
    FWLOGERROR("logic_server_common_module not found");
    return;
  }

  auto service_discovery_mod = common_mod->get_service_discovery_module();
  if (!service_discovery_mod) {
    FWLOGERROR("service_discovery module not found");
    return;
  }

  {
    auto self_node = common_mod->get_discovery_by_id(logic_config::me()->get_local_server_id());
    if (self_node) {
      slot_distribute_etcd_current_revision_ = self_node->get_version().modify_revision;
      slot_distribute_etcd_current_revision_action_sequence_ = 0;
      slot_distribute_etcd_next_revision_ = slot_distribute_etcd_current_revision_;
      slot_distribute_etcd_next_revision_action_sequence_ = 0;
    }
  }

  // 注册关注节点变化，可能导致slot需要迁移。对于短期多个进程频繁启停，我们需要等待稳定窗口后再逐步操作slot迁移。
  // 以防短期IO过于密集。
  service_discovery_mod->add_on_node_discovery_event([](atfw::atapp::service_discovery_module::node_action_t action,
                                                        const atfw::atapp::etcd_discovery_node::ptr_t& discovery) {
    if (!discovery || global_order_manager::is_instance_destroyed()) {
      return;
    }

    if (discovery->get_discovery_info().type_id() !=
        atfw::shared::config::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber) {
      return;
    }

    const bool is_put = action == atfw::atapp::service_discovery_module::node_action_t::kPut;
    if (!is_put && action != atfw::atapp::service_discovery_module::node_action_t::kDelete) {
      return;
    }

    int64_t discovery_version = discovery->get_version().modify_revision;
    if (is_put && discovery_version < global_order_manager::me()->slot_distribute_etcd_next_revision_) {
      return;
    }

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
          protobuf_to_system_clock(tradesvr_order_get_service_cfg().shared_setting().order_slot_stabilization_window());
    }
  });

  const auto& calculate_pool_map = excel::get_ExcelTradeMarket_all_of_calculate_pool_id();
  for (const auto& pool_pair : calculate_pool_map) {
    int32_t calculate_pool_id = std::get<0>(pool_pair.first);

    // 加载结算池商品表
    for (const auto area_code : logic_config::me()->get_logic_cfg().trade().available_area_code()) {
      if (area_code >= 0) {
        load_trade_market_calculate_pool_standard_price_db_by_pool_id(area_code, calculate_pool_id);
      }
    }
  }
}

void global_order_manager::stop() {
  if (closing_) {
    return;
  }

  closing_ = true;
  // 停服改变本机的 slot 归属，旧分配结果需要重新检查。
  ++slot_distribute_version_;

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
      {opentelemetry::semconv::rpc::kRpcMethod, "global_order_manager/refresh_order_index"},
  };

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
    if (!slot_lifetime || (slot_data == nullptr)) {
      continue;
    }

    auto order_iter = slot_data->slot_order_ticket_id_index.find(order_ticket_pair.second->get_order_ticket_id());
    if (order_iter == slot_data->slot_order_ticket_id_index.end() || !order_iter->second) {
      continue;
    }
    if (order_iter->second != order_ticket_pair.second) {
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
    ret = finish_order_ticket_detail_load(ctx, key, obj_ptr, from_recycle_bin, ret);
    if (ret < 0) {
      // 交给 slot 迁出流程先保存脏订单，再回收。
      if (ret != PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_SLOT_MOVED) {
        process_recycle_order_ticket(ctx, obj_ptr);
      }
      RPC_RETURN_CODE(ret);
    }

    atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
    slot_data_set_type* slot_data = nullptr;
    mutable_slot_data(ctx, obj_ptr->get_area_code(), obj_ptr->get_slot_id(), true, slot_group, slot_data);
    if (slot_data == nullptr) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_NOT_FOUND);
    }
    insert_or_update_into_slot(*slot_data, obj_ptr);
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

  output = std::move(obj_ptr);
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
    ret = finish_order_ticket_detail_load(ctx, key, obj_ptr, from_recycle_bin, ret);
    if (ret < 0) {
      if (ret != PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_SLOT_MOVED) {
        process_recycle_order_ticket(ctx, obj_ptr);
      }
      RPC_RETURN_CODE(ret);
    }

    atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
    slot_data_set_type* slot_data = nullptr;
    mutable_slot_data(ctx, obj_ptr->get_area_code(), obj_ptr->get_slot_id(), true, slot_group, slot_data);
    if (slot_data == nullptr) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_NOT_FOUND);
    }
    insert_or_update_into_slot(*slot_data, obj_ptr);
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

  output = std::move(obj_ptr);
  RPC_RETURN_CODE(ret);
}

int32_t global_order_manager::async_mutable_writeable_order_ticket(
    rpc::context& ctx, const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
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
    rpc::context& ctx, const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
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

  if (!obj_ptr->lockable(ctx)) {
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
  const auto* price_unit = &req.price_id_bound_info();
  std::unordered_set<int32_t> visited_slots;

  for (const auto& slot_id : req.slot_ids()) {
    if (slot_id <= 0) {
      rsp.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_AREA_CODE);
      continue;
    }
    if (slot_id > atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE || !visited_slots.insert(slot_id).second) {
      continue;
    }

    atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
    slot_data_set_type* slot_data = nullptr;
    mutable_slot_data(ctx, req.product_key().area_code(), slot_id, true, slot_group, slot_data);
    if (!slot_group || slot_data == nullptr || !is_slot_local_sales_slot_running(*slot_data)) {
      if (rsp.result_code() == 0) {
        rsp.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY);
      }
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
        ctx, *product_iter->second, *price_unit, req.check_fetch_lock(), true, nullptr,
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

  std::vector<const atfw::trade::SSTradeOrderPriceIdBoundUnit*> prices;
  prices.reserve(static_cast<size_t>(req.price_id_bound_infos_size()));
  for (const auto& price_unit : req.price_id_bound_infos()) {
    prices.push_back(&price_unit);
  }
  // 从后向前搜，增加匹配命中率
  std::sort(prices.begin(), prices.end(),
            [](const atfw::trade::SSTradeOrderPriceIdBoundUnit* l, const atfw::trade::SSTradeOrderPriceIdBoundUnit* r) {
              const auto& left = l->bound_min();
              const auto& right = r->bound_min();
              return std::make_pair(left.price(), left.trade_order_ticket_id()) >
                     std::make_pair(right.price(), right.trade_order_ticket_id());
            });

  int32_t order_type = static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder);
  const bool preorder =
      req.check_fetch_lock().lock_type() == static_cast<uint32_t>(trade_matchmaking::lock_type::preorder_purchase);
  std::unordered_set<int32_t> visited_slots;

  for (const auto& slot_id : req.slot_ids()) {
    if (slot_id <= 0) {
      rsp.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_AREA_CODE);
      continue;
    }
    if (slot_id > atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE || !visited_slots.insert(slot_id).second) {
      continue;
    }

    atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
    slot_data_set_type* slot_data = nullptr;
    mutable_slot_data(ctx, req.product_key().area_code(), slot_id, true, slot_group, slot_data);
    if (!slot_group || slot_data == nullptr || !is_slot_local_purchase_slot_running(*slot_data)) {
      if (rsp.result_code() == 0) {
        rsp.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY);
      }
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

    trade_order_ticket_price_index_key last_returned;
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
          // 按价格和订单 ID 倒序匹配，遇到已返回的边界就结束当前区间。
          ctx, *product_iter->second, *price_unit, req.check_fetch_lock(), true, nullptr,
          [&](const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
            if (!order_ticket_ptr || (preorder && order_ticket_ptr->get_meta().purchase_order().is_fixed())) {
              return true;
            }

            const auto index = order_ticket_ptr->get_stored_slot_price_index();
            if (last_returned.is_valid() && index >= last_returned) {
              return false;
            }

            if (count >= price_unit->count()) {
              rsp.set_has_more_data(true);
              return false;
            }

            order_ticket_ptr->dump_meta(ctx, *rsp.add_orders());
            last_returned = index;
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
  std::unordered_set<int64_t> locked_order_ids;

  for (const auto& lock_product : req.try_lock()) {
    if (!is_valid_area_code(lock_product.product_key().area_code())) {
      invalid_area_codes.insert(lock_product.product_key().area_code());
      continue;
    }
    auto* result_product = rsp.add_locked();
    if (nullptr == result_product) {
      FCTXLOGERROR(ctx, "malloc product {}:{}:{} failed", lock_product.product_key().area_code(),
                   lock_product.product_key().trade_market_id(), lock_product.product_key().trade_product_id());
      continue;
    }
    protobuf_copy_message(*result_product->mutable_product_key(), lock_product.product_key());
    result_product->set_order_type(lock_product.order_type());

    auto* type_index_ptr =
        get_global_type_index_set(global_index_, lock_product.product_key().area_code(), lock_product.order_type());
    if (type_index_ptr == nullptr) {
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

    std::vector<const atfw::trade::SSTradeOrderPriceIdBoundUnit*> prices;
    prices.reserve(static_cast<size_t>(lock_product.lock_unit_size()));
    for (const auto& price_unit : lock_product.lock_unit()) {
      prices.push_back(&price_unit);
    }

    const bool reverse_order = lock_product.reverse_order();
    std::sort(prices.begin(), prices.end(),
              [reverse_order](const atfw::trade::SSTradeOrderPriceIdBoundUnit* left,
                              const atfw::trade::SSTradeOrderPriceIdBoundUnit* right) {
                const auto left_bound =
                    std::make_pair(left->bound_min().price(), left->bound_min().trade_order_ticket_id());
                const auto right_bound =
                    std::make_pair(right->bound_min().price(), right->bound_min().trade_order_ticket_id());
                return reverse_order ? right_bound < left_bound : left_bound < right_bound;
              });

    trade_order_ticket_price_index_key last_returned;
    for (auto& lock_bound : prices) {
      auto* result_unit = result_product->add_lock_unit();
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

      const auto lock_order = [&](const order_ticket::ptr_type& order_ticket_ptr) {
        if (!order_ticket_ptr) {
          return true;
        }

        const auto index = order_ticket_ptr->get_stored_global_current_price_index();
        if (last_returned.is_valid() && (reverse_order ? index >= last_returned : index <= last_returned)) {
          return false;
        }

        // 同一请求可以包含多个商品条目，按请求去重。
        if (locked_order_ids.count(index.order_ticket_id) != 0) {
          return true;
        }

        if (result_unit->order_tickets_size() >= lock_bound->count()) {
          result_unit->set_has_more_data(true);
          return false;
        }

        const auto ret = order_ticket_ptr->fetch_lock(ctx, req.fetch_lock_data());
        if (ret < 0) {
          FWLOGWARNING("fetch_lock fail ret {} req {}", ret, req.DebugString());
          ++lock_failed_counter;
          return true;
        }

        ++lock_success_counter;
        order_ticket_ptr->dump_meta(ctx, *result_unit->add_order_tickets());
        last_returned = index;
        locked_order_ids.insert(index.order_ticket_id);
        return true;
      };
      if (reverse_order) {
        fetch_lock_foreach_backward(ctx, *iter_product->second, *lock_bound, req.fetch_lock_data(), true, nullptr,
                                    lock_order);
      } else {
        fetch_lock_foreach_forward(ctx, *iter_product->second, *lock_bound, req.fetch_lock_data(), true, nullptr,
                                   lock_order);
      }
    }
  }

  for (const auto& invalid_area_code : invalid_area_codes) {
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

  for (const auto& lock_product : req.unlock()) {
    if (!is_valid_area_code(lock_product.product_key().area_code())) {
      invalid_area_codes.insert(lock_product.product_key().area_code());
      continue;
    }
    auto* result_product = rsp.add_unlocked();
    if (nullptr == result_product) {
      FCTXLOGERROR(ctx, "malloc product {}:{}:{} failed", lock_product.product_key().area_code(),
                   lock_product.product_key().trade_market_id(), lock_product.product_key().trade_product_id());
      continue;
    }
    protobuf_copy_message(*result_product->mutable_product_key(), lock_product.product_key());

    for (const auto& order_ticket_id : lock_product.trade_order_ticket_id()) {
      auto iter_order_ticket = global_index_.id_index.find(order_ticket_id);
      if (iter_order_ticket == global_index_.id_index.end()) {
        continue;
      }
      if (!iter_order_ticket->second) {
        continue;
      }

      if (iter_order_ticket->second->fetch_unlock(ctx, req.check_lock_data())) {
        result_product->add_trade_order_ticket_id(order_ticket_id);

        ++unlock_success_counter;
      } else {
        ++unlock_failed_counter;
      }
    }
  }

  for (const auto& invalid_area_code : invalid_area_codes) {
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

  auto next_index_view_expire = ctx.logical_now();
  {
    auto expire_duration = tradesvr_order_get_service_cfg().index_view_cache_timeout();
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
  if (!is_finished) {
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
  if (!atfw::trade_api::has_supported_recommend_price_modes(query)) {
    return PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
  }

  // 空市场也要返回与每条查询对应的结果，以便调用方按序号关联。
  const int batch_result_offset = output.batch_recommend_score_result_size();
  for (const auto& batch_query : query.batch_recommend_score_rule()) {
    auto* batch_result = output.add_batch_recommend_score_result();
    batch_result->set_sequence(batch_query.sequence());
    if (batch_query.has_private_data()) {
      protobuf_copy_message(*batch_result->mutable_private_data(), batch_query.private_data());
    }
  }

  auto next_index_view_expire = ctx.logical_now();
  {
    auto expire_duration = tradesvr_order_get_service_cfg().index_view_cache_timeout();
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

  // 推荐分推荐（Batch）
  for (int batch_index = 0; batch_index < query.batch_recommend_score_rule_size(); ++batch_index) {
    auto* batch_result = output.mutable_batch_recommend_score_result(batch_result_offset + batch_index);
    const auto& rule = query.batch_recommend_score_rule(batch_index).rule();
    internal_algorithm_for_order_ticket_recommend_score::recommend_by_recommend_score(
        ctx, *this, query.area_code(), query.order_ticket_type(), query.trade_market_id(), *type_index_ptr,
        market_index_ptr->recommend_indexes[rule.filter_rule().price_mode()], rule, next_index_view_expire,
        *batch_result->mutable_result(), metrics_data);
  }

  // 新上架推荐
  if (query.has_publish_new_rule()) {
    internal_algorithm_for_order_ticket_recommend_score::recommend_by_publish_new(
        ctx, *this, market_index_ptr->recommend_indexes[query.publish_new_rule().filter_rule().price_mode()],
        query.trade_market_id(), query.publish_new_rule(), *output.mutable_publish_new_result(), metrics_data);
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
    get_top_sale_and_top_premium_product_by_last_calculate_cycle(ctx, query.area_code(), query.trade_market_id(),
                                                                 trade_market_product_best_selling_count, 0,
                                                                 &best_selling_set, nullptr);

    internal_algorithm_for_order_ticket_recommend_score::recommend_by_best_selling(
        ctx, best_selling_set, query.trade_market_id(), *type_index_ptr, query.best_selling_amount_rule(),
        *output.mutable_best_selling_amount_result());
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
    get_top_sale_and_top_premium_product_by_last_calculate_cycle(ctx, query.area_code(), query.trade_market_id(), 0,
                                                                 trade_market_product_price_increase_count, nullptr,
                                                                 &best_selling_set);
    internal_algorithm_for_order_ticket_recommend_score::recommend_by_best_selling(
        ctx, best_selling_set, query.trade_market_id(), *type_index_ptr, query.best_selling_price_increase_rule(),
        *output.mutable_best_selling_price_increase_result());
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
    rpc::context& ctx, const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
  if (!order_ticket_ptr) {
    return;
  }

  setup_order_ticket_timer_and_price_index(ctx, order_ticket_ptr, false);
}

std::shared_ptr<global_order_manager::metrics_product_time_histogram>
global_order_manager::mutable_product_time_histogram(
    const std::shared_ptr<global_order_manager::metrics_market_data>& metrics_data, int32_t /*market_id*/,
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
    // TODO(any): 统计模块稀有度读取
    ret->rarity = 0;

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
    const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
  if (!order_ticket_ptr) {
    return;
  }

  // 仅统计confirmation和expired
  if (order_ticket_ptr->get_state() != atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION &&
      order_ticket_ptr->get_state() != atfw::trade::EN_TRADE_ORDER_TICKET_STATE_EXPIRATION) {
    return;
  }

  // 仅统计同质化交易
  auto market_row = excel::get_ExcelTradeMarket_by_id(order_ticket_ptr->get_trade_market_id());
  if (market_row == nullptr) {
    return;
  }
  if (market_row->market_type() != PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS) {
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

  if (order_ticket_ptr->get_state() == atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION) {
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
    if (order_ticket_ptr->get_state() == atfw::trade::EN_TRADE_ORDER_TICKET_STATE_EXPIRATION) {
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
    const slot_data_set_type& slot_data, const atfw::trade::DTradeMarketProductKey& key,
    ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeMarketProductOnSaleDistribution>& out_stat_list,
    atfw::trade::trade_product_single_price_info* order_single_price_stat_ptr) {
  auto key_find = slot_data.local_slot_product_onsale_ticket_index.find(key);
  if (key_find == slot_data.local_slot_product_onsale_ticket_index.end()) {
    out_stat_list.Clear();
    return;
  }

  key_find->second.onsale.write_ranges(out_stat_list);

  // 商品单个价格信息（最低价等）
  do {
    if (order_single_price_stat_ptr == nullptr) {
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

void global_order_manager::fetch_product_by_index(rpc::context& ctx, const atfw::trade::SSTradeOrderProductLoadReq& req,
                                                  atfw::trade::SSTradeOrderProductLoadRsp& rsp) {
  for (const auto& order_key : req.product_order_key()) {
    const auto& key = order_key.product_key();
    int32_t slot_id = order_key.order_slot_id();
    int32_t ret = 0;
    do {
      atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
      slot_data_set_type* slot_data = nullptr;
      mutable_slot_data(ctx, key.area_code(), slot_id, false, slot_group, slot_data);
      if (!slot_group || (slot_data == nullptr)) {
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
      if (slot_data->local_slot_product_price_stat_index.find(key) ==
          slot_data->local_slot_product_price_stat_index.end()) {
        // 合法商品没有挂单或成交时也要返回当前周期的空快照，否则索引服无法建立首个周期。
        if (!excel::get_ExcelTradeCommodity_by_id_market_id(key.trade_product_id(), key.trade_market_id())) {
          break;
        }
        const auto current_cycle = get_current_product_standard_price_calculate_cycle_ts(key);
        if (current_cycle <= 0 || (order_key.cycle_id() != 0 && order_key.cycle_id() != current_cycle)) {
          break;
        }
      }

      auto* mute_order_info = rsp.add_product_detail();
      // 裁剪同步到client的统计数据（非相关不同步）
      save_product_stat_info(*slot_data, {order_key.order_type(), order_key.need_price_pool(), key}, *mute_order_info,
                             order_key.cycle_id());
    } while (false);

    if (ret != 0) {
      rsp.set_result_code(ret);
    }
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

  if (global_top_sale_product_info_.find(std::make_pair(req.area_code(), req.market_id())) ==
      global_top_sale_product_info_.end()) {
    rsp.set_has_ready(false);
    return 0;
  }

  rsp.set_has_ready(true);
  auto fetch_num = static_cast<uint32_t>(req.top_n() > 0 ? req.top_n() : 0);
  get_top_sale_and_top_premium_product_by_last_calculate_cycle(ctx, req.area_code(), req.market_id(), fetch_num, 0,
                                                               rsp.mutable_product_key(), nullptr);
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

  output = slot_data->find_indexed_ticket(key.trade_order_ticket_id(), &from_recycle_bin);
  // A failed detail load can leave an unreadable entry under the earlier request's order type.
  if (output && !output->is_readable() && output->get_order_type() != key.order_type() &&
      !output->is_io_task_running()) {
    output.reset();
  }
  if (output) {
    if (output->is_readable() && !output->check_cache(key)) {
      output.reset();
      return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_NOT_FOUND;
    }
    return 0;
  }

  from_recycle_bin = false;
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
    rpc::context& ctx, int32_t area_code, bool refresh_visit_time) {
  if (!is_valid_area_code(area_code)) {
    return nullptr;
  }

  auto iter = area_slots_.find(area_code);
  if (iter != area_slots_.end()) {
    if (iter->second) {
      if (refresh_visit_time) {
        iter->second->last_visit_time = ctx.logical_now();
      }

      return iter->second;
    }
  }

  atfw::util::memory::strong_rc_ptr<slot_data_group_type> ret =
      atfw::memory::object_allocator::make_strong_rc<slot_data_group_type>();
  if (!ret) {
    return ret;
  }

  ret->last_visit_time = ctx.logical_now();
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

order_ticket::ptr_type global_order_manager::slot_data_set_type::find_indexed_ticket(int64_t order_ticket_id,
                                                                                     bool* from_recycle_bin) const {
  if (from_recycle_bin != nullptr) {
    *from_recycle_bin = false;
  }
  const auto active = slot_order_ticket_id_index.find(order_ticket_id);
  if (active != slot_order_ticket_id_index.end() && active->second) {
    return active->second;
  }
  const auto recycled = slot_order_ticket_recycle_id_index.find(order_ticket_id);
  if (recycled == slot_order_ticket_recycle_id_index.end() || !recycled->second.second) {
    return {};
  }
  if (from_recycle_bin != nullptr) {
    *from_recycle_bin = true;
  }
  return recycled->second.second;
}

bool global_order_manager::slot_data_set_type::contains_ticket(const order_ticket::ptr_type& ticket) const {
  auto active = slot_order_ticket_id_index.find(ticket->get_order_ticket_id());
  if (active != slot_order_ticket_id_index.end()) {
    return active->second == ticket;
  }
  auto recycled = slot_order_ticket_recycle_id_index.find(ticket->get_order_ticket_id());
  return recycled != slot_order_ticket_recycle_id_index.end() && recycled->second.second == ticket;
}

bool global_order_manager::insert_or_update_into_slot(
    slot_data_set_type& slot_data, const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr) {
  if (!order_ticket_ptr) {
    return false;
  }

  atfw::trade_api::product_key_equal_type product_key_equal;
  auto id_iter = slot_data.slot_order_ticket_id_index.find(order_ticket_ptr->get_order_ticket_id());
  if (id_iter != slot_data.slot_order_ticket_id_index.end()) {
    if (id_iter->second == order_ticket_ptr) {
      if (product_key_equal(order_ticket_ptr->get_stored_slot_product_key(), order_ticket_ptr->get_product_key())) {
        return true;
      }
    } else if (id_iter->second) {
      FWLOGWARNING("slot {}:{} slot_order_ticket_id_index {} will replace old record {}", slot_data.area_code,
                   slot_data.slot_id, *order_ticket_ptr, *id_iter->second);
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
          tradesvr_order_get_service_cfg().order_ticket_recycle_close_interval().seconds();
    } else {
      order_ticket_recycle_cleanup_timeout =
          tradesvr_order_get_service_cfg().order_ticket_recycle_cleanup_timeout().seconds();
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
  // 迁入时，读库必须同时等到写保护和加载退避结束。
  auto consider_load = [&](const slot_data_order_type_db_data& data, bool running, gsl::string_view reason) {
    if (data.service_instance_id != local_server_id || running) {
      return;
    }
    auto next = std::max(now, data.writable_timepoint);
    if (data.db_data_version == 0) {
      next = std::max(next, slot_data.next_load_retry_timepoint);
    }
    if (!std::get<0>(tick_timepoint) || next < std::get<2>(tick_timepoint)) {
      tick_timepoint = return_type{true, reason, next};
    }
  };
  consider_load(slot_data.purchase_db_data, is_slot_local_purchase_slot_running(slot_data),
                "purchase slot move in and load");
  consider_load(slot_data.sales_db_data, is_slot_local_sales_slot_running(slot_data), "sales slot move in and load");
  consider_load(slot_data.auction_db_data, is_slot_local_auction_slot_running(slot_data),
                "auction slot move in and load");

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
      quick_offset = tradesvr_order_get_service_cfg().order_ticket_recycle_cleanup_timeout().seconds() -
                     tradesvr_order_get_service_cfg().order_ticket_recycle_stop_timeout().seconds();
    } else if (slot_data.slot_order_ticket_recycle_id_index.size() >
               tradesvr_order_get_service_cfg().order_ticket_recycle_quick_count()) {
      quick_offset = tradesvr_order_get_service_cfg().order_ticket_recycle_cleanup_timeout().seconds() -
                     tradesvr_order_get_service_cfg().order_ticket_recycle_quick_timeout().seconds();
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
  auto now = ctx.logical_now();

  // Writable protect
  if (slot_data.service_slot_version != slot_distribute_version_) {
    const auto& order_server_cfg = tradesvr_order_get_service_cfg();
    std::chrono::system_clock::duration slot_move_in_writable_protect =
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::seconds(order_server_cfg.slot_move_in_writable_protect().seconds()) +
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
  auto now = ctx.logical_now();
  auto now_sec = std::chrono::system_clock::to_time_t(now);

  bool is_purchase_writable = is_slot_local_purchase_slot_writable(slot_data);
  bool is_sales_writable = is_slot_local_sales_slot_writable(slot_data);
  bool is_auction_writable = is_slot_local_auction_slot_writable(slot_data);

  // 激活延迟生效的委托单
  const auto& order_server_cfg = tradesvr_order_get_service_cfg();
  size_t io_events_per_tick = io_events_per_tick_current_;
  bool is_task_system_busy = task_manager::me()->is_busy() || task_manager::me()->is_busy_warn();
  const size_t stats_slot_io_rpc_counter = stats_slot_io_rpc_counter_;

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
    if (now >= slot_data.next_save_timepoint) {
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
            now + random_duration(order_server_cfg.slot_save_db_stop_retry_interval_base(),
                                  order_server_cfg.slot_save_db_stop_retry_interval_random(), std::chrono::seconds{1});
      } else {
        slot_data.next_save_timepoint =
            now + random_duration(order_server_cfg.slot_save_db_interval(),
                                  order_server_cfg.slot_save_db_interval_random(), std::chrono::minutes{1});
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
  uint64_t quick_gc_count = 0;
  time_t quick_gc_timeout_offset = 0;
  if (closing_) {
    quick_gc_count = 0;
    quick_gc_timeout_offset = tradesvr_order_get_service_cfg().order_ticket_recycle_cleanup_timeout().seconds() -
                              tradesvr_order_get_service_cfg().order_ticket_recycle_stop_timeout().seconds();
  } else {
    quick_gc_count = tradesvr_order_get_service_cfg().order_ticket_recycle_quick_count();
    quick_gc_timeout_offset = tradesvr_order_get_service_cfg().order_ticket_recycle_cleanup_timeout().seconds() -
                              tradesvr_order_get_service_cfg().order_ticket_recycle_quick_timeout().seconds();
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
    if (id_iter != slot_data.slot_order_ticket_recycle_id_index.end() && id_iter->second.first == first_key) {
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
  auto now = ctx.logical_now();
  if (slot_data.next_leak_check_timepoint < now) {
    const auto& order_server_cfg = tradesvr_order_get_service_cfg();
    std::chrono::system_clock::duration slot_leak_check_interval =
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::seconds(order_server_cfg.slot_leak_check_interval().seconds()) +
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

    auto now_sec = std::chrono::system_clock::to_time_t(now);

    time_t quick_gc_timeout_offset = tradesvr_order_get_service_cfg().order_ticket_recycle_cleanup_timeout().seconds() -
                                     tradesvr_order_get_service_cfg().order_ticket_recycle_quick_timeout().seconds();
    uint64_t order_ticket_recycle_quick_count = tradesvr_order_get_service_cfg().order_ticket_recycle_quick_count();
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
  std::vector<rpc::db::table_trade_product_histogram::table_trade_product_histogram_list_message> out_table_list;

  global_order_manager::me()->global_metrics_increase_io_counter();
  auto deployment_environment = static_cast<std::string>(logic_config::me()->get_deployment_environment_name());

  int32_t res = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_product_histogram::get_all(
      ctx, deployment_environment, slot_data.area_code, key.trade_market_id(), key.trade_product_id(), out_table_list));

  bool is_sale_main_slot = global_order_manager::me()->check_product_is_in_sale_main_slot(key, slot_data);
  // 不存在则插入
  if ((res == 0 && out_table_list.empty()) || res == PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND ||
      res == PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND) {
    // 主slot 进行插入操作 从slot什么都不做
    rpc::shared_message<::PROJECT_NAMESPACE_ID::table_trade_product_histogram> db_table{ctx};
    if (is_sale_main_slot) {
      int64_t cur_cycle_ts = global_order_manager::me()->get_current_product_standard_price_calculate_cycle_ts(key);
      if (cur_cycle_ts < 0) {
        FWLOGERROR("get_current_product_standard_price_calculate_cycle_ts failed by product:{}:{}:{}", key.area_code(),
                   key.trade_market_id(), key.trade_product_id());
        RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_UNKNOWN);
      }

      db_table->set_deployment_environment(deployment_environment);
      db_table->set_area_code(slot_data.area_code);
      db_table->set_trade_market_id(key.trade_market_id());
      db_table->set_trade_product_id(key.trade_product_id());
      db_table->set_timestamp(cur_cycle_ts);
      auto* mute_blob = db_table->mutable_product_metric();
      protobuf_copy_message(*mute_blob->mutable_product_key(), key);

      mute_blob->mutable_statistics_of_cycle()->mutable_timestamp()->set_seconds(cur_cycle_ts);
      mute_blob->mutable_statistics_of_cycle()->set_version(1);
      global_order_manager::me()->global_metrics_increase_io_counter();
      res = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_product_histogram::add(ctx, std::move(db_table)));
      FWLOGDEBUG("product {}:{}:{} add record to db by cycle_ts:{}", key.area_code(), key.trade_market_id(),
                 key.trade_product_id(), cur_cycle_ts);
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

bool global_order_manager::is_current_price_load(const rpc::context& ctx,
                                                 const atfw::trade::DTradeStandardPriceKey& price_key) const {
  const auto pending = pending_db_load_price_key_.find(price_key);
  return pending != pending_db_load_price_key_.end() && pending->second == ctx.get_task_context().task_id;
}

rpc::result_code_type global_order_manager::load_trade_market_calculate_pool_standard_price_db(
    rpc::context& ctx, const atfw::trade::DTradeStandardPriceKey& price_key) {
  FWLOGDEBUG("load_trade_market_calculate_pool_standard_price_db by price_key:{}:{}:{}", price_key.area_code(),
             price_key.price_pool_id(), price_key.trade_product_id());
  std::vector<rpc::db::table_trade_product_price_pool::table_trade_product_price_pool_list_message> out_table_list;

  global_order_manager::me()->global_metrics_increase_io_counter();
  auto deployment_environment = static_cast<std::string>(logic_config::me()->get_deployment_environment_name());
  int32_t res = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_product_price_pool::get_all(
      ctx, deployment_environment, price_key.area_code(), price_key.price_pool_id(), price_key.trade_product_id(),
      out_table_list));

  // 读库期间同一个键可能先被移除再重新启用，旧任务不能写回新一轮加载。
  if (!is_current_price_load(ctx, price_key)) {
    RPC_RETURN_CODE(0);
  }

  if (res != 0) {
    if (res != PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND && res != PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND) {
      if (res == PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT || res == PROJECT_NAMESPACE_ID::EN_ERR_TIMEOUT) {
        global_order_manager::me()->add_io_event_busy();
      }

      FWLOGERROR("trade market pool standard_price db by price_key:{}:{}:{} load from db failed, result: {}({})",
                 price_key.area_code(), price_key.price_pool_id(), price_key.trade_product_id(), res,
                 protobuf_mini_dumper_get_error_msg(res));
      RPC_RETURN_CODE(res);
    }
  }

  // 读取期间可能已收到价格服推送，按周期和版本合并，避免较旧的数据库快照覆盖新价。
  for (const auto& record : out_table_list) {
    if (!record.message) {
      continue;
    }
    const auto& blob_data = (*record.message)->product_metric_blob_data();
    if (!try_update_calculate_pool_price_info(blob_data.price_key(), blob_data.product_standard_price_summary(),
                                              false)) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_MALLOC);
    }
    const auto& standard_price_info = blob_data.product_standard_price_summary().total_standard_price();
    FWLOGDEBUG("---load from db by price_key:{}:{}:{} cycle_idx:{} standard_price:{}", price_key.area_code(),
               price_key.price_pool_id(), price_key.trade_product_id(), standard_price_info.timestamp().seconds(),
               standard_price_info.standard_price());
  }

  construction_trade_pool_standard_price_info(price_key);
  RPC_RETURN_CODE(0);
}

int32_t global_order_manager::load_trade_market_calculate_pool_standard_price_db_by_pool_id(int32_t area_code,
                                                                                            int32_t calculate_pool_id) {
  FWLOGINFO("load_trade_market_calculate_pool_standard_price_db_by_pool_id by area_code:{} calculate_pool_id:{}",
            area_code, calculate_pool_id);

  const auto* sharing_market_product_map =
      excel::get_trade_product_sharing_makert_by_calculate_pool_id(calculate_pool_id);
  if (sharing_market_product_map == nullptr) {
    FWLOGERROR("excel::get_trade_product_sharing_makert_by_calculate_pool_id failed by calculate_pool_id:{}",
               calculate_pool_id);
    return PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
  }

  for (const auto& sharing_product_pair : *sharing_market_product_map) {
    int32_t product_id = sharing_product_pair.first;
    atfw::trade::DTradeStandardPriceKey price_key;
    price_key.set_area_code(area_code);
    price_key.set_price_pool_id(calculate_pool_id);
    price_key.set_trade_product_id(product_id);
    if (!pending_db_load_price_key_.emplace(price_key, 0).second) {
      continue;
    }
    pending_timer_actions_.emplace_back([price_key](rpc::context& child_ctx) {
      global_order_manager::me()->async_load_trade_market_calculate_pool_standard_price_db(child_ctx, price_key);
    });
  }

  return 0;
}

void global_order_manager::async_load_trade_market_calculate_pool_standard_price_db(
    rpc::context& ctx, const atfw::trade::DTradeStandardPriceKey& price_key) {
  // 重复的定时回调不能再投递任务，投递失败会把正在读库的任务误标为待重试。
  const auto current = pending_db_load_price_key_.find(price_key);
  if (current == pending_db_load_price_key_.end() || current->second != 0) {
    return;
  }
  auto pool_product_load_ret = rpc::async_invoke(
      ctx, "global_order_manager::load_trade_market_calculate_pool_standard_price_db",
      [price_key](rpc::context& child_ctx) -> rpc::result_code_type {
        auto& manager = *global_order_manager::me();
        auto pending = manager.pending_db_load_price_key_.find(price_key);
        if (pending == manager.pending_db_load_price_key_.end() || pending->second != 0) {
          RPC_RETURN_CODE(0);
        }
        pending->second = child_ctx.get_task_context().task_id;
        int32_t res =
            RPC_AWAIT_CODE_RESULT(manager.load_trade_market_calculate_pool_standard_price_db(child_ctx, price_key));
        if (!manager.is_current_price_load(child_ctx, price_key)) {
          RPC_RETURN_CODE(res);
        }
        if (res == 0) {
          manager.append_finished_db_load_price_key_set(price_key);
        } else {
          manager.append_failed_db_load_price_key_set(price_key);
        }
        RPC_RETURN_CODE(res);
      });
  if (pool_product_load_ret.is_error()) {
    append_failed_db_load_price_key_set(price_key);
  }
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
    auto pending = pending_db_load_price_key_.find(price_key);
    if (pending == pending_db_load_price_key_.end()) {
      continue;
    }
    pending->second = 0;
    pending_timer_actions_.emplace_back([price_key](rpc::context& child_ctx) {
      global_order_manager::me()->async_load_trade_market_calculate_pool_standard_price_db(child_ctx, price_key);
    });
  }
  failed_db_load_price_key_.clear();
}

void global_order_manager::process_slot_load(rpc::context& ctx,
                                             const atfw::util::memory::strong_rc_ptr<slot_data_group_type>& lifetime,
                                             slot_data_set_type& slot_data, bool load_purchase, bool load_sales,
                                             bool load_auction) {
  FWLOGINFO("slot {}:{}({}) start to load. purchase: {}, sales: {}, auction: {}", slot_data.area_code,
            slot_data.slot_id, reinterpret_cast<const void*>(&slot_data), load_purchase ? "yes" : "no",
            load_sales ? "yes" : "no", load_auction ? "yes" : "no");

  reset_slot_load_retry_timeout(slot_data);

  auto task_timeout = protobuf_to_system_clock(tradesvr_order_get_service_cfg().slot_io_task_timeout());
  if (task_timeout < std::chrono::seconds{1}) {
    task_timeout = std::chrono::seconds{16};
  }

  slot_data_set_type* slot_ptr = &slot_data;
  auto invoke_result = rpc::async_invoke(
      ctx, "global_order_manager.process_slot_load",
      [lifetime, load_purchase, load_sales, load_auction, slot_ptr](rpc::context& child_ctx) -> rpc::result_code_type {
        rpc::result_code_type::value_type ret = 0;

        {
          auto reset_task = gsl::finally([&] {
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
            //   RPC_AWAIT_IGNORE_VOID(load_all_product_standard_price_by_sales_slot(child_ctx, *slot_ptr));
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
            const auto& order_server_cfg = tradesvr_order_get_service_cfg();

            if (global_order_manager::me()->closing_) {
              slot_ptr->next_save_timepoint =
                  child_ctx.logical_now() + random_duration(order_server_cfg.slot_save_db_stop_retry_interval_base(),
                                                            order_server_cfg.slot_save_db_stop_retry_interval_random(),
                                                            std::chrono::seconds{1});
            } else {
              slot_ptr->next_save_timepoint =
                  child_ctx.logical_now() + random_duration(order_server_cfg.slot_save_db_interval(),
                                                            order_server_cfg.slot_save_db_interval_random(),
                                                            std::chrono::minutes{1});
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
    const auto& order_server_cfg = tradesvr_order_get_service_cfg();

    if (load_purchase) {
      slot_data.purchase_db_data.writable_timepoint =
          ctx.logical_now() + random_duration(order_server_cfg.slot_move_in_writable_protect_quick_retry_base(),
                                              order_server_cfg.slot_move_in_writable_protect_quick_retry_random(),
                                              std::chrono::seconds{10});
    }
    if (load_sales) {
      slot_data.sales_db_data.writable_timepoint =
          ctx.logical_now() + random_duration(order_server_cfg.slot_move_in_writable_protect_quick_retry_base(),
                                              order_server_cfg.slot_move_in_writable_protect_quick_retry_random(),
                                              std::chrono::seconds{10});
    }
    if (load_auction) {
      slot_data.auction_db_data.writable_timepoint =
          ctx.logical_now() + random_duration(order_server_cfg.slot_move_in_writable_protect_quick_retry_base(),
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
  const auto order_type_data = get_slot_order_type_db_data(slot_data, order_type);
  const auto order_type_log_str = order_type_data.first;
  auto* db_data_ptr = order_type_data.second;
  if (nullptr == db_data_ptr) {
    FWLOGERROR("slot {}:{} wrong order_type {}", slot_data.area_code, slot_data.slot_id, order_type);
    RPC_RETURN_CODE(0);
  }

  uint64_t db_record_version = 0;
  auto deployment_environment = static_cast<std::string>(logic_config::me()->get_deployment_environment_name());

  if (!db_data_ptr->current_loading_slot_slices) {
    db_data_ptr->current_loading_slot_slices =
        atfw::memory::object_allocator::make_strong_rc<slot_data_order_type_db_slice_set>();
    for (const auto& entry : slot_data.slot_order_ticket_id_index) {
      if (entry.second && entry.second->get_order_type() == order_type) {
        db_data_ptr->current_loading_slot_slices->previous_orders.emplace(entry.first, entry.second);
      }
    }
    for (const auto& entry : slot_data.slot_order_ticket_recycle_id_index) {
      const auto& ticket = entry.second.second;
      if (ticket && ticket->get_order_type() == order_type && !ticket->is_final_finished()) {
        db_data_ptr->current_loading_slot_slices->previous_orders.emplace(entry.first, ticket);
      }
    }
  }
  const auto loading = db_data_ptr->current_loading_slot_slices;
  // 从第 0 片顺序读取，到末片或第一个不存在的续片时结束。
  bool more_slice = true;
  int32_t res = 0;
  while (more_slice) {
    if (slot_data.manager != nullptr) {
      slot_data.manager->global_metrics_increase_io_counter();
    }

    using slot_table = PROJECT_NAMESPACE_ID::table_trade_order_ticket_slot;
    rpc::db::table_trade_order_ticket_slot::table_trade_order_ticket_slot_map_key map_key;
    map_key.slice_index = db_data_ptr->current_loading_slice_index;
    std::vector<atfw::util::memory::strong_rc_ptr<rpc::shared_message<slot_table>>> records;
    res = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_slot::get_by_map_key(
        ctx, deployment_environment, slot_data.area_code, order_type, slot_data.slot_id, {&map_key, 1}, records,
        db_record_version));
    rpc::shared_message<slot_table> db_table{ctx};
    if (loading != db_data_ptr->current_loading_slot_slices) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_DB_OLD_VERSION);
    }
    if (map_key.slice_index != 0 && res == 0 && db_record_version != db_data_ptr->current_loading_data_version) {
      process_slot_order_type_db_data_cleanup(*db_data_ptr, true, false, false);
      res = PROJECT_NAMESPACE_ID::err::EN_DB_OLD_VERSION;
    }
    if (res == 0 && !records.empty()) {
      db_table = *records.front();
    } else if ((res == 0 && records.empty()) || res == PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND ||
               res == PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND) {
      if (map_key.slice_index != 0) {
        res = 0;
        break;
      }

      db_table->set_deployment_environment(deployment_environment);
      db_table->set_area_code(slot_data.area_code);
      db_table->set_order_type(order_type);
      db_table->set_slot_id(slot_data.slot_id);
      db_table->set_slice_index(db_data_ptr->current_loading_slice_index);
      db_table->mutable_order_meta()->Clear();

      if (slot_data.manager != nullptr) {
        slot_data.manager->global_metrics_increase_io_counter();
      }

      res = RPC_AWAIT_CODE_RESULT(
          rpc::db::table_trade_order_ticket_slot::replace_by_map_key(ctx, {&db_table, 1}, db_record_version));
      if (loading != db_data_ptr->current_loading_slot_slices) {
        RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_DB_OLD_VERSION);
      }
    }
    if (res < 0) {
      if (res == PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT || res == PROJECT_NAMESPACE_ID::EN_ERR_TIMEOUT) {
        slot_data.manager->add_io_event_busy();
      }

      FWLOGERROR("slot {}:{}({}) load {} from db failed, slice index: {}, result: {}({})", slot_data.area_code,
                 slot_data.slot_id, reinterpret_cast<const void*>(&slot_data), order_type_log_str, map_key.slice_index,
                 res, protobuf_mini_dumper_get_error_msg(res));

      // 启动失败则等一会儿再重试
      const auto& order_server_cfg = tradesvr_order_get_service_cfg();
      std::chrono::system_clock::duration slot_move_in_writable_protect_retry =
          std::chrono::duration_cast<std::chrono::system_clock::duration>(
              std::chrono::seconds(order_server_cfg.slot_move_in_writable_protect_retry().seconds()) +
              std::chrono::nanoseconds{order_server_cfg.slot_move_in_writable_protect_retry().nanos()});
      if (slot_move_in_writable_protect_retry < std::chrono::seconds{1}) {
        slot_move_in_writable_protect_retry =
            std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds{30});
      }
      db_data_ptr->writable_timepoint = ctx.logical_now() + slot_move_in_writable_protect_retry;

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
      more_slice = db_table->order_meta().more_meta_slice();

      if (db_data_ptr->current_loading_slice_index == 0) {
        db_data_ptr->current_loading_data_version = db_record_version;
      }
      if (more_slice) {
        ++db_data_ptr->current_loading_slice_index;
      }
      FWLOGINFO("slot {}:{}({}) load slice {} of {} from db success, order count: {}, version: {}, dirty version: {}",
                slot_data.area_code, slot_data.slot_id, reinterpret_cast<const void*>(&slot_data),
                db_table->slice_index(), order_type_log_str, db_table->order_meta().meta_size(), db_record_version,
                db_data_ptr->db_dirty_version);

      loading->data_slice.emplace_back(*db_table);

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
  const size_t slice_count = loading->data_slice.size();
  for (auto& db_table : loading->data_slice) {
    auto& blob_data = *db_table.mutable_order_meta();
    slot_data.slot_order_ticket_id_index.reserve(static_cast<size_t>(blob_data.meta_size()));
    for (auto& order_ticket_meta : *blob_data.mutable_meta()) {
      loading->previous_orders.erase(order_ticket_meta.trade_order_ticket_id());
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

    for (auto& stat_data : *blob_data.mutable_product_statistics_process()) {
      // 价格桶由各分片恢复的挂单重建，周期统计不再持有一份无法随撤单更新的快照。
      stat_data.mutable_statistics_of_cycle()->clear_order_price();
      auto& stat_info = slot_data.local_slot_product_price_stat_index[stat_data.product_key()];
      protobuf_copy_message(stat_info, stat_data.statistics_of_cycle());
      // 确保即使slot迁移 version总保持最新 防止version回退
      stat_info.set_version(std::max(stat_info.version(), (atfw::util::time::time_utility::get_sys_now() * 1000000) +
                                                              atfw::util::time::time_utility::get_now_usec()));
    }
  }

  // 只移除本次加载开始时已有、且仍是同一实例的订单。
  for (const auto& previous : loading->previous_orders) {
    auto current = slot_data.slot_order_ticket_id_index.find(previous.first);
    if (current != slot_data.slot_order_ticket_id_index.end() && current->second == previous.second &&
        previous.second) {
      slot_data.manager->process_recycle_order_ticket(ctx, previous.second, true);
    } else {
      auto recycled = slot_data.slot_order_ticket_recycle_id_index.find(previous.first);
      if (recycled != slot_data.slot_order_ticket_recycle_id_index.end() &&
          recycled->second.second == previous.second) {
        slot_data.slot_order_ticket_recycle_timeout_index.erase(recycled->second.first);
        slot_data.slot_order_ticket_recycle_id_index.erase(recycled);
      }
    }
    slot_data.manager->pending_refresh_index_orders_.erase(previous.second.get());
  }
  if (!loading->previous_orders.empty()) {
    slot_data.slot_order_ticket_force_process_timer.remove_if(
        [&slot_data](const order_ticket::ptr_type& ticket) { return !ticket || !slot_data.contains_ticket(ticket); });
  }
  slot_data.db_operation_continue_error_count = 0;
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

void global_order_manager::reset_slot_load_retry_timeout(slot_data_set_type& slot_data) {
  const auto& order_server_cfg = tradesvr_order_get_service_cfg();
  std::chrono::system_clock::duration slot_load_db_retry_interval_unit =
      random_duration(order_server_cfg.slot_load_db_retry_interval_unit(),
                      order_server_cfg.slot_load_db_retry_interval_random(), std::chrono::seconds{1});
  std::chrono::system_clock::duration slot_load_db_retry_interval_max =
      std::chrono::duration_cast<std::chrono::system_clock::duration>(
          std::chrono::seconds(order_server_cfg.slot_load_db_retry_interval_max().seconds()) +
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

  const auto& order_server_cfg = tradesvr_order_get_service_cfg();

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
static void process_slot_save_append_db_table(
    std::list<PROJECT_NAMESPACE_ID::table_trade_order_ticket_slot>& data_slice, int32_t area_code, int32_t slot_id,
    int32_t order_type, int32_t slice_index, bool more_slice,
    PROJECT_NAMESPACE_ID::table_trade_order_ticket_slot& db_table) {
  db_table.set_deployment_environment(static_cast<std::string>(logic_config::me()->get_deployment_environment_name()));
  db_table.set_area_code(area_code);
  db_table.set_order_type(order_type);
  db_table.set_slot_id(slot_id);
  db_table.set_slice_index(slice_index);

  auto* blob_data = db_table.mutable_order_meta();
  if (nullptr != blob_data) {
    blob_data->set_more_meta_slice(more_slice);
  }

  data_slice.emplace_back();
  (*data_slice.rbegin()).Swap(&db_table);

  blob_data = db_table.mutable_order_meta();
  if (nullptr != blob_data) {
    blob_data->set_more_meta_slice(false);
    blob_data->clear_meta();
    // blob_data->clear_product_auction_stats_process();
    blob_data->clear_product_statistics_process();
  }
}
}  // namespace

rpc::result_code_type global_order_manager::process_slot_save_by_type_internal(rpc::context& ctx,
                                                                               slot_data_set_type& slot_data,
                                                                               int32_t order_type) {
  // 多种类型订单，统一在一个函数内处理，逻辑相同，仅Type不同
  const auto order_type_data = get_slot_order_type_db_data(slot_data, order_type);
  const auto order_type_log_str = order_type_data.first;
  auto* db_data_ptr = order_type_data.second;
  if (nullptr == db_data_ptr) {
    FWLOGERROR("slot {}:{} wrong order_type {}", slot_data.area_code, slot_data.slot_id, order_type);
    RPC_RETURN_CODE(0);
  }
  int32_t order_ticket_max_count_per_slot = tradesvr_order_get_service_cfg().order_ticket_max_count_per_slot();
  if (order_ticket_max_count_per_slot <= 1) {
    order_ticket_max_count_per_slot = 10000;
  }

  if (!db_data_ptr->current_saving_slot_slices) {
    db_data_ptr->current_saving_slot_slices =
        atfw::memory::object_allocator::make_strong_rc<slot_data_order_type_db_slice_set>();
  }
  // 如果前一次保存未完成，这里要继续之前的保存。否则才是新创建一批保存
  if (db_data_ptr->current_saving_slot_slices->data_slice.empty()) {
    db_data_ptr->current_saving_meta_size = 0;
    db_data_ptr->current_saving_dirty_version = db_data_ptr->db_dirty_version;

    PROJECT_NAMESPACE_ID::table_trade_order_ticket_slot db_table;
    // 一个分片存不下可以扩展为多分片存储
    // 第一个分片用于存储商品统计数据
    int32_t current_slice_index = 0;
    {
      auto* blob_data = db_table.mutable_order_meta();
      // stat info
      int ret = process_slot_save_product_sale_stat(ctx, slot_data, *blob_data->mutable_product_statistics_process());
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
    // 冷启动时，已恢复的销售单可能还在等待详情。仅在本次存档中补齐这些订单，
    // 不把尚未进入交易索引的订单发布到实时统计。
    product_key_map_type<order_onsale_price_statistics> pending;
    auto dump_ticket = [&](order_ticket& ticket, bool moving_out) {
      auto* blob_data = db_table.mutable_order_meta();
      if (blob_data->meta_size() >= order_ticket_max_count_per_slot) {
        process_slot_save_append_db_table(db_data_ptr->current_saving_slot_slices->data_slice, slot_data.area_code,
                                          slot_data.slot_id, order_type, current_slice_index, true, db_table);
        ++current_slice_index;
        blob_data = db_table.mutable_order_meta();
      }
      ticket.dump_meta(ctx, *blob_data->add_meta());
      ++db_data_ptr->current_saving_meta_size;

      if (!ticket.is_sales_order() || !ticket.is_trading() ||
          (!moving_out && ticket.is_writeable() && ticket.get_stored_global_current_price_index().is_valid())) {
        return;
      }
      const auto quote = ticket.get_onsale_price();
      if (quote.first <= 0 || quote.second <= 0) {
        return;
      }
      const auto& key = ticket.get_product_key();
      auto live = slot_data.local_slot_product_onsale_ticket_index.find(key);
      if (live != slot_data.local_slot_product_onsale_ticket_index.end() &&
          live->second.onsale.has_ticket(ticket.get_order_ticket_id())) {
        return;
      }
      const auto bounds = slot_data.manager->lookup_onsale_price_range(key.trade_market_id(), quote.first);
      if (bounds.low > 0) {
        pending[key].update_ticket([bounds](int64_t) { return bounds; }, ticket.get_order_ticket_id(), quote.first,
                                   quote.second);
      }
    };

    // Dump订单
    do {
      const order_ticket_id_map_type* dumped_set = nullptr;
      auto iter = slot_data.slot_order_ticket_type_id_index.find(order_type);
      if (iter != slot_data.slot_order_ticket_type_id_index.end()) {
        dumped_set = &iter->second.id_index;
      }

      if (dumped_set != nullptr) {
        for (const auto& order_ticket_inst : *dumped_set) {
          if (!order_ticket_inst.second) {
            continue;
          }

          if (!order_ticket_inst.second->is_readable()) {
            continue;
          }

          dump_ticket(*order_ticket_inst.second, false);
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

        dump_ticket(*order_ticket_inst.second, true);
      }
    } while (false);

    if (current_slice_index == 0 || db_table.order_meta().meta_size() > 0) {
      process_slot_save_append_db_table(db_data_ptr->current_saving_slot_slices->data_slice, slot_data.area_code,
                                        slot_data.slot_id, order_type, current_slice_index, false, db_table);
    }

    if (!pending.empty()) {
      auto* first = db_data_ptr->current_saving_slot_slices->data_slice.front().mutable_order_meta();
      for (auto& metric : *first->mutable_product_statistics_process()) {
        auto it = pending.find(metric.product_key());
        if (it == pending.end()) {
          continue;
        }
        atfw::trade::trade_product_order_price_statistics_info extra;
        it->second.write_ranges(*extra.mutable_price_ranges());
        order_onsale_price_statistics::merge_snapshot(
            slot_data.manager->get_onsale_price_rules(metric.product_key().trade_market_id()), extra,
            *metric.mutable_statistics_of_cycle()->mutable_order_price());
        pending.erase(it);
      }
      for (const auto& entry : pending) {
        auto* metric = first->add_product_statistics_process();
        protobuf_copy_message(*metric->mutable_product_key(), entry.first);
        entry.second.write_ranges(
            *metric->mutable_statistics_of_cycle()->mutable_order_price()->mutable_price_ranges());
      }
    }
  }

  const auto saving = db_data_ptr->current_saving_slot_slices;
  const size_t slice_count = saving ? saving->data_slice.size() : 0;
  while (saving && !saving->data_slice.empty()) {
    auto slice =
        rpc::clone_shared_message<PROJECT_NAMESPACE_ID::table_trade_order_ticket_slot>(ctx, saving->data_slice.front());
    if (slot_data.manager != nullptr) {
      slot_data.manager->global_metrics_increase_io_counter();
    }
    uint64_t version = db_data_ptr->db_data_version;
    auto meta_size = slice->order_meta().meta_size();
    auto res =
        RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_slot::replace_by_map_key(ctx, {&slice, 1}, version));
    if (saving != db_data_ptr->current_saving_slot_slices) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_DB_OLD_VERSION);
    }
    if (res < 0) {
      FCTXLOGERROR(ctx, "slot {}:{} save {} slice {} failed: {}({})", slot_data.area_code, slot_data.slot_id,
                   order_type_log_str, slice->slice_index(), res, protobuf_mini_dumper_get_error_msg(res));
      if (res == PROJECT_NAMESPACE_ID::err::EN_DB_OLD_VERSION) {
        db_data_ptr->db_data_version = 0;
        process_slot_order_type_db_data_cleanup(*db_data_ptr, false, true, false);
      }
      ++slot_data.db_operation_continue_error_count;
      RPC_RETURN_CODE(res);
    }
    db_data_ptr->db_data_version = version;
    saving->data_slice.pop_front();

    FWLOGINFO("slot {}:{}({}) save slice {} of {} to db success, order count: {}, version: {}, dirty version: {}",
              slot_data.area_code, slot_data.slot_id, reinterpret_cast<const void*>(&slot_data), slice->slice_index(),
              order_type_log_str, meta_size, version, db_data_ptr->current_saving_dirty_version);
  }

  slot_data.db_operation_continue_error_count = 0;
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
    auto* mute_product_stat = out_list.Add();
    auto* mute_stat_detail = mute_product_stat->mutable_statistics_of_cycle();

    protobuf_copy_message(*mute_product_stat->mutable_product_key(), pair.first);
    protobuf_copy_message(*mute_stat_detail, pair.second);
    auto live = slot_data.local_slot_product_onsale_ticket_index.find(pair.first);
    if (live != slot_data.local_slot_product_onsale_ticket_index.end() && !live->second.onsale.ranges().empty()) {
      live->second.onsale.write_ranges(*mute_stat_detail->mutable_order_price()->mutable_price_ranges());
    }
  }

  return 0;
}

// The caller's slot group stays owned through the returned coroutine.
rpc::result_code_type global_order_manager::process_slot_save_purchase(
    // NOLINTNEXTLINE(performance-unnecessary-value-param)
    rpc::context& ctx, atfw::util::memory::strong_rc_ptr<slot_data_group_type>, slot_data_set_type& slot_data) {
  return global_order_manager::me()->process_slot_save_internal(ctx, slot_data,
                                                                atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder);
}

// The caller's slot group stays owned through the returned coroutine.
rpc::result_code_type global_order_manager::process_slot_save_sales(
    // NOLINTNEXTLINE(performance-unnecessary-value-param)
    rpc::context& ctx, atfw::util::memory::strong_rc_ptr<slot_data_group_type>, slot_data_set_type& slot_data) {
  return global_order_manager::me()->process_slot_save_internal(ctx, slot_data,
                                                                atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
}

// The caller's slot group stays owned through the returned coroutine.
rpc::result_code_type global_order_manager::process_slot_save_auction(
    // NOLINTNEXTLINE(performance-unnecessary-value-param)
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
  //! FIXME(owent): 临时触发更新商品缓存，后面要改成index服务来心跳确认
  for (const auto& market_group_cfg : excel::get_ExcelTradeCommodity_all_of_market_id()) {
    if (market_group_cfg.second->empty()) {
      continue;
    }

    bool market_order_type_checked = false;

    for (const auto& commodify_cfg : *market_group_cfg.second) {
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

void global_order_manager::on_slot_order_type_move_out(rpc::context& ctx, slot_data_set_type& slot_data,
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
  auto now = ctx.logical_now();
  if (slot_data.move_out_save_timepoint <= now) {
    reset_slot_move_out_save_timepoint(slot_data, closing_);

    const auto& order_server_cfg = tradesvr_order_get_service_cfg();
    if (closing_) {
      if (slot_data.next_save_retry_timepoint >=
          now + protobuf_to_system_clock(order_server_cfg.slot_save_db_stop_retry_interval_base()) +
              protobuf_to_system_clock(order_server_cfg.slot_save_db_stop_retry_interval_random())) {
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
  auto* db_data_ptr = get_slot_order_type_db_data(slot_data, order_type).second;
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

  // 个别订单可能只剩主 ID 索引。先走正常移除流程，同时清理全局价格索引和挂单统计。
  if (!slot_data.slot_order_ticket_id_index.empty()) {
    auto ctx = rpc::context::create_without_task();
    const auto remaining = slot_data.slot_order_ticket_id_index;
    for (const auto& entry : remaining) {
      if (entry.second) {
        process_recycle_order_ticket(ctx, entry.second, true);
        pending_refresh_index_orders_.erase(entry.second.get());
      } else {
        slot_data.slot_order_ticket_id_index.erase(entry.first);
      }
    }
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
  // 清理基准价统计缓存数据
  slot_data.local_slot_product_price_stat_index.clear();
  slot_data.local_slot_product_onsale_ticket_index.clear();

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
  }

  if (clear_load) {
    order_type_db_data.current_loading_slice_index = 0;
    order_type_db_data.current_loading_data_version = 0;
    order_type_db_data.current_loading_slot_slices.reset();
  }
}

void global_order_manager::reset_slot_save_retry_timeout(slot_data_set_type& slot_data, bool closing_mode) {
  const auto& order_server_cfg = tradesvr_order_get_service_cfg();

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
          std::chrono::seconds(order_server_cfg.slot_save_db_retry_interval_max().seconds()) +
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
                                             const atfw::util::memory::strong_rc_ptr<slot_data_group_type>& lifetime,
                                             slot_data_set_type& slot_data, bool save_purchase, bool save_sales,
                                             bool save_auction) {
  FWLOGINFO("slot {}:{}({}) start to save. purchase: {}, sales: {}, auction: {}", slot_data.area_code,
            slot_data.slot_id, reinterpret_cast<const void*>(&slot_data), save_purchase ? "yes" : "no",
            save_sales ? "yes" : "no", save_auction ? "yes" : "no");

  const auto& order_server_cfg = tradesvr_order_get_service_cfg();

  auto task_timeout = protobuf_to_system_clock(order_server_cfg.slot_io_task_timeout());
  if (task_timeout < std::chrono::seconds{1}) {
    task_timeout = std::chrono::seconds{16};
  }

  slot_data_set_type* slot_ptr = &slot_data;
  auto invoke_result = rpc::async_invoke(
      ctx, "global_order_manager.process_slot_save",
      [lifetime, save_purchase, save_sales, save_auction, slot_ptr](rpc::context& child_ctx) -> rpc::result_code_type {
        rpc::result_code_type::value_type ret = 0;

        {
          auto reset_task = gsl::finally([&] {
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
    if (*invoke_result.get_error() == PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SLOT_MOVE_OUT_SAVE_WAIT) {
      slot_data.move_out_save_timepoint = ctx.logical_now() + std::chrono::seconds{1};
    } else {
      FWLOGERROR("slot {}:{}({}) start save to DB failed, res: {}({})", slot_data.area_code, slot_data.slot_id,
                 reinterpret_cast<const void*>(&slot_data), *invoke_result.get_error(),
                 protobuf_mini_dumper_get_error_msg(*invoke_result.get_error()));

      if (closing_) {
        slot_data.next_save_timepoint =
            ctx.logical_now() + random_duration(order_server_cfg.slot_save_db_stop_retry_interval_base(),
                                                order_server_cfg.slot_save_db_stop_retry_interval_random(),
                                                std::chrono::milliseconds{200});
        slot_data.next_save_retry_timepoint =
            ctx.logical_now() + random_duration(order_server_cfg.slot_save_db_stop_retry_interval_base(),
                                                order_server_cfg.slot_save_db_stop_retry_interval_random(),
                                                std::chrono::milliseconds{200});
      } else {
        slot_data.next_save_timepoint =
            ctx.logical_now() + random_duration(order_server_cfg.slot_save_db_quick_retry_save_interval(),
                                                order_server_cfg.slot_save_db_quick_retry_save_interval_random(),
                                                std::chrono::minutes{1});

        slot_data.next_save_retry_timepoint =
            ctx.logical_now() + random_duration(order_server_cfg.slot_save_db_quick_retry_interval_base(),
                                                order_server_cfg.slot_save_db_quick_retry_interval_random(),
                                                std::chrono::seconds{4});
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
  if (!slot_group || (slot_data == nullptr)) {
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
  const auto* db_data_ptr = get_slot_order_type_db_data(slot_data, order_type).second;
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
  auto* db_data_ptr = get_slot_order_type_db_data(slot_data, order_type).second;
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
  auto order_type_int = order_type;
  if (slot_data.slot_order_ticket_type_id_index.find(order_type_int) ==
      slot_data.slot_order_ticket_type_id_index.end()) {
    return true;
  }

  return slot_data.slot_order_ticket_type_id_index[order_type_int].id_index.empty();
}

void global_order_manager::process_slot_leak_checking(
    rpc::context& ctx, const atfw::util::memory::strong_rc_ptr<slot_data_group_type>& lifetime,
    slot_data_set_type& slot_data) {
  if (repair_slot_recycle_timers(ctx, slot_data)) {
    insert_slot_timer(lifetime, slot_data);
  }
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
    auto now = ctx.logical_now();
    time_t now_sec = std::chrono::system_clock::to_time_t(now);
    time_t time_tolerate = logic_config::me()->get_const_settings().time_tolerate();

    const auto& order_server_cfg = tradesvr_order_get_service_cfg();
    std::chrono::system_clock::duration create_protect_interval =
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::seconds(order_server_cfg.slot_move_in_writable_protect().seconds()) +
            std::chrono::nanoseconds{order_server_cfg.slot_move_in_writable_protect().nanos()});

    create_protect_interval += std::chrono::duration_cast<std::chrono::system_clock::duration>(
        std::chrono::seconds(order_server_cfg.slot_load_db_retry_interval_unit().seconds()) +
        std::chrono::nanoseconds{order_server_cfg.slot_load_db_retry_interval_unit().nanos()});

    create_protect_interval += std::chrono::duration_cast<std::chrono::system_clock::duration>(
        std::chrono::seconds(order_server_cfg.slot_load_db_retry_interval_random().seconds()) +
        std::chrono::nanoseconds{order_server_cfg.slot_load_db_retry_interval_random().nanos()});

    create_protect_interval +=
        std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds{time_tolerate});

    std::list<atfw::util::memory::strong_rc_ptr<order_ticket>> leak_order_tickets;
    for (auto& order_ticket_ptr : slot_data.slot_order_ticket_id_index) {
      if (!order_ticket_ptr.second) {
        continue;
      }

      if ((order_ticket_ptr.second->is_final_finished() &&
           order_ticket_ptr.second->get_final_finished_timepoint() + std::chrono::seconds{time_tolerate} < now) ||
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
      }
    }
  }

  // 检查交易单类型索引
  {
    size_t type_id_count = 0;
    for (auto& type_id_index : slot_data.slot_order_ticket_type_id_index) {
      size_t current_id_count = type_id_index.second.id_index.size();
      size_t current_type_product_count = 0;
      for (auto& type_product_index : type_id_index.second.product_index) {
        current_type_product_count += type_product_index.second.size();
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
          } else if (product_iter->second.end() == product_iter->second.find(order_ticket_pair.first)) {
            invalid_ids.push_back(order_ticket_pair.first);
          }
        }

        for (auto& product_pair : type_id_index.second.product_index) {
          for (auto& order_ticket_pair : product_pair.second) {
            if (type_id_index.second.id_index.find(order_ticket_pair.first) == type_id_index.second.id_index.end()) {
              invalid_product_keys.emplace_back(product_pair.first, order_ticket_pair.first);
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

        current_id_count = type_id_index.second.id_index.size();
      }

      type_id_count += current_id_count;
    }

    if (type_id_count != slot_data.slot_order_ticket_id_index.size()) {
      FWLOGWARNING("trade {} mismatch leak, we will try to remove invalid index", "sum(type id)");
      std::vector<std::pair<int32_t, int64_t>> invalid_ids;
      std::vector<std::pair<int32_t, std::pair<atfw::trade::DTradeMarketProductKey, int64_t>>> invalid_product_keys;
      for (auto& type_id_index : slot_data.slot_order_ticket_type_id_index) {
        for (auto& order_ticket_pair : type_id_index.second.id_index) {
          if (!order_ticket_pair.second) {
            invalid_ids.emplace_back(type_id_index.first, order_ticket_pair.first);
            continue;
          }

          if (slot_data.slot_order_ticket_id_index.end() ==
              slot_data.slot_order_ticket_id_index.find(order_ticket_pair.first)) {
            invalid_ids.emplace_back(type_id_index.first, order_ticket_pair.first);
            invalid_product_keys.push_back(
                {type_id_index.first, {order_ticket_pair.second->get_product_key(), order_ticket_pair.first}});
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
    // TODO(any): OSSLOG
  }

  // 检查Move out缓存泄露,
  {
    auto local_server_id = logic_config::me()->get_local_server_id();
    slot_data_order_type_db_data* order_type_db_data[] = {
        &slot_data.purchase_db_data,
        &slot_data.sales_db_data,
        &slot_data.auction_db_data,
    };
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
                       !(db_data_ptr->current_saving_dirty_version == 0u);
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
    for (auto& slot_data : group_data->slots) {
      if (repair_slot_recycle_timers(ctx, slot_data)) {
        insert_slot_timer(group_data, slot_data);
      }
    }
  }
}

bool global_order_manager::repair_slot_recycle_timers(rpc::context& ctx, slot_data_set_type& slot_data) {
  auto& timers = slot_data.slot_order_ticket_recycle_timeout_index;
  const auto& tickets = slot_data.slot_order_ticket_recycle_id_index;
  // Check the sizes and the next deadline before scanning the queue.
  if (tickets.size() == timers.size()) {
    if (timers.empty()) {
      return false;
    }
    const auto& next_timer = *timers.begin();
    auto next_ticket = tickets.find(next_timer.second);
    if (next_ticket != tickets.end() && next_ticket->second.first == next_timer) {
      return false;
    }
  }

  size_t removed = 0;
  for (auto timer = timers.begin(); timer != timers.end();) {
    auto ticket = tickets.find(timer->second);
    if (ticket == tickets.end() || ticket->second.first != *timer) {
      timer = timers.erase(timer);
      ++removed;
    } else {
      ++timer;
    }
  }

  const auto restored = tickets.size() - timers.size();
  if (restored != 0) {
    for (const auto& ticket : tickets) {
      timers.insert(ticket.second.first);
    }
  }
  if (removed == 0 && restored == 0) {
    return false;
  }
  FCTXLOGWARNING(ctx, "slot {}:{} repaired recycle timers, restored {}, removed {}", slot_data.area_code,
                 slot_data.slot_id, restored, removed);
  return true;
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
  const auto& order_server_cfg = tradesvr_order_get_service_cfg();
  std::chrono::system_clock::duration slot_move_in_writable_protect =
      std::chrono::duration_cast<std::chrono::system_clock::duration>(
          std::chrono::seconds(order_server_cfg.slot_move_in_writable_protect().seconds()) +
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
    if ((triggered_event_count & 7U) == 0) {
      atfw::util::time::time_utility::update();
      now = ctx.logical_now();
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
  const auto& order_server_cfg = tradesvr_order_get_service_cfg();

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
      for (auto& slot : area_slot.second->slots) {
        if (!is_slot_removable(slot)) {
          if (need_remove) {
            need_remove = false;
          }
        }
      }

      if (need_remove) {
        expired_area_codes.insert(area_slot.first);
      }
    }

    for (auto& slot : area_slot.second->slots) {
      if (need_remove) {
        auto timer_inst = slot.timer_handle.lock();
        if (timer_inst) {
          slot_timer_type::remove_timer(*timer_inst);
        }
      }
    }
  }

  // gc area
  for (const auto& area_code : expired_area_codes) {
    area_slots_.erase(area_code);
    ++ret;
  }

  // reload area codes in current service nodes
  for (const auto& area_code : logic_config::me()->get_logic_cfg().trade().available_area_code()) {
    if (area_code >= 0) {
      mutable_slot_group(ctx, area_code, true);
    }
  }

  start_slot_onsale_leak_checking();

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
    if ((triggered_event_count & 7U) == 0) {
      atfw::util::time::time_utility::update();
      now = ctx.logical_now();
    }
  }

  if (last_leak_checking_slot_index_ > previous_slot_index) {
    FWLOGINFO("Leak checking for {} slots in {}us",
              (last_leak_checking_slot_index_ - previous_slot_index) * static_cast<int32_t>(area_slots_.size()),
              std::chrono::duration_cast<std::chrono::microseconds>(now - tick_start).count());
  }

  return ret;
}

void global_order_manager::start_slot_onsale_leak_checking() {
  if (onsale_leak_check_areas_.empty()) {
    for (const auto& area : area_slots_) {
      onsale_leak_check_areas_.push_back(area.first);
    }
  }
}

void global_order_manager::tick_slot_onsale_leak_checking(size_t budget) {
  while (budget > 0 && !onsale_leak_check_areas_.empty()) {
    auto area = area_slots_.find(onsale_leak_check_areas_.back());
    if (area != area_slots_.end() && area->second) {
      auto& slot = area->second->slots[onsale_leak_check_slot_];
      if (!repair_slot_onsale_tickets(slot, budget)) {
        return;
      }
      ++onsale_leak_check_slot_;
      if (onsale_leak_check_slot_ < atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE) {
        continue;
      }
    } else {
      --budget;
    }
    onsale_leak_check_slot_ = 0;
    onsale_leak_check_bucket_count_ = 0;
    onsale_leak_check_ticket_ = std::numeric_limits<int64_t>::min();
    onsale_leak_check_areas_.pop_back();
  }
}

bool global_order_manager::repair_slot_onsale_tickets(slot_data_set_type& slot, size_t& budget) {
  auto& products = slot.local_slot_product_onsale_ticket_index;
  // 跨 tick 只保存商品键。扩容会改变遍历顺序，扩容或商品移除后从当前 Slot 开头重新检查。
  auto product = products.end();
  if (onsale_leak_check_bucket_count_ != 0 && onsale_leak_check_bucket_count_ == products.bucket_count()) {
    product = products.find(onsale_leak_check_product_);
  }
  if (product == products.end()) {
    product = products.begin();
    onsale_leak_check_ticket_ = std::numeric_limits<int64_t>::min();
  }
  const auto equal = atfw::trade_api::product_key_equal_type{};
  if (product == products.end()) {
    --budget;
  }
  for (; product != products.end() && budget > 0; ++product) {
    const auto& key = product->first;
    auto& stats = product->second.onsale;
    auto lookup = [this, &key](int64_t price) { return lookup_onsale_price_range(key.trade_market_id(), price); };
    auto get_quote = [&slot, &key, &equal](int64_t ticket_id) -> std::pair<int64_t, int64_t> {
      auto active = slot.slot_order_ticket_id_index.find(ticket_id);
      if (active == slot.slot_order_ticket_id_index.end()) {
        return {0, 0};
      }
      const auto* ticket = active->second.get();
      if (ticket == nullptr || !ticket->is_trading() || !ticket->is_writeable() ||
          !equal(ticket->get_product_key(), key)) {
        return {0, 0};
      }
      return ticket->get_onsale_price();
    };
    bool changed = false;
    const auto count = stats.ticket_count();
    if (count == 0) {
      --budget;
    }
    const bool done = stats.repair_tickets(onsale_leak_check_ticket_, budget, lookup, get_quote, changed);
    if (changed) {
      const auto removed = static_cast<int64_t>(count - stats.ticket_count());
      metrics_data_.onsale_order_ticket_id_cache_counter.fetch_sub(removed, std::memory_order_release);
      mark_onsale_stat_dirty(slot, key);
    }
    if (!done) {
      break;
    }
    onsale_leak_check_ticket_ = std::numeric_limits<int64_t>::min();
  }
  if (product == products.end()) {
    onsale_leak_check_bucket_count_ = 0;
    return true;
  }
  protobuf_copy_message(onsale_leak_check_product_, product->first);
  onsale_leak_check_bucket_count_ = products.bucket_count();
  return false;
}

void global_order_manager::tick_global_index_leak_checking(rpc::context& ctx) {
  if (!global_index_leak_checking_handle_) {
    global_index_leak_checking_handle_ =
        atfw::memory::object_allocator::make_strong_rc<internal_algorithm_for_leak_checking>();
  }

  if (!global_index_leak_checking_handle_) {
    return;
  }

  const auto& order_server_cfg = tradesvr_order_get_service_cfg();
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
  }
  global_index_leak_checking_handle_->tick(ctx);
}

int global_order_manager::tick_continue_process_slot_checking(rpc::context& ctx,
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
      if ((triggered_event_count & 7U) == 0) {
        atfw::util::time::time_utility::update();
        now = ctx.logical_now();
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
      if ((last_process_slot_reset_time_ / 4) != (atfw::util::time::time_utility::get_sys_now() / 4)) {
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
  std::map<atfw::util::memory::strong_rc_ptr<atfw::atapp::etcd_discovery_node>,
           ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeOrderSlotTransferSync>>
      pending_transfer_server;
  ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeOrderSlotTransferSync> pending_transfer;
  pending_transfer.Swap(&pending_notify_transfer_);
  for (auto& data : pending_transfer) {
    atfw::util::memory::strong_rc_ptr<atfw::atapp::etcd_discovery_node> server_node;
    switch (data.order_type()) {
      case atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder: {
        server_node = atfw::trade_api::get_server_node_of_purchase_slot(data.area_code(), data.slot_id());
        break;
      }
      case atfw::trade::DTradeOrderTicketMeta::kSalesOrder: {
        server_node = atfw::trade_api::get_server_node_of_sales_slot(data.area_code(), data.slot_id());
        break;
      }
      case atfw::trade::DTradeOrderTicketMeta::kAuctionOrder: {
        server_node = atfw::trade_api::get_server_node_of_auction_slot(data.area_code(), data.slot_id());
        break;
      }
      default: {
        break;
      }
    }
    if (server_node) {
      protobuf_move_message(*pending_transfer_server[server_node].Add(), std::move(data));
    }
  }
  for (auto& iter : pending_transfer_server) {
    rpc::context::message_holder<atfw::trade::SSTradeOrderSlotTransferSync> rpc_req_body{ctx};
    rpc_req_body->mutable_transfer_data()->Swap(&iter.second);
    int32_t res = rpc::trade_order::oneway::trade_slot_transfer_sync(ctx, *iter.first, *rpc_req_body);
    if (0 != res) {
      FWLOGERROR("send trade_slot_transfer_sync to server {:#x} failed, res: {}({})",
                 iter.first->get_discovery_info().id(), res, protobuf_mini_dumper_get_error_msg(res));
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

std::shared_ptr<global_order_manager::metrics_standard_price_data>
global_order_manager::mutable_standard_price_count_metrics_data(int32_t area_code, int32_t market_id,
                                                                int32_t product_id, bool is_sale_main_slot) {
  std::shared_ptr<metrics_standard_price_data> ret;
  do {
    // 先上读锁，大部分情况下读锁是不会冲突的。除非交易行ID切换或区域变化
    auto iter_area = metrics_data_.area_standard_price_count_metric_data.find(area_code);
    if (iter_area == metrics_data_.area_standard_price_count_metric_data.end() || !iter_area->second) {
      break;
    }

    auto iter_market = iter_area->second->market_standard_price_metric.find(market_id);
    if (iter_market == iter_area->second->market_standard_price_metric.end() || !iter_market->second) {
      break;
    }

    auto iter_product = iter_market->second->product_standard_price_metric.find(product_id);
    if (iter_product == iter_market->second->product_standard_price_metric.end()) {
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
  ret = atfw::memory::object_allocator::make_shared<metrics_standard_price_data>();
  if (!ret) {
    return ret;
  }
  ret->is_sale_main_slot = is_sale_main_slot;
  // TODO(any): 统计模块稀有度读取
  ret->rarity = 0;
  ret->standard_price.store(0, std::memory_order_release);

  do {
    // 先上写锁
    auto& area_data = metrics_data_.area_standard_price_count_metric_data[area_code];
    if (!area_data) {
      area_data = atfw::memory::object_allocator::make_shared<metrics_area_standard_price_data>();
    }
    if (!area_data) {
      break;
    }

    auto& market_data = area_data->market_standard_price_metric[market_id];
    if (!market_data) {
      market_data = atfw::memory::object_allocator::make_shared<metrics_market_standard_price_data>();
    }
    if (!market_data) {
      break;
    }

    market_data->product_standard_price_metric[product_id] = ret;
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

    // TODO(any): OSSLOG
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
  auto old_timer = slot_data.timer_handle.lock();
  if (old_timer && slot_data.nearest_timer_tick > timers_.get_last_tick() &&
      absolute_tick >= slot_data.nearest_timer_tick) {
    return;
  }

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
  pending_timer_actions_.emplace_back([lifetime = std::move(lifetime), slot_data_ptr](rpc::context& child_ctx) {
    slot_data_ptr->has_pending_timer_action = false;

    global_order_manager::me()->process_slot_timer(child_ctx, lifetime, *slot_data_ptr);
  });
}

bool global_order_manager::could_be_writable(const atfw::util::memory::strong_rc_ptr<order_ticket>& order_ticket_ptr,
                                             slot_data_set_type& slot_data) {
  if (order_ticket_ptr->is_purchase_order()) {
    return could_slot_local_purchase_slot_writable(slot_data);
  }
  if (order_ticket_ptr->is_sales_order()) {
    return could_slot_local_sales_slot_writable(slot_data);
  }
  if (order_ticket_ptr->is_auction_order()) {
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
  if (!slot_group || (slot_data == nullptr)) {
    return false;
  }

  return could_be_writable(order_ticket_ptr, *slot_data);
}

int32_t global_order_manager::check_order_ticket_load_ownership(const order_ticket::ptr_type& ticket,
                                                                slot_data_set_type** local_slot) {
  const auto slot_id = ticket->get_slot_id();
  const auto area = area_slots_.find(ticket->get_area_code());
  if (closing_ || slot_id <= 0 || slot_id > atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE ||
      area == area_slots_.end() || !area->second) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_SLOT_MOVED;
  }

  auto& slot = area->second->slots[slot_id - 1];
  // An in-flight detail load can finish under the current local assignment during move-in.
  if (!could_be_writable(ticket, slot)) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_SLOT_MOVED;
  }
  if (local_slot != nullptr) {
    *local_slot = &slot;
  }
  const auto current = slot.find_indexed_ticket(ticket->get_order_ticket_id());
  if (current && current != ticket && (current->is_writeable() || current->is_db_dirty())) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_UNAVAILABLE;
  }
  return 0;
}

int32_t global_order_manager::restore_missing_order_ticket(rpc::context& ctx, const order_ticket::ptr_type& ticket,
                                                           bool& restored) {
  restored = false;
  slot_data_set_type* slot = nullptr;
  auto result = check_order_ticket_load_ownership(ticket, &slot);
  if (result < 0) {
    return result;
  }
  if (!slot->contains_ticket(ticket)) {
    auto previous = slot->find_indexed_ticket(ticket->get_order_ticket_id());
    if (previous && previous != ticket) {
      process_recycle_order_ticket(ctx, previous, true);
    }
    restored = insert_or_update_into_slot(*slot, ticket);
  }
  return 0;
}

int32_t global_order_manager::finish_order_ticket_detail_load(rpc::context& ctx,
                                                              const atfw::trade::trade_order_ticket_key& key,
                                                              order_ticket::ptr_type& ticket, bool& from_recycle_bin,
                                                              int32_t result) {
  if (result >= 0) {
    bool restored = false;
    result = restore_missing_order_ticket(ctx, ticket, restored);
  }
  if (result != PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_UNAVAILABLE) {
    return result;
  }
  slot_data_set_type* slot = nullptr;
  auto ownership_result = check_order_ticket_load_ownership(ticket, &slot);
  if (ownership_result != PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_UNAVAILABLE) {
    return ownership_result < 0 ? ownership_result : result;
  }
  bool current_from_recycle_bin = false;
  auto current = slot->find_indexed_ticket(ticket->get_order_ticket_id(), &current_from_recycle_bin);
  if (!current || !current->is_writeable() || !current->check_cache(key)) {
    return result;
  }
  ticket = std::move(current);
  from_recycle_bin = current_from_recycle_bin;
  return 0;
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
  if (!slot_group || (slot_data == nullptr) || !slot_data->contains_ticket(order_ticket_ptr)) {
    return;
  }

  bool could_make_writable = could_be_writable(order_ticket_ptr, *slot_data);
  // 非move out时且writable，先tick一下
  if (could_make_writable && order_ticket_ptr->is_writeable()) {
    order_ticket_ptr->refresh_feature_limit(ctx);
  }

  time_t now_sec = std::chrono::system_clock::to_time_t(ctx.logical_now());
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
  const auto finished_transaction_expiration = order_ticket_ptr->get_next_finished_transaction_expiration();
  if (could_make_writable && order_ticket_ptr->is_writeable() && finished_transaction_expiration > now_sec) {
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
    const auto auction_key_retry = order_ticket_ptr->get_auction_confirmation_key_retry_timepoint();
    if (auction_key_retry > now_sec && (!has_timer || auction_key_retry < timeout.first)) {
      has_timer = true;
      timeout = {auction_key_retry, order_ticket_ptr->get_order_ticket_id()};
      timer_type_name = "auction_confirmation_key_retry";
    }
    if (finished_transaction_expiration > now_sec && (!has_timer || finished_transaction_expiration < timeout.first)) {
      has_timer = true;
      timeout = {finished_transaction_expiration, order_ticket_ptr->get_order_ticket_id()};
      timer_type_name = "finished_transaction_expiration";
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
      time_t retry_interval = tradesvr_order_get_service_cfg().order_ticket_db_retry_interval_base().seconds();
      time_t retry_random = tradesvr_order_get_service_cfg().order_ticket_db_retry_interval_random().seconds();
      if (retry_interval <= 0) {
        retry_interval = 5;
      }
      if (retry_random <= 0) {
        retry_random = 5;
      }
      retry_interval += atfw::component::random_engine::fast_random_between<time_t>(0, retry_random + 1);

      if (!order_ticket_ptr->is_writeable()) {
        if (is_slot_order_type_running(*slot_data, order_ticket_ptr->get_order_type())) {
          // slot写保护后再mutable订单，否则会失败报错
          async_mutable_writeable_order_ticket(ctx, order_ticket_ptr);
        }
        order_ticket::manager_accessor::set_db_operation_protect_timepoint(*order_ticket_ptr, now_sec + retry_interval);
      } else if (db_is_dirty || !could_make_writable) {  // 有数据脏或要move out则必须保存
        // 保存任务可能立即失败并重新触发定时器。
        order_ticket::manager_accessor::set_db_operation_protect_timepoint(*order_ticket_ptr, now_sec + retry_interval);
        async_save_order_ticket(ctx, order_ticket_ptr);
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
    time_t leak_recover_timer = tradesvr_order_get_service_cfg().order_ticket_leak_recover_timer().seconds();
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
          tradesvr_order_get_service_cfg().order_ticket_close_max_timer_interval().seconds();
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
    }
    if (old_timeout.first > 0 && old_timeout.first > timeout.first) {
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

  if (previous_current_price_index == current_price_index && previous_fixed_price_index == fixed_price_index) {
    return;
  }

  order_ticket_price_map_type* price_index = nullptr;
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

  const auto& product = order_ticket_ptr->get_product_key();
  const auto update_mode_index = [&](const auto& previous, const auto& price) {
    if (previous == price) {
      return;
    }
    if (!price.is_valid()) {
      erase_slot_price_mode_index(slot_data, product, previous);
      return;
    }

    // 当前价和一口价分别更新各自的索引和最低价统计。
    auto& prices = slot_data.slot_price_mode_price_index[price.price_type][product];
    if (!prices) {
      prices = gsl::make_unique<order_ticket_price_map_type>();
    }
    if (previous.is_valid()) {
#ifdef PROJECT_TRADE_DEBUG_TRACE_ORDER
      const auto removed = prices->erase(previous);
      FWLOGDEBUG("{} {} slot price index: {}", *order_ticket_ptr, removed > 0 ? "remove from" : "already removed from",
                 previous);
#else
      prices->erase(previous);
#endif
    }
    prices->insert_or_assign(price, order_ticket_ptr);
#ifdef PROJECT_TRADE_DEBUG_TRACE_ORDER
    FWLOGDEBUG("{} add into slot price index: {}", *order_ticket_ptr, price);
#endif
    slot_data.local_slot_product_onsale_ticket_index[product].product_single_price_info[price.price_type].set_min_price(
        prices->begin()->first.price);
  };
  update_mode_index(previous_current_price_index, current_price_index);
  update_mode_index(previous_fixed_price_index, fixed_price_index);
  order_ticket::manager_accessor::set_stored_slot_price_index(*order_ticket_ptr, current_price_index);
  order_ticket::manager_accessor::set_stored_slot_fixed_price_index(*order_ticket_ptr, fixed_price_index);
}

void global_order_manager::erase_slot_price_mode_index(
    slot_data_set_type& slot_data, const atfw::trade::DTradeMarketProductKey& product,
    const atfw::trade_api::trade_order_ticket_price_index_key& price) {
  if (!price.is_valid()) {
    return;
  }
  auto mode = slot_data.slot_price_mode_price_index.find(price.price_type);
  if (mode == slot_data.slot_price_mode_price_index.end()) {
    return;
  }
  auto index = mode->second.find(product);
  if (index == mode->second.end() || !index->second || index->second->erase(price) == 0) {
    return;
  }
  auto statistics = slot_data.local_slot_product_onsale_ticket_index.find(product);
  if (index->second->empty()) {
    mode->second.erase(index);
    if (statistics != slot_data.local_slot_product_onsale_ticket_index.end()) {
      statistics->second.product_single_price_info.erase(price.price_type);
    }
  } else if (statistics != slot_data.local_slot_product_onsale_ticket_index.end()) {
    statistics->second.product_single_price_info[price.price_type].set_min_price(index->second->begin()->first.price);
  }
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
    // 数量和每份件数变化时，单价索引可能不变。
    if (is_trading && order_ticket_ptr->is_sales_order()) {
      update_product_onsale_info(ctx, order_ticket_ptr, EnProductOnSaleUpdateType::kUpdate);
    }
    return;
  }

  // 全局索引更新
  if (previous_current_price_index.is_valid()) {
    // The synchronous remove/add pair moves the price index of an order that is still on sale.
    const auto* previous_repricing = repricing_sales_ticket_;
    auto restore = gsl::finally([this, previous_repricing] { repricing_sales_ticket_ = previous_repricing; });
    repricing_sales_ticket_ = is_trading && order_ticket_ptr->is_sales_order() ? order_ticket_ptr.get() : nullptr;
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

  // standard_price on sale metrics
  if (order_ticket_ptr->is_trading() && order_ticket_ptr->is_sales_order()) {
    const auto& key = order_ticket_ptr->get_product_key();
    mutable_standard_price_count_metrics_data(key.area_code(), key.trade_market_id(), key.trade_product_id(),
                                              check_product_is_in_sale_main_slot(key, slot_data));
  }
}

const global_order_manager::order_ticket_price_map_type* global_order_manager::find_onsale_price_index(
    int32_t area_code, int32_t market_id, int32_t product_id) {
  auto* sales = get_global_type_index_set(global_index_, area_code, atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
  if (sales == nullptr) {
    return nullptr;
  }
  auto mode = sales->price_mode_price_index.find(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT);
  if (mode == sales->price_mode_price_index.end()) {
    return nullptr;
  }
  atfw::trade::DTradeMarketProductKey key;
  key.set_area_code(area_code);
  key.set_trade_market_id(market_id);
  key.set_trade_product_id(product_id);
  auto product = mode->second.find(key);
  return product == mode->second.end() ? nullptr : product->second.get();
}

void global_order_manager::foreach_onsale_price_range(
    int32_t market_id, const order_ticket_price_map_type& prices,
    atfw::util::nostd::function_ref<void(order_onsale_price_statistics::resolved_range, int64_t)> observe) {
  const auto& rules = get_onsale_price_rules(market_id);
  if (rules.empty()) {
    return;
  }
  // 价格索引已按单价排序，每个有订单的档位只查一次边界。
  auto it = prices.lower_bound(trade_order_ticket_price_index_key::min(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT));
  while (it != prices.end()) {
    const int64_t price = it->first.price;
    const auto range = excel::find_valid_price_range(rules, price);
    if (range.low <= 0) {
      ++it;
      continue;
    }
    // 同价订单按 ID 排序，包含上限价的全部订单，避免对最高价加一。
    const auto next = prices.upper_bound(
        trade_order_ticket_price_index_key{it->first.price_type, range.high, std::numeric_limits<int64_t>::max()});
    observe(range, static_cast<int64_t>(next - it));
    it = next;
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
    area_ptr = std::make_unique<global_market_index_map_type>();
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
  const auto& recommendations = market_iter->second->recommend_indexes;
  if (current_price_index.empty() &&
      recommendations[atfw::trade::EN_TRADE_PRICE_MODE_CURRENT].recommend_score_index.empty() &&
      recommendations[atfw::trade::EN_TRADE_PRICE_MODE_FIXED].recommend_score_index.empty()) {
    data_set.market_index.erase(market_iter);
  }
}

global_order_manager::global_market_index_data_type* global_order_manager::mutable_global_market_index_set(
    global_type_index_data_type& data_set, int32_t trade_market_id) {
  auto& market_ptr = data_set.market_index[trade_market_id];
  if (!market_ptr) {
    market_ptr = std::make_unique<global_market_index_data_type>();
  }

  return market_ptr.get();
}

global_order_manager::global_market_index_data_type* global_order_manager::get_global_market_index_set(
    global_area_index_data_type& data_set, int32_t area_code, int32_t order_type, int32_t trade_market_id) {
  auto* type_ptr = get_global_type_index_set(data_set, area_code, order_type);
  if (nullptr == type_ptr) {
    return nullptr;
  }

  return get_global_market_index_set(*type_ptr, trade_market_id);
}

global_order_manager::global_market_index_data_type* global_order_manager::mutable_global_market_index_set(
    global_area_index_data_type& data_set, int32_t area_code, int32_t order_type, int32_t trade_market_id) {
  auto* type_ptr = mutable_global_type_index_set(data_set, area_code, order_type);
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
      uint32_t index_view_cache_min_count = tradesvr_order_get_service_cfg().index_view_cache_min_count();
      if (index_view_cache_min_count <= 0) {
        index_view_cache_min_count = 4;
      }
      if (index_view.size() > index_view_cache_min_count) {
        need_remove_first = true;
      }
    } else {
      uint32_t index_view_cache_max_count = tradesvr_order_get_service_cfg().index_view_cache_max_count();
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

// Keep ownership while changing the slot indexes.
void global_order_manager::process_recycle_order_ticket(
    // NOLINTNEXTLINE(performance-unnecessary-value-param)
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
  if (!slot_group || (slot_data == nullptr)) {
    FWLOGERROR("slot {}:{} process_recycle_order_ticket order id {} !slot_group || !slot_data. return",
               order_ticket_ptr->get_area_code(), order_ticket_ptr->get_slot_id(),
               order_ticket_ptr->get_order_ticket_id());
    return;
  }

  if (!slot_data->contains_ticket(order_ticket_ptr)) {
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

    erase_slot_price_mode_index(*slot_data, order_ticket_ptr->get_product_key(), price_index_key);
    order_ticket::manager_accessor::set_stored_slot_price_index(*order_ticket_ptr,
                                                                order_ticket::get_invalid_price_index());
  }

  {
    erase_slot_price_mode_index(*slot_data, order_ticket_ptr->get_product_key(),
                                order_ticket_ptr->get_stored_slot_fixed_price_index());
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

// Keep ownership while changing the slot indexes.
void global_order_manager::process_restore_order_ticket(
    // NOLINTNEXTLINE(performance-unnecessary-value-param)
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
  if (!slot_group || (slot_data == nullptr)) {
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

  out = std::make_unique<area_slots_index_type>(area_slots_);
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
    rpc::context& ctx, const order_ticket_price_map_type& data_source,
    const atfw::trade::SSTradeOrderPriceIdBoundUnit& price_unit,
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
    if (!order_iter->second) {
      continue;
    }

    // 到上限跳过
    if (order_iter->first >=
        trade_order_ticket_price_index_key{price_mode, bound_max_price, bound_max_order_ticket_id}) {
      break;
    }

    // 跳过已锁住的委托单
    if (check_transaction_lock && !order_iter->second->lockable(ctx)) {
      continue;
    }

    // 定时器可能延迟触发，跳过已过期商品
    if (order_iter->second->is_finished() || now >= order_iter->second->get_expire_timepoint().first) {
      ++finish_skip_counter;
      continue;
    }

    // Fetch锁抢占检查
    if (!order_iter->second->fetch_lockable(ctx, lock_data.lock_by_server_id(), lock_data.lock_by_server_name(),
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
    rpc::context& ctx, const order_ticket_price_map_type& data_source,
    const atfw::trade::SSTradeOrderPriceIdBoundUnit& price_unit,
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
      }
      --order_iter;

      continue;
    }

    // 跳过已锁住的委托单
    if (check_transaction_lock && !order_iter->second->lockable(ctx)) {
      if (order_iter == data_source.begin()) {
        break;
      }
      --order_iter;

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
      }
      --order_iter;

      ++finish_skip_counter;
      continue;
    }

    // Fetch锁抢占检查
    if (!order_iter->second->fetch_lockable(ctx, lock_data.lock_by_server_id(), lock_data.lock_by_server_name(),
                                            lock_data.lock_type())) {
      // FWLOGDEBUG("{}:{}:{} slot_id {} !fetch_lockable.continue", req.product_key().area_code(),
      //            req.product_key().trade_market_id(), req.product_key().trade_product_id(), slot_id);

      if (order_iter == data_source.begin()) {
        break;
      }
      --order_iter;

      ++unlockable_skip_counter;
      continue;
    }

    if (nullptr != selected_order_ids) {
      if (selected_order_ids->end() != selected_order_ids->find(order_iter->second->get_order_ticket_id())) {
        if (order_iter == data_source.begin()) {
          break;
        }
        --order_iter;
        continue;
      }
      selected_order_ids->insert(order_iter->second->get_order_ticket_id());
    }

    if (!fn(order_iter->second)) {
      break;
    }

    if (order_iter == data_source.begin()) {
      break;
    }
    --order_iter;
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
  for (const auto& data : transfer_data) {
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
          if (!slot_group || (slot_data == nullptr)) {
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
          if (!slot_group || (slot_data == nullptr)) {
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
          if (!slot_group || (slot_data == nullptr)) {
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

// Each observer owns its guard and collection logic.
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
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

            for (const auto& slot_dist : order_type_data.second->slot_distribution) {
              rpc::telemetry::trace_attribute_pair_type internal_attributes[] = {
                  {"trade_area_code", area_data.first},
                  {"trade_order_type", order_type_data.first},
                  {"trade_order_slot_id", slot_dist},
              };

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
                  {"trade_market_id", market_data.first},
              };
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
                  {"trade_market_id", market_data.first},
              };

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
                  {"trade_market_id", market_data.first},
              };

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
                  {"trade_market_id", market_data.first},
              };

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
                  {"trade_market_id", market_data.first},
              };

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
                  {"trade_market_id", market_data.first},
              };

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
                  {"trade_market_id", market_data.first},
              };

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
                  {"trade_market_id", market_data.first},
              };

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
                  {"trade_market_id", market_data.first},
              };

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
                  {"trade_market_id", market_data.first},
              };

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
                  {"trade_market_id", market_data.first},
              };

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
                  {"trade_market_id", market_data.first},
              };

              rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
                  result,
                  static_cast<int64_t>(
                      market_data.second->update_recommend_index_cost_cpu_time_us.load(std::memory_order_acquire)),
                  lifetime, internal_attributes);
            }
          }
        }
      });

  // standard_price
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_order", {"trade_order_product_standard_price", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }

        std::shared_ptr<::rpc::telemetry::group_type> lifetime;

        for (auto& area_data : global_order_manager::me()->metrics_data_.area_standard_price_count_metric_data) {
          if (!area_data.second) {
            continue;
          }

          for (auto& market_data : area_data.second->market_standard_price_metric) {
            if (!market_data.second) {
              continue;
            }

            for (auto& product_data : market_data.second->product_standard_price_metric) {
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
                  {"rarity", product_data.second->rarity},
              };

              rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
                  result, static_cast<int64_t>(product_data.second->standard_price.load(std::memory_order_acquire)),
                  lifetime, internal_attributes);
            }
          }
        }
      });

  // standard_price on sale metrics
  // product total_count
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_order",
      {"trade_order_onsale_product_total_count", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }

        std::shared_ptr<::rpc::telemetry::group_type> lifetime;

        for (auto& area_data : global_order_manager::me()->metrics_data_.area_standard_price_count_metric_data) {
          if (!area_data.second) {
            continue;
          }

          for (auto& market_data : area_data.second->market_standard_price_metric) {
            if (!market_data.second) {
              continue;
            }

            for (auto& product_data : market_data.second->product_standard_price_metric) {
              if (!product_data.second) {
                continue;
              }

              rpc::telemetry::trace_attribute_pair_type internal_attributes[] = {
                  {"trade_area_code", area_data.first},
                  {"trade_market_id", market_data.first},
                  {"trade_product_id", product_data.first},
                  {"rarity", product_data.second->rarity},
              };

              const auto* prices = global_order_manager::me()->find_onsale_price_index(
                  area_data.first, market_data.first, product_data.first);
              rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
                  result, prices == nullptr ? int64_t{0} : static_cast<int64_t>(prices->size()), lifetime,
                  internal_attributes);
            }
          }
        }
      });

  // standard_price on sale metrics
  // product price count
  rpc::telemetry::opentelemetry_utility::add_global_metics_observable_int64(
      rpc::telemetry::metrics_observable_type::kGauge, "trade_order",
      {"trade_order_onsale_product_price_count", "", ""},
      [](rpc::telemetry::opentelemetry_utility::metrics_observer& result) {
        if (global_order_manager::is_instance_destroyed()) {
          return;
        }

        std::shared_ptr<::rpc::telemetry::group_type> lifetime;

        for (auto& area_data : global_order_manager::me()->metrics_data_.area_standard_price_count_metric_data) {
          if (!area_data.second) {
            continue;
          }

          for (auto& market_data : area_data.second->market_standard_price_metric) {
            if (!market_data.second) {
              continue;
            }

            for (auto& product_data : market_data.second->product_standard_price_metric) {
              if (!product_data.second) {
                continue;
              }

              auto& manager = *global_order_manager::me();
              const auto* prices =
                  manager.find_onsale_price_index(area_data.first, market_data.first, product_data.first);
              if (prices == nullptr) {
                continue;
              }
              manager.foreach_onsale_price_range(
                  market_data.first, *prices, [&](order_onsale_price_statistics::resolved_range range, int64_t count) {
                    rpc::telemetry::trace_attribute_pair_type internal_attributes[] = {
                        {"trade_area_code", area_data.first},     {"trade_market_id", market_data.first},
                        {"trade_product_id", product_data.first}, {"rarity", product_data.second->rarity},
                        {"trade_product_price_min", range.low},   {"trade_product_price_max", range.high},
                    };

                    rpc::telemetry::opentelemetry_utility::global_metics_observe_record_extend_attrubutes(
                        result, count, lifetime, internal_attributes);
                  });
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
                    {"rarity", product_data.second->rarity},
                };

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
                      {"rarity", product_data.second->rarity},
                  };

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

int32_t global_order_manager::get_product_standard_price_calculate_duration_ts_by_calculate_pool_id(
    int32_t calculate_pool_id) const {
  auto product_standard_price_config = excel::get_ExcelTradeStandardPrice_by_id(calculate_pool_id);
  if (!product_standard_price_config) {
    FWLOGERROR("excel::get_ExcelTradeStandardPrice_by_id failed by calculate_pool_id:{}", calculate_pool_id);
    return kProductStandardPriceCalculateFallbackDuration;
  }

  const auto interval = product_standard_price_config->update_interval().seconds();
  if (interval <= 0 || interval > std::numeric_limits<int32_t>::max()) {
    FWLOGERROR("Invalid standard price interval {} for calculate_pool_id:{}", interval, calculate_pool_id);
    return kProductStandardPriceCalculateFallbackDuration;
  }

  return static_cast<int32_t>(interval);
}

global_order_manager::product_standard_price_cycle_type
global_order_manager::get_current_product_standard_price_calculate_cycle_ts_by_calculate_pool_id(
    int32_t /*area_code*/, int32_t calculate_pool_id) const {
  auto start = static_cast<product_standard_price_cycle_type>(
      tradesvr_order_get_service_cfg().global_standard_price_calculate_cycle_start_time_point());
  auto now = atfw::util::time::time_utility::get_now();
  auto interval = get_product_standard_price_calculate_duration_ts_by_calculate_pool_id(calculate_pool_id);
  return now > start ? start + (((now - start) / interval) * interval) : start;
}

global_order_manager::product_standard_price_cycle_type
global_order_manager::get_next_product_standard_price_calculate_cycle_ts_by_calculate_pool_id(
    int32_t area_code, int32_t calculate_pool_id) {
  int32_t calculate_duration_ts =
      get_product_standard_price_calculate_duration_ts_by_calculate_pool_id(calculate_pool_id);
  if (calculate_duration_ts < 0) {
    return calculate_duration_ts;
  }

  return get_current_product_standard_price_calculate_cycle_ts_by_calculate_pool_id(area_code, calculate_pool_id) +
         calculate_duration_ts;
}

atfw::util::memory::strong_rc_ptr<atfw::trade::trade_product_standard_price_summary>
global_order_manager::get_current_product_standard_price_info_by_product_key(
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

  return get_mutable_current_product_standard_price_info_by_price_key(price_key);
}

atfw::util::memory::strong_rc_ptr<atfw::trade::trade_product_standard_price_summary>
global_order_manager::get_mutable_current_product_standard_price_info_by_price_key(
    const atfw::trade::DTradeStandardPriceKey& price_key) {
  if (!atfw::trade_api::price_key_is_valid(price_key)) {
    FWLOGWARNING("Invalid price_key by:{}:{}:{}", price_key.area_code(), price_key.price_pool_id(),
                 price_key.trade_product_id());
    return nullptr;
  }

  atfw::util::memory::strong_rc_ptr<atfw::trade::trade_product_standard_price_summary> standard_price_summary_ptr =
      nullptr;

  do {
    auto it_find = global_calculate_pool_standard_price_history_.find(price_key);
    if (it_find == global_calculate_pool_standard_price_history_.end()) {
      break;
    }

    auto& standard_price_info_map = it_find->second;
    if (standard_price_info_map.empty()) {
      break;
    }

    standard_price_summary_ptr = standard_price_info_map.rbegin()->second;
  } while (false);

  if (standard_price_summary_ptr == nullptr) {
    auto product_config = excel::get_trade_product_cfg_by_calculate_pool_id_and_product_id(
        price_key.price_pool_id(), price_key.trade_product_id());
    if (!product_config) {
      FWLOGERROR(
          "excel::get_trade_product_cfg_by_calculate_pool_id_and_product_id failed by calculate_pool_id:{} "
          "product_id:{}",
          price_key.price_pool_id(), price_key.trade_product_id());
      return nullptr;
    }

    auto current_cycle_ts = get_current_product_standard_price_calculate_cycle_ts_by_calculate_pool_id(
        price_key.area_code(), price_key.price_pool_id());
    auto& standard_price_info_set = global_calculate_pool_standard_price_history_[price_key];
    standard_price_summary_ptr =
        atfw::memory::object_allocator::make_strong_rc<atfw::trade::trade_product_standard_price_summary>();
    if (!standard_price_summary_ptr) {
      FWLOGERROR(
          "atfw::memory::object_allocator::make_strong_rc<atfw::trade::trade_product_standard_price_summary>()"
          "failed.");
      return nullptr;
    }

    if (!init_trade_product_standard_price_info_summary(price_key, *standard_price_summary_ptr,
                                                        product_config->price_def(), current_cycle_ts)) {
      return nullptr;
    }
    standard_price_info_set[current_cycle_ts] = standard_price_summary_ptr;
  }

  return standard_price_summary_ptr;
}

bool global_order_manager::init_trade_product_standard_price_info_summary(
    const atfw::trade::DTradeStandardPriceKey& price_key,
    atfw::trade::trade_product_standard_price_summary& out_standard_price_summary, int64_t standard_price,
    product_standard_price_cycle_type cycle_idx) {
  FWLOGDEBUG("init_trade_product_standard_price_info_summary by price_key:{}:{}:{} standard_price:{} cycle_idx:{}",
             price_key.area_code(), price_key.price_pool_id(), price_key.trade_product_id(), standard_price, cycle_idx);
  const auto* sharing_market_vec = excel::get_trade_product_sharing_market_by_calculate_pool_id_and_product_id(
      price_key.price_pool_id(), price_key.trade_product_id());
  if (nullptr == sharing_market_vec) {
    FWLOGERROR(
        "excel::get_trade_product_sharing_market_by_calculate_pool_id_and_product_id failed by "
        "calculate_pool_id:{} "
        "product_id:{}",
        price_key.price_pool_id(), price_key.trade_product_id());
    return false;
  }

  auto* mute_total_standard_price_info = out_standard_price_summary.mutable_total_standard_price();
  mute_total_standard_price_info->set_standard_price(standard_price);
  mute_total_standard_price_info->mutable_timestamp()->set_seconds(cycle_idx);
  // 默认价只用于冷启动，不能覆盖价格服首次落库的版本 1。
  out_standard_price_summary.set_version(0);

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

int32_t global_order_manager::set_product_standard_price(
    rpc::context& /*ctx*/, const atfw::trade::DTradeMarketProductKey& key, slot_data_set_type& slot_data,
    const atfw::trade::trade_product_standard_price_summary& standard_price_summary_info, int32_t order_type) {
  FWLOGDEBUG(
      "set_product_standard_price by product_id:{} market_id:{} slot_id:{} standard_price_summary_info:{} "
      "order_type:{}",
      key.trade_product_id(), key.trade_market_id(), slot_data.slot_id,
      standard_price_summary_info.Utf8DebugString().c_str(), order_type);

  const auto& total = standard_price_summary_info.total_standard_price();
  const auto cycle = total.timestamp().seconds();
  const auto new_product_standard_price = total.standard_price();
  atfw::trade::DTradeStandardPriceKey price_key;
  price_key.set_area_code(key.area_code());
  price_key.set_price_pool_id(get_calculate_pool_id_by_market_id(key.trade_market_id()));
  price_key.set_trade_product_id(key.trade_product_id());
  if (!atfw::trade_api::price_key_is_valid(price_key) || cycle <= 0 || new_product_standard_price <= 0) {
    return PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
  }
  const auto& history = global_calculate_pool_standard_price_history_[price_key];
  if (!history.empty() && (history.rbegin()->first > cycle ||
                           (history.rbegin()->first == cycle && history.rbegin()->second &&
                            history.rbegin()->second->version() > standard_price_summary_info.version()))) {
    return 0;
  }
  if (!try_update_calculate_pool_price_info(price_key, standard_price_summary_info, true)) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_MALLOC;
  }

  // 新价已经落库，才可以回收此前周期的成交。新周期先到的成交必须保留。
  auto found = slot_data.local_slot_product_price_stat_index.find(key);
  if (found != slot_data.local_slot_product_price_stat_index.end()) {
    auto& stats = found->second;
    auto* pending = stats.mutable_pending_deal_cycles();
    const auto previous_size = pending->size();
    for (auto iter = pending->begin(); iter != pending->end();) {
      if (iter->first < cycle) {
        iter = pending->erase(iter);
      } else {
        ++iter;
      }
    }
    const bool clear_live = stats.has_local_deal_summary() && stats.timestamp().seconds() < cycle;
    if (clear_live) {
      stats.clear_local_deal_summary();
      stats.clear_timestamp();
      increase_local_slot_stat_version(slot_data, key);
    }
    if (clear_live || previous_size != pending->size()) {
      mark_slot_order_type_dirty(slot_data, order_type);
    }
  }
  make_product_stat_sync_dirty(slot_data, {order_type, true, key});
  // TODO(any): OSSLOG

  // standard_price metrics
  {
    bool is_sale_main_slot = check_product_is_in_sale_main_slot(key, slot_data);
    if (is_sale_main_slot) {
      std::shared_ptr<metrics_standard_price_data> standard_price_metrics_data =
          mutable_standard_price_count_metrics_data(key.area_code(), key.trade_market_id(), key.trade_product_id(),
                                                    is_sale_main_slot);
      if (standard_price_metrics_data) {
        standard_price_metrics_data->standard_price = new_product_standard_price;
      }
    }
  }

  return 0;
}

int32_t global_order_manager::set_product_standard_price(
    rpc::context& ctx, const atfw::trade::SSTradeOrderProductStandardPriceSync& sync) {
  for (const auto& one_product_standard_price : sync.product_standard_price_list()) {
    const auto& key = one_product_standard_price.product_key();
    int32_t slot_id = one_product_standard_price.slot_id();
    atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
    slot_data_set_type* slot_data = nullptr;
    mutable_slot_data(ctx, key.area_code(), slot_id, false, slot_group, slot_data);
    if (!slot_group || (slot_data == nullptr)) {
      continue;
    }

    auto ret = global_order_manager::me()->set_product_standard_price(ctx, key, *slot_data,
                                                                      one_product_standard_price.standard_price_info(),
                                                                      one_product_standard_price.order_type());
    if (ret != 0) {
      FWLOGERROR("global_order_manager::me()->set_product_standard_price failed by ret:{}", ret);
    }
  }

  return 0;
}

void global_order_manager::make_product_stat_sync_dirty(slot_data_set_type& slot_data,
                                                        const distribution_order_idx& order_idx) {
  const auto& key = order_idx.key;
  auto market_cfg = excel::get_ExcelTradeMarket_by_id(key.trade_market_id());
  if (!market_cfg) {
    return;
  }

  const bool is_order_type_supported =
      (market_cfg->market_type() == PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS &&
       (order_idx.order_type == static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder) ||
        order_idx.order_type == static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kSalesOrder))) ||
      (market_cfg->market_type() == PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_AUCTION &&
       order_idx.order_type == static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kAuctionOrder));
  if (!is_order_type_supported) {
    return;
  }

  FWLOGDEBUG("ORDER_SYNC make_product_stat_sync_dirty area_code {} slot_id {} {} {} {}", slot_data.area_code,
             slot_data.slot_id, order_idx.key.ShortDebugString(), order_idx.need_standard_price_info,
             order_idx.order_type);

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

  if (it_find != pending_key_vector.end()) {
    it_find->need_standard_price_info = it_find->need_standard_price_info || order_idx.need_standard_price_info;
    return;
  }
  pending_key_vector.emplace_back(order_idx);
}

void global_order_manager::save_product_stat_info(slot_data_set_type& slot_data,
                                                  const distribution_order_idx& order_idx,
                                                  atfw::trade::trade_product_distribution_order_detail& out_stat,
                                                  int64_t cycle_id /*= 0*/) {
  const auto& key = order_idx.key;
  out_stat.set_order_type(order_idx.order_type);
  protobuf_copy_message(*out_stat.mutable_product_key(), key);
  // 取之前要先判断是否存在，不存在(version=0)需要重置version
  auto& local_stat_data = slot_data.local_slot_product_price_stat_index[key];
  if (local_stat_data.version() == 0) {
    local_stat_data.set_version((atfw::util::time::time_utility::get_sys_now() * 1000000) +
                                atfw::util::time::time_utility::get_now_usec());
    mark_slot_order_type_dirty(slot_data, order_idx.order_type);
  }
  out_stat.set_order_slot_id(slot_data.slot_id);
  out_stat.set_order_slot_data_version(local_stat_data.version());

  int32_t calculate_pool_id = get_calculate_pool_id_by_market_id(key.trade_market_id());
  // 最新价可能滞后，按快照所属的周期计算结束时间。没有基准价时保留下一次计算时间。
  const int64_t snapshot_cycle = cycle_id == 0 ? get_current_product_standard_price_calculate_cycle_ts(key) : cycle_id;
  out_stat.set_cycle_id(snapshot_cycle);
  out_stat.mutable_cycle_begin_time()->set_seconds(snapshot_cycle);
  if (snapshot_cycle == 0) {
    out_stat.mutable_cycle_end_time()->set_seconds(
        get_next_product_standard_price_calculate_cycle_ts_by_calculate_pool_id(key.area_code(), calculate_pool_id));
  } else {
    const auto interval = get_product_standard_price_calculate_duration_ts_by_calculate_pool_id(calculate_pool_id);
    const auto limit = std::numeric_limits<int64_t>::max();
    out_stat.mutable_cycle_end_time()->set_seconds(snapshot_cycle > limit - interval ? limit
                                                                                     : snapshot_cycle + interval);
  }

  // 成交数据统计
  if (local_stat_data.has_local_deal_summary() && local_stat_data.timestamp().seconds() == out_stat.cycle_id()) {
    protobuf_copy_message(*out_stat.mutable_order_deal_statistics(),
                          local_stat_data.local_deal_summary().deal_statistics());
  } else {
    const auto& pending = local_stat_data.pending_deal_cycles();
    auto found = pending.find(out_stat.cycle_id());
    if (found != pending.end()) {
      protobuf_copy_message(*out_stat.mutable_order_deal_statistics(), found->second.deal_statistics());
    }
  }

  // 档位数据
  save_order_price_stat_brief(slot_data, key, *out_stat.mutable_price_ranges(),
                              out_stat.mutable_product_single_price_statistics());

  // 价格池数据
  if (order_idx.need_standard_price_info) {
    auto standard_price_ptr = get_current_product_standard_price_info_by_product_key(key);
    if (standard_price_ptr) {
      protobuf_copy_message(*out_stat.mutable_price_pool(), *standard_price_ptr);
    }
  }

  // 确定指定周期idx 指定的是基准价信息(优先级最高)
  if (cycle_id > 0) {
    atfw::trade::DTradeStandardPriceKey price_key;
    price_key.set_area_code(key.area_code());
    price_key.set_price_pool_id(get_calculate_pool_id_by_market_id(key.trade_market_id()));
    price_key.set_trade_product_id(key.trade_product_id());

    auto standard_price_iter = global_calculate_pool_standard_price_history_.find(price_key);
    if (standard_price_iter != global_calculate_pool_standard_price_history_.end()) {
      auto& standard_price_info_map = standard_price_iter->second;
      auto cycle_it_find = standard_price_info_map.find(cycle_id);
      if (cycle_it_find != standard_price_info_map.end()) {
        auto standard_price_info_by_cycle = cycle_it_find->second;
        if (standard_price_info_by_cycle) {
          protobuf_copy_message(*out_stat.mutable_price_pool(), *standard_price_info_by_cycle);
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
                                                    const order_ticket::ptr_type& order_ticket_ptr, int64_t total_price,
                                                    int64_t total_count, int64_t unit_price,
                                                    int32_t premium_rate /*= 0*/) {
  if (!order_ticket_ptr) {
    FCTXLOGERROR(ctx, "Missing order ticket for deal in area {} slot {}", area_id, slot_id);
    return;
  }
  const auto& key = order_ticket_ptr->get_product_key();
  // 成交按实际成交时间归档，不能用尚未刷新到本服的基准价时间戳。
  auto current_cycle_ts = get_current_product_standard_price_calculate_cycle_ts_by_calculate_pool_id(
      key.area_code(), get_calculate_pool_id_by_market_id(key.trade_market_id()));
  if (current_cycle_ts < 0) {
    FWLOGERROR("get_current_product_standard_price_calculate_cycle_ts failed by product:{}:{}:{}", key.area_code(),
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

  if (!slot_group || (slot_data == nullptr)) {
    return;
  }

  if (!check_slot_readyable_by_order_type(*slot_data, order_ticket_ptr->get_order_type())) {
    FWLOGWARNING("check_slot_readyable_by_order_type failed by slot_id:{} order_type:{}", slot_id,
                 order_ticket_ptr->get_order_type());
    return;
  }
  auto& product_stats_info = slot_data->local_slot_product_price_stat_index[key];
  // 当前周期变化，数据转存到pending_deal_cycles
  if (product_stats_info.has_timestamp() && product_stats_info.timestamp().seconds() != current_cycle_ts) {
    if (product_stats_info.has_local_deal_summary()) {
      auto& pending = *product_stats_info.mutable_pending_deal_cycles();
      pending[product_stats_info.timestamp().seconds()] = product_stats_info.local_deal_summary();
      product_stats_info.clear_local_deal_summary();
    }
    product_stats_info.clear_timestamp();
  }
  if (!product_stats_info.has_timestamp()) {
    // 调时可能重新进入尚未结算的周期，先取回原来的成交，避免下次切换时覆盖。
    auto& pending = *product_stats_info.mutable_pending_deal_cycles();
    auto existing = pending.find(current_cycle_ts);
    if (existing != pending.end()) {
      product_stats_info.mutable_local_deal_summary()->Swap(&existing->second);
      pending.erase(existing);
    }
    product_stats_info.mutable_timestamp()->set_seconds(current_cycle_ts);
  }

  // 准备增加统计数据
  auto& local_summary_info = *product_stats_info.mutable_local_deal_summary();
  auto* local_stat_info = local_summary_info.mutable_local_deal();

  local_stat_info->set_total_price(add_deal_stat(local_stat_info->total_price(), total_price));
  local_stat_info->set_total_count(add_deal_stat(local_stat_info->total_count(), total_count));
  if (unit_price > local_stat_info->max_price()) {
    local_stat_info->set_max_price(unit_price);
  }

  if (unit_price > 0 && (0 == local_stat_info->min_price() || unit_price < local_stat_info->min_price())) {
    local_stat_info->set_min_price(unit_price);
  }

  increase_local_slot_stat_version(*slot_data, key);
  // 成交单数
  auto* sales_stats_info = local_summary_info.mutable_deal_statistics();
  sales_stats_info->set_deal_count(add_deal_stat(sales_stats_info->deal_count(), 1));
  // 最大溢价比例 (同质化交易 不存在溢价比例)
  if (premium_rate > sales_stats_info->max_premium_price_rate()) {
    sales_stats_info->set_max_premium_price_rate(premium_rate);
  }

  mark_slot_order_type_dirty(*slot_data, order_ticket_ptr->get_order_type());
  make_product_stat_sync_dirty(*slot_data, {order_ticket_ptr->get_order_type(), false, key});
  // TODO(any): OSSLOG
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
  const auto& key = req.product_key();
  int32_t slot_id = req.slot_id(), order_type = req.order_type();
  bool need_clear_cache = req.need_clear_cache();

  rsp.Clear();
  protobuf_copy_message(*rsp.mutable_ss_req(), req);
  auto& out_stat = *rsp.mutable_statistics_info();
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
    if (!slot_group || (slot_data == nullptr)) {
      ret = PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
      break;
    }

    if (!check_slot_readyable_by_order_type(*slot_data, order_type)) {
      ret = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SLOT_MOVE_OUT_SAVE_WAIT;
      break;
    }

    const auto cycle = req.calculate_cycle_idx();
    if (cycle != 0) {
      // 切主保护期内或分片数据尚未加载时，不能把缺失的成交当成零成交。
      if ((order_type == atfw::trade::DTradeOrderTicketMeta::kSalesOrder &&
           !is_slot_local_sales_slot_running(*slot_data)) ||
          (order_type == atfw::trade::DTradeOrderTicketMeta::kAuctionOrder &&
           !is_slot_local_auction_slot_running(*slot_data))) {
        ret = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY;
        break;
      }
      const auto pool = get_calculate_pool_id_by_market_id(key.trade_market_id());
      const auto current =
          get_current_product_standard_price_calculate_cycle_ts_by_calculate_pool_id(key.area_code(), pool);
      if (need_clear_cache || pool <= 0 || cycle < 0 || cycle > current) {
        ret = PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
        break;
      }
      // 调整周期后，仍按成交时的起点读取尚未回收的统计。
      const auto found = slot_data->local_slot_product_price_stat_index.find(key);
      if (found != slot_data->local_slot_product_price_stat_index.end()) {
        const auto& stats = found->second;
        if (stats.timestamp().seconds() == cycle && stats.has_local_deal_summary()) {
          *out_stat.mutable_local_deal_summary() = stats.local_deal_summary();
        } else {
          auto pending = stats.pending_deal_cycles().find(cycle);
          if (pending != stats.pending_deal_cycles().end()) {
            *out_stat.mutable_local_deal_summary() = pending->second;
          }
        }
      }
      // 仅在没有统计时用当前配置判断该起点能否作为空周期返回。
      const int64_t start = tradesvr_order_get_service_cfg().global_standard_price_calculate_cycle_start_time_point();
      if (!out_stat.has_local_deal_summary() &&
          (cycle < start ||
           (current - cycle) % get_product_standard_price_calculate_duration_ts_by_calculate_pool_id(pool) != 0)) {
        ret = PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
        break;
      }
      out_stat.mutable_timestamp()->set_seconds(cycle);
      rsp.set_cycle_finished(cycle < current);
      break;
    }
    auto& local_stat_info = slot_data->local_slot_product_price_stat_index[key];
    if (local_stat_info.has_local_deal_summary()) {
      protobuf_copy_message(*out_stat.mutable_local_deal_summary(), local_stat_info.local_deal_summary());
    }
    // 统计数据也拉取，但只拉取汇总数据，索引不拉去
    save_order_price_stat_brief(*slot_data, key, *out_stat.mutable_order_price()->mutable_price_ranges(), nullptr);

    // TODO(any): OSSLOG

    if (need_clear_cache) {
      increase_local_slot_stat_version(*slot_data, key);
      local_stat_info.clear_timestamp();

      local_stat_info.clear_local_deal_summary();
      // 不能清理拍卖行的交易统计数据 由交易行的单独统计接口来处理
      // 保留继承挂单数据 on_sale_info_list
    }

    // save to db
    mark_slot_order_type_dirty(*slot_data, order_type);
  } while (false);

  if (ret != 0) {
    rsp.set_error_code(ret);
  }

  return ret;
}

void global_order_manager::update_calculate_pool_price_info(
    const atfw::trade::DTradeStandardPriceKey& price_key,
    const atfw::trade::trade_product_standard_price_summary& standard_price_summary,
    bool opt_standard_price_cache /*= true*/) {
  try_update_calculate_pool_price_info(price_key, standard_price_summary, opt_standard_price_cache);
}

bool global_order_manager::try_update_calculate_pool_price_info(
    const atfw::trade::DTradeStandardPriceKey& price_key,
    const atfw::trade::trade_product_standard_price_summary& standard_price_summary, bool opt_standard_price_cache) {
  FWLOGDEBUG("update_calculate_pool_price_info by price_key:{}:{}:{} standard_price_summary:{}", price_key.area_code(),
             price_key.price_pool_id(), price_key.trade_product_id(), standard_price_summary.Utf8DebugString().c_str());

  const auto cycle = standard_price_summary.total_standard_price().timestamp().seconds();
  auto& history = global_calculate_pool_standard_price_history_[price_key];
  auto entry = history.find(cycle);
  if (entry == history.end() || !entry->second) {
    auto summary = atfw::memory::object_allocator::make_strong_rc<atfw::trade::trade_product_standard_price_summary>();
    if (!summary) {
      FWLOGERROR("Cannot allocate price summary for cycle {} price_key:{}:{}:{}", cycle, price_key.area_code(),
                 price_key.price_pool_id(), price_key.trade_product_id());
      return false;
    }
    protobuf_copy_message(*summary, standard_price_summary);
    history[cycle] = std::move(summary);
  } else if (entry->second->version() > standard_price_summary.version()) {
    return true;
  } else {
    protobuf_copy_message(*entry->second, standard_price_summary);
  }

  if (opt_standard_price_cache) {
    check_and_eliminate_trade_pool_standard_price_info(price_key);
  }
  return true;
}

void global_order_manager::check_and_eliminate_trade_pool_standard_price_info(
    const atfw::trade::DTradeStandardPriceKey& price_key) {
  auto it_find = global_calculate_pool_standard_price_history_.find(price_key);
  if (it_find == global_calculate_pool_standard_price_history_.end()) {
    return;
  }

  auto& standard_price_info_map = it_find->second;
  // 按配置限制每个商品缓存的基准价记录数
  const auto& order_server_cfg = tradesvr_order_get_service_cfg();
  while (true) {
    if (standard_price_info_map.size() <=
        static_cast<size_t>(order_server_cfg.max_slot_cache_product_standard_price_info_records())) {
      break;
    }

    if (standard_price_info_map.empty()) {
      break;
    }

    auto oldest = standard_price_info_map.begin();
    FWLOGINFO("eliminate price_key:{}:{}:{} by cycle_idx:{} standard_price:{}", price_key.area_code(),
              price_key.price_pool_id(), price_key.trade_product_id(), oldest->first,
              oldest->second ? oldest->second->total_standard_price().standard_price() : 0);
    standard_price_info_map.erase(oldest);
  }
}

void global_order_manager::construction_trade_pool_standard_price_info(
    const atfw::trade::DTradeStandardPriceKey& price_key) {
  auto it_find = global_calculate_pool_standard_price_history_.find(price_key);
  if (it_find == global_calculate_pool_standard_price_history_.end()) {
    return;
  }

  auto& history = it_find->second;
  const size_t limit = tradesvr_order_get_service_cfg().max_slot_cache_product_standard_price_info_records();
  // 沿用至少四条历史记录才补全的规则，从最新记录向前只计算能保留的周期。
  if (history.size() > 3 && limit > 1) {
    const auto interval =
        get_product_standard_price_calculate_duration_ts_by_calculate_pool_id(price_key.price_pool_id());
    auto current = std::prev(history.end());
    for (size_t retained = 1; retained < limit && current != history.begin(); ++retained) {
      auto previous = std::prev(current);
      if (previous->first == 0 || !previous->second || previous->second->total_standard_price().standard_price() == 0 ||
          current->first < std::numeric_limits<product_standard_price_cycle_type>::min() + interval ||
          current->first - interval <= previous->first) {
        current = previous;
        continue;
      }

      const auto cycle = current->first - interval;
      if (current->second && current->second->total_standard_price().standard_price() !=
                                 previous->second->total_standard_price().standard_price()) {
        FWLOGWARNING("Different standard prices across history gap for {}:{}:{} between {} and {}",
                     price_key.area_code(), price_key.price_pool_id(), price_key.trade_product_id(), previous->first,
                     current->first);
      }
      auto summary =
          atfw::memory::object_allocator::make_strong_rc<atfw::trade::trade_product_standard_price_summary>();
      if (!summary) {
        FWLOGERROR("make_strong_rc failed");
        break;
      }
      protobuf_copy_message(*summary, *previous->second);
      summary->mutable_total_standard_price()->mutable_timestamp()->set_seconds(cycle);
      current = history.emplace_hint(current, cycle, std::move(summary));
    }
  }

  check_and_eliminate_trade_pool_standard_price_info(price_key);
}

rpc::result_void_type global_order_manager::load_all_product_standard_price_by_sales_slot(
    rpc::context& ctx, slot_data_set_type& slot_data) {
  int32_t market_type = static_cast<int32_t>(PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS);
  auto market_info_list = excel::get_ExcelTradeMarket_by_market_type(market_type);
  if (!market_info_list) {
    FWLOGERROR("excel::get_ExcelTradeMarket_by_market_type failed by market_type:{}", market_type);
    RPC_RETURN_VOID;
  }

  auto market_info_list_val = *market_info_list;
  for (const auto& market_info : market_info_list_val) {
    if (!market_info) {
      continue;
    }

    auto all_id_vector = excel::get_ExcelTradeCommodity_by_market_id(market_info->id());
    if (!all_id_vector) {
      FWLOGERROR("excel::get_ExcelTradeCommodity_by_market_id failed by market_id:{}", market_info->id());
      RPC_RETURN_VOID;
    }

    auto all_id_vector_val = *all_id_vector;
    for (auto& item : all_id_vector_val) {
      if (!item) {
        continue;
      }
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
      }
    }
  }

  RPC_RETURN_VOID;
}

bool global_order_manager::check_product_is_in_sale_slot(const atfw::trade::DTradeMarketProductKey& key,
                                                         slot_data_set_type& slot_data) const {
  if (slot_data.area_code != key.area_code()) {
    return false;
  }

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
  if (key.area_code() != slot_data.area_code) {
    return false;
  }

  size_t slot_count = atfw::trade_api::get_sales_slot_count(key);
  if (slot_count <= 0) {
    FWLOGERROR("get_sales_slot_count failed by proudct: {} : {} : {}", key.area_code(), key.trade_market_id(),
               key.trade_product_id());
    return false;
  }

  if (!is_slot_local_sales_slot_running(slot_data)) {
    return false;
  }

  int32_t sale_main_slot_id = atfw::trade_api::get_sales_slot_id(key, 0);
  auto server_node = atfw::trade_api::get_server_node_of_sales_slot(key.area_code(), sale_main_slot_id);
  if (!server_node) {
    FWLOGERROR("get_server_node_of_sales_slot failed by area_code:{} slot_id:{}", key.area_code(), sale_main_slot_id);
    return false;
  }

  if (server_node->get_discovery_info().id() != logic_config::me()->get_local_server_id()) {
    return false;
  }

  return atfw::trade_api::get_sales_slot_id(key, 0) == slot_data.slot_id;
}

void global_order_manager::increase_local_slot_stat_version(slot_data_set_type& slot_data,
                                                            const atfw::trade::DTradeMarketProductKey& key) {
  auto& local_stat_data = slot_data.local_slot_product_price_stat_index[key];
  local_stat_data.set_version(add_deal_stat(local_stat_data.version(), 1));
}

int64_t global_order_manager::get_local_slot_stat_version(const slot_data_set_type& slot_data,
                                                          const atfw::trade::DTradeMarketProductKey& key) {
  auto it_find = slot_data.local_slot_product_price_stat_index.find(key);
  if (it_find == slot_data.local_slot_product_price_stat_index.end()) {
    return 0;
  }

  const auto& local_stat_info = it_find->second;
  return local_stat_info.version();
}

void global_order_manager::update_product_onsale_info(
    rpc::context& ctx, const order_ticket::ptr_type& order_ticket_ptr,
    EnProductOnSaleUpdateType type /*= EnProductOnSaleUpdateType::kAdd*/) {
  if (type == EnProductOnSaleUpdateType::kDel && order_ticket_ptr.get() == repricing_sales_ticket_) {
    return;
  }

  FWLOGDEBUG("update_product_onsale_info by product:{}:{}:{} type:{} order_ticket_id:{}",
             order_ticket_ptr->get_product_key().area_code(), order_ticket_ptr->get_product_key().trade_market_id(),
             order_ticket_ptr->get_product_key().trade_product_id(), static_cast<int32_t>(type),
             order_ticket_ptr->get_order_ticket_id());
  atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
  slot_data_set_type* slot_data = nullptr;
  mutable_slot_data(ctx, order_ticket_ptr->get_area_code(), order_ticket_ptr->get_slot_id(), false, slot_group,
                    slot_data);
  if (!slot_group || (slot_data == nullptr)) {
    FWLOGERROR("mutable_slot_data failed by area_code:{} slot_id:{}", order_ticket_ptr->get_area_code(),
               order_ticket_ptr->get_slot_id());
    return;
  }

  const auto& product_key = order_ticket_ptr->get_product_key();
  const auto quote = type == EnProductOnSaleUpdateType::kDel ? std::pair<int64_t, int64_t>{0, 0}
                                                             : order_ticket_ptr->get_onsale_price();
  auto product = slot_data->local_slot_product_onsale_ticket_index.find(product_key);
  if (product == slot_data->local_slot_product_onsale_ticket_index.end()) {
    if (quote.first <= 0 || quote.second <= 0) {
      return;
    }
    product = slot_data->local_slot_product_onsale_ticket_index
                  .emplace(std::piecewise_construct, std::forward_as_tuple(product_key), std::tuple<>{})
                  .first;
  }

  auto& stats = product->second.onsale;
  const auto previous_count = stats.ticket_count();
  auto lookup = [this, &product_key](int64_t price) {
    return lookup_onsale_price_range(product_key.trade_market_id(), price);
  };
  if (!stats.update_ticket(lookup, order_ticket_ptr->get_order_ticket_id(), quote.first, quote.second)) {
    return;
  }
  if (stats.ticket_count() > previous_count) {
    global_metrics_increase_product_onsale_ticket_counter();
  } else if (stats.ticket_count() < previous_count) {
    global_metrics_decrease_product_onsale_ticket_counter();
  }

  mark_onsale_stat_dirty(*slot_data, product_key);
}

void global_order_manager::mark_onsale_stat_dirty(slot_data_set_type& slot,
                                                  const atfw::trade::DTradeMarketProductKey& key) {
  // 销售单移出索引时，订单类型可能已经清空。
  const auto order_type = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  increase_local_slot_stat_version(slot, key);
  make_product_stat_sync_dirty(slot, {order_type, false, key});
  mark_slot_order_type_dirty(slot, order_type);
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
  if (!slot_group || (slot_data == nullptr)) {
    FWLOGERROR("mutable_slot_data failed by area_code:{} slot_id:{}", order_ticket_ptr->get_area_code(),
               order_ticket_ptr->get_slot_id());
    return;
  }

  int32_t order_type = order_ticket_ptr->get_order_type();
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

void global_order_manager::sum_of_product_local_deal_stat(
    int32_t market_id, const atfw::trade::trade_product_statistics_detail_by_cycle& in_stats,
    atfw::trade::trade_product_statistics_detail_by_cycle& out_stats) {
  if (in_stats.has_local_deal_summary()) {
    const auto& summary = in_stats.local_deal_summary();
    auto* output = out_stats.mutable_local_deal_summary();
    auto& local_deal = *output->mutable_local_deal();
    SUM_OF_LOCAL_DEAL_STAT(local_deal, summary.local_deal());
    auto& deals = *output->mutable_deal_statistics();
    SUM_OF_LOCAL_DEAL_RATE_STAT(deals, summary.deal_statistics());
  }
  if (!in_stats.order_price().price_ranges().empty()) {
    order_onsale_price_statistics::merge_snapshot(get_onsale_price_rules(market_id), in_stats.order_price(),
                                                  *out_stats.mutable_order_price());
  }
}

int32_t global_order_manager::on_product_heartbeat(rpc::context& ctx,
                                                   const atfw::trade::SSTradeOrderProductHeartbeatSync& req) {
  for (const auto& heartbeat_key : req.product_hearteat()) {
    const auto& order_key = heartbeat_key.product_order_key();
    const auto& key = order_key.product_key();

    if (!atfw::trade_api::product_key_is_valid(key)) {
      continue;
    }

    atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
    slot_data_set_type* slot_data = nullptr;
    mutable_slot_data(ctx, key.area_code(), order_key.order_slot_id(), false, slot_group, slot_data);
    if (!slot_group || (slot_data == nullptr)) {
      continue;
    }

    if (order_key.order_type() == atfw::trade::DTradeOrderTicketMeta::kSalesOrder) {
      if (!is_slot_local_sales_slot_running(*slot_data)) {
        continue;
      }
    } else if (order_key.order_type() == atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder) {
      if (!is_slot_local_purchase_slot_running(*slot_data)) {
        continue;
      }
    } else if (order_key.order_type() == atfw::trade::DTradeOrderTicketMeta::kAuctionOrder) {
      if (!is_slot_local_auction_slot_running(*slot_data)) {
        continue;
      }
    } else {
      continue;
    }

    auto cur_cycle_idx = get_current_product_standard_price_calculate_cycle_ts(key);
    if (cur_cycle_idx < 0) {
      continue;
    }

    auto it_find = slot_data->local_slot_product_price_stat_index.find(key);
    if (it_find == slot_data->local_slot_product_price_stat_index.end()) {
      continue;
    }

    auto& local_stat_info = it_find->second;
    if (cur_cycle_idx > heartbeat_key.price_pool_cycle_id() ||
        local_stat_info.version() > heartbeat_key.order_slot_data_version()) {
      bool need_standard_price_info = cur_cycle_idx > heartbeat_key.price_pool_cycle_id();
      // sync to index
      make_product_stat_sync_dirty(*slot_data, {order_key.order_type(), need_standard_price_info, key});

      FWLOGDEBUG("ORDER_SYNC Product slot_id {} local cycle {} version {}. sync cycle {} version {}",
                 slot_data->slot_id, cur_cycle_idx, local_stat_info.version(), heartbeat_key.price_pool_cycle_id(),
                 heartbeat_key.order_slot_data_version());
    }
  }

  return 0;
}

rpc::result_code_type global_order_manager::on_gm_get_price_key_standard_price(
    rpc::context& /*ctx*/, const atfw::trade::DTradeStandardPriceKey& price_key,
    atfw::trade::trade_product_standard_price_by_price_key& info) {
  auto standard_price_info_ptr = get_current_product_standard_price_info_by_price_key(price_key);
  if (!standard_price_info_ptr) {
    FWLOGWARNING("get_current_product_standard_price_info_by_price_key failed by price_key:{}:{}:{}",
                 price_key.area_code(), price_key.price_pool_id(), price_key.trade_product_id());
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM);
  }

  protobuf_copy_message(*info.mutable_price_key(), price_key);
  protobuf_copy_message(*info.mutable_standard_price(), standard_price_info_ptr->total_standard_price());

  RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}

void global_order_manager::on_stat_product_auction_order_deal(rpc::context& ctx, int32_t area_id, int32_t slot_id,
                                                              const order_ticket::ptr_type& order_ticket_ptr,
                                                              const atfw::trade::DTradeAuctionMeta& auction_ticket,
                                                              int64_t total_price, int64_t total_count,
                                                              int64_t unit_price) {
  if (!order_ticket_ptr) {
    FCTXLOGERROR(ctx, "Missing auction ticket for deal in area {} slot {}", area_id, slot_id);
    return;
  }
  const auto& key = order_ticket_ptr->get_product_key();
  FWLOGDEBUG(
      "on_stat_product_auction_order_deal by slot_id:{} total_price:{} total_count:{} product:{}:{}:{} "
      "order_ticket_id:{}"
      "unit_price:{}",
      slot_id, total_price, total_count, key.area_code(), key.trade_market_id(), key.trade_product_id(),
      order_ticket_ptr->get_order_ticket_id(), unit_price);
  // 只统计正溢价，先比较再相减，避免异常价格导致差值溢出或除以非正数。
  const auto origin_price = auction_ticket.auction_order_meta().origin_price();
  const auto bid_price = auction_ticket.bid_order_meta().price();
  const auto premium_rate =
      origin_price > 0 && bid_price > origin_price ? (bid_price - origin_price) / origin_price : 0;
  const auto bounded_rate = std::min<int64_t>(premium_rate, std::numeric_limits<int32_t>::max());
  update_product_deal_info(ctx, area_id, slot_id, order_ticket_ptr, total_price, total_count, unit_price,
                           static_cast<int32_t>(bounded_rate));
}

int32_t global_order_manager::get_top_sale_and_top_premium_product_by_last_calculate_cycle(
    rpc::context&, int32_t area_code, int32_t market_id, size_t sale_top_n, size_t premium_top_n,
    ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeMarketProductKey>* sale_out_ptr,
    ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeMarketProductKey>* premium_out_ptr) const {
  const auto market_key = std::make_pair(area_code, market_id);
  auto append_top = [&market_key](const auto& rankings, size_t count,
                                  ::google::protobuf::RepeatedPtrField<atfw::trade::DTradeMarketProductKey>* output) {
    auto market_rank = rankings.find(market_key);
    if (output == nullptr || market_rank == rankings.end()) {
      return;
    }
    for (const auto& bucket : market_rank->second) {
      for (const auto& key : bucket.second) {
        if (count == 0) {
          return;
        }
        protobuf_copy_message(*output->Add(), key);
        --count;
      }
    }
  };
  append_top(global_top_sale_product_info_, sale_top_n, sale_out_ptr);
  append_top(global_top_premium_product_info_, premium_top_n, premium_out_ptr);
  return 0;
}

void global_order_manager::add_io_event_busy() noexcept {
  if (last_process_slot_timepoint_ == io_events_protect_current_tick_) {
    return;
  }
  io_events_protect_current_tick_ = last_process_slot_timepoint_;

  const auto& order_server_cfg = tradesvr_order_get_service_cfg();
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
      protobuf_to_system_clock(order_server_cfg.io_events_protect_interval());
  if (resume_interval <= std::chrono::milliseconds{0}) {
    resume_interval = std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds{1});
  }

  io_events_protect_resume_timepoint_ = atfw::util::time::time_utility::sys_now() + resume_interval;
}

void global_order_manager::resume_io_event_busy() noexcept {
  if (atfw::util::time::time_utility::sys_now() < io_events_protect_resume_timepoint_) {
    return;
  }

  const auto& order_server_cfg = tradesvr_order_get_service_cfg();
  std::chrono::system_clock::duration resume_interval =
      protobuf_to_system_clock(order_server_cfg.io_events_protect_interval());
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

  auto all_id_vector = excel::get_ExcelTradeCommodity_by_market_id(market_id);
  if (!all_id_vector) {
    FWLOGERROR("excel::get_ExcelTradeCommodity_by_market_id failed by market_id:{}", market_id);
    RPC_RETURN_VOID;
  }
  const auto deployment_environment = static_cast<std::string>(logic_config::me()->get_deployment_environment_name());
  global_top_sale_product_map_type::mapped_type top_sales;
  global_top_premium_product_map_type::mapped_type top_premiums;
  for (const auto& item : *all_id_vector) {
    if (!item) {
      continue;
    }

    std::vector<rpc::db::table_trade_product_histogram::table_trade_product_histogram_list_message> records;
    global_metrics_increase_io_counter();
    int32_t res = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_product_histogram::get_all(
        ctx, deployment_environment, area_code, market_id, item->id(), records));
    if (res == PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND || res == PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND) {
      continue;
    }
    if (res < 0) {
      if (res == PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT || res == PROJECT_NAMESPACE_ID::EN_ERR_TIMEOUT) {
        add_io_event_busy();
      }
      FCTXLOGERROR(ctx, "load product histogram {}:{}:{} failed, result: {}", area_code, market_id, item->id(), res);
      RPC_RETURN_VOID;
    }

    const PROJECT_NAMESPACE_ID::table_trade_product_histogram* latest = nullptr;
    for (const auto& record : records) {
      if (record.message && (latest == nullptr || (*record.message)->timestamp() > latest->timestamp())) {
        latest = record.message->get();
      }
    }
    if (latest == nullptr) {
      continue;
    }
    const auto& metric = latest->product_metric();
    if (metric.statistics_of_cycle().has_local_deal_summary()) {
      const auto& summary = metric.statistics_of_cycle().local_deal_summary();
      top_sales[summary.deal_statistics().deal_count()].emplace_back(metric.product_key());
      top_premiums[summary.deal_statistics().max_premium_price_rate()].emplace_back(metric.product_key());
    }
  }
  const auto market_key = std::make_pair(area_code, market_id);
  global_top_sale_product_info_[market_key].swap(top_sales);
  global_top_premium_product_info_[market_key].swap(top_premiums);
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
    if (!market_info) {
      continue;
    }

    ret = cb(market_info->id());
    if (ret < 0) {
      break;
    }
  }

  return ret;
}

void global_order_manager::handle_pending_product_stat_info(rpc::context& ctx) {
  next_global_product_onsale_stat_sync_timepoint_ =
      atfw::util::time::time_utility::sys_now() +
      std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds{1});

  std::map<atfw::util::memory::strong_rc_ptr<atfw::atapp::etcd_discovery_node>,
           std::pair<int32_t, atfw::trade::SSTradeProductDistributionOrderSlotChangeSync>>
      sync_list;
  const auto& order_server_cfg = tradesvr_order_get_service_cfg();
  int32_t limit_unit_counter = order_server_cfg.max_product_distribution_order_unit_limit();

  for (auto iter = global_pending_sync_product_stat_by_slot_.begin();
       iter != global_pending_sync_product_stat_by_slot_.end();) {
    const auto& slot_key = iter->first;
    atfw::util::memory::strong_rc_ptr<slot_data_group_type> slot_group;
    slot_data_set_type* slot_data_ptr = nullptr;
    mutable_slot_data(ctx, slot_key.first, slot_key.second, false, slot_group, slot_data_ptr);

    if (!slot_group || (slot_data_ptr == nullptr)) {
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
        if (main_index_slot_id <= 0) {
          break;
        }

        auto index_server_node = atfw::trade_api::get_server_node_of_index_slot(
            key.area_code(), main_index_slot_id, logic_hpa_discovery_select_mode::kReady);
        if (!index_server_node) {
          break;
        }

        auto& sync_pair = sync_list[index_server_node];
        auto& sync = sync_pair.second;

        save_product_stat_info(slot_data, distribution_order, *sync.add_product_order_slot());

        // 超限的先发出去
        if (++sync_pair.first >= limit_unit_counter) {
          auto result = rpc::trade_index::oneway::sync_product_distribution_order_slot(ctx, *index_server_node, sync);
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

    iter = global_pending_sync_product_stat_by_slot_.erase(iter);
  }

  // 发送剩余包
  for (auto& pair : sync_list) {
    const auto& server_node = *pair.first;
    auto& sync_pair = pair.second;
    auto& sync = sync_pair.second;
    if (sync_pair.first > 0) {
      auto result = rpc::trade_index::oneway::sync_product_distribution_order_slot(ctx, server_node, sync);
      if (result != 0) {
        FWLOGERROR("sync_product_distribution_order_slot failed by dest_server_id:{}",
                   server_node.get_discovery_info().id());
      }
    }
  }
}

global_order_manager::distribution_order_idx::distribution_order_idx(
    int32_t type, bool need_standard_price, const atfw::trade::DTradeMarketProductKey& product_key)
    : order_type(type), need_standard_price_info(need_standard_price) {
  protobuf_copy_message(key, product_key);
}

global_order_manager::product_standard_price_sync_key::product_standard_price_sync_key(
    int32_t slot_idx, int32_t type, const atfw::trade::DTradeMarketProductKey& product_key)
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
    for (const auto& slot_data : slot_data_group.slots) {
      auto slot_id = slot_data.slot_id;

      // 当前周期的slot价格信息local_slot_product_price_stat_index
      for (const auto& product_price_stat : slot_data.local_slot_product_price_stat_index) {
        auto cycle_id = product_price_stat.second.timestamp().seconds();
        const auto& key = product_price_stat.first;
        auto product = slot_data.local_slot_product_onsale_ticket_index.find(key);
        if (product == slot_data.local_slot_product_onsale_ticket_index.end()) {
          continue;
        }
        for (const auto& range : product->second.onsale.ranges()) {
          if (current_log_count >= max_log_count) {
            break;
          }
          FWLOGDEBUG("STATUS {}:{}:{} slot_id {} cycle_id {} price [{}, {}] count {}", key.area_code(),
                     key.trade_market_id(), key.trade_product_id(), slot_id, cycle_id, range.first, range.second.high,
                     range.second.ticket_count);
          ++current_log_count;
        }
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
  if (logic_module == nullptr) {
    FWLOGERROR("[HPA]: fail to logic_server_last_common_module.return");
    return;
  }
  auto hpa_controller = logic_module->get_hpa_controller();
  if (!hpa_controller) {
    FWLOGERROR("[HPA]: fail to get_hpa_controller.return");
    return;
  }
  hpa_controller->set_on_setup_custom_policy(
      "product_sales_order", [](logic_hpa_controller&, const std::shared_ptr<logic_hpa_policy>& custom_policy) {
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
                      {"slot_id", static_cast<int32_t>(slot_info.first) + 1},
                  };

                  observer.observe(static_cast<int64_t>(count_info.second), attributes);
                }
              }
            });
      });
}

std::string global_order_manager::cmd_show_order_lock_status(int32_t product_id, int32_t order_type) {
  rpc::context ctx{rpc::context::create_without_task()};
  std::string info;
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
  for (auto& slot_data : lifetime->slots) {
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
        if (!ticket->fetch_lockable(ctx)) {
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
        if (!ticket->fetch_lockable(ctx)) {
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
        if (!ticket->fetch_lockable(ctx)) {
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
  start_slot_onsale_leak_checking();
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

  // global_calculate_pool_standard_price_map_type global_calculate_pool_standard_price_history_;
  count = 0;
  for (auto& data : global_calculate_pool_standard_price_history_) {
    count += data.second.size();
  }
  info += atfw::util::log::format("global_calculate_pool_standard_price_history_ {}\n", count);

  // global_top_sale_product_map_type global_top_sale_product_info_;
  count = 0;
  for (auto& data : global_top_sale_product_info_) {
    for (auto& inner : data.second) {
      count += inner.second.size();
    }
  }
  info += atfw::util::log::format("global_top_sale_product_info_ {}\n", count);

  // global_top_premium_product_map_type global_top_premium_product_info_;
  count = 0;
  for (auto& data : global_top_premium_product_info_) {
    for (auto& inner : data.second) {
      count += inner.second.size();
    }
  }
  info += atfw::util::log::format("global_top_premium_product_info_ {}\n", count);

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
    for (auto& slot_data : area_data.second->slots) {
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

      count = slot_data.local_slot_product_price_stat_index.size();
      if (count > 0) {
        info += atfw::util::log::format("area_slots_ {}:{}\tlocal_slot_product_price_stat_index {}\n", area_code,
                                        slot_id, count);
      }

      // product order cache
      count = 0;
      for (auto& data : slot_data.local_slot_product_onsale_ticket_index) {
        count += data.second.onsale.ticket_count();
      }

      if (count > 0) {
        info += atfw::util::log::format("area_slots_ {}:{}\tlocal_slot_product_onsale_ticket_index {}\n", area_code,
                                        slot_id, count);
      }
    }
  }

  // global_area_index_data_type global_index_;
  info += atfw::util::log::format("global_index_.id_index {} capacity {}\n", global_index_.id_index.size(),
                                  global_index_.id_index.capacity());

  info += atfw::util::log::format("global_index_.area_index {} capacity {}\n", global_index_.area_index.size(),
                                  global_index_.area_index.capacity());

  for (auto& data : global_index_.area_index) {
    for (auto& inner : *data.second) {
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
        auto& market_index_data = *market_data.second;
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

        if (market_price_mode_index.custom_price_index.size() > 0 ||
            market_price_mode_index.custom_price_index.capacity() > 0) {
          info += atfw::util::log::format("\t\t\tmarket_data.custom_price_index {} capacity {}\n",
                                          market_price_mode_index.custom_price_index.size(),
                                          market_price_mode_index.custom_price_index.capacity());
        }

        if (market_price_mode_index.rarity_custom_price_index.size() > 0 ||
            market_price_mode_index.rarity_custom_price_index.capacity() > 0) {
          info += atfw::util::log::format("\t\t\tmarket_data.rarity_custom_price_index {} capacity {}\n",
                                          market_price_mode_index.rarity_custom_price_index.size(),
                                          market_price_mode_index.rarity_custom_price_index.capacity());
        }

        for (auto mode : {atfw::trade::EN_TRADE_PRICE_MODE_CURRENT, atfw::trade::EN_TRADE_PRICE_MODE_FIXED}) {
          const auto& indexes = market_index_data.recommend_indexes[mode];
          if (indexes.recommend_rarity_recommend_score_index.size() > 0 ||
              indexes.recommend_rarity_recommend_score_index.capacity() > 0) {
            info +=
                atfw::util::log::format("\t\t\tmarket_data[{}].recommend_rarity_recommend_score_index {} capacity {}\n",
                                        static_cast<int>(mode), indexes.recommend_rarity_recommend_score_index.size(),
                                        indexes.recommend_rarity_recommend_score_index.capacity());
          }

          if (indexes.recommend_rarity_custom_recommend_score_index.size() > 0 ||
              indexes.recommend_rarity_custom_recommend_score_index.capacity() > 0) {
            info += atfw::util::log::format(
                "\t\t\tmarket_data[{}].recommend_rarity_custom_recommend_score_index {} capacity {}\n",
                static_cast<int>(mode), indexes.recommend_rarity_custom_recommend_score_index.size(),
                indexes.recommend_rarity_custom_recommend_score_index.capacity());
          }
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

      for (auto mode : {atfw::trade::EN_TRADE_PRICE_MODE_CURRENT, atfw::trade::EN_TRADE_PRICE_MODE_FIXED}) {
        const auto& products = type_data.product_recommend_score_index[mode];
        if (!products.empty() || products.capacity() > 0) {
          info += atfw::util::log::format("\t\ttype_data.product_recommend_score_index[{}] {} capacity {}\n",
                                          static_cast<int>(mode), products.size(), products.capacity());
        }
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
