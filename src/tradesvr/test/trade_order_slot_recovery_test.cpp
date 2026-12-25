// Copyright 2026 atframework

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/config/com.const.config.pb.h>
#include <protocol/config/com.struct.trade.config.pb.h>
#include <protocol/config/pb_header_v3.pb.h>
#include <protocol/config/trade_order.config.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <atframe/atapp.h>
#include <atframework/testing/mock_db.h>
#include <atframework/testing/mock_discovery.h>
#include <atframework/testing/mock_resource.h>
#include <atframework/testing/mock_ss.h>
#include <atframework/testing/raw_transport.h>
#include <atframework/testing/runtime.h>
#include <atframework/testing/ss_action.h>
#include <config/excel/config_manager.h>
#include <config/excel/config_set_ExcelTradeCommodity.h>
#include <config/excel/item_type_config.h>
#include <config/excel_config_trade_market_index.h>
#include <config/excel_config_wrapper.h>
#include <config/extern_service_types.h>
#include <config/logic_config.h>
#include <dispatcher/task_manager.h>
#include <frame/test_macros.h>
#include <gsl/select-gsl.h>
#include <logic/logic_server_setup.h>
#include <rpc/async_jobs/async_jobs.h>
#include <rpc/db/global_db_interface.atfw.gen.h>
#include <rpc/db/local_db_interface.atfw.gen.h>
#include <rpc/db/uuid.h>
#include <rpc/lobby/lobbysvrservice.atfw.gen.h>
#include <rpc/rpc_async_invoke.h>
#include <rpc/rpc_context.h>
#include <rpc/rpc_utils.h>
#include <rpc/trade_index/tradeindexservice.atfw.gen.h>
#include <rpc/trade_order/tradeorderservice.atfw.gen.h>
#include <rpc/transaction/dtcoordsvrservice.atfw.gen.h>
#include <time/time_utility.h>
#include <trade/sharding.h>
#include <trade/trade_algorithm.h>
#include <trade/trade_rpc.h>
#include <trade_order_fetch_lock.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "app/handle_ss_rpc_tradeorderservice.atfw.gen.h"
#include "data/order_utility.h"
#include "logic/action/task_action_product_standard_price_sync.h"
#include "logic/action/task_action_trade_gm_set.h"
#include "logic/global_order_manager.h"

// Local (hidden) like global_order_manager and the other types its coroutine frames hold: GCC reports lambdas and
// coroutine frames of a default-visibility class that have hidden-visibility fields (-Wattributes).
class ATFW_UTIL_SYMBOL_LOCAL trade_order_slot_recovery_test {
 public:
  static void reload_onsale_price_rules() { global_order_manager::me()->reload_onsale_price_rules(); }

  static excel::valid_price_rules_ptr cached_price_rules(int32_t market_id) {
    const auto& cache = global_order_manager::me()->market_onsale_price_rules_;
    auto it = cache.find(market_id);
    return it == cache.end() ? nullptr : it->second;
  }

  static rpc::result_code_type open_order_slot(rpc::context& ctx, int32_t area, int32_t slot_id, int32_t order_type) {
    auto& manager = *global_order_manager::me();
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> lifetime;
    global_order_manager::slot_data_set_type* slot = nullptr;
    auto result = manager.mutable_slot_data(ctx, area, slot_id, false, lifetime, slot);
    if (result < 0) RPC_RETURN_CODE(result);
    auto* db_data = manager.get_slot_order_type_db_data(*slot, order_type).second;
    if (db_data == nullptr) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM);
    db_data->service_instance_id = logic_config::me()->get_local_server_id();
    RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(manager.process_slot_load_by_type_internal(ctx, *slot, order_type)));
  }

  static void close_order_slot(rpc::context& ctx, int32_t area, int32_t slot_id) {
    auto& manager = *global_order_manager::me();
    if (manager.area_slots_.find(area) == manager.area_slots_.end()) return;
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> lifetime;
    global_order_manager::slot_data_set_type* slot = nullptr;
    if (manager.mutable_slot_data(ctx, area, slot_id, false, lifetime, slot) < 0 || slot == nullptr) return;
    const auto tickets = slot->slot_order_ticket_id_index;
    for (const auto& entry : tickets) {
      manager.process_recycle_order_ticket(ctx, entry.second, true);
    }
    for (auto* db_data : {&slot->sales_db_data, &slot->purchase_db_data, &slot->auction_db_data}) {
      db_data->service_instance_id = 0;
      db_data->db_data_version = 0;
    }
    manager.process_slot_data_cleanup(*slot);
    manager.refresh_order_index(ctx);
    manager.tick_broadcast(ctx);
  }

  static int64_t protect_slot_order_type(rpc::context& ctx, const atfw::trade::trade_order_ticket_key& key) {
    auto& manager = *global_order_manager::me();
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> lifetime;
    global_order_manager::slot_data_set_type* slot = nullptr;
    if (manager.mutable_slot_data(ctx, key.area_code(), key.slot_id(), false, lifetime, slot) < 0 || slot == nullptr) {
      return -1;
    }
    auto* slot_data = manager.get_slot_order_type_db_data(*slot, key.order_type()).second;
    if (slot_data == nullptr) return -1;
    slot_data->writable_timepoint = ctx.logical_now() + std::chrono::minutes{1};
    return manager.slot_distribute_etcd_next_revision_;
  }

  static rpc::result_code_type load_standard_price(rpc::context& ctx, const atfw::trade::DTradeStandardPriceKey& key) {
    auto& manager = *global_order_manager::me();
    manager.pending_db_load_price_key_.emplace(key, ctx.get_task_context().task_id);
    auto cleanup = gsl::finally([&] { manager.pending_db_load_price_key_.erase(key); });
    RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(manager.load_trade_market_calculate_pool_standard_price_db(ctx, key)));
  }

  static void clear_standard_price(const atfw::trade::DTradeStandardPriceKey& key) {
    global_order_manager::me()->global_calculate_pool_standard_price_history_.erase(key);
  }

  static void check_standard_price_reload_with_retry(rpc::context& ctx, atfw::testing::mock_db& database,
                                                     const atfw::trade::DTradeStandardPriceKey& key) {
    auto& manager = *global_order_manager::me();
    auto clear_load_state = gsl::finally([&] {
      manager.pending_db_load_price_key_.erase(key);
      manager.failed_db_load_price_key_.erase(key);
      manager.finished_db_load_price_key_.erase(key);
    });
    const auto before = manager.get_current_product_standard_price_info_by_price_key(key);
    CASE_EXPECT_TRUE(!!before);

    int reads = 0;
    auto storage = database.mock_table("table_trade_product_price_pool");
    storage.on(atfw::testing::mock_db::op_type::kl_get_all, [&](atfw::testing::db_table_context& call) {
      if (++reads != 1) return false;
      call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
      return true;
    });
    manager.pending_db_load_price_key_.emplace(key, 0);
    manager.async_load_trade_market_calculate_pool_standard_price_db(ctx, key);
    CASE_EXPECT_EQ(1, reads);
    CASE_EXPECT_EQ(1U, manager.failed_db_load_price_key_.count(key));
    CASE_EXPECT_EQ(1U, manager.pending_db_load_price_key_.count(key));
    CASE_EXPECT_EQ(0U, manager.finished_db_load_price_key_.count(key));
    CASE_EXPECT_TRUE(before == manager.get_current_product_standard_price_info_by_price_key(key));

    // Shared slot callbacks can exhaust the tick budget before the price retry runs.
    decltype(manager.pending_timer_actions_) other_timer_actions;
    other_timer_actions.swap(manager.pending_timer_actions_);
    auto restore_timer_actions = gsl::finally(
        [&] { manager.pending_timer_actions_.splice(manager.pending_timer_actions_.begin(), other_timer_actions); });
    const auto run_retry = [&] {
      manager.db_load_failed_product_calculate_pool();
      auto now = ctx.logical_now();
      auto tick_start = now;
      manager.tick_pending_timer_action(ctx, now, tick_start, 1024, std::chrono::seconds{1});
    };
    int rejected_tasks = 0;
    const auto reject_load = [&](gsl::string_view name, std::chrono::system_clock::duration&) {
      if (name != "global_order_manager::load_trade_market_calculate_pool_standard_price_db") {
        return 0;
      }
      ++rejected_tasks;
      return static_cast<int>(PROJECT_NAMESPACE_ID::err::EN_SYS_BUSY);
    };
    auto reject = rpc::unit_test::mock_async_invoke(reject_load);
    run_retry();
    reject.reset();
    CASE_EXPECT_EQ(1, rejected_tasks);
    CASE_EXPECT_EQ(1, reads);
    CASE_EXPECT_EQ(1U, manager.failed_db_load_price_key_.count(key));
    CASE_EXPECT_EQ(0U, manager.pending_db_load_price_key_.at(key));

    // Kill a suspended read. A duplicate callback must not take its place before it exits.
    using price_table = PROJECT_NAMESPACE_ID::table_trade_product_price_pool;
    task_type_trait::id_type reader = 0;
    int suspended_reads = 0;
    auto hold = rpc::db::table_trade_product_price_pool::mock::get_all(
        [&](rpc::context& child, const price_table&, std::vector<std::pair<uint64_t, price_table>>&,
            rpc::unit_test::db_mock_meta&) -> rpc::result_code_type {
          ++suspended_reads;
          reader = child.get_task_context().task_id;
          auto options = dispatcher_make_default<dispatcher_await_options>();
          options.sequence = reader;
          RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(rpc::custom_wait(child, &reader, options)));
        });
    run_retry();
    CASE_EXPECT_NE(0U, reader);
    CASE_EXPECT_EQ(reader, manager.pending_db_load_price_key_.at(key));
    manager.async_load_trade_market_calculate_pool_standard_price_db(ctx, key);
    CASE_EXPECT_EQ(1, suspended_reads);
    // A stale timer must not mark the current reader as failed when task creation is unavailable.
    {
      auto busy = rpc::unit_test::mock_async_invoke(reject_load);
      manager.async_load_trade_market_calculate_pool_standard_price_db(ctx, key);
      CASE_EXPECT_EQ(1, rejected_tasks);
      CASE_EXPECT_EQ(0U, manager.failed_db_load_price_key_.count(key));
      CASE_EXPECT_EQ(reader, manager.pending_db_load_price_key_.at(key));
    }
    if (reader != 0 && reader != ctx.get_task_context().task_id) {
      CASE_EXPECT_EQ(0, task_manager::me()->get_native_manager()->kill(reader));
    }
    hold.reset();
    CASE_EXPECT_EQ(1U, manager.failed_db_load_price_key_.count(key));
    CASE_EXPECT_EQ(0U, manager.finished_db_load_price_key_.count(key));
    CASE_EXPECT_TRUE(before == manager.get_current_product_standard_price_info_by_price_key(key));

    run_retry();
    CASE_EXPECT_EQ(2, reads);
    CASE_EXPECT_EQ(0U, manager.failed_db_load_price_key_.count(key));
    CASE_EXPECT_EQ(0U, manager.pending_db_load_price_key_.count(key));
    CASE_EXPECT_EQ(1U, manager.finished_db_load_price_key_.count(key));
    run_retry();
    CASE_EXPECT_EQ(2, reads);
  }

  static void check_standard_price_area_reload(rpc::context& ctx, atfw::testing::mock_db& database,
                                               const atfw::trade::DTradeStandardPriceKey& key) {
    auto& manager = *global_order_manager::me();
    auto* areas = logic_config::me()->mutable_logic_cfg()->mutable_trade()->mutable_available_area_code();
    const auto saved_areas = *areas;
    decltype(manager.pending_timer_actions_) saved_actions;
    saved_actions.swap(manager.pending_timer_actions_);
    const auto reload = [&](bool enabled) {
      areas->Clear();
      if (enabled) {
        areas->Add(key.area_code());
      }
      CASE_EXPECT_EQ(0, manager.reload());
    };
    auto cleanup = gsl::finally([&] {
      reload(false);
      *areas = saved_areas;
      saved_actions.swap(manager.pending_timer_actions_);
    });

    int reads = 0;
    auto storage = database.mock_table("table_trade_product_price_pool");
    storage.on(atfw::testing::mock_db::op_type::kl_get_all, [&](atfw::testing::db_table_context& call) {
      ++reads;
      // Re-enable before the old read replies, once on success and once on timeout.
      if (reads == 3 || reads == 4 || reads == 6) {
        reload(false);
      }
      if (reads == 4 || reads == 6) {
        reload(true);
      }
      if (reads == 2 || reads == 6) {
        call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
        return true;
      }
      return false;
    });
    const auto load = [&] {
      reload(true);
      CASE_EXPECT_EQ(1U, manager.pending_db_load_price_key_.count(key));
      manager.async_load_trade_market_calculate_pool_standard_price_db(ctx, key);
    };
    load();
    reload(true);
    CASE_EXPECT_EQ(1U, manager.finished_db_load_price_key_.count(key));
    CASE_EXPECT_EQ(1U, manager.global_calculate_pool_standard_price_history_.count(key));
    CASE_EXPECT_EQ(0U, manager.pending_db_load_price_key_.count(key));
    reload(false);
    CASE_EXPECT_EQ(0U, manager.finished_db_load_price_key_.count(key));
    CASE_EXPECT_EQ(0U, manager.global_calculate_pool_standard_price_history_.count(key));

    load();
    CASE_EXPECT_EQ(1U, manager.failed_db_load_price_key_.count(key));
    reload(false);
    CASE_EXPECT_EQ(0U, manager.failed_db_load_price_key_.count(key));
    manager.db_load_failed_product_calculate_pool();
    CASE_EXPECT_EQ(0U, manager.pending_db_load_price_key_.count(key));

    load();
    CASE_EXPECT_EQ(3, reads);
    CASE_EXPECT_EQ(0U, manager.finished_db_load_price_key_.count(key));
    CASE_EXPECT_EQ(0U, manager.global_calculate_pool_standard_price_history_.count(key));
    // Timer callbacks queued before removal must not restart the load.
    auto now = ctx.logical_now();
    auto start = now;
    CASE_EXPECT_TRUE(manager.tick_pending_timer_action(ctx, now, start, 1, std::chrono::seconds{1}) > 0);
    CASE_EXPECT_EQ(3, reads);

    for (int stale_read : {4, 6}) {
      load();
      CASE_EXPECT_EQ(stale_read, reads);
      CASE_EXPECT_EQ(1U, manager.pending_db_load_price_key_.count(key));
      CASE_EXPECT_EQ(0U, manager.failed_db_load_price_key_.count(key));
      CASE_EXPECT_EQ(0U, manager.finished_db_load_price_key_.count(key));
      CASE_EXPECT_EQ(0U, manager.global_calculate_pool_standard_price_history_.count(key));
      manager.async_load_trade_market_calculate_pool_standard_price_db(ctx, key);
      CASE_EXPECT_EQ(stale_read + 1, reads);
      CASE_EXPECT_EQ(0U, manager.pending_db_load_price_key_.count(key));
      CASE_EXPECT_EQ(1U, manager.finished_db_load_price_key_.count(key));
      CASE_EXPECT_EQ(1U, manager.global_calculate_pool_standard_price_history_.count(key));
      reload(false);
    }
  }

  static void flush_product_stat_sync(rpc::context& ctx) {
    global_order_manager::me()->handle_pending_product_stat_info(ctx);
  }

  static rpc::result_code_type check_stat_flush_after_area_collection(rpc::context& ctx,
                                                                      const atfw::trade::DTradeOrderTicketMeta& sale) {
    auto& manager = *global_order_manager::me();
    const auto& product = sale.trade_product_key();
    const auto slot_id = sale.slot_id();
    const auto area = product.area_code();
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> lifetime;
    global_order_manager::slot_data_set_type* slot = nullptr;
    const auto result = manager.mutable_slot_data(ctx, area, slot_id, false, lifetime, slot);
    if (result < 0 || slot == nullptr)
      RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);

    manager.make_product_stat_sync_dirty(*slot, {sale.type_case(), false, product});
    CASE_EXPECT_EQ(1U, manager.global_pending_sync_product_stat_by_slot_.count({area, slot_id}));
    flush_product_stat_sync(ctx);
    close_order_slot(ctx, area, slot_id);
    // Closing the slot queues a real change for the removed order.
    flush_product_stat_sync(ctx);
    CASE_EXPECT_EQ(0U, manager.global_pending_sync_product_stat_by_slot_.count({area, slot_id}));
    lifetime->last_visit_time = std::chrono::system_clock::from_time_t(0);
    lifetime.reset();
    {
      std::unique_ptr<global_order_manager::area_slots_index_type> frame;
      auto now = ctx.logical_now();
      manager.tick_slot_leak_collect(ctx, frame, now);
    }
    CASE_EXPECT_EQ(0U, manager.area_slots_.count(area));
    const auto callbacks = manager.pending_timer_actions_.size();
    flush_product_stat_sync(ctx);
    CASE_EXPECT_EQ(0U, manager.area_slots_.count(area));
    CASE_EXPECT_EQ(callbacks, manager.pending_timer_actions_.size());
    CASE_EXPECT_EQ(0U, manager.global_pending_sync_product_stat_by_slot_.count({area, slot_id}));
    manager.global_pending_sync_product_stat_by_slot_.erase({area, slot_id});
    RPC_RETURN_CODE(0);
  }

  static int32_t begin_sales_move_out(rpc::context& ctx, const order_ticket::ptr_type& ticket, uint64_t next_owner) {
    auto& manager = *global_order_manager::me();
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> lifetime;
    global_order_manager::slot_data_set_type* slot = nullptr;
    auto result = manager.mutable_slot_data(ctx, ticket->get_area_code(), ticket->get_slot_id(), false, lifetime, slot);
    if (result < 0) return result;
    manager.on_slot_order_type_move_out(ctx, *slot, ticket->get_order_type());
    slot->sales_db_data.service_instance_id = next_owner;
    manager.setup_order_ticket_timer_and_price_index(ctx, ticket, false);
    return 0;
  }

  static int32_t reassign_order_slot(rpc::context& ctx, const atfw::trade::trade_order_ticket_key& key,
                                     uint64_t next_owner) {
    auto& manager = *global_order_manager::me();
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> lifetime;
    global_order_manager::slot_data_set_type* slot = nullptr;
    const auto result = manager.mutable_slot_data(ctx, key.area_code(), key.slot_id(), false, lifetime, slot);
    if (result < 0) return result;
    auto* db_data = manager.get_slot_order_type_db_data(*slot, key.order_type()).second;
    if (db_data == nullptr) return PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND;
    db_data->service_instance_id = next_owner;
    manager.on_slot_order_type_move_out(ctx, *slot, key.order_type());
    return 0;
  }

  static rpc::result_code_type save_moving_sales_slot(rpc::context& ctx, int32_t area, int32_t slot_id) {
    auto& manager = *global_order_manager::me();
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> lifetime;
    global_order_manager::slot_data_set_type* slot = nullptr;
    auto result = manager.mutable_slot_data(ctx, area, slot_id, false, lifetime, slot);
    if (result < 0) RPC_RETURN_CODE(result);
    RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(manager.process_slot_save_sales(ctx, lifetime, *slot)));
  }

  static void flush_slot_transfers(rpc::context& ctx) {
    auto& manager = *global_order_manager::me();
    manager.refresh_order_index(ctx);
    manager.tick_broadcast(ctx);
    manager.tick_notify_transfer(ctx);
  }

  static int pending_slot_transfers_for_area(int32_t area) {
    int count = 0;
    for (const auto& entry : global_order_manager::me()->pending_notify_transfer_) {
      if (entry.area_code() == area) ++count;
    }
    return count;
  }

  static void run_due_order_timers(rpc::context& ctx, const atfw::trade::trade_order_ticket_key& key) {
    auto& manager = *global_order_manager::me();
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> lifetime;
    global_order_manager::slot_data_set_type* slot = nullptr;
    const auto result = manager.mutable_slot_data(ctx, key.area_code(), key.slot_id(), false, lifetime, slot);
    CASE_EXPECT_EQ(0, result);
    if (result >= 0 && slot != nullptr) {
      manager.process_slot_timer_post(ctx, lifetime, *slot);
    }
  }

  static atfw::util::memory::weak_rc_ptr<order_ticket> collect_order_at_recycle_deadline(
      rpc::context& ctx, const atfw::trade::trade_order_ticket_key& key) {
    auto& manager = *global_order_manager::me();
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> lifetime;
    global_order_manager::slot_data_set_type* slot = nullptr;
    const auto result = manager.mutable_slot_data(ctx, key.area_code(), key.slot_id(), false, lifetime, slot);
    CASE_EXPECT_EQ(0, result);
    if (result < 0 || slot == nullptr) return {};
    const auto id = key.trade_order_ticket_id();
    CASE_EXPECT_EQ(0U, slot->slot_order_ticket_id_index.count(id));
    const auto recycled = slot->slot_order_ticket_recycle_id_index.find(id);
    CASE_EXPECT_TRUE(recycled != slot->slot_order_ticket_recycle_id_index.end());
    if (recycled == slot->slot_order_ticket_recycle_id_index.end()) return {};
    const auto ticket = atfw::util::memory::weak_rc_ptr<order_ticket>{recycled->second.second};
    const auto recycle_key = recycled->second.first;
    CASE_EXPECT_EQ(1U, slot->slot_order_ticket_recycle_timeout_index.count(recycle_key));

    using clock = atfw::util::time::time_utility;
    const auto offset = clock::get_global_now_offset();
    auto restore_clock = gsl::finally([offset] { clock::set_global_now_offset(offset); });
    const auto deadline = std::chrono::system_clock::from_time_t(recycle_key.first) + std::chrono::seconds{1};
    const auto now = ctx.logical_now();
    if (deadline > now) {
      clock::set_global_now_offset(offset + deadline - now);
    }
    manager.process_slot_timer_post(ctx, lifetime, *slot);
    CASE_EXPECT_EQ(0U, slot->slot_order_ticket_recycle_id_index.count(id));
    CASE_EXPECT_EQ(0U, slot->slot_order_ticket_recycle_timeout_index.count(recycle_key));
    return ticket;
  }

  static rpc::result_code_type check_slot_snapshot_timer_retries(rpc::context& ctx, atfw::testing::mock_db& database,
                                                                 const atfw::trade::trade_order_ticket_key& key) {
    using clock = atfw::util::time::time_utility;
    using operation = atfw::testing::mock_db::op_type;
    constexpr const char* table = "table_trade_order_ticket_slot";
    auto& manager = *global_order_manager::me();
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> lifetime;
    global_order_manager::slot_data_set_type* slot = nullptr;
    const auto result = manager.mutable_slot_data(ctx, key.area_code(), key.slot_id(), false, lifetime, slot);
    if (result < 0 || slot == nullptr)
      RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    const auto id = key.trade_order_ticket_id();
    const auto old_ticket = atfw::util::memory::weak_rc_ptr<order_ticket>{slot->find_indexed_ticket(id)};
    CASE_EXPECT_FALSE(old_ticket.expired());
    const auto offset = clock::get_global_now_offset();
    auto restore_clock = gsl::finally([offset] { clock::set_global_now_offset(offset); });
    const auto advance_to = [&](std::chrono::system_clock::time_point due) {
      clock::set_global_now_offset(clock::get_global_now_offset() + (due - ctx.logical_now()) +
                                   std::chrono::milliseconds{1});
    };
    const auto run_timer = [&] {
      manager.schedule_slot_timer(lifetime, *slot);
      auto now = ctx.logical_now();
      auto tick_start = now;
      manager.tick_pending_timer_action(ctx, now, tick_start, 1024, std::chrono::seconds{1});
    };

    int save_attempts = 0;
    int load_attempts = 0;
    auto fail_to_start =
        rpc::unit_test::mock_async_invoke([&](gsl::string_view name, std::chrono::system_clock::duration&) -> int {
          if (name == "global_order_manager.process_slot_save" && ++save_attempts == 1)
            return PROJECT_NAMESPACE_ID::err::EN_SYS_BUSY;
          if (name == "global_order_manager.process_slot_load" && ++load_attempts == 1)
            return PROJECT_NAMESPACE_ID::err::EN_SYS_BUSY;
          return 0;
        });
    CASE_EXPECT_TRUE(!!fail_to_start);
    slot->service_slot_version = manager.slot_distribute_version_;
    slot->next_save_timepoint = slot->next_save_retry_timepoint = ctx.logical_now();
    const auto writes = database.calls(table, operation::km_replace_by_map_keys);
    const auto saved_version = slot->sales_db_data.db_saved_version;
    CASE_EXPECT_TRUE(manager.is_slot_order_type_dirty(slot->sales_db_data));
    run_timer();
    CASE_EXPECT_EQ(1, save_attempts);
    CASE_EXPECT_EQ(writes, database.calls(table, operation::km_replace_by_map_keys));
    CASE_EXPECT_EQ(saved_version, slot->sales_db_data.db_saved_version);
    CASE_EXPECT_TRUE(manager.is_slot_order_type_dirty(slot->sales_db_data));

    run_timer();
    CASE_EXPECT_EQ(1, save_attempts);
    CASE_EXPECT_EQ(writes, database.calls(table, operation::km_replace_by_map_keys));

    const auto save_due = manager.next_slot_save_db_timepoint(*slot, false);
    CASE_EXPECT_TRUE(std::get<0>(save_due));
    CASE_EXPECT_TRUE(std::get<2>(save_due) > ctx.logical_now());
    advance_to(std::get<2>(save_due));
    run_timer();
    CASE_EXPECT_EQ(2, save_attempts);
    CASE_EXPECT_EQ(writes + 1, database.calls(table, operation::km_replace_by_map_keys));
    CASE_EXPECT_FALSE(manager.is_slot_order_type_dirty(slot->sales_db_data));

    close_order_slot(ctx, key.area_code(), key.slot_id());
    CASE_EXPECT_TRUE(old_ticket.expired());
    slot->sales_db_data.service_instance_id = logic_config::me()->get_local_server_id();
    slot->sales_db_data.writable_timepoint = slot->next_load_retry_timepoint =
        ctx.logical_now() - std::chrono::seconds{1};
    const auto reads = database.calls(table, operation::km_get_by_map_keys);
    run_timer();
    CASE_EXPECT_EQ(1, load_attempts);
    CASE_EXPECT_EQ(reads, database.calls(table, operation::km_get_by_map_keys));
    CASE_EXPECT_FALSE(manager.is_slot_local_sales_slot_running(*slot));
    run_timer();
    CASE_EXPECT_EQ(1, load_attempts);
    CASE_EXPECT_EQ(reads, database.calls(table, operation::km_get_by_map_keys));

    const auto load_due = manager.next_slot_load_db_timepoint(*slot, false);
    CASE_EXPECT_TRUE(std::get<0>(load_due));
    CASE_EXPECT_TRUE(std::get<2>(load_due) > ctx.logical_now());
    advance_to(std::get<2>(load_due));
    run_timer();
    CASE_EXPECT_EQ(2, load_attempts);
    CASE_EXPECT_EQ(reads + 1, database.calls(table, operation::km_get_by_map_keys));
    CASE_EXPECT_TRUE(manager.is_slot_local_sales_slot_running(*slot));
    const auto loaded = slot->find_indexed_ticket(id);
    CASE_EXPECT_TRUE(!!loaded);
    if (loaded) CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING, loaded->get_state());
    RPC_RETURN_CODE(0);
  }

  static rpc::result_code_type check_slot_snapshot_after_lost_write_reply(
      rpc::context& ctx, atfw::testing::mock_db& database, const atfw::trade::trade_order_ticket_key& key) {
    using operation = atfw::testing::mock_db::op_type;
    constexpr const char* table = "table_trade_order_ticket_slot";
    auto& manager = *global_order_manager::me();
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> lifetime;
    global_order_manager::slot_data_set_type* slot = nullptr;
    auto result = manager.mutable_slot_data(ctx, key.area_code(), key.slot_id(), false, lifetime, slot);
    if (result < 0 || slot == nullptr)
      RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    auto& sales = slot->sales_db_data;
    const auto expected_version = sales.db_data_version;
    const auto saved_dirty_version = sales.db_saved_version;
    CASE_EXPECT_GT(expected_version, 0U);
    CASE_EXPECT_TRUE(manager.is_slot_order_type_dirty(sales));

    std::string database_key;
    auto lost_reply = database.mock_table(table);
    lost_reply.on(operation::km_replace_by_map_keys, [&](atfw::testing::db_table_context& call) {
      CASE_EXPECT_EQ(1U, call.map_entries.size());
      if (call.map_entries.size() != 1) return false;
      const auto& slice = call.map_entries[0];
      CASE_EXPECT_EQ("0", slice.map_key);
      CASE_EXPECT_EQ(expected_version, database.get_version(call.key));
      CASE_EXPECT_TRUE(slice.store != nullptr);
      if (slice.store == nullptr) return false;
      database_key.assign(call.key.data(), call.key.size());
      database.set_raw_km(call.key, slice.map_key, slice.store->GetTypeName(), slice.store->SerializeAsString(),
                          expected_version + 1);
      call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
      return true;
    });
    result = RPC_AWAIT_CODE_RESULT(manager.process_slot_save_sales(ctx, lifetime, *slot));
    lost_reply.reset();
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT, result);
    CASE_EXPECT_EQ(saved_dirty_version, sales.db_saved_version);
    CASE_EXPECT_EQ(expected_version, sales.db_data_version);
    CASE_EXPECT_EQ(expected_version + 1, database.get_version(database_key));

    result = RPC_AWAIT_CODE_RESULT(manager.process_slot_save_sales(ctx, lifetime, *slot));
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_DB_OLD_VERSION, result);
    CASE_EXPECT_EQ(0U, sales.db_data_version);
    CASE_EXPECT_FALSE(sales.current_saving_slot_slices);
    CASE_EXPECT_EQ(saved_dirty_version, sales.db_saved_version);
    CASE_EXPECT_EQ(expected_version + 1, database.get_version(database_key));

    const auto old_ticket =
        atfw::util::memory::weak_rc_ptr<order_ticket>{slot->find_indexed_ticket(key.trade_order_ticket_id())};
    close_order_slot(ctx, key.area_code(), key.slot_id());
    CASE_EXPECT_TRUE(old_ticket.expired());
    result = RPC_AWAIT_CODE_RESULT(
        open_order_slot(ctx, key.area_code(), key.slot_id(), atfw::trade::DTradeOrderTicketMeta::kSalesOrder));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(expected_version + 1, sales.db_data_version);
    CASE_EXPECT_FALSE(manager.is_slot_order_type_dirty(sales));
    CASE_EXPECT_EQ(1U, slot->slot_order_ticket_id_index.count(key.trade_order_ticket_id()));
    RPC_RETURN_CODE(0);
  }

  static rpc::result_code_type check_slot_snapshot_resumes_after_detail_read(
      rpc::context& ctx, atfw::testing::mock_db& database, const atfw::trade::trade_order_ticket_key& missing) {
    using clock = atfw::util::time::time_utility;
    auto& manager = *global_order_manager::me();
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> lifetime;
    global_order_manager::slot_data_set_type* slot = nullptr;
    auto result = manager.mutable_slot_data(ctx, missing.area_code(), missing.slot_id(), false, lifetime, slot);
    if (result < 0 || slot == nullptr)
      RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    const auto missing_id = missing.trade_order_ticket_id();
    CASE_EXPECT_FALSE(slot->find_indexed_ticket(missing_id));
    std::vector<std::string> slices;
    auto storage = database.mock_table("table_trade_order_ticket_slot");
    storage.on(atfw::testing::mock_db::op_type::km_get_by_map_keys, [&](atfw::testing::db_table_context& call) {
      CASE_EXPECT_EQ(1U, call.map_keys.size());
      if (call.map_keys.size() != 1) return false;
      slices.emplace_back(call.map_keys[0]);
      if (slices.size() != 2 || slices.back() != "1") return false;
      call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
      return true;
    });
    result = RPC_AWAIT_CODE_RESULT(manager.process_slot_load_sales(ctx, lifetime, *slot));
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT, result);
    CASE_EXPECT_TRUE((slices == std::vector<std::string>{"0", "1"}));
    CASE_EXPECT_TRUE(!!slot->sales_db_data.current_loading_slot_slices);
    if (result != PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_UNKNOWN);

    const auto now = ctx.logical_now();
    if (slot->sales_db_data.writable_timepoint >= now) {
      clock::set_global_now_offset(clock::get_global_now_offset() + (slot->sales_db_data.writable_timepoint - now) +
                                   std::chrono::milliseconds{1});
    }
    atfw::trade::SSTradeOrderGetOrderReq get;
    *get.add_ticket_key() = missing;
    atfw::trade::SSTradeOrderGetOrderRsp detail;
    result =
        RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, logic_config::me()->get_local_server_id(), get, detail));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(1, detail.order_detail_size());
    const auto recovered = slot->find_indexed_ticket(missing_id);
    if (!recovered) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    CASE_EXPECT_TRUE(recovered->is_writeable());

    result = RPC_AWAIT_CODE_RESULT(manager.process_slot_load_sales(ctx, lifetime, *slot));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_TRUE((slices == std::vector<std::string>{"0", "1", "1"}));
    CASE_EXPECT_FALSE(slot->sales_db_data.current_loading_slot_slices);
    CASE_EXPECT_TRUE(recovered == slot->find_indexed_ticket(missing_id));
    CASE_EXPECT_TRUE(recovered->is_writeable());
    RPC_RETURN_CODE(0);
  }

  static rpc::result_code_type drain_sales_slot_on_stop(rpc::context& ctx,
                                                        const atfw::trade::trade_order_ticket_key& key) {
    auto& manager = *global_order_manager::me();
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> lifetime;
    global_order_manager::slot_data_set_type* slot = nullptr;
    const auto result = manager.mutable_slot_data(ctx, key.area_code(), key.slot_id(), false, lifetime, slot);
    if (result < 0 || slot == nullptr)
      RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    const auto ticket =
        atfw::util::memory::weak_rc_ptr<order_ticket>{slot->find_indexed_ticket(key.trade_order_ticket_id())};
    CASE_EXPECT_FALSE(ticket.expired());

    using clock = atfw::util::time::time_utility;
    const auto offset = clock::get_global_now_offset();
    auto restore_clock = gsl::finally([offset] { clock::set_global_now_offset(offset); });
    const auto closing = manager.closing_;
    const auto slot_index = manager.last_process_slot_index_;
    const auto only_writable = manager.last_process_slot_only_writable_;
    const auto reset_time = manager.last_process_slot_reset_time_;
    const auto distribution_version = manager.slot_distribute_version_;
    const auto slot_version = slot->service_slot_version;
    const auto discovery_revision = manager.slot_distribute_etcd_current_revision_;
    auto restore_manager = gsl::finally([&] {
      manager.closing_ = closing;
      manager.last_process_slot_index_ = slot_index;
      manager.last_process_slot_only_writable_ = only_writable;
      manager.last_process_slot_reset_time_ = reset_time;
      manager.slot_distribute_version_ = distribution_version;
      slot->service_slot_version = slot_version;
    });
    // Start from a slot which has already applied the current distribution.
    slot->service_slot_version = distribution_version;
    manager.stop();
    CASE_EXPECT_FALSE(manager.is_closed());
    order_ticket::ptr_type rejected;
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_SLOT_MOVED,
                   RPC_AWAIT_CODE_RESULT(manager.mutable_writeable_order_ticket(ctx, key, rejected)));

    auto pending = ticket.lock();
    if (!pending) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    CASE_EXPECT_TRUE(pending->is_db_dirty());
    const auto deadline = protobuf_to_system_clock(pending->get_lock().lock_timeout());
    pending.reset();

    // Drive the actual scheduled deadlines until the slot drains or the live lock expires.
    while (ctx.logical_now() < deadline) {
      manager.schedule_slot_timer(lifetime, *slot);
      auto now = ctx.logical_now();
      auto tick_start = now;
      manager.tick_pending_timer_action(ctx, now, tick_start, 1024, std::chrono::milliseconds{4});
      manager.refresh_order_index(ctx);
      manager.tick_broadcast(ctx);
      if (manager.is_closed() && ticket.expired()) break;
      if (slot->has_pending_timer_action) continue;
      const auto ticks = manager.next_slot_timer_tick(*slot).first;
      if (ticks <= 0) break;
      constexpr int64_t milliseconds_per_tick = 100;
      const auto step = std::chrono::milliseconds{ticks * milliseconds_per_tick};
      if (ctx.logical_now() + step >= deadline) break;
      clock::set_global_now_offset(clock::get_global_now_offset() + step);
    }
    CASE_EXPECT_TRUE(manager.is_closed());
    CASE_EXPECT_EQ(discovery_revision, manager.slot_distribute_etcd_current_revision_);
    CASE_EXPECT_TRUE(ticket.expired());
    CASE_EXPECT_EQ(0U, slot->sales_db_data.db_data_version);
    CASE_EXPECT_EQ(0U, slot->slot_order_ticket_id_index.size());
    CASE_EXPECT_EQ(0U, slot->slot_order_ticket_timer.size());
    CASE_EXPECT_EQ(0U, slot->sales_db_data.moving_out_cache.size());
    CASE_EXPECT_EQ(0U, manager.pending_refresh_index_orders_.size());
    RPC_RETURN_CODE(0);
  }

  static rpc::result_code_type check_idle_area_collection(rpc::context& ctx, int32_t idle_area,
                                                          const atfw::trade::trade_order_ticket_key& key) {
    auto& manager = *global_order_manager::me();
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> active;
    global_order_manager::slot_data_set_type* slot = nullptr;
    auto result = manager.mutable_slot_data(ctx, key.area_code(), key.slot_id(), false, active, slot);
    if (result < 0 || slot == nullptr)
      RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    auto ticket = slot->find_indexed_ticket(key.trade_order_ticket_id());
    if (!ticket) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    const auto order_watcher = atfw::util::memory::weak_rc_ptr<order_ticket>{ticket};
    const auto active_watcher = atfw::util::memory::weak_rc_ptr<global_order_manager::slot_data_group_type>{active};
    auto idle = manager.mutable_slot_group(ctx, idle_area, false);
    if (!idle) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);
    const auto idle_watcher = atfw::util::memory::weak_rc_ptr<global_order_manager::slot_data_group_type>{idle};
    active->last_visit_time = idle->last_visit_time = std::chrono::system_clock::from_time_t(0);
    idle.reset();
    slot->service_slot_version = manager.slot_distribute_version_;
    CASE_EXPECT_TRUE(manager.is_slot_order_type_dirty(slot->sales_db_data));

    const auto collect = [&] {
      std::unique_ptr<global_order_manager::area_slots_index_type> frame;
      auto now = ctx.logical_now();
      manager.tick_slot_leak_collect(ctx, frame, now);
    };
    collect();
    CASE_EXPECT_EQ(0U, manager.area_slots_.count(idle_area));
    CASE_EXPECT_EQ(1U, manager.area_slots_.count(key.area_code()));
    CASE_EXPECT_TRUE(slot->contains_ticket(ticket));
    CASE_EXPECT_TRUE(manager.is_slot_order_type_dirty(slot->sales_db_data));

    result = begin_sales_move_out(ctx, ticket, 0);
    if (result < 0) RPC_RETURN_CODE(result);
    result = RPC_AWAIT_CODE_RESULT(save_moving_sales_slot(ctx, key.area_code(), key.slot_id()));
    if (result < 0) RPC_RETURN_CODE(result);
    flush_slot_transfers(ctx);
    CASE_EXPECT_EQ(0U, slot->sales_db_data.db_data_version);
    ticket.reset();
    active.reset();
    collect();
    CASE_EXPECT_EQ(0U, manager.area_slots_.count(key.area_code()));

    auto now = ctx.logical_now();
    auto tick_start = now;
    manager.tick_pending_timer_action(ctx, now, tick_start, 1024, std::chrono::seconds{1});
    CASE_EXPECT_TRUE(order_watcher.expired());
    CASE_EXPECT_TRUE(active_watcher.expired());
    CASE_EXPECT_TRUE(idle_watcher.expired());
    RPC_RETURN_CODE(0);
  }

  static bool slot_contains_price(rpc::context& ctx, const atfw::trade::DTradeMarketProductKey& product,
                                  int32_t slot_id, const atfw::trade_api::trade_order_ticket_price_index_key& price) {
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> lifetime;
    global_order_manager::slot_data_set_type* slot = nullptr;
    global_order_manager::me()->mutable_slot_data(ctx, product.area_code(), slot_id, false, lifetime, slot);
    if (slot == nullptr) {
      return false;
    }
    auto mode = slot->slot_price_mode_price_index.find(price.price_type);
    if (mode == slot->slot_price_mode_price_index.end()) {
      return false;
    }
    auto index = mode->second.find(product);
    return index != mode->second.end() && index->second && index->second->count(price) != 0;
  }

  static void check_deal_statistics_limits(rpc::context& ctx, const atfw::trade::DTradeOrderTicketMeta& sale) {
    auto& manager = *global_order_manager::me();
    const auto& product = sale.trade_product_key();
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> lifetime;
    global_order_manager::slot_data_set_type* slot = nullptr;
    CASE_EXPECT_EQ(0, manager.mutable_slot_data(ctx, product.area_code(), sale.slot_id(), false, lifetime, slot));
    if (slot == nullptr) {
      return;
    }
    auto found = slot->slot_order_ticket_id_index.find(sale.trade_order_ticket_id());
    CASE_EXPECT_TRUE(found != slot->slot_order_ticket_id_index.end());
    if (found == slot->slot_order_ticket_id_index.end()) {
      return;
    }
    constexpr auto limit = std::numeric_limits<int64_t>::max();
    auto& stats = slot->local_slot_product_price_stat_index[product];
    stats.set_version(limit - 1);
    manager.update_product_deal_info(ctx, product.area_code(), sale.slot_id(), nullptr, 80, 1, 80);
    CASE_EXPECT_EQ(limit - 1, stats.version());
    auto& summary = *stats.mutable_local_deal_summary();
    summary.mutable_deal_statistics()->set_deal_count(limit - 1);
    summary.mutable_local_deal()->set_total_count(limit - 1);
    summary.mutable_local_deal()->set_total_price(limit - 1);
    manager.update_product_deal_info(ctx, product.area_code(), sale.slot_id(), found->second, 80, 1, 80);
    CASE_EXPECT_EQ(limit, summary.deal_statistics().deal_count());
    manager.update_product_deal_info(ctx, product.area_code(), sale.slot_id(), found->second, 90, 1, 90);
    CASE_EXPECT_EQ(limit, stats.version());
    CASE_EXPECT_EQ(limit, summary.deal_statistics().deal_count());
    CASE_EXPECT_EQ(limit, summary.local_deal().total_count());
    CASE_EXPECT_EQ(limit, summary.local_deal().total_price());
    CASE_EXPECT_EQ(80, summary.local_deal().min_price());
    CASE_EXPECT_EQ(90, summary.local_deal().max_price());

    atfw::trade::trade_product_statistics_detail_by_cycle combined;
    auto& result = *combined.mutable_local_deal_summary();
    result.mutable_deal_statistics()->set_deal_count(1);
    result.mutable_local_deal()->set_total_count(1);
    result.mutable_local_deal()->set_total_price(100);
    result.mutable_local_deal()->set_min_price(100);
    result.mutable_local_deal()->set_max_price(100);
    manager.sum_of_product_local_deal_stat(product.trade_market_id(), stats, combined);
    CASE_EXPECT_EQ(limit, result.deal_statistics().deal_count());
    CASE_EXPECT_EQ(limit, result.local_deal().total_count());
    CASE_EXPECT_EQ(limit, result.local_deal().total_price());
    CASE_EXPECT_EQ(80, result.local_deal().min_price());
    CASE_EXPECT_EQ(100, result.local_deal().max_price());
  }

  static void check_auction_premium_limits(rpc::context& ctx, const order_ticket::ptr_type& ticket) {
    auto& manager = *global_order_manager::me();
    const auto& product = ticket->get_product_key();
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> lifetime;
    global_order_manager::slot_data_set_type* slot = nullptr;
    CASE_EXPECT_EQ(0,
                   manager.mutable_slot_data(ctx, product.area_code(), ticket->get_slot_id(), false, lifetime, slot));
    if (!lifetime || slot == nullptr) return;
    auto& stats = slot->local_slot_product_price_stat_index[product];
    atfw::trade::DTradeAuctionMeta auction;
    const auto before = stats.version();
    manager.on_stat_product_auction_order_deal(ctx, product.area_code(), ticket->get_slot_id(), nullptr, auction, 100,
                                               1, 100);
    CASE_EXPECT_EQ(before, stats.version());
    auto premium = [&](int64_t origin, int64_t bid) {
      auction.mutable_auction_order_meta()->set_origin_price(origin);
      auction.mutable_bid_order_meta()->set_price(bid);
      manager.on_stat_product_auction_order_deal(ctx, product.area_code(), ticket->get_slot_id(), ticket, auction, 100,
                                                 1, 100);
      return stats.local_deal_summary().deal_statistics().max_premium_price_rate();
    };
    CASE_EXPECT_EQ(0, premium(0, 100));
    CASE_EXPECT_EQ(0, premium(-1, std::numeric_limits<int64_t>::max()));
    CASE_EXPECT_EQ(0, premium(1, std::numeric_limits<int64_t>::min()));
    CASE_EXPECT_EQ(2, premium(30, 100));
    CASE_EXPECT_EQ(std::numeric_limits<int32_t>::max(), premium(1, std::numeric_limits<int64_t>::max()));
    CASE_EXPECT_EQ(5, stats.local_deal_summary().deal_statistics().deal_count());
  }

  static const auto* auction_market_indexes(int32_t area, int32_t market) {
    return global_order_manager::get_global_market_index_set(global_order_manager::me()->global_index_, area,
                                                             atfw::trade::DTradeOrderTicketMeta::kAuctionOrder, market);
  }

  static order_ticket::ptr_type find_global_order_ticket(int64_t order_ticket_id) {
    auto& id_index = global_order_manager::me()->global_index_.id_index;
    auto iter = id_index.find(order_ticket_id);
    return iter == id_index.end() ? order_ticket::ptr_type{} : iter->second;
  }

  static atfw::util::memory::strong_rc_ptr<global_order_manager::index_view_recommend_score_cache_type>
  ensure_recommend_view_cache(int32_t area_code, int32_t order_type, int32_t trade_market_id,
                              const atfw::trade::DTradeOrderTicketSearchRule& search_rule) {
    auto& manager = *global_order_manager::me();
    auto* type_index =
        global_order_manager::mutable_global_type_index_set(manager.global_index_, area_code, order_type);
    if (type_index == nullptr) {
      return {};
    }

    atfw::trade_api::product_label_view_key::ctor_reset_options ctor_options;
    ctor_options.trade_market_id = trade_market_id;
    atfw::trade_api::product_label_view_key view_key{ctor_options, search_rule};
    std::shared_ptr<global_order_manager::metrics_market_data> metrics_data;
    auto cache = global_order_manager::mutable_index_view_recommend_score_index(
        *type_index, view_key, std::chrono::system_clock::now() + std::chrono::minutes{5}, metrics_data);
    if (cache.second) {
      cache.second->more_data = false;
    }
    return cache.second;
  }

  static void check_recommend_leak_resume(rpc::context& ctx, const atfw::trade::DTradeOrderTicketMeta& auction,
                                          size_t live_count) {
    auto& manager = *global_order_manager::me();
    const auto& product = auction.trade_product_key();
    auto* type = global_order_manager::get_global_type_index_set(manager.global_index_, product.area_code(),
                                                                 auction.type_case());
    CASE_EXPECT_TRUE(type != nullptr);
    if (type == nullptr) {
      return;
    }
    auto& market = *type->market_index.at(product.trade_market_id());
    const auto batch =
        std::max<uint32_t>(500, tradesvr_order_get_service_cfg().global_index_leak_checking_round_count());
    const auto modes = {atfw::trade::EN_TRADE_PRICE_MODE_CURRENT, atfw::trade::EN_TRADE_PRICE_MODE_FIXED};
    // 市场主树一次就能查完，两个稀有度索引都需要在下一次 tick 继续检查。
    for (auto mode : modes) {
      auto& scores =
          *market.recommend_indexes[mode].recommend_rarity_recommend_score_index.at(auction.label_cache_rarity());
      CASE_EXPECT_EQ(live_count, scores.size());
      for (uint32_t i = 0; i <= batch; ++i) {
        scores[{auction.recommend_score() + 1, 100, 20000LL + i, auction.label_cache_rarity(), mode}] = nullptr;
      }
    }
    manager.next_global_index_leak_check_timepoint_ = {};
    for (size_t remaining : {1U, 0U}) {
      manager.tick_global_index_leak_checking(ctx);
      for (auto mode : modes) {
        const auto& indexes = market.recommend_indexes[mode];
        const auto& scores = *indexes.recommend_rarity_recommend_score_index.at(auction.label_cache_rarity());
        const atfw::trade_api::trade_order_ticket_recommend_score_index_key key{mode, auction};
        CASE_EXPECT_EQ(live_count + remaining, scores.size());
        CASE_EXPECT_EQ(1U, scores.count(key));
        CASE_EXPECT_EQ(1U, indexes.recommend_score_index.count(key));
        CASE_EXPECT_EQ(1U, type->product_recommend_score_index[mode].at(product)->count(key));
      }
    }
  }

  static void check_market_price_leak_resume(rpc::context& ctx, const atfw::trade::DTradeOrderTicketMeta& sale,
                                             atfw::trade::DTradeOrderTicketMeta orphan) {
    auto& manager = *global_order_manager::me();
    manager.refresh_order_index(ctx);
    const auto& product = sale.trade_product_key();
    auto* market = global_order_manager::mutable_global_market_index_set(manager.global_index_, product.area_code(),
                                                                         sale.type_case(), product.trade_market_id());
    constexpr auto mode = atfw::trade::EN_TRADE_PRICE_MODE_CURRENT;
    constexpr auto fixed_mode = atfw::trade::EN_TRADE_PRICE_MODE_FIXED;
    auto& fixed = market->price_mode_price_index[fixed_mode];
    auto& prices = market->price_mode_price_index[mode];
    const auto live = manager.global_index_.id_index.at(sale.trade_order_ticket_id());
    const auto valid_key = live->get_stored_global_current_price_index();
    CASE_EXPECT_EQ(1U, prices.price_index.count(valid_key));

    // The primary tree fits in one tick. A category still has a live order and stale entries beyond that tick.
    auto& category = prices.major_index_type_price_index[17];
    category = atfw::memory::stl::make_strong_rc<global_order_manager::order_ticket_price_map_type>();
    category->emplace(valid_key, live);
    const auto batch =
        std::max<uint32_t>(500, tradesvr_order_get_service_cfg().global_index_leak_checking_round_count());
    for (uint32_t i = 1; i < batch; ++i) {
      (*category)[{mode, 100, 10000LL + i}] = nullptr;
    }
    const atfw::trade_api::trade_order_ticket_price_index_key stale_key{mode, orphan};
    (*category)[stale_key] = order_ticket::create(std::move(orphan));
    const atfw::util::memory::weak_rc_ptr<order_ticket> watcher = category->at(stale_key);
    manager.next_global_index_leak_check_timepoint_ = {};
    manager.tick_global_index_leak_checking(ctx);
    CASE_EXPECT_EQ(2U, category->size());
    CASE_EXPECT_FALSE(watcher.expired());

    // The fixed-price group already finished. Its new category must wait for the next round.
    auto& late = fixed.custom_price_index[23][1];
    late = atfw::memory::stl::make_strong_rc<global_order_manager::order_ticket_price_map_type>();
    (*late)[{fixed_mode, 150, 3703}] = nullptr;
    manager.tick_global_index_leak_checking(ctx);
    CASE_EXPECT_TRUE(watcher.expired());
    CASE_EXPECT_EQ(1U, category->size());
    CASE_EXPECT_TRUE(category->at(valid_key) == live);
    CASE_EXPECT_TRUE(prices.price_index.at(valid_key) == live);
    CASE_EXPECT_EQ(1U, late->size());

    manager.next_global_index_leak_check_timepoint_ = {};
    manager.tick_global_index_leak_checking(ctx);
    CASE_EXPECT_TRUE(late->empty());
  }

  static void check_orphaned_order_index(rpc::context& ctx, const atfw::trade::DTradeOrderTicketMeta& orphan) {
    auto& manager = *global_order_manager::me();
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> lifetime;
    global_order_manager::slot_data_set_type* slot = nullptr;
    const auto& product = orphan.trade_product_key();
    const auto id = orphan.trade_order_ticket_id();
    CASE_EXPECT_EQ(0, manager.mutable_slot_data(ctx, product.area_code(), orphan.slot_id(), false, lifetime, slot));
    if (slot == nullptr) return;
    manager.refresh_order_index(ctx);
    manager.tick_broadcast(ctx);
    const auto found = slot->slot_order_ticket_id_index.find(id);
    CASE_EXPECT_TRUE(found != slot->slot_order_ticket_id_index.end());
    if (found == slot->slot_order_ticket_id_index.end() || !found->second) return;
    const auto ticket = atfw::util::memory::weak_rc_ptr<order_ticket>{found->second};
    const auto current = found->second->get_stored_slot_price_index();
    const auto fixed = found->second->get_stored_slot_fixed_price_index();

    // Simulate an interrupted index update after the order left the slot indexes.
    CASE_EXPECT_TRUE(manager.remove_from_slot(*slot, id, true, false));
    auto erase_price = [&](global_order_manager::order_ticket_product_price_map_type& index,
                           const atfw::trade_api::trade_order_ticket_price_index_key& price) {
      auto prices = index.find(product);
      if (prices != index.end() && prices->second) prices->second->erase(price);
    };
    erase_price(slot->slot_order_type_ticket_price_index[orphan.type_case()], current);
    erase_price(slot->slot_price_mode_price_index[atfw::trade::EN_TRADE_PRICE_MODE_CURRENT], current);
    erase_price(slot->slot_price_mode_price_index[atfw::trade::EN_TRADE_PRICE_MODE_FIXED], fixed);
    CASE_EXPECT_EQ(1U, manager.global_index_.id_index.count(id));
    CASE_EXPECT_FALSE(ticket.expired());

    manager.next_global_index_leak_check_timepoint_ = {};
    manager.tick_global_index_leak_checking(ctx);
    CASE_EXPECT_EQ(0U, manager.global_index_.id_index.count(id));
    CASE_EXPECT_TRUE(ticket.expired());
    if (!orphan.has_sales_order()) {
      return;
    }
    const auto* prices =
        manager.find_onsale_price_index(product.area_code(), product.trade_market_id(), product.trade_product_id());
    CASE_EXPECT_TRUE(prices != nullptr);
    if (prices != nullptr) CASE_EXPECT_EQ(1U, prices->size());
    const auto stat = slot->local_slot_product_onsale_ticket_index.find(product);
    CASE_EXPECT_TRUE(stat != slot->local_slot_product_onsale_ticket_index.end());
    if (stat != slot->local_slot_product_onsale_ticket_index.end()) {
      CASE_EXPECT_EQ(1U, stat->second.onsale.ticket_count());
    }
  }

  static size_t count_search_views(int32_t area, int32_t order_type) {
    auto& manager = *global_order_manager::me();
    const auto* index = manager.get_global_type_index_set(manager.global_index_, area, order_type);
    return index == nullptr ? 0 : index->index_view_price_index.size();
  }

  static rpc::result_code_type check_search_view_collection(rpc::context& ctx,
                                                            const atfw::trade::DTradeOrderTicketMeta& auction) {
    const auto& product = auction.trade_product_key();
    atfw::trade::SSTradeOrderSearchReq request;
    request.set_area_code(product.area_code());
    request.set_order_type(auction.type_case());
    request.set_count(2);
    request.mutable_query()->set_trade_market_id(product.trade_market_id());
    request.mutable_query()->set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT);
    request.mutable_query()->set_max_price(-1);
    const auto search = [&](int32_t rarity) -> rpc::result_code_type {
      request.mutable_query()->set_max_rarity(rarity);
      atfw::trade::SSTradeOrderSearchRsp response;
      const auto result = RPC_AWAIT_CODE_RESULT(
          rpc::trade_order::search(ctx, logic_config::me()->get_local_server_id(), request, response));
      if (result < 0) RPC_RETURN_CODE(result);
      CASE_EXPECT_EQ(0, response.result_code());
      CASE_EXPECT_FALSE(response.query_has_more_data());
      CASE_EXPECT_EQ(1, response.orders_size());
      if (response.orders_size() == 1) {
        CASE_EXPECT_EQ(auction.trade_order_ticket_id(), response.orders(0).trade_order_ticket_id());
      }
      RPC_RETURN_CODE(response.result_code());
    };

    auto& manager = *global_order_manager::me();
    auto* index = manager.get_global_type_index_set(manager.global_index_, product.area_code(), auction.type_case());
    if (index == nullptr) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    auto& views = index->index_view_price_index;
    using weak_view = atfw::util::memory::weak_rc_ptr<global_order_manager::index_view_price_cache_type>;
    const auto watch = [&](int32_t rarity) {
      auto rule = request.query();
      rule.set_max_rarity(rarity);
      const auto found = views.find(atfw::trade_api::product_label_view_key{rule}, false);
      return found == views.end() ? weak_view{} : weak_view{found->second};
    };
    for (const auto rarity : {1, 2}) {
      const auto result = RPC_AWAIT_CODE_RESULT(search(rarity));
      if (result < 0) RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(2U, views.size());
    const auto first = watch(1);
    const auto second = watch(2);
    CASE_EXPECT_FALSE(first.expired());
    CASE_EXPECT_FALSE(second.expired());

    for (const auto rarity : {1, 3}) {
      const auto result = RPC_AWAIT_CODE_RESULT(search(rarity));
      if (result < 0) RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(2U, views.size());
    CASE_EXPECT_FALSE(first.expired());
    CASE_EXPECT_TRUE(second.expired());
    const auto third = watch(3);
    CASE_EXPECT_FALSE(third.expired());

    // Age only the least recently used view, independent of the process clock.
    if (auto old = first.lock()) old->expired_timepoint = ctx.logical_now() - std::chrono::seconds{1};
    const auto result = RPC_AWAIT_CODE_RESULT(search(3));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(1U, views.size());
    CASE_EXPECT_TRUE(first.expired());
    CASE_EXPECT_FALSE(third.expired());
    RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(search(2)));
  }

  static bool sales_slot_is_running(int32_t area, int32_t slot_id) {
    auto& manager = *global_order_manager::me();
    auto found = manager.area_slots_.find(area);
    return found != manager.area_slots_.end() && found->second &&
           manager.is_slot_local_sales_slot_running(found->second->slots[slot_id - 1]);
  }

  static void check_load_backoff() {
    global_order_manager::slot_data_set_type slot;
    const auto local_id = logic_config::me()->get_local_server_id();
    const auto now = atfw::util::time::time_utility::now();
    slot.next_load_retry_timepoint = now + std::chrono::seconds{20};
    slot.purchase_db_data.service_instance_id = local_id;
    slot.sales_db_data.service_instance_id = local_id;
    slot.sales_db_data.writable_timepoint = now + std::chrono::seconds{40};
    auto next = global_order_manager::next_slot_load_db_timepoint(slot, false);
    CASE_EXPECT_TRUE(std::get<0>(next));
    CASE_EXPECT_TRUE(slot.next_load_retry_timepoint == std::get<2>(next));
    slot.purchase_db_data.db_data_version = 1;
    next = global_order_manager::next_slot_load_db_timepoint(slot, false);
    CASE_EXPECT_TRUE(slot.sales_db_data.writable_timepoint == std::get<2>(next));

    slot.auction_db_data.service_instance_id = local_id;
    slot.sales_db_data.db_data_version = 1;
    slot.auction_db_data.db_data_version = 1;
    slot.sales_db_data.writable_timepoint = now - std::chrono::seconds{1};
    for (auto* data : {&slot.purchase_db_data, &slot.sales_db_data, &slot.auction_db_data}) {
      data->writable_timepoint = now;
      next = global_order_manager::next_slot_load_db_timepoint(slot, false);
      CASE_EXPECT_TRUE(std::get<0>(next));
      CASE_EXPECT_TRUE(now == std::get<2>(next));
      data->writable_timepoint = now - std::chrono::seconds{1};
    }
    next = global_order_manager::next_slot_load_db_timepoint(slot, false);
    CASE_EXPECT_FALSE(std::get<0>(next));
  }

  static void check_price_history() {
    auto& manager = *global_order_manager::me();
    atfw::trade::DTradeStandardPriceKey key;
    key.set_price_pool_id(98765);
    key.set_trade_product_id(73);
    const int64_t interval =
        manager.get_product_standard_price_calculate_duration_ts_by_calculate_pool_id(key.price_pool_id());
    const int64_t latest = 253402300799;  // Last second of year 9999.
    auto add_price = [&](int64_t cycle, int64_t price) {
      atfw::trade::trade_product_standard_price_summary summary;
      summary.mutable_total_standard_price()->mutable_timestamp()->set_seconds(cycle);
      summary.mutable_total_standard_price()->set_standard_price(price);
      manager.update_calculate_pool_price_info(key, summary, false);
    };
    auto& cache = manager.global_calculate_pool_standard_price_history_[key];
    cache[1] = nullptr;
    cache[latest] = nullptr;
    add_price(interval, 10);
    add_price(2 * interval, 20);
    add_price(latest - interval, 30);
    add_price(latest, 40);
    CASE_EXPECT_TRUE(cache.at(latest) != nullptr);
    manager.construction_trade_pool_standard_price_info(key);
    const auto& history = manager.global_calculate_pool_standard_price_history_.at(key);
    CASE_EXPECT_EQ(3U, history.size());
    const int64_t expected_prices[] = {40, 30, 20};
    for (int i = 0; i < 3; ++i) {
      const auto cycle = latest - i * interval;
      auto entry = history.find(cycle);
      CASE_EXPECT_TRUE(entry != history.end());
      if (entry == history.end()) continue;
      CASE_EXPECT_TRUE(entry->second != nullptr);
      if (!entry->second) continue;
      const auto& price = entry->second->total_standard_price();
      CASE_EXPECT_EQ(cycle, price.timestamp().seconds());
      CASE_EXPECT_EQ(expected_prices[i], price.standard_price());
    }
    manager.global_calculate_pool_standard_price_history_.erase(key);
  }

  static rpc::result_code_type check_best_selling_recommendations(rpc::context& ctx) {
    auto& manager = *global_order_manager::me();
    constexpr int32_t area = 2, market = 21;
    constexpr auto sales = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
    constexpr auto price_mode = atfw::trade::EN_TRADE_PRICE_MODE_CURRENT;
    const auto market_key = std::make_pair(area, market);
    auto& type_index = *global_order_manager::mutable_global_type_index_set(manager.global_index_, area, sales);
    global_order_manager::mutable_global_market_index_set(type_index, market);

    for (int32_t product_id : {73, 74}) {
      atfw::trade::DTradeMarketProductKey product;
      product.set_area_code(area);
      product.set_trade_market_id(market);
      product.set_trade_product_id(product_id);
      manager.global_top_sale_product_info_[market_key][100].push_back(product);
      manager.global_top_premium_product_info_[market_key][product_id].push_back(product);

      auto& index = type_index.product_recommend_score_index[price_mode][product];
      index = atfw::memory::stl::make_strong_rc<global_order_manager::order_ticket_recommend_score_map_type>();
      const auto now = std::chrono::system_clock::to_time_t(ctx.logical_now());
      auto add_order = [&](int64_t id, int64_t score, int64_t price, int64_t expiration) {
        atfw::trade::DTradeOrderTicketMeta meta;
        *meta.mutable_trade_product_key() = product;
        meta.set_trade_order_ticket_id(id);
        meta.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
        meta.mutable_valid_begin_timestamp()->set_seconds(now - 60);
        meta.mutable_valid_end_timestamp()->set_seconds(expiration);
        meta.mutable_sales_order()->set_unit_price(price);
        (*index)[{score, price, id, 0, price_mode}] = order_ticket::create(std::move(meta));
      };
      const int64_t order_id_base = static_cast<int64_t>(product_id) * 10;
      // 定时器尚未移除的到期订单不应占用推荐名额，也不能使末页多出下一页。
      add_order(order_id_base, 4, 100, now);
      add_order(order_id_base + 1, 3, 150, now + 60);
      add_order(order_id_base + 2, 2, 100, now + 60);
      if (product_id == 73) {
        add_order(733, 1, 100, now + 60);
      }
      add_order(order_id_base + 4, 0, 150, now + 60);
    }

    atfw::trade::SSTradeOrderGetRecommendOrderTicketReq recommend;
    auto* query = recommend.mutable_query();
    query->set_area_code(area);
    query->set_trade_market_id(market);
    query->set_order_ticket_type(sales);
    auto* amount_rule = query->mutable_best_selling_amount_rule();
    auto* premium_rule = query->mutable_best_selling_price_increase_rule();
    amount_rule->mutable_filter_rule()->set_max_price(100);
    *premium_rule->mutable_filter_rule() = amount_rule->filter_rule();

    // 即使市场不存在，也要在选择推荐索引之前拒绝不支持的价格模式。
    auto invalid = *query;
    invalid.set_trade_market_id(market + 1);
    auto check_invalid_mode = [&](atfw::trade::DTradeRecommendOrderTicketBasicRule& rule) {
      rule.set_count(1);
      rule.mutable_filter_rule()->set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_MIXED);
      atfw::trade::DTradeRecommendOrderTicketResult result;
      CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM, manager.recommend(ctx, invalid, result));
      rule.mutable_filter_rule()->clear_price_mode();
    };
    check_invalid_mode(*invalid.mutable_best_selling_amount_rule());
    check_invalid_mode(*invalid.mutable_best_selling_price_increase_rule());
    check_invalid_mode(*invalid.mutable_publish_new_rule());
    check_invalid_mode(*invalid.add_batch_recommend_score_rule()->mutable_rule());

    const auto server = logic_config::me()->get_local_server_id();
    const int64_t amount_ids[] = {732, 742, 733};
    const int64_t premium_ids[] = {742, 732, 733};
    for (int count : {1, 2, 3}) {
      amount_rule->set_count(count);
      premium_rule->set_count(count);
      atfw::trade::SSTradeOrderGetRecommendOrderTicketRsp response;
      CASE_EXPECT_EQ(
          0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_recommend_order_ticket(ctx, server, recommend, response)));
      const auto& output = response.result();
      const auto check_ranked = [&](const auto& result, const int64_t (&expected_ids)[3]) {
        CASE_EXPECT_EQ(count, result.order_ticket_size());
        CASE_EXPECT_EQ(count < 3, result.has_more());
        if (result.order_ticket_size() == count) {
          for (int index = 0; index < count; ++index) {
            CASE_EXPECT_EQ(expected_ids[index], result.order_ticket(index).trade_order_ticket_id());
          }
        }
      };
      check_ranked(output.best_selling_amount_result(), amount_ids);
      check_ranked(output.best_selling_price_increase_result(), premium_ids);
    }

    atfw::trade::SSTradeOrderFetchProductHotSaleReq hot_sale;
    hot_sale.set_area_code(area);
    hot_sale.set_market_id(market);
    hot_sale.set_top_n(1);
    atfw::trade::SSTradeOrderFetchProductHotSaleRsp ranked;
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_hot_sale_product(ctx, server, hot_sale, ranked)));
    CASE_EXPECT_TRUE(ranked.has_ready());
    CASE_EXPECT_EQ(1, ranked.product_key_size());
    if (ranked.product_key_size() == 1) {
      CASE_EXPECT_EQ(73, ranked.product_key(0).trade_product_id());
    }
    for (int32_t top_n : {2, 3}) {
      hot_sale.set_top_n(top_n);
      ranked.Clear();
      CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_hot_sale_product(ctx, server, hot_sale, ranked)));
      CASE_EXPECT_TRUE(ranked.has_ready());
      CASE_EXPECT_EQ(2, ranked.product_key_size());
      if (ranked.product_key_size() == 2) {
        CASE_EXPECT_EQ(73, ranked.product_key(0).trade_product_id());
        CASE_EXPECT_EQ(74, ranked.product_key(1).trade_product_id());
      }
    }

    hot_sale.set_top_n(0);
    ranked.Clear();
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_hot_sale_product(ctx, server, hot_sale, ranked)));
    CASE_EXPECT_TRUE(ranked.has_ready());
    CASE_EXPECT_EQ(0, ranked.product_key_size());

    // These score entries have no matching base IDs. The second tick must resume past the erased keys.
    auto& scores = *type_index.product_recommend_score_index[price_mode].begin()->second;
    const auto initial = scores.size();
    const auto orphan = atfw::util::memory::weak_rc_ptr<order_ticket>{scores.begin()->second};
    const auto batch =
        std::max<uint32_t>(500, tradesvr_order_get_service_cfg().global_index_leak_checking_round_count());
    for (uint32_t i = 0; i < batch; ++i) {
      scores[{10, 100, 1000LL + i, 0, price_mode}] = nullptr;
    }
    manager.next_global_index_leak_check_timepoint_ = {};
    manager.tick_global_index_leak_checking(ctx);
    CASE_EXPECT_EQ(initial, scores.size());
    CASE_EXPECT_FALSE(orphan.expired());
    manager.tick_global_index_leak_checking(ctx);
    CASE_EXPECT_TRUE(scores.empty());
    CASE_EXPECT_TRUE(orphan.expired());

    manager.global_index_.area_index.erase(area);
    manager.global_top_sale_product_info_.erase(market_key);
    manager.global_top_premium_product_info_.erase(market_key);
    hot_sale.set_top_n(2);
    ranked.Clear();
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_hot_sale_product(ctx, server, hot_sale, ranked)));
    CASE_EXPECT_FALSE(ranked.has_ready());
    CASE_EXPECT_EQ(0, ranked.product_key_size());
    RPC_RETURN_CODE(0);
  }

  static rpc::result_code_type run(rpc::context& ctx, atfw::testing::mock_db& database) {
    auto& manager = *global_order_manager::me();
    constexpr int32_t area = 1, slot_id = 1, market = 21, product = 73;
    constexpr auto sales = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> lifetime;
    global_order_manager::slot_data_set_type* slot = nullptr;
    auto rc = manager.mutable_slot_data(ctx, area, slot_id, false, lifetime, slot);
    if (rc < 0) RPC_RETURN_CODE(rc);
    slot->sales_db_data.service_instance_id = logic_config::me()->get_local_server_id();
    rc = RPC_AWAIT_CODE_RESULT(manager.process_slot_load_sales(ctx, lifetime, *slot));
    if (rc < 0) RPC_RETURN_CODE(rc);

    auto add_order = [&](int64_t id, int64_t price) {
      atfw::trade::table_trade_order_ticket_detail_mutable_blob_data detail;
      auto* meta = detail.mutable_order_ticket_data_mutable()->mutable_meta();
      meta->set_slot_id(slot_id);
      meta->set_trade_order_ticket_id(id);
      meta->mutable_trade_product_key()->set_area_code(area);
      meta->mutable_trade_product_key()->set_trade_market_id(market);
      meta->mutable_trade_product_key()->set_trade_product_id(product);
      meta->set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
      meta->mutable_valid_end_timestamp()->set_seconds(std::chrono::system_clock::to_time_t(ctx.logical_now()) + 3600);
      meta->mutable_sales_order()->set_unit_price(price);
      meta->mutable_sales_order()->set_unit_count(1);
      meta->mutable_sales_order()->set_left_item_count(3);
      meta->mutable_sales_order()->set_origin_item_count(3);
      atfw::trade::DTradeOrderTicketMeta copy = *meta;
      auto order = order_ticket::create(std::move(copy));
      CASE_EXPECT_EQ(0, order->load(ctx, {}, detail));
      manager.insert_or_update_into_slot(*slot, order);
      manager.update_order_ticket_global_price_index(ctx, order, *slot);
      return order;
    };
    constexpr auto maximum = std::numeric_limits<int64_t>::max();
    manager.market_onsale_price_rules_[market] = std::make_shared<excel::valid_price_rules>(
        excel::make_valid_price_rules({{100, 200, 20}, {maximum, maximum, 1}}));
    {
      // 同一上限价的订单跨越多个 B-tree 节点，最大订单 ID 也应计入该档。
      constexpr int64_t order_count = 64;
      constexpr auto mode = atfw::trade::EN_TRADE_PRICE_MODE_CURRENT;
      global_order_manager::order_ticket_price_map_type prices;
      for (int64_t i = 0; i < order_count; ++i) {
        prices.emplace(atfw::trade_api::trade_order_ticket_price_index_key{mode, 119, maximum - i}, nullptr);
      }
      prices.emplace(atfw::trade_api::trade_order_ticket_price_index_key{mode, maximum, 1}, nullptr);
      std::map<int64_t, int64_t> groups;
      manager.foreach_onsale_price_range(market, prices,
                                         [&](order_onsale_price_statistics::resolved_range range, int64_t count) {
                                           CASE_EXPECT_TRUE(groups.emplace(range.low, count).second);
                                         });
      CASE_EXPECT_EQ(2U, groups.size());
      CASE_EXPECT_EQ(order_count, groups[100]);
      CASE_EXPECT_EQ(1, groups[maximum]);
    }
    add_order(1, 100);
    add_order(2, 119);
    auto last = add_order(3, 120);
    auto check_counts = [&](int expected, int at_100) {
      auto* prices = manager.find_onsale_price_index(area, market, product);
      CASE_EXPECT_TRUE(prices != nullptr);
      if (prices == nullptr) return;
      CASE_EXPECT_EQ(expected, static_cast<int>(prices->size()));
      std::map<int64_t, int64_t> groups;
      manager.foreach_onsale_price_range(market, *prices,
                                         [&](order_onsale_price_statistics::resolved_range range, int64_t count) {
                                           CASE_EXPECT_EQ(range.low + 19, range.high);
                                           CASE_EXPECT_TRUE(groups.emplace(range.low, count).second);
                                         });
      CASE_EXPECT_EQ(expected == at_100 ? 1U : 2U, groups.size());
      CASE_EXPECT_EQ(at_100, groups[100]);
      CASE_EXPECT_EQ(expected - at_100, groups[120]);
      auto live = slot->local_slot_product_onsale_ticket_index.find(last->get_product_key());
      CASE_EXPECT_TRUE(live != slot->local_slot_product_onsale_ticket_index.end());
      if (live != slot->local_slot_product_onsale_ticket_index.end()) {
        CASE_EXPECT_EQ(expected, static_cast<int>(live->second.onsale.ticket_count()));
      }
    };
    check_counts(3, 2);
    auto reprice = [&](int64_t price) {
      atfw::trade::table_trade_order_ticket_detail_mutable_blob_data detail;
      auto* meta = detail.mutable_order_ticket_data_mutable()->mutable_meta();
      last->dump_meta(ctx, *meta);
      meta->mutable_sales_order()->set_unit_price(price);
      CASE_EXPECT_EQ(0, last->load(ctx, {}, detail));
      manager.update_order_ticket_global_price_index(ctx, last, *slot);
    };
    reprice(100);
    check_counts(3, 3);
    reprice(120);
    check_counts(3, 2);
    int32_t read_error = 0;
    bool change_version_during_read = false;
    bool move_out_during_read = false;
    std::string failing_write_slice;
    std::vector<std::string> reads, writes;
    using operation = atfw::testing::mock_db::op_type;
    auto rule = database.mock_table("table_trade_order_ticket_slot");
    rule.on(operation::km_get_by_map_keys, [&](atfw::testing::db_table_context& call) {
      CASE_EXPECT_EQ(1U, call.map_keys.size());
      if (call.map_keys.size() != 1) return false;
      reads.emplace_back(call.map_keys[0]);
      if (read_error != 0 && reads.back() != "0") {
        call.return_code = read_error;
        return true;
      }
      if (change_version_during_read && reads.back() == "1") {
        call.output_version = slot->sales_db_data.current_loading_data_version + 1;
        return true;
      }
      if (move_out_during_read && reads.back() == "1") {
        slot->sales_db_data.service_instance_id = 0;
      }
      return false;
    });
    rule.on(operation::km_replace_by_map_keys, [&](atfw::testing::db_table_context& call) {
      CASE_EXPECT_EQ(1U, call.map_entries.size());
      if (call.map_entries.size() != 1) return false;
      writes.emplace_back(call.map_entries[0].map_key);
      if (writes.back() == failing_write_slice) {
        call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
        return true;
      }
      return false;
    });

    rc = RPC_AWAIT_CODE_RESULT(manager.process_slot_save_by_type_internal(ctx, *slot, sales));
    if (rc < 0) RPC_RETURN_CODE(rc);
    CASE_EXPECT_TRUE((writes == std::vector<std::string>{"0", "1"}));
    auto stale = add_order(4, 100);
    atfw::util::memory::weak_rc_ptr<order_ticket> stale_watcher = stale;
    check_counts(4, 3);

    move_out_during_read = true;
    rc = RPC_AWAIT_CODE_RESULT(manager.process_slot_load_sales(ctx, lifetime, *slot));
    if (rc < 0) RPC_RETURN_CODE(rc);
    CASE_EXPECT_TRUE((reads == std::vector<std::string>{"0", "1"}));
    CASE_EXPECT_TRUE((writes == std::vector<std::string>{"0", "1"}));
    CASE_EXPECT_TRUE(slot->contains_ticket(stale));
    CASE_EXPECT_FALSE(slot->sales_db_data.current_loading_slot_slices);
    check_counts(4, 3);
    move_out_during_read = false;
    slot->sales_db_data.service_instance_id = logic_config::me()->get_local_server_id();
    reads.clear();

    read_error = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
    rc = RPC_AWAIT_CODE_RESULT(manager.process_slot_load_sales(ctx, lifetime, *slot));
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT, rc);
    check_counts(4, 3);
    read_error = 0;
    rc = RPC_AWAIT_CODE_RESULT(manager.process_slot_load_sales(ctx, lifetime, *slot));
    if (rc < 0) RPC_RETURN_CODE(rc);
    CASE_EXPECT_TRUE((reads == std::vector<std::string>{"0", "1", "1"}));
    CASE_EXPECT_FALSE(slot->contains_ticket(stale));
    manager.setup_order_ticket_timer_and_price_index(ctx, stale, false);
    manager.refresh_order_index(ctx);
    stale.reset();
    manager.tick_broadcast(ctx);
    CASE_EXPECT_TRUE(stale_watcher.expired());
    check_counts(3, 2);
    change_version_during_read = true;
    for (int attempt = 1; attempt <= 2; ++attempt) {
      rc = RPC_AWAIT_CODE_RESULT(manager.process_slot_load_sales(ctx, lifetime, *slot));
      CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_DB_OLD_VERSION, rc);
      CASE_EXPECT_EQ(attempt, slot->db_operation_continue_error_count);
    }
    change_version_during_read = false;
    rc = RPC_AWAIT_CODE_RESULT(manager.process_slot_load_sales(ctx, lifetime, *slot));
    if (rc < 0) RPC_RETURN_CODE(rc);
    CASE_EXPECT_EQ(0, slot->db_operation_continue_error_count);
    check_counts(3, 2);

    // Wait out the write protection from the failed slot read before accepting new orders.
    using clock = atfw::util::time::time_utility;
    const auto clock_offset = clock::get_global_now_offset();
    auto restore_clock = gsl::finally([clock_offset] { clock::set_global_now_offset(clock_offset); });
    const auto now = ctx.logical_now();
    if (slot->sales_db_data.writable_timepoint >= now) {
      clock::set_global_now_offset(clock_offset + (slot->sales_db_data.writable_timepoint - now) +
                                   std::chrono::milliseconds{1});
    }
    CASE_EXPECT_TRUE(manager.is_slot_local_sales_slot_writable(*slot));

    // A failed write resumes at the same slice.
    add_order(5, 100);
    add_order(6, 100);
    writes.clear();
    failing_write_slice = "2";
    rc = RPC_AWAIT_CODE_RESULT(manager.process_slot_save_by_type_internal(ctx, *slot, sales));
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT, rc);
    CASE_EXPECT_TRUE((writes == std::vector<std::string>{"0", "1", "2"}));
    const auto interrupted_version = slot->sales_db_data.current_saving_dirty_version;
    constexpr int64_t new_order_id = 12;
    add_order(new_order_id, 100);
    writes.clear();
    failing_write_slice.clear();
    rc = RPC_AWAIT_CODE_RESULT(manager.process_slot_save_by_type_internal(ctx, *slot, sales));
    if (rc < 0) RPC_RETURN_CODE(rc);
    CASE_EXPECT_TRUE((writes == std::vector<std::string>{"2"}));
    CASE_EXPECT_EQ(interrupted_version, slot->sales_db_data.db_saved_version);
    CASE_EXPECT_TRUE(manager.is_slot_order_type_dirty(slot->sales_db_data));
    writes.clear();
    rc = RPC_AWAIT_CODE_RESULT(manager.process_slot_save_by_type_internal(ctx, *slot, sales));
    if (rc < 0) RPC_RETURN_CODE(rc);
    CASE_EXPECT_TRUE((writes == std::vector<std::string>{"0", "1", "2"}));
    CASE_EXPECT_FALSE(manager.is_slot_order_type_dirty(slot->sales_db_data));
    using slot_table = PROJECT_NAMESPACE_ID::table_trade_order_ticket_slot;
    std::vector<atfw::util::memory::strong_rc_ptr<rpc::shared_message<slot_table>>> persisted_slices;
    uint64_t persisted_version = 0;
    rc = RPC_AWAIT_CODE_RESULT(
        rpc::db::table_trade_order_ticket_slot::get_all(ctx, logic_config::me()->get_deployment_environment_name(),
                                                        area, sales, slot_id, persisted_slices, persisted_version));
    if (rc < 0) RPC_RETURN_CODE(rc);
    int persisted_new_orders = 0;
    int persisted_ranges = 0;
    for (const auto& persisted_slice : persisted_slices) {
      if (!persisted_slice) continue;
      for (const auto& metric : (*persisted_slice)->order_meta().product_statistics_process()) {
        persisted_ranges += metric.statistics_of_cycle().order_price().price_ranges_size();
      }
      for (const auto& persisted_order : (*persisted_slice)->order_meta().meta()) {
        if (persisted_order.trade_order_ticket_id() == new_order_id) ++persisted_new_orders;
      }
    }
    CASE_EXPECT_EQ(1, persisted_new_orders);
    CASE_EXPECT_EQ(2, persisted_ranges);
    reads.clear();
    rc = RPC_AWAIT_CODE_RESULT(manager.process_slot_load_sales(ctx, lifetime, *slot));
    if (rc < 0) RPC_RETURN_CODE(rc);
    CASE_EXPECT_TRUE((reads == std::vector<std::string>{"0", "1", "2"}));
    CASE_EXPECT_EQ(1U, slot->slot_order_ticket_id_index.count(new_order_id));
    check_counts(6, 5);
    // 恢复后价格桶由订单维护，周期统计只保留版本和成交等信息。
    const auto& key = last->get_product_key();
    const auto& cycle_stat = slot->local_slot_product_price_stat_index.at(key);
    CASE_EXPECT_GT(cycle_stat.version(), 0);
    CASE_EXPECT_FALSE(cycle_stat.has_order_price());
    CASE_EXPECT_EQ(2U, slot->local_slot_product_onsale_ticket_index.at(key).onsale.ranges().size());

    // Reload after an interrupted save. Redis has slices 0, 1 and 2, but the new last slice is missing.
    add_order(7, 100);
    add_order(8, 120);
    failing_write_slice = "3";
    rc = RPC_AWAIT_CODE_RESULT(manager.process_slot_save_by_type_internal(ctx, *slot, sales));
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT, rc);
    reads.clear();
    writes.clear();
    rc = RPC_AWAIT_CODE_RESULT(manager.process_slot_load_sales(ctx, lifetime, *slot));
    if (rc < 0) RPC_RETURN_CODE(rc);
    CASE_EXPECT_TRUE((reads == std::vector<std::string>{"0", "1", "2", "3"}));
    CASE_EXPECT_TRUE(writes.empty());
    CASE_EXPECT_EQ(6U, slot->slot_order_ticket_id_index.size());
    read_error = PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND;
    reads.clear();
    rc = RPC_AWAIT_CODE_RESULT(manager.process_slot_load_sales(ctx, lifetime, *slot));
    if (rc < 0) RPC_RETURN_CODE(rc);
    CASE_EXPECT_TRUE((reads == std::vector<std::string>{"0", "1"}));
    CASE_EXPECT_TRUE(writes.empty());
    CASE_EXPECT_EQ(2U, slot->slot_order_ticket_id_index.size());

    // Simulate two contributions left behind after their tickets are gone.
    auto live = add_order(9, 120);
    auto& stats = slot->local_slot_product_onsale_ticket_index.at(live->get_product_key()).onsale;
    const auto before = stats.ticket_count();
    const auto metric_before = manager.metrics_data_.onsale_order_ticket_id_cache_counter.load();
    auto lookup = [&manager](int64_t price) { return manager.lookup_onsale_price_range(market, price); };
    stats.update_ticket(lookup, 10, 140, 5);
    stats.update_ticket(lookup, 11, 160, 7);
    manager.global_metrics_increase_product_onsale_ticket_counter();
    manager.global_metrics_increase_product_onsale_ticket_counter();
    size_t budget = before + 1;
    CASE_EXPECT_FALSE(manager.repair_slot_onsale_tickets(*slot, budget));
    CASE_EXPECT_EQ(0U, budget);
    CASE_EXPECT_EQ(before + 1, stats.ticket_count());
    CASE_EXPECT_EQ(0U, stats.ranges().count(140));
    CASE_EXPECT_EQ(1U, stats.ranges().count(160));
    budget = 1;
    CASE_EXPECT_TRUE(manager.repair_slot_onsale_tickets(*slot, budget));
    CASE_EXPECT_EQ(before, stats.ticket_count());
    CASE_EXPECT_EQ(0U, stats.ranges().count(160));
    CASE_EXPECT_EQ(metric_before, manager.metrics_data_.onsale_order_ticket_id_cache_counter.load());

    // 跨 tick 扩容后必须重扫当前 Slot，不能跳过游标之前新增的订单或其他市场的同 ID 商品。
    auto& products = slot->local_slot_product_onsale_ticket_index;
    const auto& live_key = live->get_product_key();
    stats.update_ticket(lookup, 101, 140, 5);
    stats.update_ticket(lookup, 102, 160, 7);
    manager.global_metrics_increase_product_onsale_ticket_counter();
    manager.global_metrics_increase_product_onsale_ticket_counter();
    budget = before + 1;
    CASE_EXPECT_FALSE(manager.repair_slot_onsale_tickets(*slot, budget));
    CASE_EXPECT_EQ(0U, budget);
    auto peer = live_key;
    peer.set_trade_market_id(market + 1);
    auto peer_lookup = [&](int64_t price) { return manager.lookup_onsale_price_range(peer.trade_market_id(), price); };
    products[peer].onsale.update_ticket(peer_lookup, 103, 180, 3);
    products.at(live_key).onsale.update_ticket(lookup, 100, 140, 5);
    manager.global_metrics_increase_product_onsale_ticket_counter();
    manager.global_metrics_increase_product_onsale_ticket_counter();
    products.rehash(products.bucket_count() * 2);
    for (size_t remaining = before + 3; remaining > 0; --remaining) {
      budget = 1;
      CASE_EXPECT_EQ(remaining == 1, manager.repair_slot_onsale_tickets(*slot, budget));
      CASE_EXPECT_EQ(0U, budget);
    }
    CASE_EXPECT_EQ(before, products.at(live_key).onsale.ticket_count());
    CASE_EXPECT_TRUE(products.at(peer).onsale.ranges().empty());
    CASE_EXPECT_EQ(metric_before, manager.metrics_data_.onsale_order_ticket_id_cache_counter.load());

    // Reproduce a moved-out slot with primary ID entries left after its type index was cleared.
    slot->sales_db_data.db_data_version = 0;
    slot->sales_db_data.service_instance_id = 0;
    slot->slot_order_ticket_type_id_index.erase(sales);
    manager.process_slot_data_cleanup(*slot);
    manager.process_slot_data_cleanup(*slot);
    CASE_EXPECT_TRUE(slot->slot_order_ticket_id_index.empty());
    CASE_EXPECT_TRUE(slot->local_slot_product_onsale_ticket_index.empty());
    const auto* prices = manager.find_onsale_price_index(area, market, product);
    CASE_EXPECT_TRUE(prices == nullptr || prices->empty());
    RPC_RETURN_CODE(0);
  }

  static void check_empty_onsale_snapshot(rpc::context& ctx, const atfw::trade::DTradeMarketProductKey& product,
                                          int32_t slot_id) {
    auto& manager = *global_order_manager::me();
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> lifetime;
    global_order_manager::slot_data_set_type* slot = nullptr;
    CASE_EXPECT_EQ(0, manager.mutable_slot_data(ctx, product.area_code(), slot_id, false, lifetime, slot));
    if (!slot) return;
    const auto live = slot->local_slot_product_onsale_ticket_index.find(product);
    CASE_EXPECT_TRUE(live != slot->local_slot_product_onsale_ticket_index.end());
    if (live != slot->local_slot_product_onsale_ticket_index.end()) {
      CASE_EXPECT_TRUE(live->second.onsale.ranges().empty());
    }
    google::protobuf::RepeatedPtrField<atfw::trade::table_trade_product_metric_blob_data> snapshot;
    CASE_EXPECT_EQ(0, manager.process_slot_save_product_sale_stat(ctx, *slot, snapshot));
    const auto equal = atfw::trade_api::product_key_equal_type{};
    bool found = false;
    for (const auto& metric : snapshot) {
      if (!equal(product, metric.product_key())) continue;
      found = true;
      CASE_EXPECT_GT(metric.statistics_of_cycle().version(), 0);
      CASE_EXPECT_FALSE(metric.statistics_of_cycle().has_order_price());
    }
    CASE_EXPECT_TRUE(found);
  }

  static rpc::result_code_type prepare_heartbeat_slot(rpc::context& ctx, int32_t area, int32_t slot_id,
                                                      const atfw::trade::DTradeOrderTicketMeta& stale_meta) {
    auto& manager = *global_order_manager::me();
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> lifetime;
    global_order_manager::slot_data_set_type* slot = nullptr;
    auto result = manager.mutable_slot_data(ctx, area, slot_id, false, lifetime, slot);
    if (result < 0) RPC_RETURN_CODE(result);
    slot->sales_db_data.service_instance_id = logic_config::me()->get_local_server_id();
    result = RPC_AWAIT_CODE_RESULT(manager.process_slot_load_sales(ctx, lifetime, *slot));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_TRUE(slot->slot_order_ticket_id_index.empty());
    auto stale = order_ticket::create(atfw::trade::DTradeOrderTicketMeta{stale_meta});
    CASE_EXPECT_EQ(0, stale->load(ctx, stale_meta, true));
    manager.insert_or_update_into_slot(*slot, stale);
    RPC_RETURN_CODE(0);
  }

  static void check_heartbeat_slot(rpc::context& ctx, const atfw::trade::DTradeOrderTicketMeta& live,
                                   int64_t stale_id) {
    auto& manager = *global_order_manager::me();
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> lifetime;
    global_order_manager::slot_data_set_type* slot = nullptr;
    const auto& product = live.trade_product_key();
    CASE_EXPECT_EQ(0, manager.mutable_slot_data(ctx, product.area_code(), live.slot_id(), false, lifetime, slot));
    if (slot == nullptr) return;

    CASE_EXPECT_EQ(0U, slot->slot_order_ticket_id_index.count(stale_id));
    const auto found = slot->slot_order_ticket_id_index.find(live.trade_order_ticket_id());
    CASE_EXPECT_TRUE(found != slot->slot_order_ticket_id_index.end());
    if (found != slot->slot_order_ticket_id_index.end() && found->second) {
      CASE_EXPECT_TRUE(found->second->is_writeable());
      CASE_EXPECT_EQ(live.sales_order().unit_price(), found->second->get_current_price());
    }
    const auto* prices =
        manager.find_onsale_price_index(product.area_code(), product.trade_market_id(), product.trade_product_id());
    CASE_EXPECT_TRUE(prices != nullptr);
    if (prices != nullptr) {
      CASE_EXPECT_EQ(1U, prices->size());
      if (!prices->empty()) {
        CASE_EXPECT_EQ(live.trade_order_ticket_id(), prices->begin()->second->get_order_ticket_id());
      }
    }

    if (found != slot->slot_order_ticket_id_index.end()) {
      manager.process_recycle_order_ticket(ctx, found->second, true);
    }
    slot->sales_db_data.service_instance_id = 0;
    slot->sales_db_data.db_data_version = 0;
    manager.process_slot_data_cleanup(*slot);
    manager.refresh_order_index(ctx);
    manager.tick_broadcast(ctx);
  }

  static rpc::result_code_type check_detail_load_move_out(rpc::context& ctx, atfw::testing::mock_db& database,
                                                          bool move_during_allocation) {
    constexpr int32_t area = 6, slot_id = 4;
    constexpr int64_t order_id = 501;
    auto& manager = *global_order_manager::me();
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> lifetime;
    global_order_manager::slot_data_set_type* slot = nullptr;
    auto result = manager.mutable_slot_data(ctx, area, slot_id, false, lifetime, slot);
    if (result < 0) RPC_RETURN_CODE(result);
    const auto local_id = logic_config::me()->get_local_server_id();
    slot->auction_db_data.service_instance_id = local_id;
    result = RPC_AWAIT_CODE_RESULT(manager.process_slot_load_auction(ctx, lifetime, *slot));
    if (result < 0) RPC_RETURN_CODE(result);

    atfw::trade::DTradeOrderTicketMeta meta;
    meta.set_slot_id(slot_id);
    meta.set_trade_order_ticket_id(order_id);
    meta.mutable_trade_product_key()->set_area_code(area);
    meta.mutable_trade_product_key()->set_trade_market_id(21);
    meta.mutable_trade_product_key()->set_trade_product_id(73);
    meta.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
    meta.mutable_valid_end_timestamp()->set_seconds(std::chrono::system_clock::to_time_t(ctx.logical_now()) + 3600);
    auto* auction = meta.mutable_auction_order()->mutable_auction_order_meta();
    auction->set_auction_trade_order_ticket_id(order_id);
    auction->mutable_user_key()->set_zone_id(1);
    auction->mutable_user_key()->set_user_id(1234);
    auction->set_origin_price(80);
    auction->set_current_price(80);
    auction->set_fixed_price(100);
    auto ticket = order_ticket::create(atfw::trade::DTradeOrderTicketMeta{meta});
    const auto key = ticket->get_ticket_key();
    manager.insert_or_update_into_slot(*slot, ticket);
    result = RPC_AWAIT_CODE_RESULT(manager.process_slot_save_auction(ctx, lifetime, *slot));
    if (result < 0) RPC_RETURN_CODE(result);

    using table = PROJECT_NAMESPACE_ID::table_trade_order_ticket_detail;
    rpc::shared_message<table> record{ctx};
    const auto environment = logic_config::me()->get_deployment_environment_name();
    record->set_deployment_environment(environment.data(), environment.size());
    record->set_area_code(area);
    record->set_trade_order_tick_id(order_id);
    auto* immutable = record->mutable_order_detail_stable()->mutable_order_ticket_data_immutable();
    *immutable->mutable_publisher() = auction->user_key();
    immutable->mutable_item_data()->mutable_item_basic()->set_type_id(73);
    immutable->mutable_item_data()->mutable_item_basic()->set_count(1);
    auto* detail = record->mutable_order_detail_unstable()->mutable_order_ticket_data_mutable();
    if (!move_during_allocation) {
      detail->set_auction_confirmation_key(901);
    }
    *detail->mutable_meta() = meta;
    auto* stored_auction = detail->mutable_meta()->mutable_auction_order();
    stored_auction->mutable_auction_order_meta()->set_current_price(100);
    auto* bid = stored_auction->mutable_bid_order_meta();
    bid->set_bid_trade_order_ticket_id(502);
    bid->mutable_user_key()->set_zone_id(1);
    bid->mutable_user_key()->set_user_id(5678);
    bid->set_price(100);
    uint64_t version = 0;
    result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::replace(ctx, record, version));
    if (result < 0) RPC_RETURN_CODE(result);

    // The detail read and the following UUID allocation can each suspend the load.
    using operation = atfw::testing::mock_db::op_type;
    auto rule = database.mock_table(move_during_allocation ? "uuid_allocator" : "table_trade_order_ticket_detail");
    int move_outs = 0;
    rule.on(move_during_allocation ? operation::kv_inc_field : operation::kv_get_all,
            [&](atfw::testing::db_table_context& call) {
              ++move_outs;
              manager.on_slot_order_type_move_out(*call.rpc_context, *slot, key.order_type());
              slot->auction_db_data.service_instance_id = 0;
              return false;
            });
    order_ticket::ptr_type output;
    result = RPC_AWAIT_CODE_RESULT(manager.mutable_writeable_order_ticket(ctx, key, output));
    CASE_EXPECT_EQ(1, move_outs);
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_SLOT_MOVED, result);
    CASE_EXPECT_FALSE(output);
    CASE_EXPECT_FALSE(ticket->is_writeable());
    CASE_EXPECT_FALSE(ticket->is_db_dirty());
    CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING, ticket->get_state());
    CASE_EXPECT_EQ(80, ticket->get_current_price());
    CASE_EXPECT_TRUE(slot->contains_ticket(ticket));
    CASE_EXPECT_FALSE(ticket->is_io_task_running());

    rule.reset();
    auto old_ticket = atfw::util::memory::weak_rc_ptr<order_ticket>{ticket};
    ticket.reset();
    manager.process_slot_timer_post(ctx, lifetime, *slot);
    if (move_during_allocation && slot->auction_db_data.db_data_version > 0) {
      // The move-out cache owns the order until the slot snapshot has been saved.
      auto save_task = slot->io_task;
      if (task_type_trait::empty(save_task)) {
        result = RPC_AWAIT_CODE_RESULT(manager.process_slot_save_auction(ctx, lifetime, *slot));
      } else {
        result = RPC_AWAIT_CODE_RESULT(rpc::wait_task(ctx, save_task));
      }
      if (result < 0) RPC_RETURN_CODE(result);
    }
    manager.refresh_order_index(ctx);
    manager.tick_broadcast(ctx);
    CASE_EXPECT_EQ(0U, slot->slot_order_ticket_id_index.count(order_id));
    CASE_EXPECT_EQ(0U, slot->auction_db_data.db_data_version);
    CASE_EXPECT_TRUE(slot->auction_db_data.moving_out_cache.empty());
    CASE_EXPECT_TRUE(old_ticket.expired());
    if (move_during_allocation) {
      table stored;
      uint64_t stored_version = 0;
      result = RPC_AWAIT_CODE_RESULT(
          rpc::db::table_trade_order_ticket_detail::get_all(ctx, environment, area, order_id, stored, stored_version));
      if (result < 0) RPC_RETURN_CODE(result);
      CASE_EXPECT_EQ(version, stored_version);
      const auto& stored_detail = stored.order_detail_unstable().order_ticket_data_mutable();
      CASE_EXPECT_EQ(0, stored_detail.auction_confirmation_key());
      CASE_EXPECT_TRUE(stored_detail.confirmation().empty());
      CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING, stored_detail.meta().ticket_state());
      RPC_RETURN_CODE(0);
    }

    // Reuse the fixture to exercise a fresh owner loading the persisted slot and then the detail.
    slot->auction_db_data.service_instance_id = local_id;
    result = RPC_AWAIT_CODE_RESULT(manager.process_slot_load_auction(ctx, lifetime, *slot));
    if (result < 0) RPC_RETURN_CODE(result);
    const auto slot_version = slot->auction_db_data.db_data_version;
    auto loaded = slot->slot_order_ticket_id_index.find(order_id);
    CASE_EXPECT_TRUE(loaded != slot->slot_order_ticket_id_index.end());
    if (loaded == slot->slot_order_ticket_id_index.end()) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    ticket = loaded->second;
    detail->clear_auction_confirmation_key();
    stored_auction->mutable_auction_order_meta()->set_current_price(90);
    bid->set_price(90);
    result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::replace(ctx, record, version));
    if (result < 0) RPC_RETURN_CODE(result);

    // Reassign the slot back to this node while the detail load preallocates its confirmation key.
    int allocator_calls = 0;
    auto allocator_rule = database.mock_table("uuid_allocator");
    allocator_rule.on(operation::kv_inc_field, [&](atfw::testing::db_table_context& call) {
      ++allocator_calls;
      CASE_EXPECT_FALSE(ticket->is_writeable());
      CASE_EXPECT_EQ(80, ticket->get_current_price());
      slot->auction_db_data.service_instance_id = 0;
      slot->auction_db_data.service_instance_id = local_id;
      slot->auction_db_data.writable_timepoint = ctx.logical_now() + std::chrono::minutes{1};
      slot->auction_db_data.db_data_version = 0;
      manager.process_recycle_order_ticket(*call.rpc_context, ticket, true);
      CASE_EXPECT_FALSE(slot->contains_ticket(ticket));
      return false;
    });
    result = RPC_AWAIT_CODE_RESULT(manager.mutable_writeable_order_ticket(ctx, key, output));
    CASE_EXPECT_EQ(1, allocator_calls);
    allocator_rule.reset();
    CASE_EXPECT_EQ(0, result);
    CASE_EXPECT_TRUE(output == ticket);
    CASE_EXPECT_TRUE(slot->contains_ticket(ticket));
    const auto order_type = slot->slot_order_ticket_type_id_index.find(key.order_type());
    CASE_EXPECT_TRUE(order_type != slot->slot_order_ticket_type_id_index.end());
    if (order_type != slot->slot_order_ticket_type_id_index.end()) {
      CASE_EXPECT_EQ(1U, order_type->second.id_index.count(order_id));
      const auto product = order_type->second.product_index.find(ticket->get_product_key());
      CASE_EXPECT_TRUE(product != order_type->second.product_index.end());
      if (product != order_type->second.product_index.end()) {
        CASE_EXPECT_EQ(1U, product->second.count(order_id));
      }
    }
    CASE_EXPECT_TRUE(ticket->is_writeable());
    CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING, ticket->get_state());
    CASE_EXPECT_EQ(90, ticket->get_current_price());
    atfw::trade::DTradeOrderTicketDetail snapshot;
    CASE_EXPECT_EQ(0, ticket->dump_snapshot(ctx, snapshot));
    CASE_EXPECT_GT(snapshot.auction_confirmation_key(), 0);

    if (result >= 0) {
      result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
      CASE_EXPECT_EQ(0, result);
      uint64_t saved_version = 0;
      rpc::shared_message<table> saved{ctx};
      result = RPC_AWAIT_CODE_RESULT(
          rpc::db::table_trade_order_ticket_detail::get_all(ctx, environment, area, order_id, *saved, saved_version));
      CASE_EXPECT_EQ(0, result);
      CASE_EXPECT_EQ(snapshot.auction_confirmation_key(),
                     saved->order_detail_unstable().order_ticket_data_mutable().auction_confirmation_key());
    }
    manager.process_recycle_order_ticket(ctx, ticket, true);
    slot->auction_db_data.writable_timepoint = std::chrono::system_clock::from_time_t(0);
    slot->auction_db_data.db_data_version = slot_version;
    manager.insert_or_update_into_slot(*slot, ticket);

    // While the old instance reads the DB, another request has already made this order writable.
    auto current_detail = record->order_detail_unstable();
    auto* current_meta = current_detail.mutable_order_ticket_data_mutable();
    current_meta->set_auction_confirmation_key(snapshot.auction_confirmation_key());
    current_meta->mutable_meta()->mutable_auction_order()->mutable_auction_order_meta()->set_current_price(97);
    current_meta->mutable_meta()->mutable_auction_order()->mutable_bid_order_meta()->set_price(97);
    order_ticket::ptr_type current;
    auto replacement_rule = database.mock_table("table_trade_order_ticket_detail");
    replacement_rule.on(operation::kv_get_all, [&](atfw::testing::db_table_context& call) {
      manager.process_recycle_order_ticket(*call.rpc_context, ticket, true);
      current = order_ticket::create(atfw::trade::DTradeOrderTicketMeta{current_meta->meta()});
      CASE_EXPECT_EQ(0, current->load(*call.rpc_context, record->order_detail_stable(), current_detail));
      current->debug_make_db_dirty();
      manager.insert_or_update_into_slot(*slot, current);
      return false;
    });
    output.reset();
    result = RPC_AWAIT_CODE_RESULT(manager.mutable_writeable_order_ticket(ctx, key, output));
    CASE_EXPECT_EQ(0, result);
    CASE_EXPECT_TRUE(current && current == output);
    CASE_EXPECT_FALSE(ticket->is_writeable());
    if (current) {
      CASE_EXPECT_TRUE(slot->contains_ticket(current));
      CASE_EXPECT_EQ(97, current->get_current_price());
      CASE_EXPECT_TRUE(current->is_db_dirty());

      // The detail can be loaded before the caller moves the order from the recycle queue to the active index.
      manager.process_recycle_order_ticket(ctx, current);
      CASE_EXPECT_EQ(0U, slot->slot_order_ticket_id_index.count(order_id));
      CASE_EXPECT_EQ(1U, slot->slot_order_ticket_recycle_id_index.count(order_id));
      CASE_EXPECT_EQ(0, current->load(ctx, record->order_detail_stable(), current_detail));
      output = ticket;
      bool from_recycle_bin = false;
      CASE_EXPECT_EQ(
          0, manager.finish_order_ticket_detail_load(ctx, key, output, from_recycle_bin,
                                                     PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_UNAVAILABLE));
      CASE_EXPECT_TRUE(current == output);
      CASE_EXPECT_TRUE(from_recycle_bin);
      manager.insert_or_update_into_slot(*slot, current);
      manager.process_recycle_order_ticket(ctx, current, true);
    }
    slot->auction_db_data.service_instance_id = 0;
    slot->auction_db_data.db_data_version = 0;
    manager.process_slot_data_cleanup(*slot);
    manager.refresh_order_index(ctx);
    manager.tick_broadcast(ctx);
    RPC_RETURN_CODE(0);
  }

  static void check_recycle_timer_repair(rpc::context& ctx) {
    constexpr int32_t area = 7, slot_id = 5;
    constexpr int64_t expired_id = 601, live_id = 602;
    auto& manager = *global_order_manager::me();
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> lifetime;
    global_order_manager::slot_data_set_type* slot = nullptr;
    CASE_EXPECT_EQ(0, manager.mutable_slot_data(ctx, area, slot_id, false, lifetime, slot));
    if (slot == nullptr) return;

    const auto now = std::chrono::system_clock::to_time_t(ctx.logical_now());
    auto add_recycled_ticket = [&](int64_t id, time_t deadline) {
      atfw::trade::trade_order_ticket_key key;
      key.set_area_code(area);
      key.set_slot_id(slot_id);
      key.set_trade_order_ticket_id(id);
      key.set_order_type(atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
      auto ticket = order_ticket::create(key);
      slot->slot_order_ticket_recycle_id_index.emplace(
          id, global_order_manager::order_ticket_recycle_data_type{{deadline, id}, ticket});
      return atfw::util::memory::weak_rc_ptr<order_ticket>{ticket};
    };
    auto expired = add_recycled_ticket(expired_id, now - 1);
    auto live = add_recycled_ticket(live_id, now + 3600);
    slot->slot_order_ticket_recycle_timeout_index.emplace(now + 3600, live_id);
    slot->slot_order_ticket_recycle_timeout_index.emplace(now - 1, live_id);

    manager.process_slot_timer_post(ctx, lifetime, *slot);
    CASE_EXPECT_FALSE(live.expired());
    CASE_EXPECT_FALSE(expired.expired());
    slot->slot_order_ticket_recycle_timeout_index.emplace(now - 1, live_id);

    manager.process_slot_leak_checking(ctx, lifetime, *slot);
    CASE_EXPECT_EQ(1U, slot->slot_order_ticket_recycle_timeout_index.count({now - 1, expired_id}));
    CASE_EXPECT_EQ(0U, slot->slot_order_ticket_recycle_timeout_index.count({now - 1, live_id}));
    manager.process_slot_timer_post(ctx, lifetime, *slot);
    CASE_EXPECT_TRUE(expired.expired());
    CASE_EXPECT_FALSE(live.expired());

    manager.force_trigger_leak_checking();
    CASE_EXPECT_EQ(1U, slot->slot_order_ticket_recycle_id_index.size());
    CASE_EXPECT_EQ(1U, slot->slot_order_ticket_recycle_timeout_index.count({now + 3600, live_id}));

    constexpr int64_t later_id = 603;
    auto later = add_recycled_ticket(later_id, now + 7200);
    slot->slot_order_ticket_recycle_timeout_index.emplace(now + 10800, later_id);
    manager.force_trigger_leak_checking();
    CASE_EXPECT_EQ(1U, slot->slot_order_ticket_recycle_timeout_index.count({now + 10800, later_id}));
    CASE_EXPECT_EQ(0U, slot->slot_order_ticket_recycle_timeout_index.count({now + 7200, later_id}));

    slot->slot_order_ticket_recycle_timeout_index.erase({now + 10800, later_id});
    manager.force_trigger_leak_checking();
    CASE_EXPECT_EQ(1U, slot->slot_order_ticket_recycle_timeout_index.count({now + 7200, later_id}));
    CASE_EXPECT_FALSE(later.expired());

    slot->need_cleanup = true;
    manager.process_slot_data_cleanup(*slot);
  }

  static rpc::result_code_type check_recycle_restore(rpc::context& ctx,
                                                     const atfw::trade::trade_order_ticket_key& key) {
    auto& manager = *global_order_manager::me();
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> lifetime;
    global_order_manager::slot_data_set_type* slot = nullptr;
    auto result = manager.mutable_slot_data(ctx, key.area_code(), key.slot_id(), false, lifetime, slot);
    if (result < 0) RPC_RETURN_CODE(result);
    const auto id = key.trade_order_ticket_id();
    auto active = slot->slot_order_ticket_id_index.find(id);
    CASE_EXPECT_TRUE(active != slot->slot_order_ticket_id_index.end());
    if (active == slot->slot_order_ticket_id_index.end()) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    auto ticket = active->second;
    result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
    if (result < 0) RPC_RETURN_CODE(result);

    manager.process_recycle_order_ticket(ctx, ticket);
    manager.process_recycle_order_ticket(ctx, ticket);
    CASE_EXPECT_EQ(0U, slot->slot_order_ticket_id_index.count(id));
    CASE_EXPECT_EQ(1U, slot->slot_order_ticket_recycle_id_index.count(id));
    CASE_EXPECT_EQ(1U, slot->slot_order_ticket_recycle_timeout_index.size());

    order_ticket::ptr_type restored;
    result = RPC_AWAIT_CODE_RESULT(manager.mutable_writeable_order_ticket(ctx, key, restored));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_TRUE(restored == ticket);
    CASE_EXPECT_TRUE(slot->contains_ticket(ticket));
    CASE_EXPECT_TRUE(slot->slot_order_ticket_recycle_id_index.empty());
    CASE_EXPECT_TRUE(slot->slot_order_ticket_recycle_timeout_index.empty());

    manager.process_recycle_order_ticket(ctx, restored);
    auto recycled = slot->slot_order_ticket_recycle_id_index.find(id);
    CASE_EXPECT_TRUE(recycled != slot->slot_order_ticket_recycle_id_index.end());
    if (recycled == slot->slot_order_ticket_recycle_id_index.end()) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    }
    const auto deadline = recycled->second.first;
    const auto now = std::chrono::system_clock::to_time_t(ctx.logical_now());
    slot->slot_order_ticket_recycle_timeout_index.emplace(now - 2, id);
    manager.process_slot_timer_post(ctx, lifetime, *slot);
    recycled = slot->slot_order_ticket_recycle_id_index.find(id);
    CASE_EXPECT_TRUE(recycled != slot->slot_order_ticket_recycle_id_index.end());
    if (recycled == slot->slot_order_ticket_recycle_id_index.end()) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    }
    CASE_EXPECT_EQ(1U, slot->slot_order_ticket_recycle_timeout_index.count(deadline));
    CASE_EXPECT_EQ(1U, slot->slot_order_ticket_recycle_timeout_index.size());

    // Expire the current entry without moving the shared clock.
    slot->slot_order_ticket_recycle_timeout_index.erase(deadline);
    recycled->second.first = {now - 1, id};
    slot->slot_order_ticket_recycle_timeout_index.insert(recycled->second.first);
    auto previous = atfw::util::memory::weak_rc_ptr<order_ticket>{ticket};
    restored.reset();
    ticket.reset();
    manager.process_slot_timer_post(ctx, lifetime, *slot);
    manager.refresh_order_index(ctx);
    manager.tick_broadcast(ctx);
    CASE_EXPECT_TRUE(previous.expired());
    CASE_EXPECT_TRUE(slot->slot_order_ticket_recycle_id_index.empty());
    CASE_EXPECT_TRUE(slot->slot_order_ticket_recycle_timeout_index.empty());
    RPC_RETURN_CODE(0);
  }
};

namespace {
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_order, best_selling_recommendations_scan_past_filtered_orders) {
  atfw::testing::runtime runtime;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  options.setup_callback = [](atfw::testing::runtime&) {
    return handle::trade_order::register_handles_for_tradeorderservice();
  };
  CASE_EXPECT_EQ(0, runtime.start(options));
  if (!runtime.is_running()) return;
  auto task = runtime.run_task("best_selling_recommendations", std::chrono::seconds{3},
                               trade_order_slot_recovery_test::check_best_selling_recommendations);
  const auto result = runtime.wait(task, std::chrono::seconds{5});
  CASE_EXPECT_TRUE(result.task_exited);
  CASE_EXPECT_EQ(0, result.result_code);
  CASE_EXPECT_EQ(0, runtime.stop());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_order, load_repairs_only_missing_publisher_keys) {
  auto ctx = rpc::context::create_without_task();
  atfw::trade::table_trade_order_ticket_detail_immutable_blob_data immutable;
  auto* publisher = immutable.mutable_order_ticket_data_immutable()->mutable_publisher();
  publisher->set_zone_id(1);
  publisher->set_user_id(11);

  atfw::trade::table_trade_order_ticket_detail_mutable_blob_data detail;
  auto* meta = detail.mutable_order_ticket_data_mutable()->mutable_meta();
  meta->set_trade_order_ticket_id(101);
  auto* user = meta->mutable_sales_order()->mutable_user_key();
  user->set_zone_id(2);
  user->set_user_id(22);
  auto ticket = order_ticket::create(atfw::trade::DTradeOrderTicketMeta{*meta});

  atfw::trade::DTradeOrderTicketMeta loaded;
  CASE_EXPECT_EQ(0, ticket->load(ctx, immutable, detail));
  CASE_EXPECT_EQ(0, ticket->dump_meta(ctx, loaded));
  CASE_EXPECT_EQ(2, loaded.sales_order().user_key().zone_id());
  CASE_EXPECT_EQ(22, loaded.sales_order().user_key().user_id());

  user->set_user_id(0);
  CASE_EXPECT_EQ(0, ticket->load(ctx, immutable, detail));
  CASE_EXPECT_EQ(0, ticket->dump_meta(ctx, loaded));
  CASE_EXPECT_EQ(1, loaded.sales_order().user_key().zone_id());
  CASE_EXPECT_EQ(11, loaded.sales_order().user_key().user_id());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_order, load_enforces_atomic_immutable_label_and_custom_index) {
  auto ctx = rpc::context::create_without_task();
  atfw::trade::table_trade_order_ticket_detail_immutable_blob_data immutable;
  auto* immutable_data = immutable.mutable_order_ticket_data_immutable();
  auto* label = immutable_data->mutable_label();
  label->set_major_index_type(17);
  label->set_minor_index_type(23);
  label->set_rarity(5);
  label->set_recommend_score(321);
  auto* tag = label->add_item_tag();
  tag->set_label_type(3);
  tag->add_label_value(9);
  tag->add_label_value(4);
  auto* attribute = label->add_item_attribute();
  attribute->set_attribute_type(2);
  attribute->set_attribute_value(7);
  auto* category = immutable_data->add_custom_index_type();
  category->set_type_id(7);
  category->add_type_value(9);
  category->add_type_value(3);
  auto* extra = immutable_data->add_custom_index_type();
  extra->set_type_id(8);
  extra->add_type_value(42);

  atfw::trade::table_trade_order_ticket_detail_mutable_blob_data detail;
  auto* meta = detail.mutable_order_ticket_data_mutable()->mutable_meta();
  meta->set_trade_order_ticket_id(102);
  meta->mutable_sales_order()->set_unit_price(80);
  meta->mutable_sales_order()->set_unit_count(1);
  meta->mutable_sales_order()->set_left_item_count(1);
  auto ticket = order_ticket::create(atfw::trade::DTradeOrderTicketMeta{*meta});
  CASE_EXPECT_EQ(0, ticket->load(ctx, immutable, detail));

  const auto& loaded_label = ticket->get_label();
  CASE_EXPECT_EQ(17, loaded_label.major_index_type());
  CASE_EXPECT_EQ(23, loaded_label.minor_index_type());
  CASE_EXPECT_EQ(5, loaded_label.rarity());
  CASE_EXPECT_EQ(321, loaded_label.recommend_score());
  CASE_EXPECT_EQ(1, loaded_label.item_tag_size());
  if (loaded_label.item_tag_size() == 1) {
    const auto& loaded_tag = loaded_label.item_tag(0);
    CASE_EXPECT_EQ(3, loaded_tag.label_type());
    CASE_EXPECT_EQ(2, loaded_tag.label_value_size());
    if (loaded_tag.label_value_size() == 2) {
      CASE_EXPECT_EQ(4, loaded_tag.label_value(0));
      CASE_EXPECT_EQ(9, loaded_tag.label_value(1));
    }
  }
  CASE_EXPECT_EQ(1, loaded_label.item_attribute_size());
  if (loaded_label.item_attribute_size() == 1) {
    const auto& loaded_attribute = loaded_label.item_attribute(0);
    CASE_EXPECT_EQ(2, loaded_attribute.attribute_type());
    CASE_EXPECT_EQ(7, loaded_attribute.attribute_value());
  }

  auto category_values = ticket->get_label_custom_index(7);
  CASE_EXPECT_EQ(2U, category_values.size());
  if (category_values.size() == 2) {
    CASE_EXPECT_EQ(3, category_values[0]);
    CASE_EXPECT_EQ(9, category_values[1]);
  }
  auto extra_values = ticket->get_label_custom_index(8);
  CASE_EXPECT_EQ(1U, extra_values.size());
  if (extra_values.size() == 1) {
    CASE_EXPECT_EQ(42, extra_values[0]);
  }
  CASE_EXPECT_EQ(2U, ticket->get_label_custom_indexes().size());

  // 修改 major/minor 时记录错误并忽略变化，保留首次加载的标签和索引快照。
  auto changed_major = immutable;
  auto* changed_major_label = changed_major.mutable_order_ticket_data_immutable()->mutable_label();
  changed_major_label->set_major_index_type(117);
  changed_major_label->set_minor_index_type(123);
  CASE_EXPECT_EQ(0, ticket->load(ctx, changed_major, detail));
  CASE_EXPECT_EQ(17, ticket->get_label().major_index_type());
  CASE_EXPECT_EQ(23, ticket->get_label().minor_index_type());
  CASE_EXPECT_EQ(2U, ticket->get_label_custom_indexes().size());

  // 修改自定义索引时同样记录错误并忽略，label_ 和 label_custom_index_ 不能部分更新。
  auto changed_custom = immutable;
  auto* changed_custom_data = changed_custom.mutable_order_ticket_data_immutable();
  changed_custom_data->clear_custom_index_type();
  auto* changed_category = changed_custom_data->add_custom_index_type();
  changed_category->set_type_id(7);
  changed_category->add_type_value(100);
  auto* changed_extra = changed_custom_data->add_custom_index_type();
  changed_extra->set_type_id(9);
  changed_extra->add_type_value(50);
  CASE_EXPECT_EQ(0, ticket->load(ctx, changed_custom, detail));
  CASE_EXPECT_EQ(17, ticket->get_label().major_index_type());
  CASE_EXPECT_EQ(23, ticket->get_label().minor_index_type());
  auto unchanged_category_values = ticket->get_label_custom_index(7);
  CASE_EXPECT_EQ(2U, unchanged_category_values.size());
  if (unchanged_category_values.size() == 2) {
    CASE_EXPECT_EQ(3, unchanged_category_values[0]);
    CASE_EXPECT_EQ(9, unchanged_category_values[1]);
  }
  auto unchanged_extra_values = ticket->get_label_custom_index(8);
  CASE_EXPECT_EQ(1U, unchanged_extra_values.size());
  if (unchanged_extra_values.size() == 1) {
    CASE_EXPECT_EQ(42, unchanged_extra_values[0]);
  }
  CASE_EXPECT_EQ(0U, ticket->get_label_custom_index(9).size());
  CASE_EXPECT_EQ(2U, ticket->get_label_custom_indexes().size());

  // 不可变数据一致时，正常重载可变数据。
  detail.mutable_order_ticket_data_mutable()->mutable_meta()->mutable_sales_order()->set_unit_price(123);
  CASE_EXPECT_EQ(0, ticket->load(ctx, immutable, detail));
  atfw::trade::DTradeOrderTicketMeta dumped;
  CASE_EXPECT_EQ(0, ticket->dump_meta(ctx, dumped));
  CASE_EXPECT_EQ(123, dumped.sales_order().unit_price());
}
}  // namespace

CASE_TEST(trade_order, slot_snapshot_recovery) {
  atfw::testing::runtime runtime;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::db};
  CASE_EXPECT_EQ(0, runtime.start(options));
  if (!runtime.is_running()) return;
  logic_config::me()->set_server_instance_config_loader(
      [](atfw::atapp::app&, logic_config&, logic_config::server_instance_config_ptr& config) {
        auto settings = atfw::component::memory::stl::make_strong_rc<atfw::trade::config::tradesvr_order_cfg>();
        settings->set_order_ticket_max_count_per_slot(2);
        settings->set_max_slot_cache_product_standard_price_info_records(3);
        config = atfw::util::memory::static_pointer_cast<google::protobuf::Message>(settings);
      });
  logic_config::me()->reload(*runtime.get_app());
  trade_order_slot_recovery_test::check_load_backoff();
  trade_order_slot_recovery_test::check_price_history();
  runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_trade_order_ticket_slot>();
  auto task = runtime.run_task("slot_snapshot_recovery", std::chrono::seconds{5}, [&](rpc::context& ctx) {
    return trade_order_slot_recovery_test::run(ctx, runtime.db());
  });
  auto result = runtime.wait(task, std::chrono::seconds{10});
  CASE_EXPECT_TRUE(result.task_exited);
  CASE_EXPECT_EQ(0, result.result_code);
  logic_config::me()->set_server_instance_config_loader(nullptr);
  CASE_EXPECT_EQ(0, runtime.stop());
}

namespace {
static void run_detail_load_move_out_case(bool move_during_allocation) {
  rpc::db::uuid::reset_global_unique_id_pools_for_test();
  atfw::testing::runtime runtime;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::db};
  CASE_EXPECT_EQ(0, runtime.start(options));
  if (!runtime.is_running()) return;
  runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_trade_order_ticket_detail>();
  runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_trade_order_ticket_slot>();
  runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_uuid_allocator>();
  auto task = runtime.run_task("detail_load_rejects_slot_move_out", std::chrono::seconds{3}, [&](rpc::context& ctx) {
    return trade_order_slot_recovery_test::check_detail_load_move_out(ctx, runtime.db(), move_during_allocation);
  });
  auto result = runtime.wait(task, std::chrono::seconds{5});
  CASE_EXPECT_TRUE(result.task_exited);
  CASE_EXPECT_EQ(0, result.result_code);
  CASE_EXPECT_EQ(0, runtime.stop());
}
}  // namespace

CASE_TEST(trade_order, detail_load_rejects_slot_move_out) { run_detail_load_move_out_case(false); }

CASE_TEST(trade_order, auction_detail_load_rejects_move_out_during_confirmation_id_allocation) {
  run_detail_load_move_out_case(true);
}

CASE_TEST(trade_order, recycle_queue_repairs_missing_deadline) {
  atfw::testing::runtime runtime;
  atfw::testing::runtime_options options;
  CASE_EXPECT_EQ(0, runtime.start(options));
  if (!runtime.is_running()) return;
  auto ctx = rpc::context::create_without_task();
  trade_order_slot_recovery_test::check_recycle_timer_repair(ctx);
  CASE_EXPECT_EQ(0, runtime.stop());
}

CASE_TEST(trade_order, detail_save_recovery) {
  atfw::testing::runtime runtime;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::db};
  CASE_EXPECT_EQ(0, runtime.start(options));
  if (!runtime.is_running()) return;
  runtime.get_app()->set_metadata_label("deployment.environment.name", "order-recovery");
  using table = PROJECT_NAMESPACE_ID::table_trade_order_ticket_detail;
  using operation = atfw::testing::mock_db::op_type;
  constexpr uint64_t publisher = 1234;
  constexpr int32_t item_type = 73;
  runtime.db().register_message_type<table>();
  auto task = runtime.run_task(
      "detail_save_recovery", std::chrono::seconds{5}, [&](rpc::context& ctx) -> rpc::result_code_type {
        atfw::trade::table_trade_order_ticket_detail_mutable_blob_data detail;
        auto& meta = *detail.mutable_order_ticket_data_mutable()->mutable_meta();
        meta.set_trade_order_ticket_id(123);
        meta.set_slot_id(1);
        meta.mutable_trade_product_key()->set_area_code(1);
        meta.mutable_trade_product_key()->set_trade_market_id(21);
        meta.mutable_trade_product_key()->set_trade_product_id(item_type);
        meta.mutable_sales_order()->set_unit_price(119);
        rpc::shared_message<table> initial{ctx};
        initial->set_deployment_environment("order-recovery");
        initial->set_area_code(1);
        initial->set_trade_order_tick_id(123);
        auto* immutable = initial->mutable_order_detail_stable()->mutable_order_ticket_data_immutable();
        immutable->mutable_publisher()->set_zone_id(1);
        immutable->mutable_publisher()->set_user_id(publisher);
        immutable->mutable_item_data()->mutable_item_basic()->set_type_id(item_type);
        *initial->mutable_order_detail_unstable() = detail;
        uint64_t initial_version = 0;
        auto rc =
            RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::insert(ctx, initial, &initial_version));
        if (rc < 0) RPC_RETURN_CODE(rc);
        atfw::trade::DTradeOrderTicketMeta copy = meta;
        auto order = order_ticket::create(std::move(copy));
        CASE_EXPECT_EQ(0, order->load(ctx, initial->order_detail_stable(), detail));
        rc = RPC_AWAIT_CODE_RESULT(order->save(ctx));
        if (rc < 0) RPC_RETURN_CODE(rc);
        // The in-memory DB merges present fields even for kv_set. Assert the write scope as well as the stored data.
        CASE_EXPECT_EQ(1U, runtime.db().calls("table_trade_order_ticket_detail", operation::kv_partly_set));
        rpc::shared_message<table> stored{ctx};
        uint64_t version = 0;
        rc = RPC_AWAIT_CODE_RESULT(
            rpc::db::table_trade_order_ticket_detail::get_all(ctx, "order-recovery", 1, 123, *stored, version));
        CASE_EXPECT_EQ(0, rc);
        CASE_EXPECT_EQ(initial_version + 1, version);
        const auto& saved_immutable = stored->order_detail_stable().order_ticket_data_immutable();
        CASE_EXPECT_EQ(publisher, saved_immutable.publisher().user_id());
        CASE_EXPECT_EQ(item_type, saved_immutable.item_data().item_basic().type_id());
        CASE_EXPECT_EQ(119,
                       stored->order_detail_unstable().order_ticket_data_mutable().meta().sales_order().unit_price());

        // The DB commits the write, but the caller loses the reply and retries with its former CAS version.
        auto lost_reply = runtime.db().mock_table("table_trade_order_ticket_detail");
        lost_reply.on(operation::kv_partly_set, [&](atfw::testing::db_table_context& call) {
          const auto* written = dynamic_cast<const table*>(call.input_table);
          if (written == nullptr) return false;
          table committed = *stored;
          *committed.mutable_order_detail_unstable() = written->order_detail_unstable();
          runtime.db().set_raw_kv(call.key, committed.GetTypeName(), committed.SerializeAsString(), version + 1);
          call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
          return true;
        });
        order->make_db_new_dirty(ctx);
        rc = RPC_AWAIT_CODE_RESULT(order->save(ctx));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT, rc);
        lost_reply.reset();
        order->make_db_new_dirty(ctx);
        const auto recovered_data_version = order->get_current_data_version();

        // Let the stale CAS fail normally, then lose the write using the recovered version before it commits.
        int repair_writes = 0;
        auto repair_timeout = runtime.db().mock_table("table_trade_order_ticket_detail");
        repair_timeout.on(operation::kv_partly_set, [&](atfw::testing::db_table_context& call) {
          if (++repair_writes != 2) return false;
          call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
          return true;
        });
        rc = RPC_AWAIT_CODE_RESULT(order->save(ctx));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT, rc);
        CASE_EXPECT_EQ(2, repair_writes);
        CASE_EXPECT_TRUE(order->is_writeable());
        CASE_EXPECT_TRUE(order->is_db_save_interval_dirty());
        repair_timeout.reset();

        rc = RPC_AWAIT_CODE_RESULT(order->save(ctx));
        if (rc < 0) RPC_RETURN_CODE(rc);
        CASE_EXPECT_FALSE(order->is_db_dirty());
        uint64_t recovered_version = 0;
        rc = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(ctx, "order-recovery", 1, 123,
                                                                                     *stored, recovered_version));
        if (rc < 0) RPC_RETURN_CODE(rc);
        CASE_EXPECT_EQ(version + 2, recovered_version);
        CASE_EXPECT_EQ(recovered_data_version,
                       stored->order_detail_unstable().order_ticket_data_mutable().data_version());
        const auto& recovered_immutable = stored->order_detail_stable().order_ticket_data_immutable();
        CASE_EXPECT_EQ(publisher, recovered_immutable.publisher().user_id());
        CASE_EXPECT_EQ(item_type, recovered_immutable.item_data().item_basic().type_id());

        auto rule = runtime.db().mock_table("table_trade_order_ticket_detail");
        int writes = 0;
        int32_t write_error = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
        int32_t read_error = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
        rule.on(operation::kv_partly_set, [&](atfw::testing::db_table_context& call) {
          ++writes;
          call.return_code = write_error;
          return true;
        });
        rule.on(operation::kv_get_all, [&](atfw::testing::db_table_context& call) {
          call.return_code = read_error;
          return true;
        });
        order->make_db_new_dirty(ctx);
        rc = RPC_AWAIT_CODE_RESULT(order->save(ctx));
        CASE_EXPECT_EQ(write_error, rc);
        write_error = PROJECT_NAMESPACE_ID::err::EN_DB_OLD_VERSION;
        rc = RPC_AWAIT_CODE_RESULT(order->save(ctx));
        CASE_EXPECT_EQ(read_error, rc);
        CASE_EXPECT_TRUE(order->is_writeable());
        CASE_EXPECT_TRUE(order->is_db_save_interval_dirty());
        read_error = PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND;
        rc = RPC_AWAIT_CODE_RESULT(order->save(ctx));
        CASE_EXPECT_EQ(read_error, rc);
        CASE_EXPECT_TRUE(order->is_not_found());
        rc = RPC_AWAIT_CODE_RESULT(order->save(ctx));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_UNAVAILABLE, rc);
        CASE_EXPECT_EQ(3, writes);
        RPC_RETURN_CODE(0);
      });
  auto result = runtime.wait(task, std::chrono::seconds{10});
  CASE_EXPECT_TRUE(result.task_exited);
  CASE_EXPECT_EQ(0, result.result_code);
  CASE_EXPECT_EQ(0, runtime.stop());
}

namespace {
static bool send_heartbeat(atfw::testing::runtime& runtime, const atfw::atapp::etcd_discovery_node::ptr_t& sender,
                           uint64_t user_id, const atfw::trade::SSTradeUpdateOrderHeartbeatReq& request,
                           atfw::trade::SSTradeUpdateOrderHeartbeatRsp& response,
                           std::vector<PROJECT_NAMESPACE_ID::SSTradeOrderTicketEventSync>& pushes) {
  constexpr uint64_t sequence = 101;
  const auto heartbeat_rpc = rpc::trade_order::packer::get_full_name_of_update_order_heartbeat();
  const auto event_rpc = rpc::lobby::packer::get_full_name_of_trade_order_ticket_event_sync();
  atfw::SSMsg envelope;
  auto* head = envelope.mutable_head();
  head->set_node_id(sender->get_discovery_info().id());
  head->set_node_name(sender->get_discovery_info().name());
  head->set_source_task_id(88);
  head->set_sequence(sequence);
  head->set_user_zone_id(1);
  head->set_user_user_id(user_id);
  head->mutable_rpc_request()->set_rpc_name(heartbeat_rpc.data(), heartbeat_rpc.size());
  head->mutable_rpc_request()->set_type_url(request.GetTypeName());
  std::string payload;
  if (!rpc::trade_order::packer::pack_update_order_heartbeat(*envelope.mutable_body_bin(), request) ||
      !envelope.SerializeToString(&payload)) {
    return false;
  }

  auto& transport = runtime.transport();
  transport.clear_history();
  if (transport.inject_inbound(sender, static_cast<int32_t>(atfw::component::message_type::kInServerMessage),
                               {reinterpret_cast<const unsigned char*>(payload.data()), payload.size()},
                               sequence) != 0) {
    return false;
  }
  pushes.clear();
  response.Clear();
  size_t next_record = 0;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
  while (std::chrono::steady_clock::now() < deadline && runtime.pump_once() >= 0) {
    bool received_response = false;
    for (; next_record < transport.outbound_count(); ++next_record) {
      const auto* record = transport.outbound_at(next_record);
      if (record == nullptr || record->target_node_id != head->node_id()) continue;
      atfw::SSMsg outbound;
      if (!outbound.ParseFromArray(record->payload.data(), static_cast<int>(record->payload.size()))) return false;
      if (outbound.head().has_rpc_stream()) {
        if (outbound.head().rpc_stream().rpc_name() != event_rpc) continue;
        pushes.emplace_back();
        if (!pushes.back().ParseFromString(outbound.body_bin())) return false;
      } else if (outbound.head().has_rpc_response() && outbound.head().rpc_response().rpc_name() == heartbeat_rpc) {
        CASE_EXPECT_EQ(sequence, outbound.head().sequence());
        CASE_EXPECT_EQ(0, outbound.head().error_code());
        if (!response.ParseFromString(outbound.body_bin())) return false;
        received_response = true;
      }
    }
    if (received_response) return true;
  }
  return false;
}
}  // namespace

CASE_TEST(trade_order, owner_heartbeat_repairs_slot_from_order_detail) {
  atfw::testing::runtime runtime;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::db, atfw::testing::feature::ss};
  options.setup_callback = [](atfw::testing::runtime&) {
    return handle::trade_order::register_handles_for_tradeorderservice();
  };
  CASE_EXPECT_EQ(0, runtime.start(options));
  if (!runtime.is_running()) return;

  constexpr int32_t area = 5, slot_id = 3;
  constexpr uint64_t owner_user_id = 1234;
  constexpr int64_t live_id = 401, stale_id = 402;
  atfw::testing::mock_node source;
  source.set_id(0x130051).set_name("order-heartbeat-lobby").set_type_id(4097).set_type_name("lobbysvr").set_zone_id(1);
  auto sender = runtime.discovery().add_node(source);
  CASE_EXPECT_TRUE(!!sender);
  if (!sender) {
    CASE_EXPECT_EQ(0, runtime.stop());
    return;
  }

  using table = PROJECT_NAMESPACE_ID::table_trade_order_ticket_detail;
  runtime.db().register_message_type<table>();
  runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_trade_order_ticket_slot>();
  atfw::trade::DTradeOrderTicketMeta meta;
  constexpr int64_t unit_price = 119;
  constexpr int64_t compacted_event = 2, first_retained_event = 3, last_retained_event = 4;
  constexpr const char* owner_device = "owner-test-device";
  auto setup =
      runtime.run_task("seed_order_detail", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        meta.set_trade_order_ticket_id(live_id);
        meta.set_slot_id(slot_id);
        meta.mutable_trade_product_key()->set_area_code(area);
        meta.mutable_trade_product_key()->set_trade_market_id(21);
        meta.mutable_trade_product_key()->set_trade_product_id(73);
        meta.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
        meta.mutable_valid_end_timestamp()->set_seconds(std::chrono::system_clock::to_time_t(ctx.logical_now()) + 3600);
        auto* sales = meta.mutable_sales_order();
        sales->set_unit_price(unit_price);
        sales->set_unit_count(1);
        sales->set_left_item_count(3);
        sales->set_origin_item_count(3);
        sales->mutable_user_key()->set_zone_id(1);
        sales->mutable_user_key()->set_user_id(owner_user_id);

        rpc::shared_message<table> record{ctx};
        const auto environment = logic_config::me()->get_deployment_environment_name();
        record->set_deployment_environment(environment.data(), environment.size());
        record->set_area_code(area);
        record->set_trade_order_tick_id(live_id);
        *record->mutable_order_detail_stable()->mutable_order_ticket_data_immutable()->mutable_publisher() =
            sales->user_key();
        auto* order_blob = record->mutable_order_detail_unstable();
        order_blob->set_last_removed_log_event_id(compacted_event);
        order_blob->set_event_id_allocator(last_retained_event);
        for (const auto id : {last_retained_event, first_retained_event}) {
          auto* event = order_blob->add_event_logs();
          event->set_event_id(id);
          event->mutable_create_timepoint()->set_seconds(std::chrono::system_clock::to_time_t(ctx.logical_now()));
          event->mutable_state()->set_state(id == last_retained_event
                                                ? atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING
                                                : atfw::trade::EN_TRADE_ORDER_TICKET_STATE_INEFFECTIVE);
        }
        auto* detail = order_blob->mutable_order_ticket_data_mutable();
        *detail->mutable_meta() = meta;
        detail->mutable_publisher_client_profile()->set_device_id(owner_device);
        uint64_t version = 0;
        auto result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::replace(ctx, record, version));
        if (result < 0) RPC_RETURN_CODE(result);

        auto stale_meta = meta;
        stale_meta.set_trade_order_ticket_id(stale_id);
        RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(
            trade_order_slot_recovery_test::prepare_heartbeat_slot(ctx, area, slot_id, stale_meta)));
      });
  auto result = runtime.wait(setup, std::chrono::seconds{5});
  CASE_EXPECT_TRUE(result.task_exited);
  CASE_EXPECT_EQ(0, result.result_code);
  if (result.task_exited && result.result_code == 0) {
    atfw::trade::SSTradeUpdateOrderHeartbeatReq request;
    auto* live_key = request.add_heartbeat_data()->mutable_ticket_key();
    live_key->set_area_code(area);
    live_key->set_slot_id(slot_id);
    live_key->set_order_type(atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
    live_key->set_trade_order_ticket_id(live_id);
    auto* stale_key = request.add_heartbeat_data()->mutable_ticket_key();
    *stale_key = *live_key;
    stale_key->set_trade_order_ticket_id(stale_id);

    atfw::trade::SSTradeUpdateOrderHeartbeatRsp response;
    std::vector<PROJECT_NAMESPACE_ID::SSTradeOrderTicketEventSync> pushes;
    CASE_EXPECT_TRUE(send_heartbeat(runtime, sender, owner_user_id, request, response, pushes));
    CASE_EXPECT_EQ(0, response.result_code());
    CASE_EXPECT_EQ(1, response.not_found_ticket_key_size());
    if (response.not_found_ticket_key_size() == 1) {
      CASE_EXPECT_EQ(stale_id, response.not_found_ticket_key(0).trade_order_ticket_id());
    }
    CASE_EXPECT_EQ(1U, pushes.size());
    if (pushes.size() == 1) {
      CASE_EXPECT_EQ(1, pushes[0].user_keys_size());
      if (pushes[0].user_keys_size() == 1) {
        CASE_EXPECT_EQ(owner_user_id, pushes[0].user_keys(0).user_id());
      }
      CASE_EXPECT_EQ(live_id, pushes[0].data().ticket_key().trade_order_ticket_id());
      CASE_EXPECT_EQ(unit_price, pushes[0].data().snapshot().meta().sales_order().unit_price());
      CASE_EXPECT_EQ(owner_device, pushes[0].data().snapshot().publisher_client_profile().device_id());
    }

    request.mutable_heartbeat_data()->RemoveLast();
    request.mutable_heartbeat_data(0)->set_event_id(compacted_event);
    CASE_EXPECT_TRUE(send_heartbeat(runtime, sender, owner_user_id, request, response, pushes));
    CASE_EXPECT_EQ(0, response.result_code());
    CASE_EXPECT_EQ(1U, pushes.size());
    if (pushes.size() == 1) {
      const auto& update = pushes[0].data();
      CASE_EXPECT_FALSE(update.has_snapshot());
      CASE_EXPECT_EQ(2, update.event_data_size());
      if (update.event_data_size() == 2) {
        CASE_EXPECT_EQ(first_retained_event, update.event_data(0).event_id());
        CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_INEFFECTIVE, update.event_data(0).state().state());
        CASE_EXPECT_EQ(last_retained_event, update.event_data(1).event_id());
        CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING, update.event_data(1).state().state());
      }
    }

    request.mutable_heartbeat_data(0)->set_event_id(first_retained_event);
    CASE_EXPECT_TRUE(send_heartbeat(runtime, sender, owner_user_id, request, response, pushes));
    CASE_EXPECT_EQ(0, response.result_code());
    CASE_EXPECT_EQ(1U, pushes.size());
    if (pushes.size() == 1) {
      const auto& update = pushes.front().data();
      CASE_EXPECT_FALSE(update.has_snapshot());
      CASE_EXPECT_EQ(1, update.event_data_size());
      if (update.event_data_size() == 1) CASE_EXPECT_EQ(last_retained_event, update.event_data(0).event_id());
    }

    request.mutable_heartbeat_data(0)->set_event_id(std::numeric_limits<int64_t>::max());
    CASE_EXPECT_TRUE(send_heartbeat(runtime, sender, owner_user_id, request, response, pushes));
    CASE_EXPECT_EQ(0, response.result_code());
    CASE_EXPECT_EQ(0, response.not_found_ticket_key_size());
    CASE_EXPECT_EQ(1, response.event_id_error_ticket_key_size());
    if (response.event_id_error_ticket_key_size() == 1) {
      CASE_EXPECT_EQ(live_id, response.event_id_error_ticket_key(0).trade_order_ticket_id());
    }
    CASE_EXPECT_TRUE(pushes.empty());

    request.mutable_heartbeat_data(0)->set_event_id(last_retained_event);
    CASE_EXPECT_TRUE(send_heartbeat(runtime, sender, owner_user_id, request, response, pushes));
    CASE_EXPECT_EQ(0, response.result_code());
    CASE_EXPECT_EQ(0, response.event_id_error_ticket_key_size());
    CASE_EXPECT_TRUE(pushes.empty());

    auto ctx = rpc::context::create_without_task();
    trade_order_slot_recovery_test::check_heartbeat_slot(ctx, meta, stale_id);
  }
  CASE_EXPECT_EQ(0, runtime.stop());
}

CASE_TEST(trade_order, action_reply_contracts) {
  atfw::testing::runtime runtime;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, runtime.start(options));
  if (!runtime.is_running()) return;

  constexpr uint64_t source_id = 0x130001;
  atfw::testing::mock_node source;
  source.set_id(source_id).set_name("order-client").set_type_id(4097).set_type_name("trade-test").set_zone_id(1);
  runtime.discovery().add_node(source);
  auto task =
      runtime.run_task("order_actions", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        atfw::testing::ss_action_invoke_options gm_options{rpc::trade_order::packer::get_full_name_of_trade_gm_set()};
        gm_options.source = {source_id, "order-client", 13, 27};
        atfw::trade::SSTradeOrderGmReq gm;
        gm.mutable_set_standard_price();
        auto rc = RPC_AWAIT_CODE_RESULT(
            atfw::testing::invoke_ss_action<handle::trade_order::task_action_trade_gm_set>(ctx, gm, gm_options));
        if (rc < 0) RPC_RETURN_CODE(rc);

        atfw::testing::ss_action_invoke_options standard_price_options{
            rpc::trade_order::packer::get_full_name_of_product_standard_price_sync()};
        standard_price_options.source = {source_id, "order-client", 13, 28};
        RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<task_action_product_standard_price_sync>(
            ctx, atfw::trade::SSTradeOrderProductStandardPriceSync{}, standard_price_options)));
      });
  auto result = runtime.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(result.task_exited);
  CASE_EXPECT_EQ(0, result.result_code);
  CASE_EXPECT_EQ(1U, runtime.transport().outbound_count_to(source_id));
  for (size_t i = 0; i < runtime.transport().outbound_count(); ++i) {
    const auto* record = runtime.transport().outbound_at(i);
    if (record == nullptr || record->target_node_id != source_id) continue;
    atfw::SSMsg message;
    CASE_EXPECT_TRUE(message.ParseFromArray(record->payload.data(), static_cast<int>(record->payload.size())));
    CASE_EXPECT_EQ(27U, message.head().sequence());
    atfw::trade::SSTradeOrderGmRsp response;
    CASE_EXPECT_TRUE(response.ParseFromString(message.body_bin()));
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM, response.error_code());
  }
  CASE_EXPECT_EQ(0, runtime.stop());
}

namespace {
using detail_table = PROJECT_NAMESPACE_ID::table_trade_order_ticket_detail;
constexpr int32_t kOrderSlot = 4;
constexpr int32_t kOrderMarket = 21;
constexpr int32_t kAuctionMarket = 9021;
constexpr int32_t kProductSyncMarket = 9022;
constexpr int32_t kPricePool = 1;
constexpr int32_t kOrderProduct = 73;
constexpr uint64_t kOrderPublisher = 13001;

class order_detail_read_gate {
 public:
  rpc::result_code_type hold(rpc::context& ctx) {
    task_id_ = ctx.get_task_context().task_id;
    auto options = dispatcher_make_default<dispatcher_await_options>();
    options.sequence = task_id_;
    RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(rpc::custom_wait(ctx, this, options)));
  }

  bool entered() const { return task_id_ != 0; }

  int release() {
    auto resume = dispatcher_make_default<dispatcher_resume_data_type>();
    resume.sequence = task_id_;
    resume.message.message_type = reinterpret_cast<uintptr_t>(this);
    return rpc::custom_resume(task_id_, resume);
  }

 private:
  task_type_trait::id_type task_id_ = 0;
};

int32_t load_order_market(atfw::testing::runtime& runtime, int32_t market_id,
                          PROJECT_NAMESPACE_ID::config::EnTradeMarketType market_type,
                          const std::string& version_suffix = {}, int64_t price_step = 20) {
  const auto version = "order-market-test-" + std::to_string(market_id) + version_suffix;
  org::xresloader::pb::xresloader_datablocks table;
  table.mutable_header()->set_hash_code(version);
  PROJECT_NAMESPACE_ID::config::ExcelTradeMarket market;
  market.set_id(market_id);
  market.set_market_type(market_type);
  if (market_type == PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_AUCTION) {
    market.add_ticket_type(PROJECT_NAMESPACE_ID::config::EN_TRADE_TICKET_TYPE_AUCTION);
    market.set_bid_price_percentage(10);
  } else {
    market.add_ticket_type(PROJECT_NAMESPACE_ID::config::EN_TRADE_TICKET_TYPE_FIXED);
    market.add_ticket_type(PROJECT_NAMESPACE_ID::config::EN_TRADE_TICKET_TYPE_PURCHASE);
  }
  market.set_currency_type(1);
  market.set_publish_cost_currency_type(1);
  market.set_valid_price_id(1);
  market.set_calculate_pool_id(kPricePool);
  market.set_valid_lower_limit(1);
  market.set_po_amount_limit(5);
  market.set_so_amount_limit(5);
  table.add_data_block(market.SerializeAsString());
  // Load the market through the generated config manager's lazy loading path.
  runtime.resource().bind();
  runtime.resource().set_version(version);
  runtime.resource().set_file("trade_market.bytes", table.SerializeAsString());
  org::xresloader::pb::xresloader_datablocks prices;
  prices.mutable_header()->set_hash_code(version + "-prices");
  if (price_step > 0) {
    PROJECT_NAMESPACE_ID::config::ExcelTradeValidPrice row;
    row.set_id(market.valid_price_id());
    row.set_min_price(80);
    row.set_max_price(199);
    row.set_range(price_step);
    prices.add_data_block(row.SerializeAsString());
  }
  runtime.resource().set_file("trade_valid_price.bytes", prices.SerializeAsString());
  const auto result = excel::config_manager::me()->reload();
  if (result >= 0) {
    trade_order_slot_recovery_test::reload_onsale_price_rules();
  }
  return result;
}

bool start_order_runtime(atfw::testing::runtime& runtime, atfw::testing::runtime_options options = {}) {
  options.features = {atfw::testing::feature::db, atfw::testing::feature::ss};
  options.setup_callback = [](atfw::testing::runtime&) {
    return handle::trade_order::register_handles_for_tradeorderservice();
  };
  CASE_EXPECT_EQ(0, runtime.start(options));
  if (!runtime.is_running()) return false;
  runtime.db().register_message_type<detail_table>();
  runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_trade_order_ticket_slot>();
  return true;
}

void run_order_case(int32_t area, atfw::trade::DTradeOrderTicketMeta::TypeCase order_type,
                    const std::function<rpc::result_code_type(rpc::context&, atfw::testing::runtime&)>& body,
                    int32_t slot_id = kOrderSlot) {
  atfw::testing::runtime runtime;
  if (!start_order_runtime(runtime)) return;
  if (order_type == atfw::trade::DTradeOrderTicketMeta::kAuctionOrder) {
    const auto result =
        load_order_market(runtime, kAuctionMarket, PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_AUCTION);
    CASE_EXPECT_GE(result, 0);
    if (result < 0) {
      CASE_EXPECT_EQ(0, runtime.stop());
      return;
    }
    runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_uuid_allocator>();
  }
  auto task =
      runtime.run_task("order_workflow", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        auto result =
            RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, slot_id, order_type));
        if (result >= 0) {
          result = RPC_AWAIT_CODE_RESULT(body(ctx, runtime));
        }
        trade_order_slot_recovery_test::close_order_slot(ctx, area, slot_id);
        RPC_RETURN_CODE(result);
      });
  const auto result = runtime.wait(task, std::chrono::seconds{5});
  CASE_EXPECT_TRUE(result.task_exited);
  CASE_EXPECT_FALSE(result.hard_timed_out);
  CASE_EXPECT_EQ(0, result.result_code);
  CASE_EXPECT_EQ(0, runtime.stop());
}

atfw::trade::DTradeOrderTicketMeta make_order_meta(rpc::context& ctx, int32_t area, int64_t order_id) {
  atfw::trade::DTradeOrderTicketMeta meta;
  meta.set_trade_order_ticket_id(order_id);
  meta.set_slot_id(kOrderSlot);
  meta.mutable_trade_product_key()->set_area_code(area);
  meta.mutable_trade_product_key()->set_trade_market_id(kOrderMarket);
  meta.mutable_trade_product_key()->set_trade_product_id(kOrderProduct);
  meta.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_UNPROCESSED);
  const auto now = std::chrono::system_clock::to_time_t(ctx.logical_now());
  meta.mutable_ticket_publish_timestamp()->set_seconds(now);
  meta.mutable_valid_begin_timestamp()->set_seconds(now - 1);
  meta.mutable_valid_end_timestamp()->set_seconds(now + 3600);
  return meta;
}

atfw::trade::trade_order_ticket_key order_key(const atfw::trade::DTradeOrderTicketMeta& meta) {
  atfw::trade::trade_order_ticket_key key;
  key.set_area_code(meta.trade_product_key().area_code());
  key.set_slot_id(meta.slot_id());
  key.set_trade_order_ticket_id(meta.trade_order_ticket_id());
  key.set_order_type(meta.type_case());
  return key;
}

rpc::result_code_type seed_order(
    rpc::context& ctx, const atfw::trade::DTradeOrderTicketMeta& meta, int32_t item_type, int64_t item_count,
    const atfw::trade::trade_order_fetch_lock_data* fetch_lock = nullptr, int64_t item_guid = 0,
    const atfw::trade::DTradeOrderTicketLabel* label = nullptr,
    const google::protobuf::RepeatedPtrField<atfw::trade::DTradeIndexCustomTypeKey>* custom_indexes = nullptr) {
  rpc::shared_message<detail_table> record{ctx};
  const auto environment = logic_config::me()->get_deployment_environment_name();
  record->set_deployment_environment(environment.data(), environment.size());
  record->set_area_code(meta.trade_product_key().area_code());
  record->set_trade_order_tick_id(meta.trade_order_ticket_id());
  auto* immutable = record->mutable_order_detail_stable()->mutable_order_ticket_data_immutable();
  immutable->mutable_publisher()->set_zone_id(1);
  immutable->mutable_publisher()->set_user_id(kOrderPublisher);
  immutable->mutable_item_data()->mutable_item_basic()->set_type_id(item_type);
  immutable->mutable_item_data()->mutable_item_basic()->set_count(item_count);
  immutable->mutable_item_data()->mutable_item_basic()->set_guid(item_guid);
  if (label != nullptr) {
    *immutable->mutable_label() = *label;
  }
  if (custom_indexes != nullptr) {
    for (const auto& custom_index : *custom_indexes) {
      *immutable->add_custom_index_type() = custom_index;
    }
  }
  auto* detail = record->mutable_order_detail_unstable();
  *detail->mutable_order_ticket_data_mutable()->mutable_meta() = meta;
  if (fetch_lock != nullptr) {
    *detail->mutable_fetch_lock() = *fetch_lock;
  }
  uint64_t version = 0;
  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::replace(ctx, record, version)));
}

rpc::result_code_type publish_sale(rpc::context& ctx, const atfw::trade::DTradeOrderTicketMeta& meta) {
  auto result = RPC_AWAIT_CODE_RESULT(
      seed_order(ctx, meta, meta.trade_product_key().trade_product_id(), meta.sales_order().origin_item_count()));
  if (result < 0) RPC_RETURN_CODE(result);
  atfw::trade::SSTradeOrderPublishSalesOrderReq request;
  atfw::trade::SSTradeOrderPublishSalesOrderRsp response;
  *request.mutable_order() = meta;
  result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::publish_sales_order(ctx, logic_config::me()->get_local_server_id(),
                                                                       1, kOrderPublisher, request, response));
  RPC_RETURN_CODE(result < 0 ? result : response.result_code());
}

struct order_settlement_item {
  int64_t count;
  int64_t total_price;
  int64_t confirmation_id;
  int32_t currency_type = 1;
  int64_t currency_guid = 0;
};

atfw::trade::SSTradeOrderTransactionPrepareReq make_order_settlement_request(
    rpc::context& ctx, const atfw::trade::trade_order_ticket_key& key, const char* uuid, bool force_commit = false) {
  atfw::trade::SSTradeOrderTransactionPrepareReq request;
  *request.mutable_ticket_key() = key;
  auto* storage = request.mutable_transaction_request()->mutable_storage();
  storage->mutable_metadata()->set_transaction_uuid(uuid);
  storage->mutable_metadata()->set_status(atfw::distributed_system::EN_DISTRIBUTED_TRANSACTION_STATUS_PREPARED);
  const auto now = ctx.logical_now();
  *storage->mutable_metadata()->mutable_prepare_timepoint() = protobuf_from_system_clock(now);
  *storage->mutable_metadata()->mutable_expire_timepoint() = protobuf_from_system_clock(now + std::chrono::minutes{5});
  storage->mutable_configure()->set_force_commit(force_commit);
  storage->mutable_configure()->set_resolve_max_times(3);
  storage->mutable_configure()->mutable_resolve_retry_interval()->set_seconds(60);
  return request;
}

rpc::result_code_type prepare_order_settlement(rpc::context& ctx, const atfw::trade::DTradeOrderTicketMeta& order,
                                               const char* uuid, uint64_t lock_owner, const char* lock_name,
                                               gsl::span<const order_settlement_item> items,
                                               bool force_commit = false) {
  auto request = make_order_settlement_request(ctx, order_key(order), uuid, force_commit);
  auto* storage = request.mutable_transaction_request()->mutable_storage();

  atfw::trade::trade_order_transaction_data settlement;
  settlement.set_lock_by_server_id(lock_owner);
  settlement.set_lock_by_server_name(lock_name);
  *settlement.mutable_lock_timeout() = storage->metadata().expire_timepoint();
  for (const auto& item : items) {
    auto* event = settlement.add_event_data();
    *event->mutable_create_timepoint() = storage->metadata().prepare_timepoint();
    auto* confirmation = event->mutable_confirmation();
    confirmation->set_confirmation_key(item.confirmation_id);
    confirmation->set_confirmation_type(atfw::trade::EN_TRADE_CONFIRMATION_TYPE_MATCHMAKING);
    *confirmation->mutable_confirm_timepoint() = event->create_timepoint();
    confirmation->mutable_sales_item_data()->mutable_item_basic()->set_type_id(
        order.trade_product_key().trade_product_id());
    confirmation->mutable_sales_item_data()->mutable_item_basic()->set_count(item.count);
    confirmation->mutable_purchase_item_data()->mutable_item_basic()->set_type_id(item.currency_type);
    confirmation->mutable_purchase_item_data()->mutable_item_basic()->set_count(item.total_price);
    confirmation->mutable_purchase_item_data()->mutable_item_basic()->set_guid(item.currency_guid);
  }
  if (!storage->mutable_participator_data()->PackFrom(settlement)) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PACK);
  }
  atfw::trade::SSTradeOrderTransactionPrepareRsp response;
  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(
      rpc::trade_order::transaction_prepare(ctx, logic_config::me()->get_local_server_id(), request, response)));
}

rpc::result_code_type prepare_order_settlement(rpc::context& ctx, const atfw::trade::DTradeOrderTicketMeta& order,
                                               const char* uuid, uint64_t lock_owner, const char* lock_name,
                                               int64_t count, int64_t total_price, int64_t confirmation_id) {
  const order_settlement_item item{count, total_price, confirmation_id};
  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, order, uuid, lock_owner, lock_name, {&item, 1})));
}

rpc::result_code_type prepare_sale_settlement(rpc::context& ctx, const atfw::trade::DTradeOrderTicketMeta& sale,
                                              const char* uuid, uint64_t lock_owner, const char* lock_name,
                                              int64_t count, int64_t confirmation_id) {
  return prepare_order_settlement(ctx, sale, uuid, lock_owner, lock_name, count,
                                  count * sale.sales_order().unit_price(), confirmation_id);
}

atfw::trade::DTradeOrderTicketMeta make_sale(rpc::context& ctx, int32_t area, int64_t order_id, int64_t price) {
  auto meta = make_order_meta(ctx, area, order_id);
  auto* sale = meta.mutable_sales_order();
  sale->set_unit_price(price);
  sale->set_unit_count(1);
  sale->set_left_item_count(5);
  sale->set_origin_item_count(5);
  sale->mutable_user_key()->set_zone_id(1);
  sale->mutable_user_key()->set_user_id(kOrderPublisher);
  return meta;
}

atfw::atapp::etcd_discovery_node::ptr_t add_local_order_node(atfw::testing::runtime& runtime) {
  atfw::testing::mock_node node;
  node.set_id(logic_config::me()->get_local_server_id())
      .set_name(logic_config::me()->get_local_server_name())
      .set_type_id(PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber)
      .set_type_name("tradesvr-order")
      .add_label("hpa_scaling_ready", "1");
  return runtime.discovery().add_node(node);
}

rpc::result_code_type persist_standard_price(rpc::context& ctx, const atfw::trade::DTradeStandardPriceKey& key,
                                             int64_t cycle, int64_t price, int64_t version) {
  using table = PROJECT_NAMESPACE_ID::table_trade_product_price_pool;
  rpc::shared_message<table> record{ctx};
  const auto environment = logic_config::me()->get_deployment_environment_name();
  record->set_deployment_environment(environment.data(), environment.size());
  record->set_area_code(key.area_code());
  record->set_pool_id(key.price_pool_id());
  record->set_product_id(key.trade_product_id());
  record->set_timestamp(cycle);
  auto* blob = record->mutable_product_metric_blob_data();
  *blob->mutable_price_key() = key;
  auto* summary = blob->mutable_product_standard_price_summary();
  summary->set_version(version);
  auto* total = summary->mutable_total_standard_price();
  total->mutable_timestamp()->set_seconds(cycle);
  total->set_standard_price(price);
  total->set_total_count(3);
  total->set_total_price(price * 3);
  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_product_price_pool::add(ctx, std::move(record))));
}

template <int32_t ProductSyncBatchLimit = 0, int32_t ViewLimit = 0>
void configure_standard_price_retention(atfw::testing::runtime& runtime) {
  logic_config::me()->set_server_instance_config_loader(
      [](atfw::atapp::app&, logic_config&, logic_config::server_instance_config_ptr& config) {
        auto settings = atfw::component::memory::stl::make_strong_rc<atfw::trade::config::tradesvr_order_cfg>();
        settings->set_global_standard_price_calculate_cycle_start_time_point(1692979200);
        settings->set_max_slot_cache_product_standard_price_info_records(10);
        settings->set_index_view_cache_max_order_count(ViewLimit);
        if (ProductSyncBatchLimit > 0) {
          settings->set_max_product_distribution_order_unit_limit(ProductSyncBatchLimit);
        }
        config = atfw::util::memory::static_pointer_cast<google::protobuf::Message>(settings);
      });
  logic_config::me()->reload(*runtime.get_app());
}

template <class Message>
std::vector<Message> outbound_streams(const atfw::testing::raw_transport& transport, size_t begin, uint64_t target,
                                      gsl::string_view rpc_name) {
  std::vector<Message> messages;
  for (size_t i = begin; i < transport.outbound_count(); ++i) {
    const auto* record = transport.outbound_at(i);
    if (record == nullptr || record->target_node_id != target) continue;
    atfw::SSMsg envelope;
    const bool decoded = envelope.ParseFromArray(record->payload.data(), static_cast<int>(record->payload.size()));
    CASE_EXPECT_TRUE(decoded);
    if (!decoded || !envelope.head().has_rpc_stream() || envelope.head().rpc_stream().rpc_name() != rpc_name) continue;
    messages.emplace_back();
    CASE_EXPECT_TRUE(messages.back().ParseFromString(envelope.body_bin()));
  }
  return messages;
}
}  // namespace

CASE_TEST(trade_order, publish_sale_and_cancel_updates_fetch_and_detail) {
  constexpr int32_t area = 8;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
        const auto server = logic_config::me()->get_local_server_id();
        const auto cheaper = make_sale(ctx, area, 701, 80);
        const auto dearer = make_sale(ctx, area, 702, 96);
        for (const auto* sale : {&dearer, &cheaper}) {
          auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, *sale));
          if (result < 0) RPC_RETURN_CODE(result);
        }

        atfw::trade::SSTradeOrderFetchSalesOrderReq fetch;
        *fetch.mutable_product_key() = cheaper.trade_product_key();
        fetch.add_slot_ids(kOrderSlot);
        fetch.mutable_price_id_bound_info()->set_count(1);
        atfw::trade::SSTradeOrderFetchSalesOrderRsp page;
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_sales_order(ctx, server, fetch, page)));
        CASE_EXPECT_EQ(0, page.result_code());
        CASE_EXPECT_EQ(1, page.orders_size());
        CASE_EXPECT_TRUE(page.has_more_data());
        if (page.orders_size() == 1) {
          CASE_EXPECT_EQ(701, page.orders(0).trade_order_ticket_id());
          CASE_EXPECT_EQ(80, page.orders(0).sales_order().unit_price());
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING, page.orders(0).ticket_state());
        }

        atfw::trade::SSTradeOrderCancelOrderReq cancel;
        atfw::trade::SSTradeOrderCancelOrderRsp cancelled;
        *cancel.mutable_ticket_key() = order_key(cheaper);
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(
                              rpc::trade_order::cancel_order(ctx, server, 1, kOrderPublisher, cancel, cancelled)));
        CASE_EXPECT_EQ(0, cancelled.result_code());
        page.Clear();
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_sales_order(ctx, server, fetch, page)));
        CASE_EXPECT_EQ(0, page.result_code());
        CASE_EXPECT_FALSE(page.has_more_data());
        CASE_EXPECT_EQ(1, page.orders_size());
        if (page.orders_size() == 1) CASE_EXPECT_EQ(702, page.orders(0).trade_order_ticket_id());

        atfw::trade::SSTradeOrderGetOrderReq get;
        *get.add_ticket_key() = cancel.ticket_key();
        *get.add_ticket_key() = cancel.ticket_key();
        get.mutable_ticket_key(1)->set_trade_order_ticket_id(799);
        *get.add_ticket_key() = order_key(dearer);
        atfw::trade::SSTradeOrderGetOrderRsp details;
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_NOT_FOUND,
                       RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details)));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_NOT_FOUND, details.result_code());
        CASE_EXPECT_EQ(1, details.not_found_ticket_key_size());
        if (details.not_found_ticket_key_size() == 1) {
          CASE_EXPECT_EQ(799, details.not_found_ticket_key(0).trade_order_ticket_id());
        }
        CASE_EXPECT_EQ(2, details.order_detail_size());
        if (details.order_detail_size() == 2) {
          CASE_EXPECT_EQ(701, details.order_detail(0).meta().trade_order_ticket_id());
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL,
                         details.order_detail(0).meta().ticket_state());
          CASE_EXPECT_EQ(702, details.order_detail(1).meta().trade_order_ticket_id());
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING,
                         details.order_detail(1).meta().ticket_state());
        }
        RPC_RETURN_CODE(0);
      });
}

namespace {
void check_sale_publish_after_write_timeout(bool first_write_commits) {
  constexpr int32_t area = 8;
  constexpr auto sales = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  run_order_case(
      area, sales, [first_write_commits](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        using operation = atfw::testing::mock_db::op_type;
        const auto sale = make_sale(ctx, area, 9201, 80);
        const auto server = logic_config::me()->get_local_server_id();
        const auto environment = logic_config::me()->get_deployment_environment_name();
        auto result =
            RPC_AWAIT_CODE_RESULT(seed_order(ctx, sale, kOrderProduct, sale.sales_order().origin_item_count()));
        if (result < 0) RPC_RETURN_CODE(result);
        uint64_t version = 0;
        detail_table committed;
        result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
            ctx, environment, area, sale.trade_order_ticket_id(), committed, version));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_UNPROCESSED,
                       committed.order_detail_unstable().order_ticket_data_mutable().meta().ticket_state());

        const auto initial_version = version;
        int writes = 0;
        auto lose_reply = runtime.db().mock_table("table_trade_order_ticket_detail");
        lose_reply.on(operation::kv_partly_set, [&](atfw::testing::db_table_context& call) {
          const auto* written = dynamic_cast<const detail_table*>(call.input_table);
          if (++writes != 1 || written == nullptr) return false;
          if (first_write_commits) {
            *committed.mutable_order_detail_unstable() = written->order_detail_unstable();
            runtime.db().set_raw_kv(call.key, committed.GetTypeName(), committed.SerializeAsString(),
                                    initial_version + 1);
          }
          call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
          return true;
        });
        atfw::trade::SSTradeOrderPublishSalesOrderReq publish;
        *publish.mutable_order() = sale;
        atfw::trade::SSTradeOrderPublishSalesOrderRsp published;
        result = RPC_AWAIT_CODE_RESULT(
            rpc::trade_order::publish_sales_order(ctx, server, 1, kOrderPublisher, publish, published));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(0, published.result_code());
        CASE_EXPECT_EQ(1, writes);
        lose_reply.reset();

        const auto key = order_key(sale);
        if (!first_write_commits) {
          result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
              ctx, environment, area, sale.trade_order_ticket_id(), committed, version));
          if (result < 0) RPC_RETURN_CODE(result);
          CASE_EXPECT_EQ(initial_version, version);
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_UNPROCESSED,
                         committed.order_detail_unstable().order_ticket_data_mutable().meta().ticket_state());

          order_ticket::ptr_type ticket;
          result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
          if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
          CASE_EXPECT_TRUE(ticket->is_db_dirty());
          const auto now = std::chrono::system_clock::to_time_t(ctx.logical_now());
          const auto retry_at = ticket->get_stored_slot_timer().first;
          CASE_EXPECT_EQ(ticket->get_db_operation_protect_timepoint().first, retry_at);
          CASE_EXPECT_GT(retry_at, now);
          if (retry_at <= now) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT);
          using clock = atfw::util::time::time_utility;
          const auto offset = clock::get_global_now_offset();
          auto restore_time = gsl::finally([offset] { clock::set_global_now_offset(offset); });
          clock::set_global_now_offset(offset + std::chrono::seconds{retry_at - now});
          trade_order_slot_recovery_test::run_due_order_timers(ctx, key);
          CASE_EXPECT_FALSE(ticket->is_db_dirty());
        }

        result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
            ctx, environment, area, sale.trade_order_ticket_id(), committed, version));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(initial_version + 1, version);
        CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING,
                       committed.order_detail_unstable().order_ticket_data_mutable().meta().ticket_state());
        trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
        result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, sales));
        if (result < 0) RPC_RETURN_CODE(result);
        published.Clear();
        result = RPC_AWAIT_CODE_RESULT(
            rpc::trade_order::publish_sales_order(ctx, server, 1, kOrderPublisher, publish, published));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(0, published.result_code());

        atfw::trade::SSTradeOrderFetchSalesOrderReq fetch;
        *fetch.mutable_product_key() = sale.trade_product_key();
        fetch.add_slot_ids(kOrderSlot);
        fetch.mutable_price_id_bound_info()->set_count(1);
        atfw::trade::SSTradeOrderFetchSalesOrderRsp page;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_sales_order(ctx, server, fetch, page));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(0, page.result_code());
        CASE_EXPECT_FALSE(page.has_more_data());
        CASE_EXPECT_EQ(1, page.orders_size());
        if (page.orders_size() == 1)
          CASE_EXPECT_EQ(sale.trade_order_ticket_id(), page.orders(0).trade_order_ticket_id());

        detail_table stored;
        result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
            ctx, environment, area, sale.trade_order_ticket_id(), stored, version));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(initial_version + 1, version);
        const auto& events = stored.order_detail_unstable().event_logs();
        CASE_EXPECT_EQ(1, events.size());
        if (events.size() == 1) {
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING, events.Get(0).state().state());
        }
        RPC_RETURN_CODE(0);
      });
}
}  // namespace

CASE_TEST(trade_order, replayed_publish_after_committed_write_loses_reply_keeps_one_activation) {
  check_sale_publish_after_write_timeout(true);
}

CASE_TEST(trade_order, publish_retries_uncommitted_activation_on_timer) {
  check_sale_publish_after_write_timeout(false);
}

CASE_TEST(trade_order, replayed_publish_keeps_cancelled_sale_after_slot_reload) {
  constexpr int32_t area = 58;
  constexpr auto order_type = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  run_order_case(area, order_type, [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
    constexpr int64_t confirmation_id = 9751;
    const auto server = logic_config::me()->get_local_server_id();
    const auto environment = logic_config::me()->get_deployment_environment_name();
    const auto sale = make_sale(ctx, area, 5601, 80);
    const auto key = order_key(sale);
    auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
    if (result < 0) RPC_RETURN_CODE(result);
    result = RPC_AWAIT_CODE_RESULT(
        prepare_sale_settlement(ctx, sale, "sale-before-cancel", 0x14001, "match-worker-a", 2, confirmation_id));
    if (result < 0) RPC_RETURN_CODE(result);
    atfw::trade::SSTradeOrderTransactionCommitReq commit;
    *commit.mutable_ticket_key() = key;
    commit.mutable_transaction_request()->set_transaction_uuid("sale-before-cancel");
    atfw::trade::SSTradeOrderTransactionCommitRsp committed;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_commit(ctx, server, commit, committed));
    if (result < 0) RPC_RETURN_CODE(result);

    atfw::trade::SSTradeOrderCancelOrderReq cancel;
    *cancel.mutable_ticket_key() = key;
    atfw::trade::SSTradeOrderCancelOrderRsp cancelled;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::cancel_order(ctx, server, 1, kOrderPublisher, cancel, cancelled));
    if (result < 0 || cancelled.result_code() < 0) RPC_RETURN_CODE(result < 0 ? result : cancelled.result_code());
    order_ticket::ptr_type ticket;
    result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
    if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    if (ticket->is_db_dirty()) {
      result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
      if (result < 0) RPC_RETURN_CODE(result);
    }
    auto retired = atfw::util::memory::weak_rc_ptr<order_ticket>{ticket};
    ticket.reset();
    detail_table stored;
    uint64_t cancelled_version = 0;
    result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
        ctx, environment, area, sale.trade_order_ticket_id(), stored, cancelled_version));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL,
                   stored.order_detail_unstable().order_ticket_data_mutable().meta().ticket_state());

    trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
    CASE_EXPECT_TRUE(retired.expired());
    result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, order_type));
    if (result < 0) RPC_RETURN_CODE(result);
    atfw::trade::SSTradeOrderPublishSalesOrderReq replay;
    *replay.mutable_order() = sale;
    atfw::trade::SSTradeOrderPublishSalesOrderRsp published;
    result = RPC_AWAIT_CODE_RESULT(
        rpc::trade_order::publish_sales_order(ctx, server, 1, kOrderPublisher, replay, published));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(0, published.result_code());

    atfw::trade::SSTradeOrderGetOrderReq get;
    *get.add_ticket_key() = key;
    atfw::trade::SSTradeOrderGetOrderRsp details;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(1, details.order_detail_size());
    if (details.order_detail_size() == 1) {
      const auto& detail = details.order_detail(0);
      CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL, detail.meta().ticket_state());
      CASE_EXPECT_EQ(3, detail.meta().sales_order().left_item_count());
      CASE_EXPECT_EQ(1U, detail.confirmation().size());
      CASE_EXPECT_EQ(1U, detail.confirmation().count(confirmation_id));
    }
    atfw::trade::SSTradeOrderFetchSalesOrderReq fetch;
    *fetch.mutable_product_key() = sale.trade_product_key();
    fetch.add_slot_ids(kOrderSlot);
    fetch.mutable_price_id_bound_info()->set_count(1);
    atfw::trade::SSTradeOrderFetchSalesOrderRsp page;
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_sales_order(ctx, server, fetch, page)));
    CASE_EXPECT_EQ(0, page.result_code());
    CASE_EXPECT_TRUE(page.orders().empty());
    uint64_t version = 0;
    result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
        ctx, environment, area, sale.trade_order_ticket_id(), stored, version));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(cancelled_version, version);
    RPC_RETURN_CODE(0);
  });
}

CASE_TEST(trade_order, detail_read_timeout_keeps_batch_usable_and_allows_reload) {
  constexpr int32_t area = 32;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        constexpr int64_t unavailable_id = 3101;
        constexpr int64_t available_id = 3102;
        const auto server = logic_config::me()->get_local_server_id();
        auto unavailable = make_sale(ctx, area, unavailable_id, 80);
        auto available = make_sale(ctx, area, available_id, 96);
        unavailable.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
        auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, unavailable, kOrderProduct, 5));
        if (result < 0) RPC_RETURN_CODE(result);
        result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, available));
        if (result < 0) RPC_RETURN_CODE(result);

        auto missing = order_key(unavailable);
        missing.set_trade_order_ticket_id(3103);
        atfw::trade::SSTradeOrderGetOrderReq get_missing;
        *get_missing.add_ticket_key() = missing;
        atfw::trade::SSTradeOrderGetOrderRsp missing_response;
        constexpr int32_t not_found = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_NOT_FOUND;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get_missing, missing_response));
        CASE_EXPECT_EQ(not_found, result);

        auto timeout = runtime.db().mock_table("table_trade_order_ticket_detail");
        timeout.on(atfw::testing::mock_db::op_type::kv_get_all, [](atfw::testing::db_table_context& call) {
          call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
          return true;
        });
        atfw::trade::SSTradeOrderGetOrderReq get;
        *get.add_ticket_key() = order_key(unavailable);
        *get.add_ticket_key() = order_key(available);
        atfw::trade::SSTradeOrderGetOrderRsp details;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT, result);
        CASE_EXPECT_EQ(result, details.result_code());
        CASE_EXPECT_TRUE(details.not_found_ticket_key().empty());
        CASE_EXPECT_EQ(1, details.order_detail_size());
        if (details.order_detail_size() == 1) {
          CASE_EXPECT_EQ(available_id, details.order_detail(0).meta().trade_order_ticket_id());
        }

        auto mixed = get;
        *mixed.add_ticket_key() = missing;
        for (int32_t expected : {not_found, int32_t{PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT}}) {
          atfw::trade::SSTradeOrderGetOrderRsp response;
          result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, mixed, response));
          CASE_EXPECT_EQ(expected, result);
          CASE_EXPECT_EQ(expected, response.result_code());
          CASE_EXPECT_EQ(1, response.order_detail_size());
          if (response.order_detail_size() == 1) {
            CASE_EXPECT_EQ(available_id, response.order_detail(0).meta().trade_order_ticket_id());
          }
          CASE_EXPECT_EQ(1, response.not_found_ticket_key_size());
          if (response.not_found_ticket_key_size() == 1) {
            CASE_EXPECT_EQ(missing.trade_order_ticket_id(), response.not_found_ticket_key(0).trade_order_ticket_id());
          }
          mixed.mutable_ticket_key()->SwapElements(0, 2);
        }
        timeout.reset();

        details.Clear();
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_TRUE(details.not_found_ticket_key().empty());
        CASE_EXPECT_EQ(2, details.order_detail_size());
        if (details.order_detail_size() == 2) {
          CASE_EXPECT_EQ(unavailable_id, details.order_detail(0).meta().trade_order_ticket_id());
          CASE_EXPECT_EQ(80, details.order_detail(0).meta().sales_order().unit_price());
          CASE_EXPECT_EQ(available_id, details.order_detail(1).meta().trade_order_ticket_id());
        }

        atfw::trade::SSTradeOrderFetchSalesOrderReq fetch;
        *fetch.mutable_product_key() = unavailable.trade_product_key();
        fetch.add_slot_ids(kOrderSlot);
        fetch.mutable_price_id_bound_info()->set_count(3);
        atfw::trade::SSTradeOrderFetchSalesOrderRsp page;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_sales_order(ctx, server, fetch, page));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(0, page.result_code());
        CASE_EXPECT_FALSE(page.has_more_data());
        CASE_EXPECT_EQ(2, page.orders_size());
        if (page.orders_size() == 2) {
          CASE_EXPECT_EQ(unavailable_id, page.orders(0).trade_order_ticket_id());
          CASE_EXPECT_EQ(available_id, page.orders(1).trade_order_ticket_id());
        }
        RPC_RETURN_CODE(0);
      });
}

CASE_TEST(trade_order, owner_heartbeat_keeps_batch_usable_after_detail_timeout) {
  using notification = PROJECT_NAMESPACE_ID::SSTradeOrderTicketEventSync;
  constexpr int32_t area = 32;
  constexpr int64_t timed_out_id = 3103;
  constexpr int64_t missing_id = 3104;
  constexpr int64_t ahead_id = 3105;
  constexpr int64_t healthy_id = 3106;
  constexpr auto order_type = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  atfw::testing::runtime runtime;
  if (!start_order_runtime(runtime)) return;
  auto cleanup = gsl::finally([&] {
    auto ctx = rpc::context::create_without_task();
    trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
    CASE_EXPECT_EQ(0, runtime.stop());
  });
  atfw::testing::mock_node lobby;
  lobby.set_id(0x130069).set_name("order-heartbeat-batch-lobby").set_type_name("lobbysvr").set_zone_id(1);
  const auto sender = runtime.discovery().add_node(lobby);
  CASE_EXPECT_TRUE(!!sender);
  if (!sender) return;

  atfw::trade::SSTradeUpdateOrderHeartbeatReq request;
  auto setup = runtime.run_task(
      "prepare_mixed_order_heartbeat", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        auto result =
            RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, order_type));
        if (result < 0) RPC_RETURN_CODE(result);
        for (const auto id : {timed_out_id, missing_id, ahead_id, healthy_id}) {
          auto order = make_sale(ctx, area, id, 80);
          auto* heartbeat = request.add_heartbeat_data();
          *heartbeat->mutable_ticket_key() = order_key(order);
          if (id == missing_id) continue;
          if (id == timed_out_id) {
            order.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
            result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, order, kOrderProduct, 5));
          } else {
            result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, order));
          }
          if (result < 0) RPC_RETURN_CODE(result);
          if (id == ahead_id) heartbeat->set_event_id(std::numeric_limits<int64_t>::max());
        }
        RPC_RETURN_CODE(0);
      });
  const auto seeded = runtime.wait(setup, std::chrono::seconds{5});
  CASE_EXPECT_TRUE(seeded.task_exited);
  CASE_EXPECT_EQ(0, seeded.result_code);
  if (!seeded.task_exited || seeded.result_code < 0) return;

  int reads = 0;
  auto timeout = runtime.db().mock_table("table_trade_order_ticket_detail");
  timeout.on(atfw::testing::mock_db::op_type::kv_get_all, [&](atfw::testing::db_table_context& call) {
    if (++reads != 1) return false;
    call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
    return true;
  });
  atfw::trade::SSTradeUpdateOrderHeartbeatRsp response;
  std::vector<notification> pushes;
  const auto received = send_heartbeat(runtime, sender, kOrderPublisher, request, response, pushes);
  CASE_EXPECT_TRUE(received);
  if (!received) return;
  timeout.reset();
  CASE_EXPECT_EQ(2, reads);
  CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT, response.result_code());
  CASE_EXPECT_EQ(1, response.not_found_ticket_key_size());
  if (response.not_found_ticket_key_size() == 1) {
    CASE_EXPECT_EQ(missing_id, response.not_found_ticket_key(0).trade_order_ticket_id());
  }
  CASE_EXPECT_EQ(1, response.event_id_error_ticket_key_size());
  if (response.event_id_error_ticket_key_size() == 1) {
    CASE_EXPECT_EQ(ahead_id, response.event_id_error_ticket_key(0).trade_order_ticket_id());
  }
  const auto expect_snapshot = [&](int64_t order_id) {
    CASE_EXPECT_EQ(1U, pushes.size());
    if (pushes.size() != 1) return int64_t{0};
    const auto& push = pushes.front();
    CASE_EXPECT_EQ(1, push.user_keys_size());
    if (push.user_keys_size() == 1) CASE_EXPECT_EQ(kOrderPublisher, push.user_keys(0).user_id());
    CASE_EXPECT_EQ(order_id, push.data().ticket_key().trade_order_ticket_id());
    CASE_EXPECT_TRUE(push.data().has_snapshot());
    CASE_EXPECT_EQ(0, push.data().event_data_size());
    CASE_EXPECT_EQ(order_id, push.data().snapshot().meta().trade_order_ticket_id());
    return push.data().snapshot().meta().event_id();
  };
  const auto healthy_event = expect_snapshot(healthy_id);
  CASE_EXPECT_GT(healthy_event, 0);

  atfw::trade::SSTradeUpdateOrderHeartbeatReq retry;
  *retry.add_heartbeat_data() = request.heartbeat_data(0);
  *retry.add_heartbeat_data() = request.heartbeat_data(3);
  retry.mutable_heartbeat_data(1)->set_event_id(healthy_event);
  CASE_EXPECT_TRUE(send_heartbeat(runtime, sender, kOrderPublisher, retry, response, pushes));
  CASE_EXPECT_EQ(0, response.result_code());
  CASE_EXPECT_TRUE(response.not_found_ticket_key().empty());
  CASE_EXPECT_TRUE(response.event_id_error_ticket_key().empty());
  CASE_EXPECT_GT(expect_snapshot(timed_out_id), 0);
}

CASE_TEST(trade_order, detail_load_task_start_failure_releases_ticket_and_allows_reload) {
  constexpr int32_t area = 72;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        using operation = atfw::testing::mock_db::op_type;
        constexpr int64_t order_id = 7201;
        constexpr int64_t unit_price = 80;
        const auto server = logic_config::me()->get_local_server_id();
        auto sale = make_sale(ctx, area, order_id, unit_price);
        sale.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
        auto result =
            RPC_AWAIT_CODE_RESULT(seed_order(ctx, sale, kOrderProduct, sale.sales_order().origin_item_count()));
        if (result < 0) RPC_RETURN_CODE(result);

        auto reject_load =
            rpc::unit_test::mock_async_invoke([](gsl::string_view name, std::chrono::system_clock::duration&) -> int {
              return name == "order_ticket.make_writeable" ? PROJECT_NAMESPACE_ID::err::EN_SYS_BUSY : 0;
            });
        CASE_EXPECT_TRUE(!!reject_load);
        atfw::trade::SSTradeOrderGetOrderReq get;
        const auto key = order_key(sale);
        *get.add_ticket_key() = key;
        atfw::trade::SSTradeOrderGetOrderRsp detail;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, detail));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_BUSY, result);
        CASE_EXPECT_EQ(result, detail.result_code());
        CASE_EXPECT_TRUE(detail.order_detail().empty());
        CASE_EXPECT_TRUE(detail.not_found_ticket_key().empty());
        CASE_EXPECT_EQ(0U, runtime.db().calls("table_trade_order_ticket_detail", operation::kv_get_all));
        if (result != PROJECT_NAMESPACE_ID::err::EN_SYS_BUSY) RPC_RETURN_CODE(result);
        reject_load.reset();

        const auto retired = trade_order_slot_recovery_test::collect_order_at_recycle_deadline(ctx, key);
        trade_order_slot_recovery_test::flush_slot_transfers(ctx);
        CASE_EXPECT_TRUE(retired.expired());

        detail.Clear();
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, detail));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(0, detail.result_code());
        CASE_EXPECT_EQ(1, detail.order_detail_size());
        if (detail.order_detail_size() == 1) {
          const auto& recovered = detail.order_detail(0).meta();
          CASE_EXPECT_EQ(order_id, recovered.trade_order_ticket_id());
          CASE_EXPECT_EQ(unit_price, recovered.sales_order().unit_price());
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING, recovered.ticket_state());
        }
        CASE_EXPECT_EQ(1U, runtime.db().calls("table_trade_order_ticket_detail", operation::kv_get_all));
        RPC_RETURN_CODE(0);
      });
}

CASE_TEST(trade_order, concurrent_detail_loads_share_one_writable_order) {
  constexpr int32_t area = 41;
  constexpr int64_t order_id = 4001;
  constexpr auto order_type = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  atfw::testing::runtime runtime;
  if (!start_order_runtime(runtime)) return;

  atfw::trade::trade_order_ticket_key key;
  detail_table stored;
  uint64_t version = 0;
  int reads = 0;
  order_detail_read_gate pending_read;
  order_ticket::ptr_type first_order, second_order;
  bool second_started = false;
  bool second_finished = false;
  auto cleanup = gsl::finally([&] {
    auto ctx = rpc::context::create_without_task();
    trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
    CASE_EXPECT_EQ(0, runtime.stop());
  });
  auto setup = runtime.run_task(
      "seed_concurrent_detail_load", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        auto result =
            RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, order_type));
        if (result < 0) RPC_RETURN_CODE(result);
        auto sale = make_sale(ctx, area, order_id, 119);
        sale.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
        key = order_key(sale);
        result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, sale, kOrderProduct, sale.sales_order().origin_item_count()));
        if (result < 0) RPC_RETURN_CODE(result);
        RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
            ctx, logic_config::me()->get_deployment_environment_name(), area, order_id, stored, version)));
      });
  const auto seeded = runtime.wait(setup, std::chrono::seconds{5});
  CASE_EXPECT_TRUE(seeded.task_exited);
  CASE_EXPECT_EQ(0, seeded.result_code);
  if (!seeded.task_exited || seeded.result_code < 0) return;

  auto rule = rpc::db::table_trade_order_ticket_detail::mock::get_all(
      [&](rpc::context& ctx, const detail_table& input, detail_table& output,
          rpc::unit_test::db_mock_meta& metadata) -> rpc::result_code_type {
        CASE_EXPECT_EQ(order_id, input.trade_order_tick_id());
        if (++reads == 1) {
          const auto result = RPC_AWAIT_CODE_RESULT(pending_read.hold(ctx));
          if (result < 0) RPC_RETURN_CODE(result);
        }
        output = stored;
        metadata.version = version;
        RPC_RETURN_CODE(0);
      });
  CASE_EXPECT_TRUE(!!rule);

  auto first = runtime.run_task("first_detail_reader", std::chrono::seconds{3}, [&](rpc::context& ctx) {
    return global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, first_order);
  });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
  while (!pending_read.entered() && std::chrono::steady_clock::now() < deadline && runtime.pump_once() >= 0) {
  }
  CASE_EXPECT_TRUE(pending_read.entered());
  if (!pending_read.entered()) return;

  auto second = runtime.run_task(
      "second_detail_reader", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        second_started = true;
        const auto result =
            RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, second_order));
        second_finished = true;
        RPC_RETURN_CODE(result);
      });
  while (!second_started && std::chrono::steady_clock::now() < deadline && runtime.pump_once() >= 0) {
  }
  CASE_EXPECT_TRUE(second_started);
  CASE_EXPECT_FALSE(second_finished);
  CASE_EXPECT_EQ(1, reads);

  CASE_EXPECT_EQ(0, pending_read.release());
  const auto first_result = runtime.wait(first, std::chrono::seconds{5});
  const auto second_result = runtime.wait(second, std::chrono::seconds{5});
  CASE_EXPECT_TRUE(first_result.task_exited && second_result.task_exited);
  CASE_EXPECT_EQ(0, first_result.result_code);
  CASE_EXPECT_EQ(0, second_result.result_code);
  CASE_EXPECT_EQ(1, reads);
  CASE_EXPECT_TRUE(first_order && first_order == second_order);
  if (first_order) {
    CASE_EXPECT_TRUE(first_order->is_writeable());
    CASE_EXPECT_EQ(119, first_order->get_current_price());
  }
}

CASE_TEST(trade_order, cold_order_lookup_recovers_correct_type_after_mismatch) {
  constexpr int32_t area = 40;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        const auto server = logic_config::me()->get_local_server_id();
        auto result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(
            ctx, area, kOrderSlot, atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder));
        if (result < 0) RPC_RETURN_CODE(result);
        constexpr int64_t id = 3901;
        auto sale = make_sale(ctx, area, id, 119);
        sale.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
        result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, sale, kOrderProduct, sale.sales_order().origin_item_count()));
        if (result < 0) RPC_RETURN_CODE(result);

        atfw::trade::SSTradeOrderGetOrderReq get;
        auto* wrong = get.add_ticket_key();
        *wrong = order_key(sale);
        wrong->set_order_type(atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder);
        *get.add_ticket_key() = order_key(sale);
        atfw::trade::SSTradeOrderGetOrderRsp response;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, response));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_NOT_FOUND, result);
        CASE_EXPECT_EQ(1, response.not_found_ticket_key_size());
        if (response.not_found_ticket_key_size() == 1) {
          CASE_EXPECT_EQ(atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder,
                         response.not_found_ticket_key(0).order_type());
        }
        CASE_EXPECT_EQ(1, response.order_detail_size());
        if (response.order_detail_size() == 1) {
          CASE_EXPECT_EQ(id, response.order_detail(0).meta().trade_order_ticket_id());
          CASE_EXPECT_EQ(119, response.order_detail(0).meta().sales_order().unit_price());
        }
        using operation = atfw::testing::mock_db::op_type;
        const auto reads = runtime.db().calls("table_trade_order_ticket_detail", operation::kv_get_all);
        CASE_EXPECT_EQ(2U, reads);
        get.mutable_ticket_key()->RemoveLast();
        response.Clear();
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, response));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_NOT_FOUND, result);
        CASE_EXPECT_TRUE(response.order_detail().empty());
        CASE_EXPECT_EQ(1, response.not_found_ticket_key_size());
        CASE_EXPECT_EQ(reads, runtime.db().calls("table_trade_order_ticket_detail", operation::kv_get_all));

        constexpr int64_t timed_out_id = 3902;
        sale.set_trade_order_ticket_id(timed_out_id);
        result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, sale, kOrderProduct, sale.sales_order().origin_item_count()));
        if (result < 0) RPC_RETURN_CODE(result);
        auto timeout = runtime.db().mock_table("table_trade_order_ticket_detail");
        timeout.on(operation::kv_get_all, [](atfw::testing::db_table_context& call) {
          call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
          return true;
        });
        get.mutable_ticket_key(0)->set_trade_order_ticket_id(timed_out_id);
        response.Clear();
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, response));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT, result);
        CASE_EXPECT_TRUE(response.not_found_ticket_key().empty());
        timeout.reset();

        *get.mutable_ticket_key(0) = order_key(sale);
        response.Clear();
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, response));
        CASE_EXPECT_EQ(0, result);
        CASE_EXPECT_EQ(1, response.order_detail_size());
        if (response.order_detail_size() == 1) {
          CASE_EXPECT_EQ(timed_out_id, response.order_detail(0).meta().trade_order_ticket_id());
        }

        constexpr int64_t read_first_id = 3903;
        sale.set_trade_order_ticket_id(read_first_id);
        result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, sale, kOrderProduct, sale.sales_order().origin_item_count()));
        if (result < 0) RPC_RETURN_CODE(result);
        *get.mutable_ticket_key(0) = order_key(sale);
        order_ticket::ptr_type readable_ticket;
        result = RPC_AWAIT_CODE_RESULT(
            global_order_manager::me()->mutable_readable_order_ticket(ctx, get.ticket_key(0), readable_ticket));
        if (result < 0) RPC_RETURN_CODE(result);

        response.Clear();
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, response));
        CASE_EXPECT_EQ(0, result);
        CASE_EXPECT_EQ(1, response.order_detail_size());
        if (response.order_detail_size() == 1) {
          CASE_EXPECT_EQ(read_first_id, response.order_detail(0).meta().trade_order_ticket_id());
          CASE_EXPECT_EQ(119, response.order_detail(0).meta().sales_order().unit_price());
          CASE_EXPECT_EQ(0, response.order_detail(0).data_version());
        }
        RPC_RETURN_CODE(0);
      });
}

CASE_TEST(trade_order, detail_save_immediate_timeout_retries_on_timer) {
  constexpr int32_t area = 33;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        constexpr int64_t order_id = 3201;
        auto sale = make_sale(ctx, area, order_id, 119);
        sale.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
        auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, sale, kOrderProduct, 5));
        if (result < 0) RPC_RETURN_CODE(result);

        const auto key = order_key(sale);
        auto& manager = *global_order_manager::me();
        order_ticket::ptr_type ticket;
        result = RPC_AWAIT_CODE_RESULT(manager.mutable_writeable_order_ticket(ctx, key, ticket));
        if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);

        int writes = 0;
        auto timeout = runtime.db().mock_table("table_trade_order_ticket_detail");
        timeout.on(atfw::testing::mock_db::op_type::kv_partly_set, [&](atfw::testing::db_table_context& call) {
          // Allow later writes so an early retry fails an assertion without exhausting the stack.
          if (++writes != 1) return false;
          call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
          return true;
        });

        atfw::trade::trade_order_transaction_data lock;
        lock.set_lock_by_server_id(0x14001);
        lock.set_lock_by_server_name("retry-match-worker");
        *lock.mutable_lock_timeout() = protobuf_from_system_clock(ctx.logical_now() + std::chrono::minutes{1});
        CASE_EXPECT_EQ(0, ticket->lock(ctx, lock));
        CASE_EXPECT_EQ(1, writes);
        CASE_EXPECT_TRUE(ticket->is_db_dirty());
        if (writes != 1) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_CALL);

        const auto now = std::chrono::system_clock::to_time_t(ctx.logical_now());
        const auto retry_at = ticket->get_stored_slot_timer().first;
        CASE_EXPECT_EQ(ticket->get_db_operation_protect_timepoint().first, retry_at);
        CASE_EXPECT_GT(retry_at, now);
        if (retry_at <= now) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT);
        manager.force_trigger_order_ticket_timer(ctx, ticket);
        CASE_EXPECT_EQ(1, writes);

        using clock = atfw::util::time::time_utility;
        const auto offset = clock::get_global_now_offset();
        auto restore_time = gsl::finally([offset] { clock::set_global_now_offset(offset); });
        clock::set_global_now_offset(offset + std::chrono::seconds{retry_at - now});
        trade_order_slot_recovery_test::run_due_order_timers(ctx, key);
        CASE_EXPECT_EQ(2, writes);
        CASE_EXPECT_FALSE(ticket->is_db_dirty());

        detail_table stored;
        uint64_t version = 0;
        result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
            ctx, logic_config::me()->get_deployment_environment_name(), area, order_id, stored, version));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(2U, version);
        CASE_EXPECT_EQ(lock.lock_by_server_id(), stored.order_detail_unstable().lock().lock_by_server_id());
        RPC_RETURN_CODE(0);
      });
}

CASE_TEST(trade_order, detail_save_start_failure_leaves_a_retry_timer) {
  constexpr int32_t area = 44;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        using operation = atfw::testing::mock_db::op_type;
        constexpr int64_t order_id = 4301;
        auto sale = make_sale(ctx, area, order_id, 119);
        sale.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
        auto result =
            RPC_AWAIT_CODE_RESULT(seed_order(ctx, sale, kOrderProduct, sale.sales_order().origin_item_count()));
        if (result < 0) RPC_RETURN_CODE(result);
        const auto key = order_key(sale);
        order_ticket::ptr_type ticket;
        result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
        if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);

        int rejected_tasks = 0;
        auto reject_save_task =
            rpc::unit_test::mock_async_invoke([&](gsl::string_view name, std::chrono::system_clock::duration&) -> int {
              if (name != "global_order_manager.async_save_order_ticket") return 0;
              ++rejected_tasks;
              return PROJECT_NAMESPACE_ID::err::EN_SYS_BUSY;
            });
        CASE_EXPECT_TRUE(!!reject_save_task);
        atfw::trade::trade_order_transaction_data lock;
        lock.set_lock_by_server_id(0x14001);
        lock.set_lock_by_server_name("save-task-retry-worker");
        *lock.mutable_lock_timeout() = protobuf_from_system_clock(ctx.logical_now() + std::chrono::minutes{1});
        CASE_EXPECT_EQ(0, ticket->lock(ctx, lock));
        CASE_EXPECT_EQ(1, rejected_tasks);
        CASE_EXPECT_TRUE(ticket->is_db_dirty());
        CASE_EXPECT_EQ(0U, runtime.db().calls("table_trade_order_ticket_detail", operation::kv_partly_set));
        reject_save_task.reset();

        const auto now = std::chrono::system_clock::to_time_t(ctx.logical_now());
        const auto retry_at = ticket->get_stored_slot_timer().first;
        CASE_EXPECT_EQ(ticket->get_db_operation_protect_timepoint().first, retry_at);
        CASE_EXPECT_GT(retry_at, now);
        if (retry_at <= now) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT);
        using clock = atfw::util::time::time_utility;
        const auto offset = clock::get_global_now_offset();
        auto restore_time = gsl::finally([offset] { clock::set_global_now_offset(offset); });
        clock::set_global_now_offset(offset + std::chrono::seconds{retry_at - now});
        trade_order_slot_recovery_test::run_due_order_timers(ctx, key);
        CASE_EXPECT_EQ(1U, runtime.db().calls("table_trade_order_ticket_detail", operation::kv_partly_set));
        CASE_EXPECT_FALSE(ticket->is_db_dirty());

        detail_table stored;
        uint64_t version = 0;
        result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
            ctx, logic_config::me()->get_deployment_environment_name(), area, order_id, stored, version));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(2U, version);
        CASE_EXPECT_EQ(lock.lock_by_server_id(), stored.order_detail_unstable().lock().lock_by_server_id());
        RPC_RETURN_CODE(0);
      });
}

namespace {
void run_sales_slot_drain_on_stop(bool fail_snapshot) {
  constexpr int32_t area = 42;
  constexpr auto order_type = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  run_order_case(area, order_type, [=](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
    constexpr int64_t order_id = 4101;
    constexpr uint64_t worker = 0x14001;
    auto sale = make_sale(ctx, area, order_id, 119);
    sale.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
    auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, sale, kOrderProduct, sale.sales_order().origin_item_count()));
    if (result < 0) RPC_RETURN_CODE(result);
    const auto key = order_key(sale);
    order_ticket::ptr_type ticket;
    result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
    if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);

    int failed_writes = 0;
    auto timeout = runtime.db().mock_table("table_trade_order_ticket_detail");
    timeout.on(atfw::testing::mock_db::op_type::kv_partly_set, [&](atfw::testing::db_table_context& call) {
      ++failed_writes;
      call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
      return true;
    });
    atfw::trade::trade_order_transaction_data lock;
    lock.set_lock_by_server_id(worker);
    lock.set_lock_by_server_name("stop-test-worker");
    *lock.mutable_lock_timeout() = protobuf_from_system_clock(ctx.logical_now() + std::chrono::minutes{1});
    CASE_EXPECT_EQ(0, ticket->lock(ctx, lock));
    CASE_EXPECT_EQ(1, failed_writes);
    CASE_EXPECT_TRUE(ticket->is_db_dirty());
    timeout.reset();
    ticket.reset();

    int snapshot_writes = 0;
    auto snapshot = runtime.db().mock_table("table_trade_order_ticket_slot");
    if (fail_snapshot) {
      snapshot.on(atfw::testing::mock_db::op_type::km_replace_by_map_keys, [&](atfw::testing::db_table_context& call) {
        CASE_EXPECT_TRUE(global_order_manager::me()->is_closing());
        CASE_EXPECT_FALSE(global_order_manager::me()->is_closed());
        if (++snapshot_writes != 1) return false;
        call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
        return true;
      });
    }
    result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::drain_sales_slot_on_stop(ctx, key));
    if (result < 0) RPC_RETURN_CODE(result);
    if (fail_snapshot) CASE_EXPECT_EQ(2, snapshot_writes);
    const auto environment = logic_config::me()->get_deployment_environment_name();
    detail_table stored;
    uint64_t version = 0;
    result = RPC_AWAIT_CODE_RESULT(
        rpc::db::table_trade_order_ticket_detail::get_all(ctx, environment, area, order_id, stored, version));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(worker, stored.order_detail_unstable().lock().lock_by_server_id());
    CASE_EXPECT_EQ(2U, version);

    using slot_table = PROJECT_NAMESPACE_ID::table_trade_order_ticket_slot;
    std::vector<atfw::util::memory::strong_rc_ptr<rpc::shared_message<slot_table>>> slices;
    result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_slot::get_all(ctx, environment, area, order_type,
                                                                                   kOrderSlot, slices, version));
    if (result < 0) RPC_RETURN_CODE(result);
    int persisted = 0;
    for (const auto& slice : slices) {
      if (!slice) continue;
      for (const auto& meta : (*slice)->order_meta().meta()) {
        if (meta.trade_order_ticket_id() != order_id) continue;
        ++persisted;
        CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING, meta.ticket_state());
      }
    }
    CASE_EXPECT_EQ(1, persisted);
    RPC_RETURN_CODE(0);
  });
}
}  // namespace

CASE_TEST(trade_order, service_stop_drains_dirty_order_and_slot_before_closing) { run_sales_slot_drain_on_stop(false); }

CASE_TEST(trade_order, service_stop_retries_slot_snapshot_timeout_before_closing) {
  run_sales_slot_drain_on_stop(true);
}

CASE_TEST(trade_order, slot_snapshot_timer_retries_after_task_start_failure) {
  constexpr int32_t area = 50;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        const auto sale = make_sale(ctx, area, 4901, 80);
        const auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
        if (result < 0) RPC_RETURN_CODE(result);
        RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(
            trade_order_slot_recovery_test::check_slot_snapshot_timer_retries(ctx, runtime.db(), order_key(sale))));
      });
}

CASE_TEST(trade_order, slot_snapshot_recovers_after_committed_write_loses_reply) {
  constexpr int32_t area = 61;
  run_order_case(area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
                 [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
                   const auto sale = make_sale(ctx, area, 5901, 89);
                   auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
                   if (result < 0) RPC_RETURN_CODE(result);
                   result =
                       RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::check_slot_snapshot_after_lost_write_reply(
                           ctx, runtime.db(), order_key(sale)));
                   if (result < 0) RPC_RETURN_CODE(result);

                   const auto server = logic_config::me()->get_local_server_id();
                   atfw::trade::SSTradeOrderGetOrderReq get;
                   *get.add_ticket_key() = order_key(sale);
                   atfw::trade::SSTradeOrderGetOrderRsp detail;
                   result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, detail));
                   if (result < 0) RPC_RETURN_CODE(result);
                   CASE_EXPECT_EQ(1, detail.order_detail_size());

                   atfw::trade::SSTradeOrderFetchSalesOrderReq fetch;
                   *fetch.mutable_product_key() = sale.trade_product_key();
                   fetch.add_slot_ids(kOrderSlot);
                   fetch.mutable_price_id_bound_info()->set_count(2);
                   atfw::trade::SSTradeOrderFetchSalesOrderRsp response;
                   result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_sales_order(ctx, server, fetch, response));
                   if (result < 0) RPC_RETURN_CODE(result);
                   CASE_EXPECT_EQ(0, response.result_code());
                   CASE_EXPECT_FALSE(response.has_more_data());
                   CASE_EXPECT_EQ(1, response.orders_size());
                   if (response.orders_size() == 1) {
                     CASE_EXPECT_EQ(sale.trade_order_ticket_id(), response.orders(0).trade_order_ticket_id());
                     CASE_EXPECT_EQ(89, response.orders(0).sales_order().unit_price());
                   }
                   RPC_RETURN_CODE(0);
                 });
}

CASE_TEST(trade_order, sale_price_snapshot_survives_cold_slot_reload) {
  constexpr int32_t area = 193;
  constexpr auto sales = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  run_order_case(area, sales, [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
    using access = trade_order_slot_recovery_test;
    if (!add_local_order_node(runtime)) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);
    logic_server_last_common_module()->reload();
    const auto configured =
        load_order_market(runtime, kOrderMarket, PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS);
    if (configured < 0) {
      RPC_RETURN_CODE(configured);
    }
    auto sale = make_sale(ctx, area, 19301, 80);
    auto peer = make_sale(ctx, area, 19302, 80);
    auto& manager = *global_order_manager::me();
    const auto server = logic_config::me()->get_local_server_id();
    auto check_prices = [](const atfw::trade::trade_product_order_price_statistics_info& prices, int expected) {
      CASE_EXPECT_EQ(expected > 0 ? 1 : 0, prices.price_ranges_size());
      if (prices.price_ranges_size() == 1) {
        CASE_EXPECT_EQ(expected, prices.price_ranges(0).order_ticket_count());
        CASE_EXPECT_EQ(5 * expected, prices.price_ranges(0).item_count());
      }
    };
    auto save_and_check = [&](int persisted, int live) -> rpc::result_code_type {
      access::flush_slot_transfers(ctx);
      auto status = RPC_AWAIT_CODE_RESULT(access::save_moving_sales_slot(ctx, area, kOrderSlot));
      if (status < 0) RPC_RETURN_CODE(status);
      using slot_table = PROJECT_NAMESPACE_ID::table_trade_order_ticket_slot;
      std::vector<atfw::util::memory::strong_rc_ptr<rpc::shared_message<slot_table>>> slices;
      uint64_t version = 0;
      status = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_slot::get_all(
          ctx, logic_config::me()->get_deployment_environment_name(), area, sales, kOrderSlot, slices, version));
      if (status < 0) RPC_RETURN_CODE(status);
      CASE_EXPECT_EQ(1U, slices.size());
      if (slices.empty() || !slices.front()) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
      const auto& blob = (*slices.front())->order_meta();
      if (persisted == 2) CASE_EXPECT_EQ(2, blob.meta_size());
      CASE_EXPECT_EQ(1, blob.product_statistics_process_size());
      if (blob.product_statistics_process_size() == 1) {
        check_prices(blob.product_statistics_process(0).statistics_of_cycle().order_price(), persisted);
      }
      atfw::trade::SSTradeOrderGetProductStatisticsReq request;
      *request.mutable_product_key() = sale.trade_product_key();
      request.set_slot_id(kOrderSlot);
      request.set_order_type(sales);
      atfw::trade::SSTradeOrderGetProductStatisticsRsp response;
      status = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_product_stat_info(ctx, server, request, response));
      if (status < 0) RPC_RETURN_CODE(status);
      CASE_EXPECT_EQ(0, response.error_code());
      check_prices(response.statistics_info().order_price(), live);
      RPC_RETURN_CODE(0);
    };

    for (auto* order : {&sale, &peer}) {
      order->set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
      auto result =
          RPC_AWAIT_CODE_RESULT(seed_order(ctx, *order, kOrderProduct, order->sales_order().left_item_count()));
      if (result < 0) RPC_RETURN_CODE(result);
      order_ticket::ptr_type ticket;
      result = RPC_AWAIT_CODE_RESULT(manager.mutable_writeable_order_ticket(ctx, order_key(*order), ticket));
      if (result < 0) RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(save_and_check(2, 2)));
    access::close_order_slot(ctx, area, kOrderSlot);
    auto result = RPC_AWAIT_CODE_RESULT(access::open_order_slot(ctx, area, kOrderSlot, sales));
    if (result < 0) RPC_RETURN_CODE(result);
    // 详情加载前、部分加载和全部加载后，两个订单均只能计入一次。
    int loaded = 0;
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(save_and_check(2, loaded)));
    for (const auto* order : {&sale, &peer}) {
      order_ticket::ptr_type ticket;
      result = RPC_AWAIT_CODE_RESULT(manager.mutable_writeable_order_ticket(ctx, order_key(*order), ticket));
      if (result < 0) RPC_RETURN_CODE(result);
      ++loaded;
      CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(save_and_check(2, loaded)));
    }
    int remaining = 2;
    for (const auto* order : {&sale, &peer}) {
      atfw::trade::SSTradeOrderCancelOrderReq cancel;
      *cancel.mutable_ticket_key() = order_key(*order);
      atfw::trade::SSTradeOrderCancelOrderRsp cancelled;
      result =
          RPC_AWAIT_CODE_RESULT(rpc::trade_order::cancel_order(ctx, server, 1, kOrderPublisher, cancel, cancelled));
      if (result < 0) RPC_RETURN_CODE(result);
      CASE_EXPECT_EQ(0, cancelled.result_code());
      --remaining;
      CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(save_and_check(remaining, remaining)));
    }
    RPC_RETURN_CODE(0);
  });
}

CASE_TEST(trade_order, slot_snapshot_resume_preserves_orders_recovered_from_details) {
  constexpr int32_t area = 51;
  constexpr auto sales = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  run_order_case(area, sales, [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
    constexpr int64_t live_id = 5001, missing_id = 5002, stored_id = 5003;
    const auto live = make_sale(ctx, area, live_id, 80);
    auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, live));
    if (result < 0) RPC_RETURN_CODE(result);
    auto missing = make_sale(ctx, area, missing_id, 100);
    auto stored = make_sale(ctx, area, stored_id, 120);
    for (auto* order : {&missing, &stored}) {
      order->set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
      result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, *order, kOrderProduct, order->sales_order().origin_item_count()));
      if (result < 0) RPC_RETURN_CODE(result);
    }

    const auto environment = logic_config::me()->get_deployment_environment_name();
    using slot_table = PROJECT_NAMESPACE_ID::table_trade_order_ticket_slot;
    rpc::shared_message<slot_table> slices[] = {rpc::shared_message<slot_table>{ctx},
                                                rpc::shared_message<slot_table>{ctx}};
    for (int i = 0; i < 2; ++i) {
      auto& slice = *slices[i];
      slice.set_deployment_environment(environment.data(), environment.size());
      slice.set_area_code(area);
      slice.set_slot_id(kOrderSlot);
      slice.set_order_type(sales);
      slice.set_slice_index(i);
      auto* snapshot = slice.mutable_order_meta();
      snapshot->set_more_meta_slice(i == 0);
      auto* order = snapshot->add_meta();
      *order = i == 0 ? live : stored;
      order->set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
      if (i == 0) order->mutable_sales_order()->set_unit_price(60);
    }
    uint64_t version = 0;
    result =
        RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_slot::replace_by_map_key(ctx, {slices, 2}, version));
    if (result < 0) RPC_RETURN_CODE(result);

    using clock = atfw::util::time::time_utility;
    const auto offset = clock::get_global_now_offset();
    auto restore_clock = gsl::finally([offset] { clock::set_global_now_offset(offset); });
    result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::check_slot_snapshot_resumes_after_detail_read(
        ctx, runtime.db(), order_key(missing)));
    if (result < 0) RPC_RETURN_CODE(result);
    atfw::trade::SSTradeOrderFetchSalesOrderReq fetch;
    *fetch.mutable_product_key() = live.trade_product_key();
    fetch.add_slot_ids(kOrderSlot);
    fetch.mutable_price_id_bound_info()->set_count(4);
    atfw::trade::SSTradeOrderFetchSalesOrderRsp page;
    result = RPC_AWAIT_CODE_RESULT(
        rpc::trade_order::fetch_sales_order(ctx, logic_config::me()->get_local_server_id(), fetch, page));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(0, page.result_code());
    CASE_EXPECT_FALSE(page.has_more_data());
    CASE_EXPECT_EQ(3, page.orders_size());
    if (page.orders_size() == 3) {
      const int64_t expected_ids[] = {live_id, missing_id, stored_id};
      const int64_t expected_prices[] = {80, 100, 120};
      for (int i = 0; i < 3; ++i) {
        CASE_EXPECT_EQ(expected_ids[i], page.orders(i).trade_order_ticket_id());
        CASE_EXPECT_EQ(expected_prices[i], page.orders(i).sales_order().unit_price());
      }
    }
    RPC_RETURN_CODE(0);
  });
}

CASE_TEST(trade_order, idle_area_collection_preserves_unsaved_slots_until_move_out) {
  constexpr int32_t area = 46;
  constexpr int32_t idle_area = 47;
  constexpr int64_t order_id = 4501;
  constexpr auto sales = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  atfw::testing::runtime runtime;
  if (!start_order_runtime(runtime)) return;
  auto task = runtime.run_task(
      "collect_idle_order_areas", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        auto result =
            RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, sales));
        if (result < 0) RPC_RETURN_CODE(result);
        const auto sale = make_sale(ctx, area, order_id, 80);
        result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
        if (result < 0) RPC_RETURN_CODE(result);
        result = RPC_AWAIT_CODE_RESULT(
            trade_order_slot_recovery_test::check_idle_area_collection(ctx, idle_area, order_key(sale)));
        if (result < 0) RPC_RETURN_CODE(result);

        using slot_table = PROJECT_NAMESPACE_ID::table_trade_order_ticket_slot;
        std::vector<atfw::util::memory::strong_rc_ptr<rpc::shared_message<slot_table>>> slices;
        uint64_t version = 0;
        result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_slot::get_all(
            ctx, logic_config::me()->get_deployment_environment_name(), area, sales, kOrderSlot, slices, version));
        if (result < 0) RPC_RETURN_CODE(result);
        int count = 0;
        for (const auto& slice : slices) {
          if (!slice) continue;
          for (const auto& meta : (*slice)->order_meta().meta()) {
            if (meta.trade_order_ticket_id() != order_id) continue;
            ++count;
            CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING, meta.ticket_state());
          }
        }
        CASE_EXPECT_EQ(1, count);
        RPC_RETURN_CODE(0);
      });
  const auto collected = runtime.wait(task, std::chrono::seconds{5});
  CASE_EXPECT_TRUE(collected.task_exited);
  CASE_EXPECT_EQ(0, collected.result_code);
  CASE_EXPECT_EQ(0, runtime.stop());
}

CASE_TEST(trade_order, detail_save_conflict_after_timeout_recovers_other_writers_lock) {
  constexpr int32_t area = 30;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        using operation = atfw::testing::mock_db::op_type;
        constexpr int64_t order_id = 2801;
        auto sale = make_sale(ctx, area, order_id, 119);
        sale.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
        auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, sale, kOrderProduct, 5));
        if (result < 0) RPC_RETURN_CODE(result);

        const auto key = order_key(sale);
        auto& manager = *global_order_manager::me();
        order_ticket::ptr_type ticket;
        result = RPC_AWAIT_CODE_RESULT(manager.mutable_writeable_order_ticket(ctx, key, ticket));
        if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);

        atfw::trade::trade_order_transaction_data local_lock;
        local_lock.set_lock_by_server_id(0x14001);
        local_lock.set_lock_by_server_name("previous-match-worker");
        *local_lock.mutable_lock_timeout() = protobuf_from_system_clock(ctx.logical_now() + std::chrono::minutes{1});
        CASE_EXPECT_EQ(0, ticket->lock(ctx, local_lock));
        if (ticket->is_db_dirty()) {
          result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
          if (result < 0) RPC_RETURN_CODE(result);
        }

        const auto environment = logic_config::me()->get_deployment_environment_name();
        uint64_t version = 0;
        rpc::shared_message<detail_table> from_other_writer{ctx};
        result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
            ctx, environment, area, order_id, *from_other_writer, version));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(local_lock.lock_by_server_id(),
                       from_other_writer->order_detail_unstable().lock().lock_by_server_id());

        auto timeout = runtime.db().mock_table("table_trade_order_ticket_detail");
        timeout.on(operation::kv_partly_set, [](atfw::testing::db_table_context& call) {
          call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
          return true;
        });
        local_lock.mutable_lock_timeout()->set_seconds(local_lock.lock_timeout().seconds() + 15);
        CASE_EXPECT_EQ(0, ticket->lock(ctx, local_lock));
        CASE_EXPECT_TRUE(ticket->is_db_dirty());
        result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT, result);
        timeout.reset();

        constexpr uint64_t other_writer = 0x15011;
        auto* foreign_update = from_other_writer->mutable_order_detail_unstable();
        foreign_update->set_last_process_order_server_id(other_writer);
        *foreign_update->mutable_lock() = local_lock;
        foreign_update->mutable_lock()->set_lock_by_server_id(0x14002);
        foreign_update->mutable_lock()->set_lock_by_server_name("current-match-worker");
        const auto other_lock = foreign_update->lock();
        result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::partly_save_mutable_data(
            ctx, environment, area, order_id, from_other_writer, version));
        if (result < 0) RPC_RETURN_CODE(result);
        const auto foreign_version = version;
        const auto writes = runtime.db().calls("table_trade_order_ticket_detail", operation::kv_partly_set);

        result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_DB_OLD_VERSION, result);

        order_ticket::ptr_type recovered;
        result = RPC_AWAIT_CODE_RESULT(manager.mutable_writeable_order_ticket(ctx, key, recovered));
        if (result < 0 || !recovered) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        CASE_EXPECT_TRUE(recovered->is_writeable());
        CASE_EXPECT_FALSE(recovered->is_db_dirty());
        CASE_EXPECT_EQ(other_lock.lock_by_server_id(), recovered->get_lock().lock_by_server_id());
        CASE_EXPECT_FALSE(recovered->lockable(ctx, local_lock.lock_by_server_id(), local_lock.lock_by_server_name()));
        CASE_EXPECT_TRUE(recovered->lockable(ctx, other_lock.lock_by_server_id(), other_lock.lock_by_server_name()));

        detail_table stored;
        result = RPC_AWAIT_CODE_RESULT(
            rpc::db::table_trade_order_ticket_detail::get_all(ctx, environment, area, order_id, stored, version));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(writes + 1, runtime.db().calls("table_trade_order_ticket_detail", operation::kv_partly_set));
        CASE_EXPECT_EQ(foreign_version, version);
        CASE_EXPECT_EQ(other_writer, stored.order_detail_unstable().last_process_order_server_id());
        CASE_EXPECT_EQ(other_lock.lock_by_server_id(), stored.order_detail_unstable().lock().lock_by_server_id());
        RPC_RETURN_CODE(0);
      });
}

CASE_TEST(trade_order, concurrent_saves_preserve_update_during_version_readback) {
  using operation = atfw::testing::mock_db::op_type;
  constexpr int32_t area = 43;
  constexpr int64_t order_id = 4201;
  constexpr auto order_type = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  constexpr const char* detail_table_name = "table_trade_order_ticket_detail";
  atfw::testing::runtime runtime;
  if (!start_order_runtime(runtime)) return;

  order_ticket::ptr_type ticket;
  detail_table committed;
  uint64_t committed_version = 0;
  atfw::trade::trade_order_transaction_data lock;
  order_detail_read_gate readback;
  int readbacks = 0;
  bool second_started = false;
  auto cleanup = gsl::finally([&] {
    auto ctx = rpc::context::create_without_task();
    trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
    CASE_EXPECT_EQ(0, runtime.stop());
  });
  auto setup = runtime.run_task(
      "persist_detail_without_reply", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        auto result =
            RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, order_type));
        if (result < 0) RPC_RETURN_CODE(result);
        auto sale = make_sale(ctx, area, order_id, 119);
        sale.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
        result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, sale, kOrderProduct, sale.sales_order().origin_item_count()));
        if (result < 0) RPC_RETURN_CODE(result);
        result = RPC_AWAIT_CODE_RESULT(
            global_order_manager::me()->mutable_writeable_order_ticket(ctx, order_key(sale), ticket));
        if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
            ctx, logic_config::me()->get_deployment_environment_name(), area, order_id, committed, committed_version));
        if (result < 0) RPC_RETURN_CODE(result);

        int writes = 0;
        auto lost_reply = runtime.db().mock_table(detail_table_name);
        lost_reply.on(operation::kv_partly_set, [&](atfw::testing::db_table_context& call) {
          const auto* written = dynamic_cast<const detail_table*>(call.input_table);
          if (++writes != 1 || written == nullptr) return false;
          *committed.mutable_order_detail_unstable() = written->order_detail_unstable();
          runtime.db().set_raw_kv(call.key, committed.GetTypeName(), committed.SerializeAsString(),
                                  ++committed_version);
          call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
          return true;
        });
        lock.set_lock_by_server_id(0x14001);
        lock.set_lock_by_server_name("concurrent-save-worker");
        *lock.mutable_lock_timeout() = protobuf_from_system_clock(ctx.logical_now() + std::chrono::minutes{1});
        CASE_EXPECT_EQ(0, ticket->lock(ctx, lock));
        CASE_EXPECT_EQ(1, writes);
        CASE_EXPECT_TRUE(ticket->is_db_dirty());
        CASE_EXPECT_EQ(lock.lock_by_server_id(), committed.order_detail_unstable().lock().lock_by_server_id());
        RPC_RETURN_CODE(0);
      });
  const auto seeded = runtime.wait(setup, std::chrono::seconds{5});
  CASE_EXPECT_TRUE(seeded.task_exited);
  CASE_EXPECT_EQ(0, seeded.result_code);
  if (!seeded.task_exited || seeded.result_code < 0 || !ticket) return;

  auto rule = rpc::db::table_trade_order_ticket_detail::mock::get_all(
      [&](rpc::context& ctx, const detail_table& input, detail_table& output,
          rpc::unit_test::db_mock_meta& metadata) -> rpc::result_code_type {
        CASE_EXPECT_EQ(order_id, input.trade_order_tick_id());
        if (++readbacks == 1) {
          const auto result = RPC_AWAIT_CODE_RESULT(readback.hold(ctx));
          if (result < 0) RPC_RETURN_CODE(result);
        }
        output = committed;
        metadata.version = committed_version;
        RPC_RETURN_CODE(0);
      });
  CASE_EXPECT_TRUE(!!rule);
  auto first = runtime.run_task("read_back_conflicting_order_version", std::chrono::seconds{3},
                                [&](rpc::context& ctx) { return ticket->save(ctx); });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
  while (!readback.entered() && std::chrono::steady_clock::now() < deadline && runtime.pump_once() >= 0) {
  }
  CASE_EXPECT_TRUE(readback.entered());
  if (!readback.entered()) return;

  const auto writes_before_release = runtime.db().calls(detail_table_name, operation::kv_partly_set);
  lock.mutable_lock_timeout()->set_seconds(lock.lock_timeout().seconds() + 15);
  auto second = runtime.run_task("save_newer_lock_while_recovering_version", std::chrono::seconds{3},
                                 [&](rpc::context& ctx) -> rpc::result_code_type {
                                   const auto result = ticket->lock(ctx, lock);
                                   second_started = true;
                                   if (result < 0) RPC_RETURN_CODE(result);
                                   RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(ticket->save(ctx)));
                                 });
  while (!second_started && std::chrono::steady_clock::now() < deadline && runtime.pump_once() >= 0) {
  }
  CASE_EXPECT_TRUE(second_started);
  CASE_EXPECT_TRUE(ticket->has_db_save_waiting());
  CASE_EXPECT_EQ(writes_before_release, runtime.db().calls(detail_table_name, operation::kv_partly_set));
  CASE_EXPECT_EQ(0, readback.release());

  const auto first_result = runtime.wait(first, std::chrono::seconds{5});
  const auto second_result = runtime.wait(second, std::chrono::seconds{5});
  CASE_EXPECT_TRUE(first_result.task_exited && second_result.task_exited);
  CASE_EXPECT_EQ(0, first_result.result_code);
  CASE_EXPECT_EQ(0, second_result.result_code);
  if (!first_result.task_exited || !second_result.task_exited) return;
  CASE_EXPECT_EQ(1, readbacks);
  CASE_EXPECT_FALSE(ticket->has_db_save_waiting());
  CASE_EXPECT_FALSE(ticket->is_db_dirty());
  rule.reset();

  auto check = runtime.run_task(
      "check_concurrent_save", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        detail_table stored;
        uint64_t version = 0;
        const auto result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
            ctx, logic_config::me()->get_deployment_environment_name(), area, order_id, stored, version));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_GT(version, committed_version);
        const auto& saved_lock = stored.order_detail_unstable().lock();
        CASE_EXPECT_EQ(lock.lock_by_server_id(), saved_lock.lock_by_server_id());
        CASE_EXPECT_EQ(lock.lock_timeout().seconds(), saved_lock.lock_timeout().seconds());
        CASE_EXPECT_EQ(kOrderPublisher,
                       stored.order_detail_stable().order_ticket_data_immutable().publisher().user_id());
        RPC_RETURN_CODE(0);
      });
  const auto checked = runtime.wait(check, std::chrono::seconds{5});
  CASE_EXPECT_TRUE(checked.task_exited);
  CASE_EXPECT_EQ(0, checked.result_code);
}

namespace {
enum class detail_removal_time { kNone, kBeforeRetry, kBeforeVersionedRewrite };

static void run_terminal_save_retry_case(int32_t area, detail_removal_time removal) {
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [area, removal](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        using operation = atfw::testing::mock_db::op_type;
        constexpr int64_t order_id = 3501;
        const auto environment = logic_config::me()->get_deployment_environment_name();
        const auto server = logic_config::me()->get_local_server_id();
        auto sale = make_sale(ctx, area, order_id, 119);
        sale.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
        auto result =
            RPC_AWAIT_CODE_RESULT(seed_order(ctx, sale, kOrderProduct, sale.sales_order().origin_item_count()));
        if (result < 0) RPC_RETURN_CODE(result);

        const auto key = order_key(sale);
        order_ticket::ptr_type ticket;
        result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
        if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        detail_table stored;
        uint64_t version = 0;
        result = RPC_AWAIT_CODE_RESULT(
            rpc::db::table_trade_order_ticket_detail::get_all(ctx, environment, area, order_id, stored, version));
        if (result < 0) RPC_RETURN_CODE(result);

        auto& database = runtime.db();
        database.set_now(database.now());
        std::string database_key;
        const auto committed_version = version + 1;
        auto lost_reply = database.mock_table("table_trade_order_ticket_detail");
        lost_reply.on(operation::kv_partly_set, [&](atfw::testing::db_table_context& call) {
          const auto* written = dynamic_cast<const detail_table*>(call.input_table);
          if (written == nullptr || !database_key.empty()) return false;
          database_key.assign(call.key.data(), call.key.size());
          *stored.mutable_order_detail_unstable() = written->order_detail_unstable();
          database.set_raw_kv(call.key, stored.GetTypeName(), stored.SerializeAsString(), committed_version);
          call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
          return true;
        });
        atfw::trade::SSTradeOrderCancelOrderReq cancel;
        *cancel.mutable_ticket_key() = key;
        atfw::trade::SSTradeOrderCancelOrderRsp cancelled;
        result =
            RPC_AWAIT_CODE_RESULT(rpc::trade_order::cancel_order(ctx, server, 1, kOrderPublisher, cancel, cancelled));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(0, cancelled.result_code());
        CASE_EXPECT_FALSE(database_key.empty());
        if (database_key.empty()) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        lost_reply.reset();

        atfw::testing::mock_db::kv_raw_entry entry;
        CASE_EXPECT_TRUE(database.get_raw_kv(database_key, entry));
        CASE_EXPECT_EQ(committed_version, entry.version);
        CASE_EXPECT_FALSE(entry.has_expire);
        CASE_EXPECT_TRUE(ticket->is_db_dirty());

        int retry_writes = 0;
        auto delete_during_retry = database.mock_table("table_trade_order_ticket_detail");
        if (removal == detail_removal_time::kBeforeRetry) {
          result = RPC_AWAIT_CODE_RESULT(
              rpc::db::table_trade_order_ticket_detail::remove_all(ctx, environment, area, order_id));
          if (result < 0) RPC_RETURN_CODE(result);
          CASE_EXPECT_FALSE(database.has_key(database_key));
        } else if (removal == detail_removal_time::kBeforeVersionedRewrite) {
          delete_during_retry.on(operation::kv_partly_set, [&](atfw::testing::db_table_context& call) {
            if (++retry_writes == 2) {
              CASE_EXPECT_TRUE(database.has_key(call.key));
              database.erase_key(call.key);
            }
            return false;
          });
        }

        result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
        if (removal != detail_removal_time::kNone) {
          CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND, result);
          CASE_EXPECT_TRUE(ticket->is_not_found());
          CASE_EXPECT_FALSE(database.has_key(database_key));
          CASE_EXPECT_EQ(0U, database.calls("table_trade_order_ticket_detail", operation::set_ttl));
          if (removal == detail_removal_time::kBeforeVersionedRewrite) {
            CASE_EXPECT_EQ(2, retry_writes);
          }
          RPC_RETURN_CODE(0);
        }
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_FALSE(ticket->is_db_dirty());
        CASE_EXPECT_EQ(1U, database.calls("table_trade_order_ticket_detail", operation::set_ttl));
        CASE_EXPECT_TRUE(database.get_raw_kv(database_key, entry));
        CASE_EXPECT_EQ(committed_version + 1, entry.version);
        CASE_EXPECT_TRUE(entry.has_expire);
        CASE_EXPECT_TRUE(entry.expire_at > database.now());
        if (!entry.has_expire || entry.expire_at <= database.now())
          RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT);

        result = RPC_AWAIT_CODE_RESULT(
            rpc::db::table_trade_order_ticket_detail::get_all(ctx, environment, area, order_id, stored, version));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL,
                       stored.order_detail_unstable().order_ticket_data_mutable().meta().ticket_state());
        CASE_EXPECT_EQ(kOrderPublisher,
                       stored.order_detail_stable().order_ticket_data_immutable().publisher().user_id());
        database.set_now(entry.expire_at - std::chrono::seconds{1});
        CASE_EXPECT_TRUE(database.has_key(database_key));
        database.advance(std::chrono::seconds{1});
        CASE_EXPECT_FALSE(database.has_key(database_key));
        RPC_RETURN_CODE(0);
      });
}
}  // namespace

CASE_TEST(trade_order, terminal_save_recovers_expiration_after_committed_write_loses_reply) {
  run_terminal_save_retry_case(36, detail_removal_time::kNone);
}

CASE_TEST(trade_order, terminal_save_retry_does_not_recreate_consumed_detail) {
  run_terminal_save_retry_case(59, detail_removal_time::kBeforeRetry);
}

CASE_TEST(trade_order, terminal_version_repair_does_not_recreate_consumed_detail) {
  run_terminal_save_retry_case(60, detail_removal_time::kBeforeVersionedRewrite);
}

CASE_TEST(trade_order, terminal_save_refreshes_expiration_after_ttl_write_timeout) {
  constexpr int32_t area = 56;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        using operation = atfw::testing::mock_db::op_type;
        constexpr const char* table = "table_trade_order_ticket_detail";
        constexpr uint64_t ttl_seconds = 93;
        auto config_group = excel::config_manager::me()->get_current_config_group();
        if (!config_group) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        auto& config = config_group->const_settings;
        auto previous_config = config;
        auto restore_config = gsl::finally([&] { config.Swap(&previous_config); });
        config.mutable_trade_order_detail_ttl()->set_seconds(ttl_seconds);
        config.mutable_trade_order_detail_ttl()->set_nanos(0);

        const auto sale = make_sale(ctx, area, 5401, 80);
        auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
        if (result < 0) RPC_RETURN_CODE(result);

        auto& database = runtime.db();
        database.set_now(database.now());
        CASE_EXPECT_EQ(0U, database.calls(table, operation::set_ttl));
        std::string database_key;
        auto expiration = database.mock_table(table);
        expiration.on(operation::set_ttl, [&](atfw::testing::db_table_context& call) {
          CASE_EXPECT_EQ(ttl_seconds, call.ttl_second);
          if (!database_key.empty()) {
            CASE_EXPECT_TRUE(call.key == database_key);
            return false;
          }
          database_key.assign(call.key.data(), call.key.size());
          call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
          return true;
        });

        const auto key = order_key(sale);
        order_ticket::ptr_type ticket;
        result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
        if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        auto defer_save =
            rpc::unit_test::mock_async_invoke([](gsl::string_view name, std::chrono::system_clock::duration&) {
              return name == "global_order_manager.async_save_order_ticket" ? PROJECT_NAMESPACE_ID::err::EN_SYS_BUSY
                                                                            : 0;
            });
        CASE_EXPECT_TRUE(!!defer_save);
        atfw::trade::SSTradeOrderCancelOrderReq cancel;
        *cancel.mutable_ticket_key() = key;
        atfw::trade::SSTradeOrderCancelOrderRsp cancelled;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::cancel_order(ctx, logic_config::me()->get_local_server_id(), 1,
                                                                      kOrderPublisher, cancel, cancelled));
        defer_save.reset();
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(0, cancelled.result_code());

        result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_FALSE(ticket->is_db_dirty());
        CASE_EXPECT_EQ(1U, database.calls(table, operation::set_ttl));
        if (database_key.empty()) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        atfw::testing::mock_db::kv_raw_entry entry;
        CASE_EXPECT_TRUE(database.get_raw_kv(database_key, entry));
        CASE_EXPECT_FALSE(entry.has_expire);
        detail_table stored;
        const bool parsed = stored.ParseFromString(entry.data);
        CASE_EXPECT_TRUE(parsed);
        CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL,
                       stored.order_detail_unstable().order_ticket_data_mutable().meta().ticket_state());

        for (size_t attempt = 2; attempt <= 3; ++attempt) {
          database.advance(std::chrono::milliseconds{100});
          result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
          if (result < 0) RPC_RETURN_CODE(result);
          CASE_EXPECT_EQ(attempt, database.calls(table, operation::set_ttl));
          CASE_EXPECT_TRUE(database.get_raw_kv(database_key, entry));
          CASE_EXPECT_TRUE(entry.has_expire);
          CASE_EXPECT_TRUE(entry.expire_at == database.now() + std::chrono::seconds{ttl_seconds});
        }
        database.set_now(entry.expire_at - std::chrono::seconds{1});
        CASE_EXPECT_TRUE(database.has_key(database_key));
        database.advance(std::chrono::seconds{1});
        CASE_EXPECT_FALSE(database.has_key(database_key));
        RPC_RETURN_CODE(0);
      });
}

CASE_TEST(trade_order, active_save_leaves_expiration_until_terminal_state_is_persisted) {
  constexpr int32_t area = 57;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        using operation = atfw::testing::mock_db::op_type;
        constexpr const char* table = "table_trade_order_ticket_detail";
        const auto sale = make_sale(ctx, area, 5501, 80);
        auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
        if (result < 0) RPC_RETURN_CODE(result);
        order_ticket::ptr_type ticket;
        result = RPC_AWAIT_CODE_RESULT(
            global_order_manager::me()->mutable_writeable_order_ticket(ctx, order_key(sale), ticket));
        if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);

        auto defer_save =
            rpc::unit_test::mock_async_invoke([](gsl::string_view name, std::chrono::system_clock::duration&) {
              return name == "global_order_manager.async_save_order_ticket" ? PROJECT_NAMESPACE_ID::err::EN_SYS_BUSY
                                                                            : 0;
            });
        CASE_EXPECT_TRUE(!!defer_save);
        auto& database = runtime.db();
        std::string database_key;
        auto on_write = database.mock_table(table);
        on_write.on(operation::kv_partly_set, [&](atfw::testing::db_table_context& call) {
          if (!database_key.empty()) return false;
          database_key.assign(call.key.data(), call.key.size());
          CASE_EXPECT_TRUE(call.rpc_context != nullptr);
          if (call.rpc_context != nullptr) {
            CASE_EXPECT_EQ(0,
                           ticket->close_trading(*call.rpc_context, atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL));
          }
          return false;
        });

        result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL, ticket->get_state());
        CASE_EXPECT_TRUE(ticket->is_db_dirty());
        CASE_EXPECT_EQ(0U, database.calls(table, operation::set_ttl));
        const auto environment = logic_config::me()->get_deployment_environment_name();
        detail_table stored;
        uint64_t version = 0;
        result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
            ctx, environment, area, sale.trade_order_ticket_id(), stored, version));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING,
                       stored.order_detail_unstable().order_ticket_data_mutable().meta().ticket_state());

        on_write.reset();
        defer_save.reset();
        const auto now = std::chrono::system_clock::to_time_t(ctx.logical_now());
        const auto retry_at = ticket->get_stored_slot_timer().first;
        CASE_EXPECT_GT(retry_at, now);
        if (retry_at <= now) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT);
        using clock = atfw::util::time::time_utility;
        const auto offset = clock::get_global_now_offset();
        auto restore_time = gsl::finally([offset] { clock::set_global_now_offset(offset); });
        clock::set_global_now_offset(offset + std::chrono::seconds{retry_at - now});
        trade_order_slot_recovery_test::run_due_order_timers(ctx, order_key(sale));
        CASE_EXPECT_FALSE(ticket->is_db_dirty());
        CASE_EXPECT_EQ(1U, database.calls(table, operation::set_ttl));
        atfw::testing::mock_db::kv_raw_entry entry;
        CASE_EXPECT_TRUE(database.get_raw_kv(database_key, entry));
        CASE_EXPECT_TRUE(entry.has_expire);
        CASE_EXPECT_TRUE(stored.ParseFromString(entry.data));
        CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL,
                       stored.order_detail_unstable().order_ticket_data_mutable().meta().ticket_state());
        RPC_RETURN_CODE(0);
      });
}

CASE_TEST(trade_order, oversized_order_detail_stops_retrying_after_save_budget) {
  atfw::testing::runtime runtime;
  if (!start_order_runtime(runtime)) return;
  auto cleanup = gsl::finally([&] {
    logic_config::me()->set_server_instance_config_loader(nullptr);
    CASE_EXPECT_EQ(0, runtime.stop());
  });
  logic_config::me()->set_server_instance_config_loader(
      [](atfw::atapp::app&, logic_config&, logic_config::server_instance_config_ptr& config) {
        auto settings = atfw::component::memory::stl::make_strong_rc<atfw::trade::config::tradesvr_order_cfg>();
        settings->set_order_ticket_db_overflow_retry_times(1);
        config = atfw::util::memory::static_pointer_cast<google::protobuf::Message>(settings);
      });
  CASE_EXPECT_EQ(0, logic_config::me()->reload(*runtime.get_app()));

  auto task = runtime.run_task(
      "oversized_order_detail", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        constexpr int32_t area = 28;
        constexpr int64_t order_id = 2601;
        constexpr int64_t prior_trades = 24000;
        constexpr size_t blob_limit = 1024 * 1024;
        constexpr size_t failed_writes = 2;
        using operation = atfw::testing::mock_db::op_type;
        const auto environment = logic_config::me()->get_deployment_environment_name();
        auto sale = make_sale(ctx, area, order_id, 80);
        sale.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
        sale.mutable_sales_order()->set_origin_item_count(prior_trades + 5);
        sale.mutable_sales_order()->set_left_item_count(prior_trades + 5);
        auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, sale, kOrderProduct, prior_trades + 5));
        if (result < 0) RPC_RETURN_CODE(result);
        detail_table previous;
        uint64_t previous_version = 0;
        result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
            ctx, environment, area, order_id, previous, previous_version));
        if (result < 0) RPC_RETURN_CODE(result);

        auto oversized = previous.order_detail_unstable();
        auto* detail = oversized.mutable_order_ticket_data_mutable();
        detail->mutable_meta()->mutable_sales_order()->set_left_item_count(5);
        const auto confirmation_time = protobuf_from_system_clock(ctx.logical_now());
        for (int64_t id = 1; id <= prior_trades; ++id) {
          auto& confirmation = (*detail->mutable_confirmation())[id];
          confirmation.set_confirmation_key(id);
          confirmation.set_confirmation_type(atfw::trade::EN_TRADE_CONFIRMATION_TYPE_MATCHMAKING);
          *confirmation.mutable_confirm_timepoint() = confirmation_time;
          confirmation.mutable_item_data()->mutable_item_basic()->set_type_id(1);
          confirmation.mutable_item_data()->mutable_item_basic()->set_count(80);
          confirmation.set_unit_price(80);
          confirmation.set_total_price(80);
          confirmation.set_final_price(80);
          confirmation.set_trade_count(1);
          confirmation.set_virtual_unit_price(80);
          confirmation.set_virtual_total_price(80);
          confirmation.set_virtual_final_price(80);
          confirmation.set_virtual_trade_count(1);
        }
        CASE_EXPECT_GT(oversized.ByteSizeLong(), blob_limit);
        auto ticket = order_ticket::create(order_key(sale));
        result = ticket->load(ctx, previous.order_detail_stable(), oversized);
        if (result < 0) RPC_RETURN_CODE(result);
        ticket->debug_make_db_dirty();

        auto reject_large_write = runtime.db().mock_table("table_trade_order_ticket_detail");
        reject_large_write.on(operation::kv_partly_set, [](atfw::testing::db_table_context& call) {
          if (call.input_table == nullptr || call.input_table->ByteSizeLong() <= blob_limit) return false;
          call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
          return true;
        });
        for (size_t attempt = 0; attempt < failed_writes; ++attempt) {
          CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT, RPC_AWAIT_CODE_RESULT(ticket->save(ctx)));
          CASE_EXPECT_TRUE(ticket->is_db_dirty());
        }
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(ticket->save(ctx)));
        CASE_EXPECT_FALSE(ticket->is_db_dirty());
        CASE_EXPECT_FALSE(ticket->is_db_save_interval_dirty());
        ticket->debug_make_db_dirty();
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(ticket->save(ctx)));
        CASE_EXPECT_EQ(failed_writes, runtime.db().calls("table_trade_order_ticket_detail", operation::kv_partly_set));

        detail_table stored;
        uint64_t stored_version = 0;
        result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
            ctx, environment, area, order_id, stored, stored_version));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(previous_version, stored_version);
        CASE_EXPECT_EQ(
            prior_trades + 5,
            stored.order_detail_unstable().order_ticket_data_mutable().meta().sales_order().left_item_count());
        CASE_EXPECT_EQ(5, ticket->get_meta().sales_order().left_item_count());

        result = ticket->load(ctx, previous.order_detail_stable(), previous.order_detail_unstable());
        if (result < 0) RPC_RETURN_CODE(result);
        ticket->debug_make_db_dirty();
        result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(failed_writes + 1,
                       runtime.db().calls("table_trade_order_ticket_detail", operation::kv_partly_set));
        uint64_t recovered_version = 0;
        result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
            ctx, environment, area, order_id, stored, recovered_version));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(previous_version + 1, recovered_version);
        RPC_RETURN_CODE(0);
      });
  const auto result = runtime.wait(task, std::chrono::seconds{5});
  CASE_EXPECT_TRUE(result.task_exited);
  CASE_EXPECT_EQ(0, result.result_code);
}

CASE_TEST(trade_order, sales_price_cursor_keeps_equal_price_orders_in_range) {
  constexpr int32_t area = 27;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
        constexpr int64_t first = 2502;
        constexpr int64_t second = 2503;
        constexpr int64_t stop = 2504;
        constexpr int64_t price = 100;
        const auto server = logic_config::me()->get_local_server_id();
        for (const auto id : {2505, 2501, 2504, 2502, 2503}) {
          const auto unit_price = id < first ? price - 1 : id > stop ? price + 1 : price;
          const auto sale = make_sale(ctx, area, id, unit_price);
          const auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
          if (result < 0) RPC_RETURN_CODE(result);
        }

        atfw::trade::SSTradeOrderFetchSalesOrderReq request;
        auto* product = request.mutable_product_key();
        product->set_area_code(area);
        product->set_trade_market_id(kOrderMarket);
        product->set_trade_product_id(kOrderProduct);
        request.add_slot_ids(kOrderSlot);
        auto* range = request.mutable_price_id_bound_info();
        range->set_count(1);
        range->mutable_bound_min()->set_price(price);
        range->mutable_bound_max()->set_price(price);
        range->mutable_bound_max()->set_trade_order_ticket_id(stop);

        for (const auto id : {first, second, stop}) {
          range->mutable_bound_min()->set_trade_order_ticket_id(id);
          atfw::trade::SSTradeOrderFetchSalesOrderRsp page;
          const auto result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_sales_order(ctx, server, request, page));
          if (result < 0) RPC_RETURN_CODE(result);
          CASE_EXPECT_EQ(0, page.result_code());
          CASE_EXPECT_EQ(id == stop ? 0 : 1, page.orders_size());
          CASE_EXPECT_EQ(id == first, page.has_more_data());
          if (page.orders_size() == 1) {
            CASE_EXPECT_EQ(id, page.orders(0).trade_order_ticket_id());
            CASE_EXPECT_EQ(price, page.orders(0).sales_order().unit_price());
          }
        }
        request.add_slot_ids(kOrderSlot);
        range->mutable_bound_min()->set_trade_order_ticket_id(first);
        range->set_count(2);
        atfw::trade::SSTradeOrderFetchSalesOrderRsp repeated;
        const auto result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_sales_order(ctx, server, request, repeated));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        CASE_EXPECT_EQ(0, repeated.result_code());
        CASE_EXPECT_FALSE(repeated.has_more_data());
        CASE_EXPECT_EQ(2, repeated.orders_size());
        if (repeated.orders_size() == 2) {
          CASE_EXPECT_EQ(first, repeated.orders(0).trade_order_ticket_id());
          CASE_EXPECT_EQ(second, repeated.orders(1).trade_order_ticket_id());
        }
        // 未加载的分片先返回，后面的就绪分片仍应提供可用卖单。
        request.clear_slot_ids();
        request.add_slot_ids(kOrderSlot + 1);
        request.add_slot_ids(kOrderSlot);
        atfw::trade::SSTradeOrderFetchSalesOrderRsp partial;
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_sales_order(ctx, server, request, partial)));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY, partial.result_code());
        CASE_EXPECT_FALSE(partial.has_more_data());
        CASE_EXPECT_EQ(2, partial.orders_size());
        if (partial.orders_size() == 2) {
          CASE_EXPECT_EQ(first, partial.orders(0).trade_order_ticket_id());
          CASE_EXPECT_EQ(second, partial.orders(1).trade_order_ticket_id());
        }
        RPC_RETURN_CODE(0);
      });
}

CASE_TEST(trade_order, recovered_sales_respect_effective_and_expiration_times) {
  constexpr int32_t area = 22;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
        constexpr int64_t pending_id = 2001;
        constexpr int64_t active_id = 2002;
        constexpr int64_t expired_id = 2003;
        const auto now = std::chrono::system_clock::to_time_t(ctx.logical_now());
        const auto pending_activation = now + 120;
        const auto pending_expiration = now + 180;
        const auto server = logic_config::me()->get_local_server_id();
        atfw::trade::DTradeMarketProductKey product;
        atfw::trade::SSTradeOrderGetOrderReq request;

        for (const auto id : {pending_id, active_id, expired_id}) {
          auto sale = make_sale(ctx, area, id, 80);
          sale.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_INEFFECTIVE);
          sale.mutable_ticket_publish_timestamp()->set_seconds(now - 120);
          sale.mutable_valid_begin_timestamp()->set_seconds(id == pending_id ? pending_activation : now - 60);
          const auto end_time = id == pending_id ? pending_expiration : now + 3600;
          sale.mutable_valid_end_timestamp()->set_seconds(id == expired_id ? now - 1 : end_time);
          const auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, sale, kOrderProduct, 5));
          if (result < 0) RPC_RETURN_CODE(result);
          product = sale.trade_product_key();
          *request.add_ticket_key() = order_key(sale);
        }

        atfw::trade::SSTradeOrderGetOrderRsp details;
        auto result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, request, details));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(0, details.result_code());
        CASE_EXPECT_EQ(3, details.order_detail_size());
        if (details.order_detail_size() == 3) {
          const auto& pending = details.order_detail(0).meta();
          const auto& active = details.order_detail(1).meta();
          const auto& expired = details.order_detail(2).meta();
          CASE_EXPECT_EQ(pending_id, pending.trade_order_ticket_id());
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_INEFFECTIVE, pending.ticket_state());
          CASE_EXPECT_EQ(active_id, active.trade_order_ticket_id());
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING, active.ticket_state());
          CASE_EXPECT_EQ(expired_id, expired.trade_order_ticket_id());
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_EXPIRATION, expired.ticket_state());
        }

        atfw::trade::SSTradeOrderFetchSalesOrderReq fetch;
        *fetch.mutable_product_key() = product;
        fetch.add_slot_ids(kOrderSlot);
        fetch.mutable_price_id_bound_info()->set_count(3);
        atfw::trade::SSTradeOrderFetchSalesOrderRsp page;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_sales_order(ctx, server, fetch, page));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(0, page.result_code());
        CASE_EXPECT_FALSE(page.has_more_data());
        CASE_EXPECT_EQ(1, page.orders_size());
        if (page.orders_size() == 1) CASE_EXPECT_EQ(active_id, page.orders(0).trade_order_ticket_id());

        using clock = atfw::util::time::time_utility;
        const auto original_offset = clock::get_global_now_offset();
        auto restore_clock = gsl::finally([original_offset] { clock::set_global_now_offset(original_offset); });
        const auto advance_to = [&](time_t target) {
          const auto deadline = std::chrono::system_clock::from_time_t(target) + std::chrono::milliseconds{1};
          clock::set_global_now_offset(clock::get_global_now_offset() + (deadline - ctx.logical_now()));
          trade_order_slot_recovery_test::run_due_order_timers(ctx, request.ticket_key(0));
        };
        advance_to(pending_activation);
        page.Clear();
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_sales_order(ctx, server, fetch, page));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(0, page.result_code());
        CASE_EXPECT_EQ(2, page.orders_size());
        if (page.orders_size() == 2) {
          CASE_EXPECT_EQ(pending_id, page.orders(0).trade_order_ticket_id());
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING, page.orders(0).ticket_state());
          CASE_EXPECT_EQ(active_id, page.orders(1).trade_order_ticket_id());
        }

        advance_to(pending_expiration);
        page.Clear();
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_sales_order(ctx, server, fetch, page));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(0, page.result_code());
        CASE_EXPECT_EQ(1, page.orders_size());
        if (page.orders_size() == 1) CASE_EXPECT_EQ(active_id, page.orders(0).trade_order_ticket_id());
        RPC_RETURN_CODE(0);
      });
}

CASE_TEST(trade_order, restored_order_clears_old_recycle_deadline) {
  constexpr int32_t area = 18;
  run_order_case(area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
                 [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
                   const auto sale = make_sale(ctx, area, 1601, 80);
                   const auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
                   if (result < 0) RPC_RETURN_CODE(result);
                   RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(
                       trade_order_slot_recovery_test::check_recycle_restore(ctx, order_key(sale))));
                 });
}

namespace {
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_order, market_price_leak_check_resumes_after_the_primary_tree_finishes) {
  constexpr int32_t area = 38;
  run_order_case(area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
                 [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
                   const auto sale = make_sale(ctx, area, 3701, 80);
                   const auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
                   if (result < 0) {
                     RPC_RETURN_CODE(result);
                   }
                   trade_order_slot_recovery_test::check_market_price_leak_resume(ctx, sale,
                                                                                  make_sale(ctx, area, 3702, 120));
                   RPC_RETURN_CODE(0);
                 });
}
}  // namespace

CASE_TEST(trade_order, global_leak_check_releases_orphaned_sales_order) {
  constexpr int32_t area = 38;
  run_order_case(area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
                 [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
                   const auto orphan = make_sale(ctx, area, 3701, 80);
                   const auto healthy = make_sale(ctx, area, 3702, 96);
                   for (const auto* sale : {&orphan, &healthy}) {
                     auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, *sale));
                     if (result < 0) RPC_RETURN_CODE(result);
                   }
                   trade_order_slot_recovery_test::check_orphaned_order_index(ctx, orphan);

                   atfw::trade::SSTradeOrderFetchSalesOrderReq fetch;
                   *fetch.mutable_product_key() = healthy.trade_product_key();
                   fetch.add_slot_ids(kOrderSlot);
                   fetch.mutable_price_id_bound_info()->set_count(3);
                   atfw::trade::SSTradeOrderFetchSalesOrderRsp page;
                   const auto result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_sales_order(
                       ctx, logic_config::me()->get_local_server_id(), fetch, page));
                   if (result < 0) RPC_RETURN_CODE(result);
                   CASE_EXPECT_EQ(0, page.result_code());
                   CASE_EXPECT_EQ(1, page.orders_size());
                   CASE_EXPECT_FALSE(page.has_more_data());
                   if (page.orders_size() == 1) {
                     CASE_EXPECT_EQ(healthy.trade_order_ticket_id(), page.orders(0).trade_order_ticket_id());
                   }
                   RPC_RETURN_CODE(0);
                 });
}

CASE_TEST(trade_order, purchase_matching_excludes_other_workers_fetch_locks) {
  constexpr int32_t area = 9;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder,
      [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
        const auto server = logic_config::me()->get_local_server_id();
        atfw::trade::DTradeMarketProductKey product;
        for (int64_t id : {801, 802}) {
          const int64_t unit_price = id == 801 ? 80 : 96;
          auto meta = make_order_meta(ctx, area, id);
          product = meta.trade_product_key();
          auto* purchase = meta.mutable_purchase_order();
          purchase->set_origin_item_count(5);
          purchase->set_left_item_count(5);
          purchase->set_current_unit_price(unit_price);
          purchase->set_origin_price(unit_price * 5);
          purchase->set_left_price(unit_price * 5);
          purchase->mutable_user_key()->set_zone_id(1);
          purchase->mutable_user_key()->set_user_id(kOrderPublisher);
          auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, meta, 1, purchase->origin_price()));
          if (result < 0) RPC_RETURN_CODE(result);
          atfw::trade::SSTradeOrderPublishPurchaseOrderReq publish;
          atfw::trade::SSTradeOrderPublishPurchaseOrderRsp published;
          *publish.mutable_order() = meta;
          CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::publish_purchase_order(
                                ctx, server, 1, kOrderPublisher, publish, published)));
          CASE_EXPECT_EQ(0, published.result_code());
        }

        atfw::trade::SSTradeOrderFetchLockOrderReq lock;
        auto* owner = lock.mutable_fetch_lock_data();
        owner->set_lock_by_server_id(0x14001);
        owner->set_lock_by_server_name("match-worker-a");
        owner->set_lock_type(3);
        owner->mutable_lock_timeout()->set_seconds(std::chrono::system_clock::to_time_t(ctx.logical_now()) + 60);
        auto* selection = lock.add_try_lock();
        *selection->mutable_product_key() = product;
        selection->set_order_type(atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder);
        selection->set_reverse_order(true);
        selection->add_lock_unit()->set_count(1);
        atfw::trade::SSTradeOrderFetchLockOrderRsp locked;
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_try_lock(ctx, server, lock, locked)));
        CASE_EXPECT_EQ(1, locked.locked_size());
        if (locked.locked_size() == 1) {
          CASE_EXPECT_EQ(1, locked.locked(0).lock_unit_size());
          if (locked.locked(0).lock_unit_size() == 1) {
            const auto& unit = locked.locked(0).lock_unit(0);
            CASE_EXPECT_TRUE(unit.has_more_data());
            CASE_EXPECT_EQ(1, unit.order_tickets_size());
            if (unit.order_tickets_size() == 1) CASE_EXPECT_EQ(802, unit.order_tickets(0).trade_order_ticket_id());
          }
        }

        atfw::trade::SSTradeOrderFetchUnlockOrderReq unlock;
        auto* worker = unlock.mutable_check_lock_data();
        worker->set_lock_by_server_id(0x14002);
        worker->set_lock_by_server_name("match-worker-b");
        worker->set_lock_type(3);
        auto* release = unlock.add_unlock();
        *release->mutable_product_key() = product;
        release->add_trade_order_ticket_id(802);
        atfw::trade::SSTradeOrderFetchUnlockOrderRsp unlocked;
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_unlock(ctx, server, unlock, unlocked)));
        CASE_EXPECT_EQ(1, unlocked.unlocked_size());
        if (unlocked.unlocked_size() == 1) CASE_EXPECT_EQ(0, unlocked.unlocked(0).trade_order_ticket_id_size());

        atfw::trade::SSTradeOrderFetchPurchaseOrderReq fetch;
        *fetch.mutable_product_key() = product;
        *fetch.mutable_check_fetch_lock() = *worker;
        fetch.add_slot_ids(kOrderSlot);
        fetch.add_price_id_bound_infos()->set_count(2);
        atfw::trade::SSTradeOrderFetchPurchaseOrderRsp page;
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, server, fetch, page)));
        CASE_EXPECT_EQ(0, page.result_code());
        CASE_EXPECT_EQ(1, page.orders_size());
        if (page.orders_size() == 1) CASE_EXPECT_EQ(801, page.orders(0).trade_order_ticket_id());

        *unlock.mutable_check_lock_data() = *owner;
        unlocked.Clear();
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_unlock(ctx, server, unlock, unlocked)));
        CASE_EXPECT_EQ(1, unlocked.unlocked_size());
        if (unlocked.unlocked_size() == 1) {
          CASE_EXPECT_EQ(1, unlocked.unlocked(0).trade_order_ticket_id_size());
          if (unlocked.unlocked(0).trade_order_ticket_id_size() == 1) {
            CASE_EXPECT_EQ(802, unlocked.unlocked(0).trade_order_ticket_id(0));
          }
        }
        page.Clear();
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, server, fetch, page)));
        CASE_EXPECT_EQ(0, page.result_code());
        CASE_EXPECT_FALSE(page.has_more_data());
        CASE_EXPECT_EQ(2, page.orders_size());
        if (page.orders_size() == 2) {
          CASE_EXPECT_EQ(802, page.orders(0).trade_order_ticket_id());
          CASE_EXPECT_EQ(801, page.orders(1).trade_order_ticket_id());
        }

        // Adjacent ranges are half-open and matched from the higher minimum price first.
        fetch.clear_price_id_bound_infos();
        auto* lower_range = fetch.add_price_id_bound_infos();
        lower_range->mutable_bound_min()->set_price(80);
        lower_range->mutable_bound_max()->set_price(96);
        lower_range->set_count(1);
        auto* upper_range = fetch.add_price_id_bound_infos();
        upper_range->mutable_bound_min()->set_price(96);
        upper_range->set_count(1);
        page.Clear();
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, server, fetch, page)));
        CASE_EXPECT_EQ(0, page.result_code());
        CASE_EXPECT_FALSE(page.has_more_data());
        CASE_EXPECT_EQ(2, page.orders_size());
        if (page.orders_size() == 2) {
          CASE_EXPECT_EQ(802, page.orders(0).trade_order_ticket_id());
          CASE_EXPECT_EQ(801, page.orders(1).trade_order_ticket_id());
        }
        RPC_RETURN_CODE(0);
      });
}

CASE_TEST(trade_order, purchase_price_cursor_keeps_equal_price_orders_in_range) {
  constexpr int32_t area = 73;
  run_order_case(area, atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder,
                 [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
                   constexpr int64_t price = 96;
                   constexpr int64_t quantity = 5;
                   constexpr int64_t excluded_id = 7301, lower_id = 7302, higher_id = 7303;
                   const auto server = logic_config::me()->get_local_server_id();
                   atfw::trade::SSTradeOrderGetOrderReq get;
                   atfw::trade::SSTradeOrderFetchPurchaseOrderReq fetch;
                   for (const auto id : {excluded_id, higher_id, lower_id}) {
                     auto order = make_order_meta(ctx, area, id);
                     order.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
                     auto* purchase = order.mutable_purchase_order();
                     purchase->set_is_fixed(id != lower_id);
                     purchase->set_origin_item_count(quantity);
                     purchase->set_left_item_count(quantity);
                     purchase->set_current_unit_price(price);
                     purchase->set_origin_price(price * quantity);
                     purchase->set_left_price(price * quantity);
                     purchase->mutable_user_key()->set_zone_id(1);
                     purchase->mutable_user_key()->set_user_id(kOrderPublisher);
                     const auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, order, 1, price * quantity));
                     if (result < 0) RPC_RETURN_CODE(result);
                     *get.add_ticket_key() = order_key(order);
                     *fetch.mutable_product_key() = order.trade_product_key();
                   }
                   atfw::trade::SSTradeOrderGetOrderRsp details;
                   auto result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details));
                   if (result < 0) RPC_RETURN_CODE(result);
                   CASE_EXPECT_EQ(3, details.order_detail_size());

                   fetch.add_slot_ids(kOrderSlot);
                   auto* bounds = fetch.add_price_id_bound_infos();
                   bounds->set_count(1);
                   bounds->mutable_bound_min()->set_price(price);
                   bounds->mutable_bound_min()->set_trade_order_ticket_id(lower_id);
                   for (const auto expected_id : {higher_id, lower_id}) {
                     atfw::trade::SSTradeOrderFetchPurchaseOrderRsp page;
                     result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, server, fetch, page));
                     if (result < 0) RPC_RETURN_CODE(result);
                     CASE_EXPECT_EQ(0, page.result_code());
                     CASE_EXPECT_EQ(1, page.orders_size());
                     CASE_EXPECT_EQ(expected_id == higher_id, page.has_more_data());
                     if (page.orders_size() != 1) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
                     const auto& order = page.orders(0);
                     CASE_EXPECT_EQ(expected_id, order.trade_order_ticket_id());
                     CASE_EXPECT_EQ(price, order.purchase_order().current_unit_price());
                     bounds->mutable_bound_max()->set_price(order.purchase_order().current_unit_price());
                     bounds->mutable_bound_max()->set_trade_order_ticket_id(order.trade_order_ticket_id());
                   }
                   atfw::trade::SSTradeOrderFetchPurchaseOrderRsp empty_page;
                   result =
                       RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, server, fetch, empty_page));
                   if (result < 0) RPC_RETURN_CODE(result);
                   CASE_EXPECT_EQ(0, empty_page.result_code());
                   CASE_EXPECT_TRUE(empty_page.orders().empty());
                   CASE_EXPECT_FALSE(empty_page.has_more_data());

                   fetch.clear_price_id_bound_infos();
                   auto* low_range = fetch.add_price_id_bound_infos();
                   low_range->mutable_bound_min()->set_price(price - 1);
                   low_range->mutable_bound_max()->set_price(price);
                   low_range->mutable_bound_max()->set_trade_order_ticket_id(higher_id);
                   low_range->set_count(1);
                   auto* high_range = fetch.add_price_id_bound_infos();
                   high_range->mutable_bound_min()->set_price(price);
                   high_range->mutable_bound_min()->set_trade_order_ticket_id(lower_id);
                   high_range->set_count(1);
                   for (const bool same_start : {false, true}) {
                     if (same_start) {
                       low_range->clear_bound_max();
                       fetch.add_slot_ids(kOrderSlot);
                     }

                     atfw::trade::SSTradeOrderFetchPurchaseOrderRsp page;
                     result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, server, fetch, page));
                     if (result < 0) {
                       RPC_RETURN_CODE(result);
                     }
                     CASE_EXPECT_EQ(0, page.result_code());
                     CASE_EXPECT_TRUE(page.has_more_data());
                     CASE_EXPECT_EQ(same_start ? 1 : 2, page.orders_size());
                     if (page.orders_size() >= 1) {
                       CASE_EXPECT_EQ(higher_id, page.orders(0).trade_order_ticket_id());
                     }
                     if (!same_start && page.orders_size() == 2) {
                       CASE_EXPECT_EQ(lower_id, page.orders(1).trade_order_ticket_id());
                     }
                   }

                   low_range->mutable_bound_min()->set_price(price);
                   low_range->mutable_bound_max()->set_price(price);
                   low_range->mutable_bound_max()->set_trade_order_ticket_id(lower_id);
                   high_range->set_count(2);
                   atfw::trade::SSTradeOrderFetchPurchaseOrderRsp adjacent;
                   result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, server, fetch, adjacent));
                   if (result < 0) {
                     RPC_RETURN_CODE(result);
                   }
                   CASE_EXPECT_EQ(0, adjacent.result_code());
                   CASE_EXPECT_FALSE(adjacent.has_more_data());
                   CASE_EXPECT_EQ(3, adjacent.orders_size());
                   if (adjacent.orders_size() == 3) {
                     CASE_EXPECT_EQ(higher_id, adjacent.orders(0).trade_order_ticket_id());
                     CASE_EXPECT_EQ(lower_id, adjacent.orders(1).trade_order_ticket_id());
                     CASE_EXPECT_EQ(excluded_id, adjacent.orders(2).trade_order_ticket_id());
                   }

                   // 普通拉取能看到全部三张单。预购时首尾的一口价单都不占页，也不产生下一页。
                   fetch.mutable_check_fetch_lock()->set_lock_type(
                       static_cast<uint32_t>(trade_matchmaking::lock_type::preorder_purchase));
                   fetch.clear_price_id_bound_infos();
                   auto* preorder_range = fetch.add_price_id_bound_infos();
                   preorder_range->set_count(1);
                   preorder_range->mutable_bound_min()->set_price(price);
                   atfw::trade::SSTradeOrderFetchPurchaseOrderRsp preorder;
                   result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, server, fetch, preorder));
                   if (result < 0) {
                     RPC_RETURN_CODE(result);
                   }
                   CASE_EXPECT_EQ(0, preorder.result_code());
                   CASE_EXPECT_FALSE(preorder.has_more_data());
                   CASE_EXPECT_EQ(1, preorder.orders_size());
                   if (preorder.orders_size() == 1) {
                     CASE_EXPECT_EQ(lower_id, preorder.orders(0).trade_order_ticket_id());
                   }
                   RPC_RETURN_CODE(0);
                 });
}

CASE_TEST(trade_order, purchase_fetch_applies_the_price_cursor_in_each_slot) {
  constexpr int32_t area = 104;
  constexpr auto purchase_type = atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder;
  atfw::trade::DTradeMarketProductKey product;
  product.set_area_code(area);
  product.set_trade_market_id(kOrderMarket);
  product.set_trade_product_id(kOrderProduct);
  const auto first_slot = atfw::trade_api::get_purchase_slot_id(product, 0);
  const auto second_slot = atfw::trade_api::get_purchase_slot_id(product, 1);
  CASE_EXPECT_NE(first_slot, second_slot);
  if (first_slot == second_slot) {
    return;
  }
  run_order_case(
      area, purchase_type,
      [&](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
        constexpr int64_t cheaper_id = 10401, first_slot_id = 10402, second_slot_id = 10403;
        const auto server = logic_config::me()->get_local_server_id();
        auto close_second_slot =
            gsl::finally([&] { trade_order_slot_recovery_test::close_order_slot(ctx, area, second_slot); });
        auto result = RPC_AWAIT_CODE_RESULT(
            trade_order_slot_recovery_test::open_order_slot(ctx, area, second_slot, purchase_type));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }

        atfw::trade::SSTradeOrderGetOrderReq get;
        atfw::trade::SSTradeOrderFetchPurchaseOrderReq fetch;
        *fetch.mutable_product_key() = product;
        for (const auto& order_price :
             {std::make_pair(cheaper_id, 80), std::make_pair(first_slot_id, 90), std::make_pair(second_slot_id, 120)}) {
          auto meta = make_order_meta(ctx, area, order_price.first);
          meta.set_slot_id(order_price.first == second_slot_id ? second_slot : first_slot);
          meta.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
          auto* purchase = meta.mutable_purchase_order();
          purchase->set_origin_item_count(5);
          purchase->set_left_item_count(5);
          purchase->set_origin_price(order_price.second * 5);
          purchase->set_left_price(order_price.second * 5);
          purchase->set_current_unit_price(order_price.second);
          purchase->mutable_user_key()->set_zone_id(1);
          purchase->mutable_user_key()->set_user_id(kOrderPublisher);
          result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, meta, 1, purchase->origin_price()));
          if (result < 0) {
            RPC_RETURN_CODE(result);
          }
          *get.add_ticket_key() = order_key(meta);
        }
        atfw::trade::SSTradeOrderGetOrderRsp details;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        CASE_EXPECT_EQ(3, details.order_detail_size());

        fetch.add_slot_ids(first_slot);
        fetch.add_slot_ids(second_slot);
        auto* bounds = fetch.add_price_id_bound_infos();
        bounds->mutable_bound_min()->set_price(80);
        bounds->set_count(1);
        atfw::trade::SSTradeOrderFetchPurchaseOrderRsp page;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, server, fetch, page));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        CASE_EXPECT_EQ(0, page.result_code());
        CASE_EXPECT_TRUE(page.has_more_data());
        CASE_EXPECT_EQ(2, page.orders_size());
        if (page.orders_size() == 2) {
          CASE_EXPECT_EQ(first_slot_id, page.orders(0).trade_order_ticket_id());
          CASE_EXPECT_EQ(first_slot, page.orders(0).slot_id());
          CASE_EXPECT_EQ(second_slot_id, page.orders(1).trade_order_ticket_id());
          CASE_EXPECT_EQ(second_slot, page.orders(1).slot_id());
        }
        // 第二个分片进入切主保护期时，不应把其仍在内存中的买单返回给撮合服。
        trade_order_slot_recovery_test::protect_slot_order_type(ctx, get.ticket_key(2));
        atfw::trade::SSTradeOrderFetchPurchaseOrderRsp partial;
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, server, fetch, partial)));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY, partial.result_code());
        CASE_EXPECT_TRUE(partial.has_more_data());
        CASE_EXPECT_EQ(1, partial.orders_size());
        if (partial.orders_size() == 1) {
          CASE_EXPECT_EQ(first_slot_id, partial.orders(0).trade_order_ticket_id());
        }
        RPC_RETURN_CODE(0);
      },
      first_slot);
}

CASE_TEST(trade_order, batch_fetch_lock_preserves_valid_products_and_price_cursor) {
  constexpr int32_t area = 101;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
        constexpr int64_t first_id = 10101;
        constexpr int64_t next_id = 10102;
        constexpr int64_t upper_bound_id = 10103;
        constexpr int64_t other_product_id = 10104;
        constexpr int64_t price = 100;
        const auto first = make_sale(ctx, area, first_id, price);
        auto other = make_sale(ctx, area, other_product_id, 90);
        other.mutable_trade_product_key()->set_trade_product_id(kOrderProduct + 1);
        for (const auto& order :
             {make_sale(ctx, area, upper_bound_id, price), other, make_sale(ctx, area, next_id, price), first}) {
          const auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, order));
          if (result < 0) {
            RPC_RETURN_CODE(result);
          }
        }

        atfw::trade::SSTradeOrderFetchLockOrderReq request;
        auto* owner = request.mutable_fetch_lock_data();
        owner->set_lock_by_server_id(0x14001);
        owner->set_lock_by_server_name("match-worker-a");
        owner->set_lock_type(3);
        *owner->mutable_lock_timeout() = protobuf_from_system_clock(ctx.logical_now() + std::chrono::minutes{1});

        auto* first_product = request.add_try_lock();
        *first_product->mutable_product_key() = first.trade_product_key();
        first_product->set_order_type(first.type_case());
        auto* bounds = first_product->add_lock_unit();
        bounds->mutable_bound_min()->set_price(price);
        bounds->mutable_bound_min()->set_trade_order_ticket_id(first_id);
        bounds->mutable_bound_max()->set_price(price);
        bounds->mutable_bound_max()->set_trade_order_ticket_id(upper_bound_id);
        bounds->set_count(1);
        auto* next_bounds = first_product->add_lock_unit();
        *next_bounds = *bounds;
        next_bounds->mutable_bound_min()->set_trade_order_ticket_id(next_id);
        next_bounds->set_count(2);

        auto invalid_product = *first_product;
        invalid_product.mutable_product_key()->set_area_code(-1);
        *request.add_try_lock() = invalid_product;
        auto* second_product = request.add_try_lock();
        *second_product->mutable_product_key() = other.trade_product_key();
        second_product->set_order_type(other.type_case());
        second_product->add_lock_unit()->set_count(1);
        *request.add_try_lock() = invalid_product;

        const auto server = logic_config::me()->get_local_server_id();
        atfw::trade::SSTradeOrderFetchLockOrderRsp locked;
        auto result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_try_lock(ctx, server, request, locked));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        CASE_EXPECT_EQ(1, locked.invalid_area_codes_size());
        if (locked.invalid_area_codes_size() == 1) {
          CASE_EXPECT_EQ(-1, locked.invalid_area_codes(0));
        }
        CASE_EXPECT_EQ(2, locked.locked_size());
        if (locked.locked_size() != 2) {
          RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        }
        const std::initializer_list<int64_t> first_product_ids{first_id, next_id};
        const std::initializer_list<int64_t> second_product_ids{other_product_id};
        for (int index = 0; index < locked.locked_size(); ++index) {
          const auto& product = locked.locked(index);
          const auto& expected = index == 0 ? first : other;
          const auto& expected_ids = index == 0 ? first_product_ids : second_product_ids;
          CASE_EXPECT_EQ(expected.trade_product_key().area_code(), product.product_key().area_code());
          CASE_EXPECT_EQ(kOrderMarket, product.product_key().trade_market_id());
          CASE_EXPECT_EQ(expected.trade_product_key().trade_product_id(), product.product_key().trade_product_id());
          CASE_EXPECT_EQ(expected.type_case(), product.order_type());
          CASE_EXPECT_EQ(static_cast<int>(expected_ids.size()), product.lock_unit_size());
          if (product.lock_unit_size() != static_cast<int>(expected_ids.size())) {
            continue;
          }
          int unit_index = 0;
          for (const auto expected_id : expected_ids) {
            const auto& unit = product.lock_unit(unit_index);
            CASE_EXPECT_EQ(index == 0 && unit_index == 0, unit.has_more_data());
            CASE_EXPECT_EQ(1, unit.order_tickets_size());
            if (unit.order_tickets_size() == 1) {
              CASE_EXPECT_EQ(expected_id, unit.order_tickets(0).trade_order_ticket_id());
            }
            ++unit_index;
          }
        }

        // The order on the exclusive upper bound remains available to other workers.
        atfw::trade::SSTradeOrderFetchSalesOrderReq fetch;
        *fetch.mutable_product_key() = first.trade_product_key();
        fetch.add_slot_ids(kOrderSlot);
        fetch.mutable_price_id_bound_info()->set_count(3);
        atfw::trade::SSTradeOrderFetchSalesOrderRsp page;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_sales_order(ctx, server, fetch, page));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        CASE_EXPECT_EQ(0, page.result_code());
        CASE_EXPECT_FALSE(page.has_more_data());
        CASE_EXPECT_EQ(1, page.orders_size());
        if (page.orders_size() == 1) {
          CASE_EXPECT_EQ(upper_bound_id, page.orders(0).trade_order_ticket_id());
        }
        RPC_RETURN_CODE(0);
      });
}

CASE_TEST(trade_order, fetch_try_lock_returns_each_ticket_once_across_overlapping_ranges) {
  constexpr int32_t area = 110;
  run_order_case(area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
                 [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
                   constexpr int64_t order_id = 11001;
                   constexpr int64_t additional_id = 11002;
                   const auto sale = make_sale(ctx, area, order_id, 90);
                   auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
                   if (result < 0) {
                     RPC_RETURN_CODE(result);
                   }
                   result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, make_sale(ctx, area, additional_id, 95)));
                   if (result < 0) {
                     RPC_RETURN_CODE(result);
                   }

                   const auto server = logic_config::me()->get_local_server_id();
                   atfw::trade::SSTradeOrderFetchLockOrderReq request;
                   auto* owner = request.mutable_fetch_lock_data();
                   owner->set_lock_by_server_id(0x14001);
                   owner->set_lock_by_server_name("match-worker-a");
                   owner->set_lock_type(3);
                   *owner->mutable_lock_timeout() =
                       protobuf_from_system_clock(ctx.logical_now() + std::chrono::minutes{1});
                   auto* product = request.add_try_lock();
                   *product->mutable_product_key() = sale.trade_product_key();
                   product->set_order_type(sale.type_case());
                   for (const auto minimum : {85, 80}) {
                     auto* range = product->add_lock_unit();
                     range->mutable_bound_min()->set_price(minimum);
                     range->mutable_bound_max()->set_price(92);
                     range->set_count(1);
                   }
                   auto* repeated = request.add_try_lock();
                   *repeated = *product;
                   for (auto& range : *repeated->mutable_lock_unit()) {
                     range.mutable_bound_max()->set_price(100);
                   }

                   for (const bool reverse : {false, true}) {
                     product->set_reverse_order(reverse);
                     repeated->set_reverse_order(!reverse);
                     atfw::trade::SSTradeOrderFetchLockOrderRsp locked;
                     result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_try_lock(ctx, server, request, locked));
                     if (result < 0) {
                       RPC_RETURN_CODE(result);
                     }
                     CASE_EXPECT_EQ(2, locked.locked_size());
                     if (locked.locked_size() != 2) {
                       RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
                     }
                     int selected_count = 0;
                     for (const auto& locked_product : locked.locked()) {
                       CASE_EXPECT_EQ(2, locked_product.lock_unit_size());
                       for (const auto& range : locked_product.lock_unit()) {
                         CASE_EXPECT_FALSE(range.has_more_data());
                         selected_count += range.order_tickets_size();
                       }
                     }
                     CASE_EXPECT_EQ(2, selected_count);
                     if (locked.locked(0).lock_unit_size() == 2) {
                       const auto& first_range = locked.locked(0).lock_unit(0);
                       CASE_EXPECT_EQ(reverse ? 85 : 80, first_range.price_id_bound_info().bound_min().price());
                       CASE_EXPECT_EQ(1, first_range.order_tickets_size());
                       if (first_range.order_tickets_size() == 1) {
                         CASE_EXPECT_EQ(order_id, first_range.order_tickets(0).trade_order_ticket_id());
                       }
                     }
                     if (locked.locked(1).lock_unit_size() == 2) {
                       const auto& first_range = locked.locked(1).lock_unit(0);
                       CASE_EXPECT_EQ(1, first_range.order_tickets_size());
                       if (first_range.order_tickets_size() == 1) {
                         CASE_EXPECT_EQ(additional_id, first_range.order_tickets(0).trade_order_ticket_id());
                       }
                     }
                   }
                   RPC_RETURN_CODE(0);
                 });
}

CASE_TEST(trade_order, fetch_try_lock_rejects_missing_owner_and_matches_id_after_rename) {
  constexpr int32_t area = 107;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
        constexpr int64_t order_id = 10701;
        const auto sale = make_sale(ctx, area, order_id, 90);
        auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }

        const auto server = logic_config::me()->get_local_server_id();
        atfw::trade::SSTradeOrderFetchLockOrderReq request;
        auto* owner = request.mutable_fetch_lock_data();
        owner->set_lock_type(3);
        *owner->mutable_lock_timeout() = protobuf_from_system_clock(ctx.logical_now() + std::chrono::minutes{1});
        auto* selection = request.add_try_lock();
        *selection->mutable_product_key() = sale.trade_product_key();
        selection->set_order_type(sale.type_case());
        selection->add_lock_unit()->set_count(1);

        atfw::trade::SSTradeOrderFetchLockOrderRsp rejected;
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM,
                       RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_try_lock(ctx, server, request, rejected)));
        CASE_EXPECT_TRUE(rejected.locked().empty());

        owner->set_lock_by_server_id(0x14001);
        owner->set_lock_by_server_name("match-worker-a");
        const auto deadline = owner->lock_timeout();
        *owner->mutable_lock_timeout() = protobuf_from_system_clock(ctx.logical_now() - std::chrono::seconds{1});
        atfw::trade::SSTradeOrderFetchLockOrderRsp expired;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_try_lock(ctx, server, request, expired));
        CASE_EXPECT_EQ(0, result);
        CASE_EXPECT_EQ(1, expired.locked_size());
        if (expired.locked_size() == 1) {
          CASE_EXPECT_EQ(1, expired.locked(0).lock_unit_size());
          for (const auto& range : expired.locked(0).lock_unit()) {
            CASE_EXPECT_TRUE(range.order_tickets().empty());
            CASE_EXPECT_FALSE(range.has_more_data());
          }
        }
        *owner->mutable_lock_timeout() = deadline;

        for (const auto* name : {"match-worker-a", "match-worker-renamed"}) {
          owner->set_lock_by_server_name(name);
          atfw::trade::SSTradeOrderFetchLockOrderRsp locked;
          result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_try_lock(ctx, server, request, locked));
          if (result < 0) {
            RPC_RETURN_CODE(result);
          }
          CASE_EXPECT_EQ(1, locked.locked_size());
          if (locked.locked_size() == 1) {
            const auto& product = locked.locked(0);
            CASE_EXPECT_EQ(1, product.lock_unit_size());
            if (product.lock_unit_size() == 1) {
              const auto& unit = product.lock_unit(0);
              CASE_EXPECT_FALSE(unit.has_more_data());
              CASE_EXPECT_EQ(1, unit.order_tickets_size());
              if (unit.order_tickets_size() == 1) {
                CASE_EXPECT_EQ(order_id, unit.order_tickets(0).trade_order_ticket_id());
              }
            }
          }
        }

        RPC_RETURN_CODE(0);
      });
}

CASE_TEST(trade_order, renewed_fetch_lock_survives_original_deadline_and_ignores_stale_unlock) {
  constexpr int32_t area = 89;
  constexpr auto sales = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  run_order_case(area, sales, [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
    constexpr int64_t order_id = 8901;
    constexpr uint64_t first_worker = 0x14001, next_worker = 0x14002;
    constexpr uint32_t lock_type = 3;
    const auto server = logic_config::me()->get_local_server_id();
    const auto sale = make_sale(ctx, area, order_id, 80);
    auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }

    const auto now = ctx.logical_now();
    const auto original_deadline = now + std::chrono::seconds{30};
    const auto renewed_deadline = now + std::chrono::seconds{90};
    const auto next_deadline = now + std::chrono::minutes{3};
    atfw::trade::trade_order_fetch_lock_data first_owner;
    first_owner.set_lock_by_server_id(first_worker);
    first_owner.set_lock_by_server_name("match-worker-a");
    first_owner.set_lock_type(lock_type);
    *first_owner.mutable_lock_timeout() = protobuf_from_system_clock(original_deadline);
    auto next_owner = first_owner;
    next_owner.set_lock_by_server_id(next_worker);
    next_owner.set_lock_by_server_name("match-worker-b");
    *next_owner.mutable_lock_timeout() = protobuf_from_system_clock(next_deadline);

    atfw::trade::SSTradeOrderFetchLockOrderReq request;
    auto* selection = request.add_try_lock();
    *selection->mutable_product_key() = sale.trade_product_key();
    selection->set_order_type(sales);
    selection->add_lock_unit()->set_count(1);
    const auto check_acquire = [&](const atfw::trade::trade_order_fetch_lock_data& owner,
                                   bool should_lock) -> rpc::result_code_type {
      *request.mutable_fetch_lock_data() = owner;
      atfw::trade::SSTradeOrderFetchLockOrderRsp response;
      const auto code = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_try_lock(ctx, server, request, response));
      if (code < 0) {
        RPC_RETURN_CODE(code);
      }
      CASE_EXPECT_EQ(1, response.locked_size());
      if (response.locked_size() != 1) {
        RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
      }
      const auto& locked = response.locked(0);
      CASE_EXPECT_EQ(1, locked.lock_unit_size());
      if (locked.lock_unit_size() != 1) {
        RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
      }
      const auto& unit = locked.lock_unit(0);
      CASE_EXPECT_FALSE(unit.has_more_data());
      CASE_EXPECT_EQ(should_lock ? 1 : 0, unit.order_tickets_size());
      if (should_lock && unit.order_tickets_size() == 1) {
        CASE_EXPECT_EQ(order_id, unit.order_tickets(0).trade_order_ticket_id());
      }
      RPC_RETURN_CODE(0);
    };
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check_acquire(first_owner, true)));
    atfw::trade::SSTradeOrderFetchUnlockOrderReq unlock;
    *unlock.mutable_check_lock_data() = first_owner;
    auto* release = unlock.add_unlock();
    *release->mutable_product_key() = sale.trade_product_key();
    release->add_trade_order_ticket_id(order_id);
    *first_owner.mutable_lock_timeout() = protobuf_from_system_clock(renewed_deadline);
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check_acquire(first_owner, true)));

    // 同一节点续锁后，旧截止时间不能释放新锁。
    atfw::trade::SSTradeOrderFetchUnlockOrderRsp stale;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_unlock(ctx, server, unlock, stale));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(1, stale.unlocked_size());
    if (stale.unlocked_size() == 1) {
      CASE_EXPECT_TRUE(stale.unlocked(0).trade_order_ticket_id().empty());
    }
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check_acquire(next_owner, false)));

    using clock = atfw::util::time::time_utility;
    const auto offset = clock::get_global_now_offset();
    auto restore_clock = gsl::finally([offset] { clock::set_global_now_offset(offset); });
    const auto advance_past = [&](std::chrono::system_clock::time_point deadline) {
      const auto past_deadline = deadline + std::chrono::seconds{1};
      clock::set_global_now_offset(clock::get_global_now_offset() + (past_deadline - ctx.logical_now()));
    };
    advance_past(original_deadline);
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check_acquire(next_owner, false)));
    advance_past(renewed_deadline);
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check_acquire(next_owner, true)));

    *unlock.mutable_check_lock_data() = first_owner;
    atfw::trade::SSTradeOrderFetchUnlockOrderRsp released;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_unlock(ctx, server, unlock, released));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(1, released.unlocked_size());
    if (released.unlocked_size() == 1) {
      CASE_EXPECT_TRUE(released.unlocked(0).trade_order_ticket_id().empty());
    }

    *first_owner.mutable_lock_timeout() = next_owner.lock_timeout();
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check_acquire(first_owner, false)));
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check_acquire(next_owner, true)));
    RPC_RETURN_CODE(0);
  });
}

CASE_TEST(trade_order, fetch_unlock_requires_matching_type_and_returns_each_released_ticket_once) {
  constexpr int32_t area = 102;
  run_order_case(area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
                 [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
                   constexpr int64_t order_id = 10201;
                   const auto sale = make_sale(ctx, area, order_id, 90);
                   auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
                   if (result < 0) {
                     RPC_RETURN_CODE(result);
                   }

                   const auto server = logic_config::me()->get_local_server_id();
                   atfw::trade::SSTradeOrderFetchLockOrderReq lock;
                   auto* owner = lock.mutable_fetch_lock_data();
                   owner->set_lock_by_server_id(0x14001);
                   owner->set_lock_by_server_name("match-worker-a");
                   owner->set_lock_type(3);
                   *owner->mutable_lock_timeout() =
                       protobuf_from_system_clock(ctx.logical_now() + std::chrono::minutes{1});
                   auto* selection = lock.add_try_lock();
                   *selection->mutable_product_key() = sale.trade_product_key();
                   selection->set_order_type(sale.type_case());
                   selection->add_lock_unit()->set_count(1);

                   atfw::trade::SSTradeOrderFetchLockOrderRsp locked;
                   result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_try_lock(ctx, server, lock, locked));
                   if (result < 0) {
                     RPC_RETURN_CODE(result);
                   }
                   CASE_EXPECT_EQ(1, locked.locked_size());
                   if (locked.locked_size() != 1) {
                     RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
                   }
                   const auto& product = locked.locked(0);
                   CASE_EXPECT_EQ(1, product.lock_unit_size());
                   if (product.lock_unit_size() != 1) {
                     RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
                   }
                   CASE_EXPECT_EQ(1, product.lock_unit(0).order_tickets_size());
                   if (product.lock_unit(0).order_tickets_size() != 1) {
                     RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
                   }
                   CASE_EXPECT_EQ(order_id, product.lock_unit(0).order_tickets(0).trade_order_ticket_id());

                   atfw::trade::SSTradeOrderFetchUnlockOrderReq unlock;
                   *unlock.mutable_check_lock_data() = *owner;
                   unlock.mutable_check_lock_data()->clear_lock_by_server_id();
                   unlock.mutable_check_lock_data()->clear_lock_timeout();
                   auto* release = unlock.add_unlock();
                   *release->mutable_product_key() = sale.trade_product_key();
                   release->mutable_product_key()->set_trade_product_id(kOrderProduct + 1);
                   release->add_trade_order_ticket_id(order_id + 1);
                   release->add_trade_order_ticket_id(order_id);
                   release->add_trade_order_ticket_id(order_id);
                   auto* repeat = unlock.add_unlock();
                   *repeat->mutable_product_key() = sale.trade_product_key();
                   repeat->add_trade_order_ticket_id(order_id);
                   const std::pair<uint32_t, int> attempts[] = {{4U, 0}, {3U, 1}, {3U, 0}};
                   for (const auto& attempt : attempts) {
                     unlock.mutable_check_lock_data()->set_lock_type(attempt.first);
                     atfw::trade::SSTradeOrderFetchUnlockOrderRsp unlocked;
                     result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_unlock(ctx, server, unlock, unlocked));
                     if (result < 0) {
                       RPC_RETURN_CODE(result);
                     }
                     CASE_EXPECT_EQ(2, unlocked.unlocked_size());
                     if (unlocked.unlocked_size() != 2) {
                       RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
                     }
                     for (int index = 0; index < unlocked.unlocked_size(); ++index) {
                       CASE_EXPECT_EQ(unlock.unlock(index).product_key().SerializeAsString(),
                                      unlocked.unlocked(index).product_key().SerializeAsString());
                     }
                     CASE_EXPECT_TRUE(unlocked.unlocked(1).trade_order_ticket_id().empty());
                     const auto& ids = unlocked.unlocked(0).trade_order_ticket_id();
                     CASE_EXPECT_EQ(attempt.second, ids.size());
                     if (ids.size() == 1) {
                       CASE_EXPECT_EQ(order_id, ids.Get(0));
                     }
                   }

                   atfw::trade::SSTradeOrderFetchSalesOrderReq fetch;
                   *fetch.mutable_product_key() = sale.trade_product_key();
                   fetch.add_slot_ids(kOrderSlot);
                   fetch.mutable_price_id_bound_info()->set_count(1);
                   atfw::trade::SSTradeOrderFetchSalesOrderRsp page;
                   result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_sales_order(ctx, server, fetch, page));
                   if (result < 0) {
                     RPC_RETURN_CODE(result);
                   }
                   CASE_EXPECT_EQ(0, page.result_code());
                   CASE_EXPECT_EQ(1, page.orders_size());
                   if (page.orders_size() == 1) {
                     CASE_EXPECT_EQ(order_id, page.orders(0).trade_order_ticket_id());
                   }
                   RPC_RETURN_CODE(0);
                 });
}

CASE_TEST(trade_order, sales_fetch_recovers_live_and_expired_locks) {
  constexpr int32_t area = 21;
  run_order_case(area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
                 [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
                   constexpr int64_t expired_id = 1901;
                   constexpr int64_t active_id = 1902;
                   constexpr uint32_t lock_type = 3;
                   const auto server = logic_config::me()->get_local_server_id();
                   const auto now = std::chrono::system_clock::to_time_t(ctx.logical_now());
                   atfw::trade::trade_order_fetch_lock_data previous;
                   previous.set_lock_by_server_id(0x14001);
                   previous.set_lock_by_server_name("match-worker-a");
                   previous.set_lock_type(lock_type);

                   atfw::trade::DTradeMarketProductKey product;
                   atfw::trade::SSTradeOrderGetOrderReq get;
                   for (const auto id : {expired_id, active_id}) {
                     auto sale = make_sale(ctx, area, id, id == expired_id ? 80 : 96);
                     sale.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
                     product = sale.trade_product_key();
                     previous.mutable_lock_timeout()->set_seconds(id == expired_id ? now - 1 : now + 60);
                     const auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, sale, kOrderProduct, 5, &previous));
                     if (result < 0) RPC_RETURN_CODE(result);
                     *get.add_ticket_key() = order_key(sale);
                   }
                   atfw::trade::SSTradeOrderGetOrderRsp details;
                   auto result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details));
                   if (result < 0) RPC_RETURN_CODE(result);
                   CASE_EXPECT_EQ(2, details.order_detail_size());

                   atfw::trade::SSTradeOrderFetchSalesOrderReq fetch;
                   *fetch.mutable_product_key() = product;
                   fetch.add_slot_ids(kOrderSlot);
                   fetch.mutable_price_id_bound_info()->set_count(2);
                   const auto expect_visible = [&](const std::vector<int64_t>& expected) -> rpc::result_code_type {
                     atfw::trade::SSTradeOrderFetchSalesOrderRsp page;
                     const auto status =
                         RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_sales_order(ctx, server, fetch, page));
                     if (status < 0) RPC_RETURN_CODE(status);
                     CASE_EXPECT_EQ(0, page.result_code());
                     CASE_EXPECT_FALSE(page.has_more_data());
                     std::vector<int64_t> actual;
                     for (const auto& order : page.orders()) {
                       actual.push_back(order.trade_order_ticket_id());
                     }
                     CASE_EXPECT_TRUE(expected == actual);
                     RPC_RETURN_CODE(0);
                   };
                   result = RPC_AWAIT_CODE_RESULT(expect_visible({expired_id}));
                   if (result < 0) RPC_RETURN_CODE(result);

                   atfw::trade::SSTradeOrderFetchLockOrderReq lock;
                   auto* worker = lock.mutable_fetch_lock_data();
                   worker->set_lock_by_server_id(0x14002);
                   worker->set_lock_by_server_name("match-worker-b");
                   worker->set_lock_type(lock_type);
                   worker->mutable_lock_timeout()->set_seconds(now + 60);
                   auto* selection = lock.add_try_lock();
                   *selection->mutable_product_key() = product;
                   selection->set_order_type(atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
                   selection->add_lock_unit()->set_count(2);
                   atfw::trade::SSTradeOrderFetchLockOrderRsp locked;
                   result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_try_lock(ctx, server, lock, locked));
                   if (result < 0) RPC_RETURN_CODE(result);
                   CASE_EXPECT_EQ(1, locked.locked_size());
                   if (locked.locked_size() == 1 && locked.locked(0).lock_unit_size() == 1) {
                     const auto& unit = locked.locked(0).lock_unit(0);
                     CASE_EXPECT_EQ(1, unit.order_tickets_size());
                     if (unit.order_tickets_size() == 1)
                       CASE_EXPECT_EQ(expired_id, unit.order_tickets(0).trade_order_ticket_id());
                   } else {
                     RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
                   }
                   result = RPC_AWAIT_CODE_RESULT(expect_visible({}));
                   if (result < 0) RPC_RETURN_CODE(result);

                   atfw::trade::SSTradeOrderFetchUnlockOrderReq unlock;
                   *unlock.mutable_check_lock_data() = previous;
                   auto* selection_to_release = unlock.add_unlock();
                   *selection_to_release->mutable_product_key() = product;
                   selection_to_release->add_trade_order_ticket_id(expired_id);
                   selection_to_release->add_trade_order_ticket_id(active_id);
                   atfw::trade::SSTradeOrderFetchUnlockOrderRsp unlocked;
                   unlock.mutable_check_lock_data()->set_lock_type(lock_type + 1);
                   result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_unlock(ctx, server, unlock, unlocked));
                   if (result < 0) RPC_RETURN_CODE(result);
                   CASE_EXPECT_EQ(1, unlocked.unlocked_size());
                   if (unlocked.unlocked_size() == 1)
                     CASE_EXPECT_EQ(0, unlocked.unlocked(0).trade_order_ticket_id_size());

                   unlocked.Clear();
                   unlock.mutable_check_lock_data()->set_lock_type(lock_type);
                   result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_unlock(ctx, server, unlock, unlocked));
                   if (result < 0) RPC_RETURN_CODE(result);
                   CASE_EXPECT_EQ(1, unlocked.unlocked_size());
                   if (unlocked.unlocked_size() == 1) {
                     CASE_EXPECT_EQ(1, unlocked.unlocked(0).trade_order_ticket_id_size());
                     if (unlocked.unlocked(0).trade_order_ticket_id_size() == 1) {
                       CASE_EXPECT_EQ(active_id, unlocked.unlocked(0).trade_order_ticket_id(0));
                     }
                   }
                   result = RPC_AWAIT_CODE_RESULT(expect_visible({active_id}));
                   if (result < 0) RPC_RETURN_CODE(result);
                   *fetch.mutable_check_fetch_lock() = *worker;
                   RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(expect_visible({expired_id, active_id})));
                 });
}

namespace {
void run_persisted_fetch_lock_release(bool rebind) {
  constexpr int32_t area = 64;
  constexpr auto sales = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  run_order_case(area, sales, [rebind](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
    auto restore_config = gsl::finally([] { logic_config::me()->set_server_instance_config_loader(nullptr); });
    logic_config::me()->set_server_instance_config_loader(
        [](atfw::atapp::app&, logic_config&, logic_config::server_instance_config_ptr& config) {
          auto settings = atfw::component::memory::stl::make_strong_rc<atfw::trade::config::tradesvr_order_cfg>();
          settings->set_order_ticket_fetch_lock_save_db(true);
          config = atfw::util::memory::static_pointer_cast<google::protobuf::Message>(settings);
        });
    const auto configured = logic_config::me()->reload(*runtime.get_app());
    if (configured < 0) RPC_RETURN_CODE(configured);

    const auto server = logic_config::me()->get_local_server_id();
    auto sale = make_sale(ctx, area, 6201, 80);
    sale.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
    atfw::trade::trade_order_fetch_lock_data lock;
    lock.set_lock_by_server_id(0x14001);
    lock.set_lock_by_server_name("match-worker-a");
    lock.set_lock_type(3);
    *lock.mutable_lock_timeout() = protobuf_from_system_clock(ctx.logical_now() + std::chrono::minutes{1});
    auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, sale, kOrderProduct, 5, &lock));
    if (result < 0) RPC_RETURN_CODE(result);
    atfw::trade::SSTradeOrderGetOrderReq get;
    *get.add_ticket_key() = order_key(sale);
    atfw::trade::SSTradeOrderGetOrderRsp detail;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, detail));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(1, detail.order_detail_size());

    atfw::trade::SSTradeOrderFetchUnlockOrderReq unlock;
    *unlock.mutable_check_lock_data() = lock;
    auto* selection = unlock.add_unlock();
    *selection->mutable_product_key() = sale.trade_product_key();
    selection->add_trade_order_ticket_id(sale.trade_order_ticket_id());
    detail_table stored;
    uint64_t version = 0;
    order_ticket::ptr_type ticket;
    if (rebind) {
      atfw::trade::SSTradeOrderFetchLockOrderReq relock;
      *relock.mutable_fetch_lock_data() = lock;
      relock.mutable_fetch_lock_data()->set_lock_by_server_id(0x14003);
      *relock.mutable_fetch_lock_data()->mutable_lock_timeout() =
          protobuf_from_system_clock(ctx.logical_now() + std::chrono::minutes{2});
      relock.mutable_fetch_lock_data()->mutable_lock_timeout()->set_nanos(1);
      auto* target = relock.add_try_lock();
      *target->mutable_product_key() = sale.trade_product_key();
      target->set_order_type(sales);
      target->add_lock_unit()->set_count(1);
      atfw::trade::SSTradeOrderFetchLockOrderRsp rebound;
      relock.mutable_fetch_lock_data()->set_lock_type(lock.lock_type() + 1);
      result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_try_lock(ctx, server, relock, rebound));
      if (result < 0) RPC_RETURN_CODE(result);
      CASE_EXPECT_EQ(1, rebound.locked_size());
      if (rebound.locked_size() == 1) {
        CASE_EXPECT_EQ(1, rebound.locked(0).lock_unit_size());
        if (rebound.locked(0).lock_unit_size() == 1) {
          CASE_EXPECT_TRUE(rebound.locked(0).lock_unit(0).order_tickets().empty());
        }
      }

      relock.mutable_fetch_lock_data()->set_lock_type(lock.lock_type());
      rebound.Clear();
      result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_try_lock(ctx, server, relock, rebound));
      if (result < 0) RPC_RETURN_CODE(result);
      if (rebound.locked_size() != 1 || rebound.locked(0).lock_unit_size() != 1 ||
          rebound.locked(0).lock_unit(0).order_tickets_size() != 1) {
        RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
      }
      CASE_EXPECT_EQ(sale.trade_order_ticket_id(),
                     rebound.locked(0).lock_unit(0).order_tickets(0).trade_order_ticket_id());

      result = RPC_AWAIT_CODE_RESULT(
          global_order_manager::me()->mutable_writeable_order_ticket(ctx, get.ticket_key(0), ticket));
      if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
      if (ticket->is_db_dirty()) {
        result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
        if (result < 0) RPC_RETURN_CODE(result);
      }
      result = RPC_AWAIT_CODE_RESULT(
          rpc::db::table_trade_order_ticket_detail::get_all(ctx, logic_config::me()->get_deployment_environment_name(),
                                                            area, sale.trade_order_ticket_id(), stored, version));
      if (result < 0) RPC_RETURN_CODE(result);
      CASE_EXPECT_GT(version, 1U);
      const auto& saved = stored.order_detail_unstable().fetch_lock();
      CASE_EXPECT_EQ(relock.fetch_lock_data().lock_by_server_id(), saved.lock_by_server_id());
      CASE_EXPECT_EQ(lock.lock_by_server_name(), saved.lock_by_server_name());
      CASE_EXPECT_EQ(lock.lock_type(), saved.lock_type());
      CASE_EXPECT_EQ(relock.fetch_lock_data().lock_timeout().seconds(), saved.lock_timeout().seconds());
      CASE_EXPECT_EQ(relock.fetch_lock_data().lock_timeout().nanos(), saved.lock_timeout().nanos());

      // Only the old ID is stale. The logical worker name still identifies the new owner.
      unlock.mutable_check_lock_data()->clear_lock_by_server_name();
      *unlock.mutable_check_lock_data()->mutable_lock_timeout() = saved.lock_timeout();
      atfw::trade::SSTradeOrderFetchUnlockOrderRsp stale;
      result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_unlock(ctx, server, unlock, stale));
      if (result < 0) RPC_RETURN_CODE(result);
      CASE_EXPECT_EQ(1, stale.unlocked_size());
      if (stale.unlocked_size() == 1) CASE_EXPECT_TRUE(stale.unlocked(0).trade_order_ticket_id().empty());

      unlock.mutable_check_lock_data()->set_lock_by_server_id(relock.fetch_lock_data().lock_by_server_id());
      auto* deadline = unlock.mutable_check_lock_data()->mutable_lock_timeout();
      deadline->set_nanos(0);
      stale.Clear();
      result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_unlock(ctx, server, unlock, stale));
      if (result < 0) {
        RPC_RETURN_CODE(result);
      }
      CASE_EXPECT_EQ(1, stale.unlocked_size());
      if (stale.unlocked_size() == 1) {
        CASE_EXPECT_TRUE(stale.unlocked(0).trade_order_ticket_id().empty());
      }
      CASE_EXPECT_FALSE(ticket->is_db_dirty());
      *deadline = saved.lock_timeout();
    }
    atfw::trade::SSTradeOrderFetchUnlockOrderRsp released;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_unlock(ctx, server, unlock, released));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(1, released.unlocked_size());
    if (released.unlocked_size() == 1) {
      CASE_EXPECT_EQ(1, released.unlocked(0).trade_order_ticket_id_size());
      if (released.unlocked(0).trade_order_ticket_id_size() == 1) {
        CASE_EXPECT_EQ(sale.trade_order_ticket_id(), released.unlocked(0).trade_order_ticket_id(0));
      }
    }

    // Releasing a recently saved lock waits for the normal dirty-save interval.
    if (ticket && ticket->is_db_dirty()) {
      result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
      if (result < 0) RPC_RETURN_CODE(result);
    }
    const auto locked_version = version;
    result = RPC_AWAIT_CODE_RESULT(
        rpc::db::table_trade_order_ticket_detail::get_all(ctx, logic_config::me()->get_deployment_environment_name(),
                                                          area, sale.trade_order_ticket_id(), stored, version));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_GT(version, 1U);
    CASE_EXPECT_GT(version, locked_version);
    const auto& saved_lock = stored.order_detail_unstable().fetch_lock();
    CASE_EXPECT_EQ(0U, saved_lock.lock_by_server_id());
    CASE_EXPECT_TRUE(saved_lock.lock_by_server_name().empty());
    CASE_EXPECT_EQ(0U, saved_lock.lock_type());

    const auto released_version = version;
    released.Clear();
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_unlock(ctx, server, unlock, released));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(1, released.unlocked_size());
    if (released.unlocked_size() == 1) CASE_EXPECT_TRUE(released.unlocked(0).trade_order_ticket_id().empty());
    result = RPC_AWAIT_CODE_RESULT(
        rpc::db::table_trade_order_ticket_detail::get_all(ctx, logic_config::me()->get_deployment_environment_name(),
                                                          area, sale.trade_order_ticket_id(), stored, version));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(released_version, version);

    ticket.reset();
    trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
    result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, sales));
    if (result < 0) RPC_RETURN_CODE(result);
    detail.Clear();
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, detail));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(1, detail.order_detail_size());

    atfw::trade::SSTradeOrderFetchSalesOrderReq fetch;
    *fetch.mutable_product_key() = sale.trade_product_key();
    fetch.add_slot_ids(kOrderSlot);
    fetch.mutable_price_id_bound_info()->set_count(1);
    fetch.mutable_check_fetch_lock()->set_lock_by_server_id(0x14002);
    fetch.mutable_check_fetch_lock()->set_lock_by_server_name("match-worker-b");
    fetch.mutable_check_fetch_lock()->set_lock_type(lock.lock_type());
    atfw::trade::SSTradeOrderFetchSalesOrderRsp page;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_sales_order(ctx, server, fetch, page));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(0, page.result_code());
    CASE_EXPECT_EQ(1, page.orders_size());
    if (page.orders_size() == 1) CASE_EXPECT_EQ(sale.trade_order_ticket_id(), page.orders(0).trade_order_ticket_id());
    RPC_RETURN_CODE(0);
  });
}
}  // namespace

CASE_TEST(trade_order, releasing_a_persisted_fetch_lock_clears_the_stored_lock) {
  run_persisted_fetch_lock_release(false);
}

CASE_TEST(trade_order, restarted_matching_worker_rebinds_persisted_fetch_lock) {
  run_persisted_fetch_lock_release(true);
}

CASE_TEST(trade_order, sale_transaction_reject_releases_lock_and_commit_is_idempotent) {
  constexpr int32_t area = 10;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
        const auto server = logic_config::me()->get_local_server_id();
        const auto sale = make_sale(ctx, area, 901, 80);
        const auto key = order_key(sale);
        auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
        if (result < 0) RPC_RETURN_CODE(result);

        auto prepare = [&](const char* uuid, uint64_t lock_owner, const char* lock_name, int64_t count,
                           int64_t confirmation_id) -> rpc::result_code_type {
          return prepare_sale_settlement(ctx, sale, uuid, lock_owner, lock_name, count, confirmation_id);
        };

        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_LEFT_ITEM_NOT_ENOUGH,
                       RPC_AWAIT_CODE_RESULT(prepare("oversized-sale", 0x14001, "match-worker-a", 6, 9001)));
        const order_settlement_item oversized_batch[] = {{3, 240, 9011}, {3, 240, 9012}};
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_LEFT_ITEM_NOT_ENOUGH,
                       RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, sale, "oversized-sales-batch", 0x14001,
                                                                      "match-worker-a", oversized_batch)));

        const order_settlement_item duplicate_batch[] = {{1, 80, 9013}, {1, 80, 9014}, {1, 80, 9013}};
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_CONFIRMATION,
                       RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, sale, "duplicate-sales-batch", 0x14001,
                                                                      "match-worker-a", duplicate_batch)));
        atfw::trade::SSTradeOrderTransactionCommitReq commit;
        *commit.mutable_ticket_key() = key;
        commit.mutable_transaction_request()->set_transaction_uuid("duplicate-sales-batch");
        atfw::trade::SSTradeOrderTransactionCommitRsp ignored_commit;
        CASE_EXPECT_EQ(
            0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_commit(ctx, server, commit, ignored_commit)));

        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(prepare("rejected-sale", 0x14002, "match-worker-b", 2, 9002)));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_CONFIRMATION,
                       RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, sale, "duplicate-sales-while-locked",
                                                                      0x14002, "match-worker-b", duplicate_batch)));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_LOCKED,
                       RPC_AWAIT_CODE_RESULT(prepare("competing-sale", 0x14001, "match-worker-a", 2, 9003)));

        atfw::trade::SSTradeOrderCancelOrderReq cancel;
        *cancel.mutable_ticket_key() = key;
        atfw::trade::SSTradeOrderCancelOrderRsp cancelled;
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(
                              rpc::trade_order::cancel_order(ctx, server, 1, kOrderPublisher, cancel, cancelled)));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_LOCKED, cancelled.result_code());

        atfw::trade::SSTradeOrderTransactionRejectReq reject;
        atfw::trade::SSTradeOrderTransactionRejectRsp rejected;
        *reject.mutable_ticket_key() = key;
        reject.mutable_transaction_request()->set_transaction_uuid("rejected-sale");
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_reject(ctx, server, reject, rejected)));
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(prepare("rejected-sale", 0x14002, "match-worker-b", 2, 9002)));

        atfw::trade::SSTradeOrderGetOrderReq get;
        *get.add_ticket_key() = key;
        atfw::trade::SSTradeOrderGetOrderRsp details;
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details)));
        CASE_EXPECT_EQ(1, details.order_detail_size());
        if (details.order_detail_size() == 1) {
          CASE_EXPECT_EQ(5, details.order_detail(0).meta().sales_order().left_item_count());
          CASE_EXPECT_TRUE(details.order_detail(0).confirmation().empty());
        }
        const order_settlement_item sales_batch[] = {{1, 80, 9004}, {1, 80, 9005}};
        constexpr char commit_uuid[] = "committed-sale";
        for (int attempt = 0; attempt < 2; ++attempt) {
          CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, sale, commit_uuid, 0x14001,
                                                                           "match-worker-a", sales_batch)));
        }
        details.Clear();
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details)));
        CASE_EXPECT_EQ(1, details.order_detail_size());
        if (details.order_detail_size() == 1) {
          CASE_EXPECT_EQ(5, details.order_detail(0).meta().sales_order().left_item_count());
          CASE_EXPECT_TRUE(details.order_detail(0).confirmation().empty());
        }

        atfw::trade::SSTradeOrderFetchSalesOrderReq fetch;
        *fetch.mutable_product_key() = sale.trade_product_key();
        fetch.add_slot_ids(kOrderSlot);
        fetch.mutable_price_id_bound_info()->set_count(1);
        atfw::trade::SSTradeOrderFetchSalesOrderRsp prepared_page;
        CASE_EXPECT_EQ(0,
                       RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_sales_order(ctx, server, fetch, prepared_page)));
        CASE_EXPECT_EQ(0, prepared_page.result_code());
        CASE_EXPECT_TRUE(prepared_page.orders().empty());

        commit.mutable_transaction_request()->set_transaction_uuid(commit_uuid);
        for (int call = 0; call < 2; ++call) {
          atfw::trade::SSTradeOrderTransactionCommitRsp committed;
          CASE_EXPECT_EQ(0,
                         RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_commit(ctx, server, commit, committed)));
          details.Clear();
          CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details)));
          CASE_EXPECT_EQ(1, details.order_detail_size());
          if (details.order_detail_size() == 1) {
            CASE_EXPECT_EQ(3, details.order_detail(0).meta().sales_order().left_item_count());
            CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING,
                           details.order_detail(0).meta().ticket_state());
            const auto& confirmations = details.order_detail(0).confirmation();
            CASE_EXPECT_EQ(2U, confirmations.size());
            for (const auto& item : sales_batch) {
              const auto confirmation = confirmations.find(item.confirmation_id);
              CASE_EXPECT_TRUE(confirmation != confirmations.end());
              if (confirmation == confirmations.end()) continue;
              CASE_EXPECT_EQ(item.count, confirmation->second.trade_count());
              CASE_EXPECT_EQ(item.total_price, confirmation->second.total_price());
            }
          }
        }

        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, sale, commit_uuid, 0x14001,
                                                                         "match-worker-a", sales_batch)));
        atfw::trade::SSTradeOrderFetchSalesOrderRsp page;
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_sales_order(ctx, server, fetch, page)));
        CASE_EXPECT_EQ(1, page.orders_size());
        if (page.orders_size() == 1) {
          CASE_EXPECT_EQ(901, page.orders(0).trade_order_ticket_id());
          CASE_EXPECT_EQ(3, page.orders(0).sales_order().left_item_count());
        }
        RPC_RETURN_CODE(0);
      });
}

CASE_TEST(trade_order, malformed_settlement_payload_leaves_sale_available_for_retry) {
  constexpr int32_t area = 83;
  constexpr auto sales = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  run_order_case(area, sales, [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
    constexpr int64_t order_id = 8301, confirmation_id = 8302;
    constexpr char transaction[] = "sale-settlement-payload-retry";
    const auto server = logic_config::me()->get_local_server_id();
    const auto sale = make_sale(ctx, area, order_id, 80);
    auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }

    const auto key = order_key(sale);
    auto prepare = make_order_settlement_request(ctx, key, transaction);
    if (!prepare.mutable_transaction_request()->mutable_storage()->mutable_participator_data()->PackFrom(key)) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PACK);
    }
    atfw::trade::SSTradeOrderTransactionPrepareRsp rejected;
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK,
                   RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_prepare(ctx, server, prepare, rejected)));

    atfw::trade::SSTradeOrderFetchSalesOrderReq fetch;
    *fetch.mutable_product_key() = sale.trade_product_key();
    fetch.add_slot_ids(kOrderSlot);
    fetch.mutable_price_id_bound_info()->set_count(1);
    atfw::trade::SSTradeOrderFetchSalesOrderRsp available;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_sales_order(ctx, server, fetch, available));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(0, available.result_code());
    CASE_EXPECT_EQ(1, available.orders_size());
    if (available.orders_size() == 1) {
      CASE_EXPECT_EQ(order_id, available.orders(0).trade_order_ticket_id());
      CASE_EXPECT_EQ(5, available.orders(0).sales_order().left_item_count());
    }

    result = RPC_AWAIT_CODE_RESULT(
        prepare_sale_settlement(ctx, sale, transaction, 0x14001, "settlement-retry-worker", 2, confirmation_id));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    atfw::trade::SSTradeOrderTransactionCommitReq commit;
    *commit.mutable_ticket_key() = key;
    commit.mutable_transaction_request()->set_transaction_uuid(transaction);
    atfw::trade::SSTradeOrderTransactionCommitRsp committed;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_commit(ctx, server, commit, committed));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }

    atfw::trade::SSTradeOrderGetOrderReq get;
    *get.add_ticket_key() = key;
    atfw::trade::SSTradeOrderGetOrderRsp details;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(0, details.result_code());
    CASE_EXPECT_EQ(1, details.order_detail_size());
    if (details.order_detail_size() == 1) {
      const auto& detail = details.order_detail(0);
      CASE_EXPECT_EQ(3, detail.meta().sales_order().left_item_count());
      CASE_EXPECT_EQ(1U, detail.confirmation().size());
      const auto confirmation = detail.confirmation().find(confirmation_id);
      CASE_EXPECT_TRUE(confirmation != detail.confirmation().end());
      if (confirmation != detail.confirmation().end()) {
        CASE_EXPECT_EQ(2, confirmation->second.trade_count());
        CASE_EXPECT_EQ(160, confirmation->second.total_price());
      }
    }
    RPC_RETURN_CODE(0);
  });
}

CASE_TEST(trade_order, force_commit_sale_settles_once_across_slot_reload) {
  constexpr int32_t area = 80;
  constexpr auto sales = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  run_order_case(area, sales, [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
    constexpr int64_t order_id = 8001, confirmation_id = 8002;
    constexpr uint64_t worker = 0x14001;
    constexpr char transaction[] = "force-commit-sale";
    const auto server = logic_config::me()->get_local_server_id();
    const auto sale = make_sale(ctx, area, order_id, 80);
    auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }

    const auto key = order_key(sale);
    const order_settlement_item settlement[] = {{2, 160, confirmation_id}};
    result = RPC_AWAIT_CODE_RESULT(
        prepare_order_settlement(ctx, sale, transaction, worker, "force-commit-worker", settlement, true));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }

    atfw::trade::SSTradeOrderGetOrderReq get;
    *get.add_ticket_key() = key;
    const auto check_settlement = [&]() -> rpc::result_code_type {
      atfw::trade::SSTradeOrderGetOrderRsp details;
      const auto code = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details));
      if (code < 0) {
        RPC_RETURN_CODE(code);
      }
      CASE_EXPECT_EQ(0, details.result_code());
      CASE_EXPECT_EQ(1, details.order_detail_size());
      if (details.order_detail_size() == 1) {
        const auto& detail = details.order_detail(0);
        CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING, detail.meta().ticket_state());
        CASE_EXPECT_EQ(3, detail.meta().sales_order().left_item_count());
        CASE_EXPECT_EQ(1U, detail.confirmation().size());
        const auto confirmation = detail.confirmation().find(confirmation_id);
        CASE_EXPECT_TRUE(confirmation != detail.confirmation().end());
        if (confirmation != detail.confirmation().end()) {
          CASE_EXPECT_EQ(2, confirmation->second.trade_count());
          CASE_EXPECT_EQ(160, confirmation->second.total_price());
        }
      }
      RPC_RETURN_CODE(details.result_code());
    };
    result = RPC_AWAIT_CODE_RESULT(check_settlement());
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }

    order_ticket::ptr_type ticket;
    result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
    if (result < 0 || !ticket) {
      RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    }
    CASE_EXPECT_EQ(0U, ticket->get_lock().lock_by_server_id());
    CASE_EXPECT_TRUE(ticket->get_lock().lock_by_server_name().empty());
    if (ticket->is_db_dirty()) {
      result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
      if (result < 0) {
        RPC_RETURN_CODE(result);
      }
    }
    ticket.reset();
    trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
    result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, sales));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }

    result = RPC_AWAIT_CODE_RESULT(
        prepare_order_settlement(ctx, sale, transaction, worker, "force-commit-worker", settlement, true));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    result = RPC_AWAIT_CODE_RESULT(check_settlement());
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }

    atfw::trade::SSTradeOrderFetchSalesOrderReq fetch;
    *fetch.mutable_product_key() = sale.trade_product_key();
    fetch.add_slot_ids(kOrderSlot);
    fetch.mutable_price_id_bound_info()->set_count(1);
    atfw::trade::SSTradeOrderFetchSalesOrderRsp page;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_sales_order(ctx, server, fetch, page));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(0, page.result_code());
    CASE_EXPECT_EQ(1, page.orders_size());
    if (page.orders_size() == 1) {
      CASE_EXPECT_EQ(order_id, page.orders(0).trade_order_ticket_id());
      CASE_EXPECT_EQ(3, page.orders(0).sales_order().left_item_count());
    }
    RPC_RETURN_CODE(0);
  });
}

CASE_TEST(trade_order, finished_transaction_records_survive_reload_and_expire_individually) {
  constexpr int32_t area = 76;
  constexpr auto sales = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  run_order_case(area, sales, [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
    constexpr char first_uuid[] = "sale-before-reload";
    constexpr char second_uuid[] = "sale-after-first-settlement";
    constexpr uint64_t worker = 0x14001;
    constexpr char worker_name[] = "match-worker-a";
    const auto server = logic_config::me()->get_local_server_id();
    const auto sale = make_sale(ctx, area, 7601, 80);
    const auto key = order_key(sale);
    const order_settlement_item first[] = {{1, 80, 9761}};
    const order_settlement_item second[] = {{1, 80, 9762}};

    auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
    if (result < 0) RPC_RETURN_CODE(result);
    result = RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, sale, first_uuid, worker, worker_name, first));
    if (result < 0) RPC_RETURN_CODE(result);

    auto& manager = *global_order_manager::me();
    order_ticket::ptr_type ticket;
    result = RPC_AWAIT_CODE_RESULT(manager.mutable_writeable_order_ticket(ctx, key, ticket));
    if (result < 0 || !ticket || !ticket->get_transaction_handle()) {
      RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    }
    atfw::distributed_system::transaction_participator_snapshot prepared;
    ticket->get_transaction_handle()->dump(prepared);
    CASE_EXPECT_EQ(1, prepared.running_transaction_size());
    if (prepared.running_transaction_size() != 1) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    const auto first_deadline = protobuf_to_system_clock(prepared.running_transaction(0).metadata().expire_timepoint());

    atfw::trade::SSTradeOrderTransactionCommitReq commit;
    *commit.mutable_ticket_key() = key;
    commit.mutable_transaction_request()->set_transaction_uuid(first_uuid);
    atfw::trade::SSTradeOrderTransactionCommitRsp committed;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_commit(ctx, server, commit, committed));
    if (result < 0) RPC_RETURN_CODE(result);
    using clock = atfw::util::time::time_utility;
    const auto offset = clock::get_global_now_offset();
    auto restore_clock = gsl::finally([offset] { clock::set_global_now_offset(offset); });
    clock::set_global_now_offset(offset + std::chrono::minutes{1});
    const auto second_deadline = ctx.logical_now() + std::chrono::minutes{5};
    result = RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, sale, second_uuid, worker, worker_name, second, true));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(3, ticket->get_meta().sales_order().left_item_count());

    result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
    if (result < 0) RPC_RETURN_CODE(result);
    const auto retired = atfw::util::memory::weak_rc_ptr<order_ticket>{ticket};
    ticket.reset();
    trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
    CASE_EXPECT_TRUE(retired.expired());
    result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, sales));
    if (result < 0) RPC_RETURN_CODE(result);
    result = RPC_AWAIT_CODE_RESULT(manager.mutable_writeable_order_ticket(ctx, key, ticket));
    if (result < 0 || !ticket || !ticket->get_transaction_handle()) {
      RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    }
    CASE_EXPECT_TRUE(ticket->has_finished_transaction(ctx, first_uuid));
    CASE_EXPECT_TRUE(ticket->has_finished_transaction(ctx, second_uuid));
    CASE_EXPECT_EQ(0U, ticket->get_transaction_handle()->get_finished_transactions().count(second_uuid));
    CASE_EXPECT_EQ(
        0, RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, sale, second_uuid, worker, worker_name, second, true)));

    // Recovery may replay the Commit callback from a snapshot taken before the SDK moved it to finished.
    ticket->get_transaction_handle()->load(prepared);
    CASE_EXPECT_EQ(1U, ticket->get_transaction_handle()->get_running_transactions().count(first_uuid));
    committed.Clear();
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_commit(ctx, server, commit, committed)));
    CASE_EXPECT_EQ(3, ticket->get_meta().sales_order().left_item_count());
    CASE_EXPECT_EQ(0U, ticket->get_lock().lock_by_server_id());

    const auto run_after = [&](std::chrono::system_clock::time_point deadline) {
      const auto target = deadline + std::chrono::seconds{1};
      clock::set_global_now_offset(clock::get_global_now_offset() + (target - ctx.logical_now()));
      trade_order_slot_recovery_test::run_due_order_timers(ctx, key);
    };
    run_after(first_deadline);
    CASE_EXPECT_FALSE(ticket->has_finished_transaction(ctx, first_uuid));
    CASE_EXPECT_TRUE(ticket->has_finished_transaction(ctx, second_uuid));
    const auto second_cleanup =
        std::chrono::system_clock::from_time_t(ticket->get_next_finished_transaction_expiration());
    CASE_EXPECT_TRUE(second_cleanup > first_deadline);
    run_after(second_deadline);
    CASE_EXPECT_EQ(0, ticket->get_next_finished_transaction_expiration());
    CASE_EXPECT_FALSE(ticket->has_finished_transaction(ctx, second_uuid));

    if (ticket->is_db_dirty()) {
      result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
      if (result < 0) RPC_RETURN_CODE(result);
    }
    detail_table stored;
    uint64_t version = 0;
    result = RPC_AWAIT_CODE_RESULT(
        rpc::db::table_trade_order_ticket_detail::get_all(ctx, logic_config::me()->get_deployment_environment_name(),
                                                          area, sale.trade_order_ticket_id(), stored, version));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_TRUE(stored.order_detail_unstable().finished_transactions().empty());
    RPC_RETURN_CODE(0);
  });
}

CASE_TEST(trade_order, recovered_finished_transaction_cleanup_retries_failed_save) {
  constexpr int32_t area = 77;
  constexpr auto sales = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  run_order_case(area, sales, [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
    constexpr int64_t order_id = 7701;
    constexpr char expired_uuid[] = "older-settlement";
    constexpr char live_uuid[] = "newer-settlement";
    const auto sale = make_sale(ctx, area, order_id, 80);
    const auto key = order_key(sale);
    const order_settlement_item first[] = {{1, 80, 9771}};
    const order_settlement_item second[] = {{1, 80, 9772}};

    auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
    if (result < 0) RPC_RETURN_CODE(result);
    result =
        RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, sale, expired_uuid, 0x14001, "sale-worker", first, true));
    if (result < 0) RPC_RETURN_CODE(result);

    using clock = atfw::util::time::time_utility;
    const auto offset = clock::get_global_now_offset();
    auto restore_time = gsl::finally([offset] { clock::set_global_now_offset(offset); });
    clock::set_global_now_offset(offset + std::chrono::minutes{1});
    result =
        RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, sale, live_uuid, 0x14001, "sale-worker", second, true));
    if (result < 0) RPC_RETURN_CODE(result);

    auto& manager = *global_order_manager::me();
    order_ticket::ptr_type ticket;
    result = RPC_AWAIT_CODE_RESULT(manager.mutable_writeable_order_ticket(ctx, key, ticket));
    if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
    if (result < 0) RPC_RETURN_CODE(result);
    const auto retired = atfw::util::memory::weak_rc_ptr<order_ticket>{ticket};
    ticket.reset();
    trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
    CASE_EXPECT_TRUE(retired.expired());

    detail_table stored;
    uint64_t version = 0;
    const auto read_stored = [&] {
      return rpc::db::table_trade_order_ticket_detail::get_all(
          ctx, logic_config::me()->get_deployment_environment_name(), area, order_id, stored, version);
    };
    result = RPC_AWAIT_CODE_RESULT(read_stored());
    if (result < 0) RPC_RETURN_CODE(result);
    const auto saved_version = version;
    const auto& records = stored.order_detail_unstable().finished_transactions();
    CASE_EXPECT_EQ(2, records.size());
    if (records.size() != 2) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    const int first_index = records.Get(0).uuid() == expired_uuid ? 0 : 1;
    const auto& first_record = records.Get(first_index);
    const auto& second_record = records.Get(1 - first_index);
    CASE_EXPECT_EQ(expired_uuid, first_record.uuid());
    CASE_EXPECT_EQ(live_uuid, second_record.uuid());
    const auto first_deadline = protobuf_to_system_clock(first_record.expire_timepoint());
    const auto second_deadline = protobuf_to_system_clock(second_record.expire_timepoint());
    const auto advance_to = [&](std::chrono::system_clock::time_point target) {
      clock::set_global_now_offset(clock::get_global_now_offset() + (target - ctx.logical_now()));
    };
    advance_to(first_deadline + std::chrono::seconds{1});
    result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, sales));
    if (result < 0) RPC_RETURN_CODE(result);
    result = RPC_AWAIT_CODE_RESULT(manager.mutable_writeable_order_ticket(ctx, key, ticket));
    if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    CASE_EXPECT_FALSE(ticket->has_finished_transaction(ctx, expired_uuid));
    CASE_EXPECT_TRUE(ticket->has_finished_transaction(ctx, live_uuid));
    const auto due = ticket->get_stored_slot_timer().first;
    CASE_EXPECT_TRUE(std::chrono::system_clock::from_time_t(due) >= second_deadline);
    CASE_EXPECT_EQ(ticket->get_next_finished_transaction_expiration(), due);

    int writes = 0;
    auto timeout = runtime.db().mock_table("table_trade_order_ticket_detail");
    timeout.on(atfw::testing::mock_db::op_type::kv_partly_set, [&](atfw::testing::db_table_context& call) {
      if (++writes != 1) return false;
      call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
      return true;
    });
    advance_to(second_deadline + std::chrono::seconds{1});
    trade_order_slot_recovery_test::run_due_order_timers(ctx, key);
    CASE_EXPECT_EQ(1, writes);
    CASE_EXPECT_FALSE(ticket->has_finished_transaction(ctx, live_uuid));
    CASE_EXPECT_TRUE(ticket->is_db_dirty());

    result = RPC_AWAIT_CODE_RESULT(read_stored());
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(saved_version, version);
    CASE_EXPECT_EQ(2, stored.order_detail_unstable().finished_transactions_size());
    const auto retry_at = ticket->get_stored_slot_timer().first;
    const auto retry_time = std::chrono::system_clock::from_time_t(retry_at);
    CASE_EXPECT_TRUE(retry_time > ctx.logical_now());
    if (retry_time <= ctx.logical_now()) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT);

    advance_to(retry_time);
    trade_order_slot_recovery_test::run_due_order_timers(ctx, key);
    CASE_EXPECT_EQ(2, writes);
    CASE_EXPECT_FALSE(ticket->is_db_dirty());
    result = RPC_AWAIT_CODE_RESULT(read_stored());
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_TRUE(stored.order_detail_unstable().finished_transactions().empty());
    const auto& saved_sale = stored.order_detail_unstable().order_ticket_data_mutable().meta().sales_order();
    CASE_EXPECT_EQ(3, saved_sale.left_item_count());
    RPC_RETURN_CODE(0);
  });
}

CASE_TEST(trade_order, large_sale_quantities_and_total_price_survive_reload) {
  constexpr int32_t area = 70;
  constexpr auto sales = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  run_order_case(area, sales, [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
    constexpr int64_t offered_count = 5'500'000'000;
    constexpr int64_t traded_count = 2'500'000'000;
    constexpr int64_t confirmation_id = 9801;
    const auto server = logic_config::me()->get_local_server_id();
    auto sale = make_sale(ctx, area, 6701, 80);
    sale.mutable_sales_order()->set_origin_item_count(offered_count);
    sale.mutable_sales_order()->set_left_item_count(offered_count);
    auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
    if (result < 0) RPC_RETURN_CODE(result);
    const auto key = order_key(sale);
    constexpr const char* transaction = "large-sale-quantity";
    result = RPC_AWAIT_CODE_RESULT(
        prepare_sale_settlement(ctx, sale, transaction, 0x14001, "match-worker-a", traded_count, confirmation_id));
    if (result < 0) RPC_RETURN_CODE(result);
    atfw::trade::SSTradeOrderTransactionCommitReq commit;
    *commit.mutable_ticket_key() = key;
    commit.mutable_transaction_request()->set_transaction_uuid(transaction);
    atfw::trade::SSTradeOrderTransactionCommitRsp committed;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_commit(ctx, server, commit, committed));
    if (result < 0) RPC_RETURN_CODE(result);

    order_ticket::ptr_type ticket;
    result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
    if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
    if (result < 0) RPC_RETURN_CODE(result);
    const auto retired = atfw::util::memory::weak_rc_ptr<order_ticket>{ticket};
    ticket.reset();
    trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
    CASE_EXPECT_TRUE(retired.expired());
    result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, sales));
    if (result < 0) RPC_RETURN_CODE(result);

    atfw::trade::SSTradeOrderGetOrderReq get;
    *get.add_ticket_key() = key;
    atfw::trade::SSTradeOrderGetOrderRsp details;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(1, details.order_detail_size());
    if (details.order_detail_size() != 1) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    const auto& detail = details.order_detail(0);
    CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING, detail.meta().ticket_state());
    CASE_EXPECT_EQ(offered_count, detail.meta().sales_order().origin_item_count());
    CASE_EXPECT_EQ(3'000'000'000, detail.meta().sales_order().left_item_count());
    const auto confirmed = detail.confirmation().find(confirmation_id);
    CASE_EXPECT_EQ(1U, detail.confirmation().size());
    CASE_EXPECT_TRUE(confirmed != detail.confirmation().end());
    if (confirmed != detail.confirmation().end()) {
      CASE_EXPECT_EQ(traded_count, confirmed->second.trade_count());
      CASE_EXPECT_EQ(200'000'000'000, confirmed->second.total_price());
    }
    RPC_RETURN_CODE(0);
  });
}

namespace {
void check_sale_tax(int32_t area, int64_t gross_price, int64_t net_price, int32_t tax_percentage = 10) {
  constexpr auto sales = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  run_order_case(area, sales, [=](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
    constexpr int64_t confirmation_id = 9851;
    constexpr char transaction_uuid[] = "taxed-sale";
    const auto tax_version = "-tax-" + std::to_string(tax_percentage);
    org::xresloader::pb::xresloader_datablocks commodities;
    commodities.mutable_header()->set_hash_code("taxed-sale-commodity" + tax_version);
    PROJECT_NAMESPACE_ID::config::ExcelTradeCommodity commodity;
    commodity.set_id(kOrderProduct);
    commodity.set_item_id(kOrderProduct);
    commodity.set_market_id(kOrderMarket);
    commodity.set_price_def(1);
    commodity.set_is_on_shelf(true);
    commodity.set_tax_percentage(tax_percentage);
    commodity.set_price_lower_limit(1);
    commodity.set_price_upper_limit(std::numeric_limits<int64_t>::max());
    commodities.add_data_block(commodity.SerializeAsString());
    runtime.resource().set_file("trade_commodity.bytes", commodities.SerializeAsString());
    auto result = load_order_market(runtime, kOrderMarket,
                                    PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS, tax_version);
    if (result < 0) RPC_RETURN_CODE(result);
    const auto loaded_commodity = excel::get_ExcelTradeCommodity_by_id_market_id(kOrderProduct, kOrderMarket);
    if (!loaded_commodity) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    CASE_EXPECT_EQ(tax_percentage, loaded_commodity->tax_percentage());

    const auto server = logic_config::me()->get_local_server_id();
    const auto order = make_sale(ctx, area, 7801, gross_price);
    const auto key = order_key(order);
    result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, order));
    if (result < 0) RPC_RETURN_CODE(result);
    result = RPC_AWAIT_CODE_RESULT(
        prepare_sale_settlement(ctx, order, transaction_uuid, 0x14001, "taxed-sale-worker", 1, confirmation_id));
    if (result < 0) RPC_RETURN_CODE(result);

    atfw::trade::SSTradeOrderTransactionCommitReq commit;
    *commit.mutable_ticket_key() = key;
    commit.mutable_transaction_request()->set_transaction_uuid(transaction_uuid);
    atfw::trade::SSTradeOrderTransactionCommitRsp committed;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_commit(ctx, server, commit, committed));
    if (result < 0) RPC_RETURN_CODE(result);

    atfw::trade::SSTradeOrderGetOrderReq get;
    *get.add_ticket_key() = key;
    atfw::trade::SSTradeOrderGetOrderRsp order_detail;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, order_detail));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(1, order_detail.order_detail_size());
    if (order_detail.order_detail_size() != 1) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    const auto& confirmations = order_detail.order_detail(0).confirmation();
    CASE_EXPECT_EQ(1U, confirmations.size());
    const auto confirmed = confirmations.find(confirmation_id);
    CASE_EXPECT_TRUE(confirmed != confirmations.end());
    if (confirmed != confirmations.end()) {
      CASE_EXPECT_EQ(gross_price, confirmed->second.total_price());
      CASE_EXPECT_EQ(net_price, confirmed->second.final_price());
      CASE_EXPECT_EQ(net_price, confirmed->second.item_data().item_basic().count());
    }
    RPC_RETURN_CODE(0);
  });
}

void check_prepare_with_saturated_batch_total(int32_t area, atfw::trade::DTradeOrderTicketMeta::TypeCase order_type,
                                              int64_t available, int32_t expected_result) {
  run_order_case(area, order_type, [=](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
    constexpr int64_t order_id = 8001;
    constexpr int64_t requested = 5'000'000'000'000'000'000;
    constexpr int64_t purchase_item_count = 5;
    const bool sales = order_type == atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
    auto order = sales ? make_sale(ctx, area, order_id, 1) : make_order_meta(ctx, area, order_id);
    order.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
    if (sales) {
      order.mutable_sales_order()->set_origin_item_count(available);
      order.mutable_sales_order()->set_left_item_count(available);
    } else {
      auto* purchase = order.mutable_purchase_order();
      purchase->set_origin_item_count(purchase_item_count);
      purchase->set_left_item_count(purchase_item_count);
      purchase->set_origin_price(available);
      purchase->set_left_price(available);
      purchase->set_current_unit_price(available / purchase_item_count);
      purchase->mutable_user_key()->set_zone_id(1);
      purchase->mutable_user_key()->set_user_id(kOrderPublisher);
    }
    auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, order, sales ? kOrderProduct : 1, available));
    if (result < 0) RPC_RETURN_CODE(result);

    const int64_t count_per_confirmation = sales ? requested : 1;
    const order_settlement_item batch[] = {{count_per_confirmation, requested, 9861},
                                           {count_per_confirmation, requested, 9862}};
    result =
        RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, order, "saturated-batch", 0x14001, "batch-worker", batch));
    CASE_EXPECT_EQ(expected_result, result);
    if (expected_result < 0) {
      CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, order, "smaller-batch", 0x14002,
                                                                       "another-worker", 1, 1, 9863)));
    }
    RPC_RETURN_CODE(0);
  });
}
}  // namespace

CASE_TEST(trade_order, sale_confirmation_rounds_taxed_currency_to_nearest) {
  check_sale_tax(78, 105, 95);  // 94.5 rounds up.
  check_sale_tax(81, 106, 95);  // 95.4 rounds down.
}

CASE_TEST(trade_order, sale_confirmation_calculates_tax_without_int64_overflow) {
  check_sale_tax(79, 200'000'000'000'000'005, 180'000'000'000'000'005);
}

CASE_TEST(trade_order, sale_confirmation_accepts_zero_and_full_tax_rates) {
  constexpr int64_t max_price = std::numeric_limits<int64_t>::max();
  check_sale_tax(82, max_price, max_price, 0);
  check_sale_tax(85, max_price, 0, 100);
}

CASE_TEST(trade_order, sale_confirmation_uses_gross_price_for_invalid_tax_rates) {
  check_sale_tax(86, 105, 105, -1);
  check_sale_tax(87, 105, 105, 101);
}

CASE_TEST(trade_order, sale_prepare_caps_combined_quantity_at_int64_max) {
  constexpr auto sales = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  constexpr auto maximum = std::numeric_limits<int64_t>::max();
  check_prepare_with_saturated_batch_total(80, sales, maximum - 1,
                                           PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_LEFT_ITEM_NOT_ENOUGH);
  check_prepare_with_saturated_batch_total(83, sales, maximum, 0);
}

CASE_TEST(trade_order, purchase_prepare_caps_combined_price_at_int64_max) {
  constexpr auto purchase = atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder;
  constexpr auto maximum = std::numeric_limits<int64_t>::max();
  check_prepare_with_saturated_batch_total(84, purchase, maximum - 1,
                                           PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_LEFT_ITEM_NOT_ENOUGH);
}

namespace {
void check_recovered_sale_confirmation(int32_t area, int64_t remaining_count,
                                       atfw::trade::EnTradeOrderTicketState final_state) {
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [area, remaining_count, final_state](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
        constexpr int64_t order_id = 3301;
        constexpr int64_t confirmation_id = 9501;
        constexpr int64_t unit_price = 80;
        const auto server = logic_config::me()->get_local_server_id();
        const auto environment = logic_config::me()->get_deployment_environment_name();
        const auto now = std::chrono::system_clock::to_time_t(ctx.logical_now());
        const auto checkpoint = now + 30;
        auto sale = make_sale(ctx, area, order_id, unit_price);
        if (final_state == atfw::trade::EN_TRADE_ORDER_TICKET_STATE_EXPIRATION) {
          sale.mutable_ticket_publish_timestamp()->set_seconds(now - 120);
          sale.mutable_valid_begin_timestamp()->set_seconds(now - 60);
          sale.mutable_valid_end_timestamp()->set_seconds(now - 1);
        }
        sale.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMING);
        sale.mutable_sales_order()->set_left_item_count(remaining_count);
        sale.mutable_next_confirmation_checkpoint()->set_seconds(checkpoint);
        const auto original_count = sale.sales_order().origin_item_count();
        const auto quantity = original_count - remaining_count;
        auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, sale, kOrderProduct, original_count));
        if (result < 0) RPC_RETURN_CODE(result);

        rpc::shared_message<detail_table> record{ctx};
        uint64_t version = 0;
        result = RPC_AWAIT_CODE_RESULT(
            rpc::db::table_trade_order_ticket_detail::get_all(ctx, environment, area, order_id, *record, version));
        if (result < 0) RPC_RETURN_CODE(result);
        auto* detail = record->mutable_order_detail_unstable();
        detail->set_delay_ticket_state(final_state);
        auto& pending = (*detail->mutable_unchecked_confirmation())[confirmation_id];
        pending.set_confirmation_key(confirmation_id);
        pending.set_confirmation_type(atfw::trade::EN_TRADE_CONFIRMATION_TYPE_MATCHMAKING);
        pending.mutable_confirm_timepoint()->set_seconds(now);
        pending.mutable_next_checkpoint()->set_seconds(checkpoint);
        pending.mutable_sales_item_data()->mutable_item_basic()->set_type_id(kOrderProduct);
        pending.mutable_sales_item_data()->mutable_item_basic()->set_count(quantity);
        pending.mutable_purchase_item_data()->mutable_item_basic()->set_type_id(1);
        pending.mutable_purchase_item_data()->mutable_item_basic()->set_count(quantity * unit_price);
        result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::partly_save_mutable_data(
            ctx, environment, area, order_id, record, version));
        if (result < 0) RPC_RETURN_CODE(result);

        const auto key = order_key(sale);
        atfw::trade::SSTradeOrderGetOrderReq get;
        *get.add_ticket_key() = key;
        atfw::trade::SSTradeOrderGetOrderRsp response;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, response));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(1, response.order_detail_size());
        if (response.order_detail_size() != 1) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMING,
                       response.order_detail(0).meta().ticket_state());
        CASE_EXPECT_TRUE(response.order_detail(0).confirmation().empty());

        order_ticket::ptr_type ticket;
        result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
        if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        CASE_EXPECT_EQ(checkpoint, ticket->get_stored_slot_timer().first);

        using clock = atfw::util::time::time_utility;
        const auto offset = clock::get_global_now_offset();
        auto restore_time = gsl::finally([offset] { clock::set_global_now_offset(offset); });
        const auto advance_to = [&](time_t deadline) {
          const auto now_sec = std::chrono::system_clock::to_time_t(ctx.logical_now());
          clock::set_global_now_offset(clock::get_global_now_offset() + std::chrono::seconds{deadline - now_sec});
        };
        int attempts = 0;
        auto fail_to_start =
            rpc::unit_test::mock_async_invoke([&](gsl::string_view name, std::chrono::system_clock::duration&) -> int {
              if (name == "order_ticket.process_confirmation_checking" && ++attempts == 1)
                return PROJECT_NAMESPACE_ID::err::EN_SYS_BUSY;
              return 0;
            });
        CASE_EXPECT_TRUE(!!fail_to_start);
        const auto event_id = ticket->get_last_event_id();
        advance_to(checkpoint);
        trade_order_slot_recovery_test::run_due_order_timers(ctx, key);
        trade_order_slot_recovery_test::run_due_order_timers(ctx, key);
        CASE_EXPECT_EQ(1, attempts);
        CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMING, ticket->get_state());
        CASE_EXPECT_EQ(event_id, ticket->get_last_event_id());
        const auto retry = ticket->get_next_confirmation_checkpoint().first;
        CASE_EXPECT_GT(retry, checkpoint);
        if (retry <= checkpoint) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_UNKNOWN);

        advance_to(retry);
        trade_order_slot_recovery_test::run_due_order_timers(ctx, key);
        trade_order_slot_recovery_test::run_due_order_timers(ctx, key);
        CASE_EXPECT_EQ(2, attempts);
        if (ticket->is_writeable() && ticket->is_db_dirty()) {
          result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
          if (result < 0) RPC_RETURN_CODE(result);
        }

        detail_table stored;
        result = RPC_AWAIT_CODE_RESULT(
            rpc::db::table_trade_order_ticket_detail::get_all(ctx, environment, area, order_id, stored, version));
        if (result < 0) RPC_RETURN_CODE(result);
        const auto& saved_detail = stored.order_detail_unstable();
        const auto& settled = saved_detail.order_ticket_data_mutable();
        CASE_EXPECT_TRUE(saved_detail.unchecked_confirmation().empty());
        CASE_EXPECT_EQ(final_state, settled.meta().ticket_state());
        CASE_EXPECT_EQ(final_state, saved_detail.delay_ticket_state());
        CASE_EXPECT_EQ(remaining_count, settled.meta().sales_order().left_item_count());
        CASE_EXPECT_EQ(1U, settled.confirmation().count(confirmation_id));
        int confirmation_events = 0;
        int completed_events = 0;
        for (const auto& event : saved_detail.event_logs()) {
          if (event.has_confirmation()) {
            ++confirmation_events;
            const auto& confirmation = event.confirmation().confirmation();
            CASE_EXPECT_EQ(confirmation_id, confirmation.confirmation_key());
            CASE_EXPECT_EQ(quantity, confirmation.trade_count());
            CASE_EXPECT_EQ(quantity * unit_price, confirmation.total_price());
          }
          if (event.has_state() && event.state().state() == final_state) {
            ++completed_events;
          }
        }
        CASE_EXPECT_EQ(1, confirmation_events);
        CASE_EXPECT_EQ(1, completed_events);
        RPC_RETURN_CODE(0);
      });
}
}  // namespace

CASE_TEST(trade_order, recovered_sale_finishes_pending_confirmation_at_checkpoint) {
  check_recovered_sale_confirmation(34, 0, atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION);
}

CASE_TEST(trade_order, recovered_partial_sale_preserves_cancellation_after_confirmation) {
  check_recovered_sale_confirmation(89, 3, atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL);
}

CASE_TEST(trade_order, recovered_partial_sale_preserves_expiration_after_confirmation) {
  check_recovered_sale_confirmation(90, 3, atfw::trade::EN_TRADE_ORDER_TICKET_STATE_EXPIRATION);
}

namespace {
void run_sale_completion_delivery(bool fail_terminal_save) {
  constexpr int32_t area = 25;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [fail_terminal_save](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        using operation = atfw::testing::mock_db::op_type;
        constexpr int64_t order_id = 2301;
        constexpr int64_t confirmation_id = 9401;
        constexpr uint64_t lobby_id = 0x130064;
        runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_user_async_jobs>();
        atfw::testing::mock_node lobby;
        lobby.set_id(lobby_id).set_name("sale-completion-lobby").set_type_name("lobbysvr").set_zone_id(1);
        if (!runtime.discovery().add_node(lobby)) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);

        const auto sale = make_sale(ctx, area, order_id, 80);
        const auto key = order_key(sale);
        auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
        if (result < 0) RPC_RETURN_CODE(result);
        order_ticket::ptr_type ticket;
        result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
        if (result < 0) RPC_RETURN_CODE(result);
        if (!ticket) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        ticket->subscribe(ctx, lobby_id, sale.sales_order().user_key(), ticket->get_last_event_id());

        result = RPC_AWAIT_CODE_RESULT(
            prepare_sale_settlement(ctx, sale, "complete-sale", 0x14001, "match-worker-a", 5, confirmation_id));
        if (result < 0) RPC_RETURN_CODE(result);
        auto defer_save = rpc::unit_test::mock_async_invoke(
            [fail_terminal_save](gsl::string_view name, std::chrono::system_clock::duration&) {
              return fail_terminal_save && name == "global_order_manager.async_save_order_ticket"
                         ? PROJECT_NAMESPACE_ID::err::EN_SYS_BUSY
                         : 0;
            });
        CASE_EXPECT_TRUE(!!defer_save);
        const auto begin = runtime.transport().outbound_count();
        atfw::trade::SSTradeOrderTransactionCommitReq request;
        *request.mutable_ticket_key() = key;
        request.mutable_transaction_request()->set_transaction_uuid("complete-sale");
        const auto server = logic_config::me()->get_local_server_id();
        for (int attempt = 0; attempt < 2; ++attempt) {
          atfw::trade::SSTradeOrderTransactionCommitRsp response;
          result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_commit(ctx, server, request, response));
          if (result < 0) RPC_RETURN_CODE(result);
        }
        defer_save.reset();
        if (fail_terminal_save) {
          int writes = 0;
          std::string detail_key;
          auto timeout = runtime.db().mock_table("table_trade_order_ticket_detail");
          timeout.on(operation::kv_partly_set, [&](atfw::testing::db_table_context& call) {
            if (++writes != 1) return false;
            detail_key.assign(call.key.data(), call.key.size());
            const auto* attempted = dynamic_cast<const detail_table*>(call.input_table);
            CASE_EXPECT_TRUE(attempted != nullptr);
            if (attempted != nullptr) {
              CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION,
                             attempted->order_detail_unstable().order_ticket_data_mutable().meta().ticket_state());
            }
            call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
            return true;
          });
          auto check_delivery = runtime.db().mock_table("async_jobs");
          check_delivery.on(operation::kl_add_index, [&](atfw::testing::db_table_context&) {
            atfw::testing::mock_db::kv_raw_entry entry;
            detail_table stored;
            const bool saved = runtime.db().get_raw_kv(detail_key, entry) && stored.ParseFromString(entry.data);
            CASE_EXPECT_TRUE(saved);
            if (saved) {
              const auto& detail = stored.order_detail_unstable().order_ticket_data_mutable();
              CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION, detail.meta().ticket_state());
              CASE_EXPECT_EQ(1U, detail.confirmation().count(confirmation_id));
            }
            return false;
          });
          CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT, RPC_AWAIT_CODE_RESULT(ticket->save(ctx)));
          CASE_EXPECT_EQ(1, writes);
          CASE_EXPECT_TRUE(ticket->is_db_dirty());
          CASE_EXPECT_EQ(0U, runtime.db().calls("async_jobs", operation::kl_add_index));

          detail_table stored;
          uint64_t version = 0;
          result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
              ctx, logic_config::me()->get_deployment_environment_name(), area, order_id, stored, version));
          if (result < 0) RPC_RETURN_CODE(result);
          const auto& detail = stored.order_detail_unstable().order_ticket_data_mutable();
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING, detail.meta().ticket_state());
          CASE_EXPECT_EQ(5, detail.meta().sales_order().left_item_count());
          CASE_EXPECT_TRUE(detail.confirmation().empty());

          const auto now = std::chrono::system_clock::to_time_t(ctx.logical_now());
          const auto retry_at = ticket->get_stored_slot_timer().first;
          CASE_EXPECT_GT(retry_at, now);
          if (retry_at <= now) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT);
          using clock = atfw::util::time::time_utility;
          const auto offset = clock::get_global_now_offset();
          auto restore_clock = gsl::finally([offset] { clock::set_global_now_offset(offset); });
          clock::set_global_now_offset(offset + std::chrono::seconds{retry_at - now});
          trade_order_slot_recovery_test::run_due_order_timers(ctx, key);
          CASE_EXPECT_EQ(2, writes);
          CASE_EXPECT_FALSE(ticket->is_db_dirty());
          CASE_EXPECT_EQ(1U, runtime.db().calls("async_jobs", operation::kl_add_index));
        }
        if (ticket->is_writeable() && ticket->is_db_dirty()) {
          result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
          if (result < 0) RPC_RETURN_CODE(result);
        }

        const auto pushes = outbound_streams<PROJECT_NAMESPACE_ID::SSTradeOrderTicketEventSync>(
            runtime.transport(), begin, lobby_id, rpc::lobby::packer::get_full_name_of_trade_order_ticket_event_sync());
        int confirmations = 0;
        int completions = 0;
        for (const auto& push : pushes) {
          CASE_EXPECT_EQ(1, push.user_keys_size());
          if (push.user_keys_size() == 1) CASE_EXPECT_EQ(kOrderPublisher, push.user_keys(0).user_id());
          CASE_EXPECT_EQ(order_id, push.data().ticket_key().trade_order_ticket_id());
          CASE_EXPECT_FALSE(push.data().has_snapshot());
          for (const auto& event : push.data().event_data()) {
            if (event.has_confirmation()) {
              ++confirmations;
              CASE_EXPECT_EQ(confirmation_id, event.confirmation().confirmation().confirmation_key());
              CASE_EXPECT_EQ(5, event.confirmation().confirmation().trade_count());
            }
            if (event.has_state() && event.state().state() == atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION) {
              ++completions;
            }
          }
        }
        CASE_EXPECT_EQ(1, confirmations);
        CASE_EXPECT_EQ(1, completions);

        std::vector<rpc::db::async_jobs::table_user_async_jobs_list_message> jobs;
        result = RPC_AWAIT_CODE_RESULT(
            rpc::async_jobs::get_jobs(ctx, PROJECT_NAMESPACE_ID::EN_PAJT_NORMAL, kOrderPublisher, 1, jobs));
        CASE_EXPECT_EQ(0, result);
        CASE_EXPECT_EQ(1U, jobs.size());
        if (jobs.size() == 1 && jobs.front().message) {
          const auto& job = **jobs.front().message;
          CASE_EXPECT_EQ(kOrderPublisher, job.user_id());
          CASE_EXPECT_EQ(1U, job.zone_id());
          const auto& update = job.job_data().trade_order().data();
          CASE_EXPECT_EQ(order_id, update.ticket_key().trade_order_ticket_id());
          CASE_EXPECT_TRUE(update.has_snapshot());
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION,
                         update.snapshot().meta().ticket_state());
          CASE_EXPECT_EQ(0, update.snapshot().meta().sales_order().left_item_count());
          CASE_EXPECT_EQ(1U, update.snapshot().confirmation().count(confirmation_id));
        }
        RPC_RETURN_CODE(0);
      });
}
}  // namespace

CASE_TEST(trade_order, sale_completion_delivers_wal_and_one_offline_snapshot) { run_sale_completion_delivery(false); }

CASE_TEST(trade_order, sale_offline_snapshot_waits_for_successful_terminal_save_retry) {
  run_sale_completion_delivery(true);
}

CASE_TEST(trade_order, owner_heartbeat_recovers_completion_after_offline_snapshot_timeout) {
  constexpr int32_t area = 26;
  constexpr int64_t order_id = 2401;
  constexpr int64_t confirmation_id = 9501;
  using operation = atfw::testing::mock_db::op_type;
  atfw::testing::runtime runtime;
  if (!start_order_runtime(runtime)) return;
  auto cleanup = gsl::finally([&] {
    auto ctx = rpc::context::create_without_task();
    trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
    CASE_EXPECT_EQ(0, runtime.stop());
  });
  runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_user_async_jobs>();
  atfw::testing::mock_node lobby;
  lobby.set_id(0x130065).set_name("offline-snapshot-heartbeat-lobby").set_type_name("lobbysvr").set_zone_id(1);
  auto sender = runtime.discovery().add_node(lobby);
  CASE_EXPECT_TRUE(!!sender);
  if (!sender) return;

  atfw::trade::trade_order_ticket_key key;
  auto settle = runtime.run_task(
      "settle_with_offline_snapshot_timeout", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        const auto server = logic_config::me()->get_local_server_id();
        auto result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(
            ctx, area, kOrderSlot, atfw::trade::DTradeOrderTicketMeta::kSalesOrder));
        if (result < 0) RPC_RETURN_CODE(result);
        const auto sale = make_sale(ctx, area, order_id, 80);
        key = order_key(sale);
        result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
        if (result < 0) RPC_RETURN_CODE(result);
        order_ticket::ptr_type ticket;
        result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
        if (result < 0) RPC_RETURN_CODE(result);
        if (!ticket) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        ticket->unsubscribe(ctx, sale.sales_order().user_key());

        result = RPC_AWAIT_CODE_RESULT(prepare_sale_settlement(ctx, sale, "offline-snapshot-timeout", 0x14001,
                                                               "match-worker-a", 5, confirmation_id));
        if (result < 0) RPC_RETURN_CODE(result);
        int append_attempts = 0;
        auto failure = runtime.db().mock_table("async_jobs");
        failure.on(operation::kl_add_index, [&](atfw::testing::db_table_context& call) {
          ++append_attempts;
          if (append_attempts != 1) return false;
          call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
          return true;
        });

        atfw::trade::SSTradeOrderTransactionCommitReq commit;
        *commit.mutable_ticket_key() = key;
        commit.mutable_transaction_request()->set_transaction_uuid("offline-snapshot-timeout");
        atfw::trade::SSTradeOrderTransactionCommitRsp committed;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_commit(ctx, server, commit, committed));
        if (result < 0) RPC_RETURN_CODE(result);
        if (ticket->is_writeable() && ticket->is_db_dirty()) {
          result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
          if (result < 0) RPC_RETURN_CODE(result);
        }
        CASE_EXPECT_EQ(1, append_attempts);
        if (ticket->is_writeable()) {
          result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
          if (result < 0) RPC_RETURN_CODE(result);
        }

        CASE_EXPECT_EQ(1, append_attempts);
        std::vector<rpc::db::async_jobs::table_user_async_jobs_list_message> jobs;
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND,
                       RPC_AWAIT_CODE_RESULT(rpc::async_jobs::get_jobs(ctx, PROJECT_NAMESPACE_ID::EN_PAJT_NORMAL,
                                                                       kOrderPublisher, 1, jobs)));
        CASE_EXPECT_TRUE(jobs.empty());
        RPC_RETURN_CODE(0);
      });
  const auto settled = runtime.wait(settle, std::chrono::seconds{5});
  CASE_EXPECT_TRUE(settled.task_exited);
  CASE_EXPECT_EQ(0, settled.result_code);
  if (!settled.task_exited || settled.result_code < 0) return;

  atfw::trade::SSTradeUpdateOrderHeartbeatReq heartbeat;
  *heartbeat.add_heartbeat_data()->mutable_ticket_key() = key;
  atfw::trade::SSTradeUpdateOrderHeartbeatRsp reply;
  std::vector<PROJECT_NAMESPACE_ID::SSTradeOrderTicketEventSync> pushes;
  CASE_EXPECT_TRUE(send_heartbeat(runtime, sender, kOrderPublisher, heartbeat, reply, pushes));
  CASE_EXPECT_EQ(0, reply.result_code());
  CASE_EXPECT_EQ(0, reply.not_found_ticket_key_size());
  CASE_EXPECT_EQ(0, reply.event_id_error_ticket_key_size());
  CASE_EXPECT_EQ(1U, pushes.size());
  if (pushes.size() == 1) {
    const auto& push = pushes.front();
    CASE_EXPECT_EQ(1, push.user_keys_size());
    if (push.user_keys_size() == 1) CASE_EXPECT_EQ(kOrderPublisher, push.user_keys(0).user_id());
    const auto& update = push.data();
    CASE_EXPECT_EQ(order_id, update.ticket_key().trade_order_ticket_id());
    CASE_EXPECT_TRUE(update.has_snapshot());
    CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION, update.snapshot().meta().ticket_state());
    CASE_EXPECT_EQ(0, update.snapshot().meta().sales_order().left_item_count());
    CASE_EXPECT_EQ(1U, update.snapshot().confirmation().count(confirmation_id));
  }
  CASE_EXPECT_EQ(1U, runtime.db().calls("async_jobs", operation::kl_add_index));
}

CASE_TEST(trade_order, prepared_sale_decisions_survive_slot_reload) {
  constexpr int32_t area = 20;
  constexpr auto order_type = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  run_order_case(area, order_type, [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
    constexpr uint64_t first_worker = 0x14001;
    constexpr uint64_t second_worker = 0x14002;
    constexpr int64_t confirmation_id = 9211;
    const auto server = logic_config::me()->get_local_server_id();
    const auto sale = make_sale(ctx, area, 1801, 80);
    const auto key = order_key(sale);
    auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
    if (result < 0) RPC_RETURN_CODE(result);
    result = RPC_AWAIT_CODE_RESULT(
        prepare_sale_settlement(ctx, sale, "recover-commit", first_worker, "match-worker-a", 2, confirmation_id));
    if (result < 0) RPC_RETURN_CODE(result);

    auto reload_ticket = [&](const char* prepared_uuid, bool damage_transaction_storage) -> rpc::result_code_type {
      order_ticket::ptr_type ticket;
      auto status = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
      if (status < 0) RPC_RETURN_CODE(status);
      if (!ticket) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
      status = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
      if (status < 0) RPC_RETURN_CODE(status);

      auto previous = atfw::util::memory::weak_rc_ptr<order_ticket>{ticket};
      ticket.reset();
      trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
      CASE_EXPECT_TRUE(previous.expired());
      status =
          RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, order_type));
      if (status < 0) RPC_RETURN_CODE(status);
      if (damage_transaction_storage) {
        const auto environment = logic_config::me()->get_deployment_environment_name();
        rpc::shared_message<detail_table> stored{ctx};
        uint64_t version = 0;
        status = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
            ctx, environment, area, key.trade_order_ticket_id(), *stored, version));
        if (status < 0) RPC_RETURN_CODE(status);
        auto* storage = stored->mutable_order_detail_unstable()->mutable_transaction_storage();
        const auto transaction_bytes = storage->value();
        CASE_EXPECT_FALSE(transaction_bytes.empty());
        if (transaction_bytes.empty()) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        storage->set_value(std::string(1, static_cast<char>(0x80)));  // Unterminated protobuf varint.
        status = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::partly_save_mutable_data(
            ctx, environment, area, key.trade_order_ticket_id(), stored, version));
        if (status < 0) RPC_RETURN_CODE(status);

        atfw::trade::SSTradeOrderGetOrderReq get;
        *get.add_ticket_key() = key;
        atfw::trade::SSTradeOrderGetOrderRsp get_order_response;
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK,
                       RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, get_order_response)));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK, get_order_response.result_code());
        CASE_EXPECT_TRUE(get_order_response.order_detail().empty());
        CASE_EXPECT_TRUE(get_order_response.not_found_ticket_key().empty());

        storage->set_value(transaction_bytes);
        status = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::partly_save_mutable_data(
            ctx, environment, area, key.trade_order_ticket_id(), stored, version));
        if (status < 0) RPC_RETURN_CODE(status);
      }
      status = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
      if (status < 0) RPC_RETURN_CODE(status);
      if (!ticket || !ticket->get_transaction_handle()) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
      CASE_EXPECT_EQ(first_worker, ticket->get_lock().lock_by_server_id());
      CASE_EXPECT_EQ(1U, ticket->get_transaction_handle()->get_running_transactions().count(prepared_uuid));
      RPC_RETURN_CODE(0);
    };

    result = RPC_AWAIT_CODE_RESULT(reload_ticket("recover-commit", true));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_LOCKED,
                   RPC_AWAIT_CODE_RESULT(prepare_sale_settlement(ctx, sale, "competing-prepare", second_worker,
                                                                 "match-worker-b", 1, 9212)));

    atfw::trade::SSTradeOrderTransactionCommitReq commit;
    *commit.mutable_ticket_key() = key;
    commit.mutable_transaction_request()->set_transaction_uuid("recover-commit");
    for (int attempt = 0; attempt < 2; ++attempt) {
      atfw::trade::SSTradeOrderTransactionCommitRsp committed;
      CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_commit(ctx, server, commit, committed)));
    }

    result = RPC_AWAIT_CODE_RESULT(
        prepare_sale_settlement(ctx, sale, "recover-reject", first_worker, "match-worker-a", 1, 9213));
    if (result < 0) RPC_RETURN_CODE(result);
    result = RPC_AWAIT_CODE_RESULT(reload_ticket("recover-reject", false));
    if (result < 0) RPC_RETURN_CODE(result);

    atfw::trade::SSTradeOrderTransactionRejectReq reject;
    *reject.mutable_ticket_key() = key;
    reject.mutable_transaction_request()->set_transaction_uuid("recover-reject");
    atfw::trade::SSTradeOrderTransactionRejectRsp rejected;
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_reject(ctx, server, reject, rejected)));

    commit.mutable_transaction_request()->set_transaction_uuid("recover-reject");
    atfw::trade::SSTradeOrderTransactionCommitRsp late_commit;
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_commit(ctx, server, commit, late_commit)));

    atfw::trade::SSTradeOrderGetOrderReq get;
    *get.add_ticket_key() = key;
    atfw::trade::SSTradeOrderGetOrderRsp details;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(1, details.order_detail_size());
    if (details.order_detail_size() == 1) {
      const auto& detail = details.order_detail(0);
      CASE_EXPECT_EQ(3, detail.meta().sales_order().left_item_count());
      CASE_EXPECT_EQ(1U, detail.confirmation().size());
      CASE_EXPECT_EQ(1U, detail.confirmation().count(confirmation_id));
    }
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(prepare_sale_settlement(ctx, sale, "prepare-after-reject", second_worker,
                                                                    "match-worker-b", 1, 9214)));
    rejected.Clear();
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_reject(ctx, server, reject, rejected)));
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_LOCKED,
                   RPC_AWAIT_CODE_RESULT(prepare_sale_settlement(ctx, sale, "prepare-after-repeated-reject",
                                                                 first_worker, "match-worker-a", 1, 9215)));
    RPC_RETURN_CODE(0);
  });
}

namespace {
void run_prepared_sale_expiration(bool commit) {
  constexpr int32_t area = 22;
  constexpr auto order_type = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  run_order_case(
      area, order_type, [commit](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        using operation = atfw::testing::mock_db::op_type;
        constexpr const char* detail_table_name = "table_trade_order_ticket_detail";
        constexpr int64_t order_id = 2004;
        constexpr int64_t confirmation_id = 9214;
        constexpr uint64_t worker = 0x14001;
        constexpr char transaction_uuid[] = "prepared-sale-past-expiration";
        const auto server = logic_config::me()->get_local_server_id();
        auto sale = make_sale(ctx, area, order_id, 80);
        const auto expiration = std::chrono::system_clock::to_time_t(ctx.logical_now()) + 60;
        sale.mutable_valid_end_timestamp()->set_seconds(expiration);
        const auto key = order_key(sale);
        auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
        if (result < 0) RPC_RETURN_CODE(result);
        result = RPC_AWAIT_CODE_RESULT(
            prepare_sale_settlement(ctx, sale, transaction_uuid, worker, "sale-expiration-worker", 2, confirmation_id));
        if (result < 0) RPC_RETURN_CODE(result);
        auto& manager = *global_order_manager::me();
        order_ticket::ptr_type ticket;
        result = RPC_AWAIT_CODE_RESULT(manager.mutable_writeable_order_ticket(ctx, key, ticket));
        if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
        if (result < 0) RPC_RETURN_CODE(result);
        const auto previous = atfw::util::memory::weak_rc_ptr<order_ticket>{ticket};
        ticket.reset();
        trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
        CASE_EXPECT_TRUE(previous.expired());
        result =
            RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, order_type));
        if (result < 0) RPC_RETURN_CODE(result);
        result = RPC_AWAIT_CODE_RESULT(manager.mutable_writeable_order_ticket(ctx, key, ticket));
        if (result < 0 || !ticket || !ticket->get_transaction_handle())
          RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);

        using clock = atfw::util::time::time_utility;
        const auto offset = clock::get_global_now_offset();
        auto restore_clock = gsl::finally([offset] { clock::set_global_now_offset(offset); });
        const auto deadline = std::chrono::system_clock::from_time_t(expiration) + std::chrono::seconds{1};
        clock::set_global_now_offset(offset + (deadline - ctx.logical_now()));
        trade_order_slot_recovery_test::run_due_order_timers(ctx, key);
        CASE_EXPECT_TRUE(protobuf_to_system_clock(ticket->get_lock().lock_timeout()) > ctx.logical_now());
        CASE_EXPECT_EQ(worker, ticket->get_lock().lock_by_server_id());
        CASE_EXPECT_EQ(1U, ticket->get_transaction_handle()->get_running_transactions().count(transaction_uuid));
        CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING, ticket->get_state());
        CASE_EXPECT_EQ(5, ticket->get_meta().sales_order().left_item_count());
        CASE_EXPECT_EQ(0U, runtime.db().calls(detail_table_name, operation::set_ttl));

        atfw::trade::SSTradeOrderFetchSalesOrderReq fetch;
        *fetch.mutable_product_key() = sale.trade_product_key();
        fetch.add_slot_ids(kOrderSlot);
        fetch.mutable_price_id_bound_info()->set_count(1);
        atfw::trade::SSTradeOrderFetchSalesOrderRsp page;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_sales_order(ctx, server, fetch, page));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(0, page.result_code());
        CASE_EXPECT_TRUE(page.orders().empty());

        if (commit) {
          atfw::trade::SSTradeOrderTransactionCommitReq req;
          *req.mutable_ticket_key() = key;
          req.mutable_transaction_request()->set_transaction_uuid(transaction_uuid);
          atfw::trade::SSTradeOrderTransactionCommitRsp rsp;
          result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_commit(ctx, server, req, rsp));
        } else {
          atfw::trade::SSTradeOrderTransactionRejectReq req;
          *req.mutable_ticket_key() = key;
          req.mutable_transaction_request()->set_transaction_uuid(transaction_uuid);
          atfw::trade::SSTradeOrderTransactionRejectRsp rsp;
          result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_reject(ctx, server, req, rsp));
        }
        if (result < 0) RPC_RETURN_CODE(result);
        trade_order_slot_recovery_test::run_due_order_timers(ctx, key);
        CASE_EXPECT_EQ(0U, ticket->get_lock().lock_by_server_id());
        CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_EXPIRATION, ticket->get_state());
        if (ticket->is_writeable() && ticket->is_db_dirty()) {
          result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
          if (result < 0) RPC_RETURN_CODE(result);
        }

        detail_table stored;
        uint64_t version = 0;
        result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
            ctx, logic_config::me()->get_deployment_environment_name(), area, order_id, stored, version));
        if (result < 0) RPC_RETURN_CODE(result);
        const auto& unstable = stored.order_detail_unstable();
        const auto& detail = unstable.order_ticket_data_mutable();
        CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_EXPIRATION, detail.meta().ticket_state());
        CASE_EXPECT_EQ(commit ? 3 : 5, detail.meta().sales_order().left_item_count());
        CASE_EXPECT_EQ(commit ? 1U : 0U, detail.confirmation().size());
        CASE_EXPECT_EQ(commit ? 1U : 0U, detail.confirmation().count(confirmation_id));
        CASE_EXPECT_EQ(0U, unstable.lock().lock_by_server_id());
        int expirations = 0;
        int confirmations = 0;
        for (const auto& event : unstable.event_logs()) {
          if (event.has_state() && event.state().state() == atfw::trade::EN_TRADE_ORDER_TICKET_STATE_EXPIRATION)
            ++expirations;
          if (event.has_confirmation() && event.confirmation().confirmation().confirmation_key() == confirmation_id)
            ++confirmations;
        }
        CASE_EXPECT_EQ(1, expirations);
        CASE_EXPECT_EQ(commit ? 1 : 0, confirmations);
        CASE_EXPECT_GT(runtime.db().calls(detail_table_name, operation::set_ttl), 0U);
        RPC_RETURN_CODE(0);
      });
}
}  // namespace

CASE_TEST(trade_order, sale_expires_after_committing_recovered_prepared_transaction) {
  run_prepared_sale_expiration(true);
}

CASE_TEST(trade_order, sale_expires_after_rejecting_recovered_prepared_transaction) {
  run_prepared_sale_expiration(false);
}

namespace {
enum class sale_coordinator_reply { kCommit, kReject, kNotFound };

template <class AcknowledgeRequest, class AcknowledgeResponse>
static void run_sale_coordinator_recovery(int32_t area, const char* transaction_uuid, gsl::string_view acknowledge_rpc,
                                          sale_coordinator_reply reply) {
  using atfw::distributed_system::EN_DISTRIBUTED_TRANSACTION_STATUS_COMMITED;
  using atfw::distributed_system::EN_DISTRIBUTED_TRANSACTION_STATUS_REJECTED;
  using atfw::distributed_system::SSDistributeTransactionQueryReq;
  using atfw::distributed_system::SSDistributeTransactionQueryRsp;
  constexpr int64_t order_id = 3801;
  constexpr int64_t confirmation_id = 9601;
  constexpr uint64_t worker = 0x14001;
  constexpr auto order_type = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  const bool commit = reply == sale_coordinator_reply::kCommit;
  const bool not_found = reply == sale_coordinator_reply::kNotFound;
  const auto decision =
      commit ? EN_DISTRIBUTED_TRANSACTION_STATUS_COMMITED : EN_DISTRIBUTED_TRANSACTION_STATUS_REJECTED;
  atfw::testing::runtime runtime;
  if (!start_order_runtime(runtime)) return;
  atfw::testing::mock_node coordinator;
  coordinator.set_id(0x1B0039)
      .set_name("order-test-coordinator")
      .set_type_id(PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kDtcoordFieldNumber)
      .set_type_name("dtcoordsvr")
      .set_zone_id(1)
      .add_label("hpa_scaling_ready", "1");
  CASE_EXPECT_TRUE(!!runtime.discovery().add_node(coordinator));
  logic_server_last_common_module()->reload();

  order_ticket::ptr_type recovered;
  atfw::trade::trade_order_ticket_key key;
  auto setup = runtime.run_task(
      "reload_prepared_sale", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        auto result =
            RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, order_type));
        if (result < 0) RPC_RETURN_CODE(result);
        const auto sale = make_sale(ctx, area, order_id, 80);
        key = order_key(sale);
        result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
        if (result < 0) RPC_RETURN_CODE(result);
        result = RPC_AWAIT_CODE_RESULT(
            prepare_sale_settlement(ctx, sale, transaction_uuid, worker, "sale-recovery-worker", 2, confirmation_id));
        if (result < 0) RPC_RETURN_CODE(result);

        order_ticket::ptr_type previous;
        auto& manager = *global_order_manager::me();
        result = RPC_AWAIT_CODE_RESULT(manager.mutable_writeable_order_ticket(ctx, key, previous));
        if (result < 0 || !previous) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        result = RPC_AWAIT_CODE_RESULT(previous->save(ctx));
        if (result < 0) RPC_RETURN_CODE(result);
        const auto old_ticket = atfw::util::memory::weak_rc_ptr<order_ticket>{previous};
        previous.reset();
        trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
        CASE_EXPECT_TRUE(old_ticket.expired());
        result =
            RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, order_type));
        if (result < 0) RPC_RETURN_CODE(result);
        RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(manager.mutable_writeable_order_ticket(ctx, key, recovered)));
      });
  const auto loaded = runtime.wait(setup, std::chrono::seconds{5});
  CASE_EXPECT_TRUE(loaded.task_exited);
  CASE_EXPECT_EQ(0, loaded.result_code);
  CASE_EXPECT_TRUE(recovered && recovered->get_transaction_handle());
  if (!loaded.task_exited || loaded.result_code < 0 || !recovered || !recovered->get_transaction_handle()) {
    CASE_EXPECT_EQ(0, runtime.stop());
    return;
  }
  const auto& handle = recovered->get_transaction_handle();
  const auto participator_key = handle->get_participator_key();
  const auto prepared_event_id = recovered->get_last_event_id();
  CASE_EXPECT_EQ(worker, recovered->get_lock().lock_by_server_id());
  CASE_EXPECT_EQ(1U, handle->get_running_transactions().count(transaction_uuid));

  size_t queries = 0;
  size_t acknowledgements = 0;
  int64_t resolved_event_id = 0;
  auto query_rule = runtime.ss().mock(
      rpc::transaction::packer::get_full_name_of_query(), SSDistributeTransactionQueryReq::descriptor()->full_name(),
      SSDistributeTransactionQueryRsp::descriptor()->full_name(),
      [&](const atfw::testing::ss_request_view& request, google::protobuf::Message& response) -> rpc::result_code_type {
        ++queries;
        const auto& query = static_cast<const SSDistributeTransactionQueryReq&>(request.body);
        CASE_EXPECT_EQ(transaction_uuid, query.metadata().transaction_uuid());
        CASE_EXPECT_EQ(worker, recovered->get_lock().lock_by_server_id());
        CASE_EXPECT_EQ(prepared_event_id, recovered->get_last_event_id());
        CASE_EXPECT_EQ(0U, acknowledgements);
        if (queries == 1) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT);
        if (not_found) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_TRANSACTION_NOT_FOUND);
        auto* storage = static_cast<SSDistributeTransactionQueryRsp&>(response).mutable_storage();
        *storage->mutable_metadata() = query.metadata();
        storage->mutable_metadata()->set_status(decision);
        auto& participant = (*storage->mutable_participators())[participator_key];
        participant.set_participator_key(participator_key);
        participant.set_participator_status(decision);
        RPC_RETURN_CODE(0);
      });
  auto ack_rule = runtime.ss().mock(
      acknowledge_rpc, AcknowledgeRequest::descriptor()->full_name(), AcknowledgeResponse::descriptor()->full_name(),
      [&](const atfw::testing::ss_request_view& request, google::protobuf::Message& response) -> rpc::result_code_type {
        ++acknowledgements;
        const auto& ack = static_cast<const AcknowledgeRequest&>(request.body);
        CASE_EXPECT_EQ(transaction_uuid, ack.metadata().transaction_uuid());
        CASE_EXPECT_EQ(participator_key, ack.participator_key());
        CASE_EXPECT_EQ(0U, recovered->get_lock().lock_by_server_id());
        if (acknowledgements == 1) {
          resolved_event_id = recovered->get_last_event_id();
          if (commit) {
            CASE_EXPECT_GT(resolved_event_id, prepared_event_id);
          } else {
            CASE_EXPECT_EQ(prepared_event_id, resolved_event_id);
          }
          RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT);
        }
        CASE_EXPECT_EQ(resolved_event_id, recovered->get_last_event_id());
        *static_cast<AcknowledgeResponse&>(response).mutable_metadata() = ack.metadata();
        RPC_RETURN_CODE(0);
      });
  CASE_EXPECT_TRUE(!!query_rule);
  CASE_EXPECT_TRUE(!!ack_rule);

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
  while (std::chrono::steady_clock::now() < deadline &&
         (!handle->get_running_transactions().empty() || !handle->get_finished_transactions().empty())) {
    if (handle->has_resolve_custom_timer_for_unit_test()) {
      handle->fire_resolve_custom_timer_for_unit_test(handle->get_resolve_custom_timer_timepoint_for_unit_test());
    }
    if (runtime.pump_once() < 0) break;
  }
  CASE_EXPECT_TRUE(handle->get_running_transactions().empty());
  CASE_EXPECT_TRUE(handle->get_finished_transactions().empty());
  CASE_EXPECT_EQ(2U, queries);
  CASE_EXPECT_EQ(not_found ? 0U : 2U, acknowledgements);
  CASE_EXPECT_EQ(0U, recovered->get_lock().lock_by_server_id());
  if (not_found) CASE_EXPECT_EQ(prepared_event_id, recovered->get_last_event_id());

  auto check =
      runtime.run_task("check_resolved_sale", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        auto close_slot =
            gsl::finally([&] { trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot); });
        atfw::trade::SSTradeOrderGetOrderReq get;
        *get.add_ticket_key() = key;
        atfw::trade::SSTradeOrderGetOrderRsp details;
        auto result = RPC_AWAIT_CODE_RESULT(
            rpc::trade_order::get_order(ctx, logic_config::me()->get_local_server_id(), get, details));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(1, details.order_detail_size());
        if (details.order_detail_size() == 1) {
          const auto& detail = details.order_detail(0);
          CASE_EXPECT_EQ(commit ? 3 : 5, detail.meta().sales_order().left_item_count());
          CASE_EXPECT_EQ(commit ? 1U : 0U, detail.confirmation().size());
          CASE_EXPECT_EQ(commit ? 1U : 0U, detail.confirmation().count(confirmation_id));
        }

        if (recovered->is_db_dirty()) {
          result = RPC_AWAIT_CODE_RESULT(recovered->save(ctx));
          if (result < 0) RPC_RETURN_CODE(result);
        }
        detail_table stored;
        uint64_t version = 0;
        result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
            ctx, logic_config::me()->get_deployment_environment_name(), area, order_id, stored, version));
        if (result < 0) RPC_RETURN_CODE(result);
        const auto& saved = stored.order_detail_unstable();
        CASE_EXPECT_EQ(0U, saved.lock().lock_by_server_id());
        CASE_EXPECT_TRUE(saved.lock().lock_by_server_name().empty());
        CASE_EXPECT_EQ(commit ? 1U : 0U, saved.order_ticket_data_mutable().confirmation().count(confirmation_id));
        if (not_found) {
          const auto& meta = saved.order_ticket_data_mutable().meta();
          CASE_EXPECT_EQ(5, meta.sales_order().left_item_count());
          atfw::distributed_system::transaction_participator_snapshot snapshot;
          if (!saved.transaction_storage().UnpackTo(&snapshot))
            RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK);
          CASE_EXPECT_TRUE(snapshot.running_transaction().empty());
          CASE_EXPECT_TRUE(snapshot.finished_transaction().empty());
          result =
              RPC_AWAIT_CODE_RESULT(prepare_sale_settlement(ctx, meta, "next-sale-after-coordinator-not-found",
                                                            worker + 1, "next-sale-worker", 2, confirmation_id + 1));
          if (result < 0) RPC_RETURN_CODE(result);
          CASE_EXPECT_EQ(worker + 1, recovered->get_lock().lock_by_server_id());
        }
        RPC_RETURN_CODE(0);
      });
  const auto checked = runtime.wait(check, std::chrono::seconds{5});
  CASE_EXPECT_TRUE(checked.task_exited);
  CASE_EXPECT_EQ(0, checked.result_code);
  recovered.reset();
  CASE_EXPECT_EQ(0, runtime.stop());
}
}  // namespace

CASE_TEST(trade_order, recovered_prepared_sale_resolves_lost_commit_through_coordinator) {
  run_sale_coordinator_recovery<atfw::distributed_system::SSDistributeTransactionCommitParticipatorReq,
                                atfw::distributed_system::SSDistributeTransactionCommitParticipatorRsp>(
      39, "sale-resolve-lost-commit", rpc::transaction::packer::get_full_name_of_commit_participator(),
      sale_coordinator_reply::kCommit);
}

CASE_TEST(trade_order, recovered_prepared_sale_resolves_lost_reject_through_coordinator) {
  run_sale_coordinator_recovery<atfw::distributed_system::SSDistributeTransactionRejectParticipatorReq,
                                atfw::distributed_system::SSDistributeTransactionRejectParticipatorRsp>(
      62, "sale-resolve-lost-reject", rpc::transaction::packer::get_full_name_of_reject_participator(),
      sale_coordinator_reply::kReject);
}

CASE_TEST(trade_order, recovered_prepared_sale_unlocks_when_coordinator_has_no_transaction) {
  run_sale_coordinator_recovery<atfw::distributed_system::SSDistributeTransactionRejectParticipatorReq,
                                atfw::distributed_system::SSDistributeTransactionRejectParticipatorRsp>(
      62, "sale-resolve-missing-transaction", rpc::transaction::packer::get_full_name_of_reject_participator(),
      sale_coordinator_reply::kNotFound);
}

CASE_TEST(trade_order, only_new_slot_owner_persists_and_acknowledges_recovered_sale) {
  using atfw::distributed_system::EN_DISTRIBUTED_TRANSACTION_STATUS_COMMITED;
  using atfw::distributed_system::SSDistributeTransactionCommitParticipatorReq;
  using atfw::distributed_system::SSDistributeTransactionCommitParticipatorRsp;
  using atfw::distributed_system::SSDistributeTransactionQueryReq;
  using atfw::distributed_system::SSDistributeTransactionQueryRsp;
  using slot_table = PROJECT_NAMESPACE_ID::table_trade_order_ticket_slot;
  namespace slot_db = rpc::db::table_trade_order_ticket_slot;
  namespace detail_db = rpc::db::table_trade_order_ticket_detail;
  constexpr int32_t area = 39;
  constexpr int64_t order_id = 3802;
  constexpr int64_t confirmation_id = 9602;
  constexpr auto order_type = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  constexpr uint64_t old_owner = 0x11000016;
  constexpr uint64_t new_owner = 0x11000017;
  constexpr char transaction_uuid[] = "sale-commit-across-slot-handoff";
  atfw::trade::trade_order_ticket_key key;
  detail_table handed_off_detail;
  std::vector<slot_table> handed_off_slices;

  for (const auto owner : {old_owner, new_owner}) {
    const bool outgoing = owner == old_owner;
    atfw::testing::runtime runtime;
    atfw::testing::runtime_options options;
    options.app_id = owner;
    options.app_name = outgoing ? "sale-commit-old-owner" : "sale-commit-new-owner";
    if (!start_order_runtime(runtime, options)) return;
    order_ticket::ptr_type ticket;
    auto cleanup = gsl::finally([&] {
      auto ctx = rpc::context::create_without_task();
      trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
      CASE_EXPECT_EQ(0, runtime.stop());
    });
    atfw::testing::mock_node coordinator;
    coordinator.set_id(0x1B0039)
        .set_name("order-test-coordinator")
        .set_type_id(PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kDtcoordFieldNumber)
        .set_type_name("dtcoordsvr")
        .set_zone_id(1)
        .add_label("hpa_scaling_ready", "1");
    CASE_EXPECT_TRUE(!!runtime.discovery().add_node(coordinator));
    logic_server_last_common_module()->reload();

    uint64_t handoff_version = 0;
    int64_t prepared_event_id = 0;
    const auto query_rpc = rpc::transaction::packer::get_full_name_of_query();
    const auto commit_rpc = rpc::transaction::packer::get_full_name_of_commit_participator();
    runtime.ss().expect(query_rpc).times(1);
    runtime.ss().expect(commit_rpc).times(outgoing ? 0 : 1);
    runtime.ss().expect(rpc::transaction::packer::get_full_name_of_reject_participator()).times(0);
    auto query_rule = runtime.ss().mock(
        query_rpc, SSDistributeTransactionQueryReq::descriptor()->full_name(),
        SSDistributeTransactionQueryRsp::descriptor()->full_name(),
        [&](const atfw::testing::ss_request_view& request,
            google::protobuf::Message& response) -> rpc::result_code_type {
          const auto& query = static_cast<const SSDistributeTransactionQueryReq&>(request.body);
          CASE_EXPECT_EQ(transaction_uuid, query.metadata().transaction_uuid());
          CASE_EXPECT_EQ(owner, request.head.node_id());
          if (!ticket || !ticket->get_transaction_handle()) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
          if (outgoing) {
            // Complete the transfer while the old resolver is waiting for its query reply.
            if (request.context == nullptr) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM);
            auto& ctx = *request.context;
            auto result = trade_order_slot_recovery_test::begin_sales_move_out(ctx, ticket, new_owner);
            if (result < 0) RPC_RETURN_CODE(result);
            result =
                RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::save_moving_sales_slot(ctx, area, kOrderSlot));
            if (result < 0) RPC_RETURN_CODE(result);
            trade_order_slot_recovery_test::flush_slot_transfers(ctx);
            CASE_EXPECT_FALSE(ticket->is_writeable());
            detail_table before_reply;
            result =
                RPC_AWAIT_CODE_RESULT(detail_db::get_all(ctx, logic_config::me()->get_deployment_environment_name(),
                                                         area, order_id, before_reply, handoff_version));
            if (result < 0) RPC_RETURN_CODE(result);
          }
          auto* storage = static_cast<SSDistributeTransactionQueryRsp&>(response).mutable_storage();
          *storage->mutable_metadata() = query.metadata();
          storage->mutable_metadata()->set_status(EN_DISTRIBUTED_TRANSACTION_STATUS_COMMITED);
          const auto& participant_key = ticket->get_transaction_handle()->get_participator_key();
          auto& participant = (*storage->mutable_participators())[participant_key];
          participant.set_participator_key(participant_key);
          participant.set_participator_status(EN_DISTRIBUTED_TRANSACTION_STATUS_COMMITED);
          RPC_RETURN_CODE(0);
        });
    auto ack_rule = runtime.ss().mock(
        commit_rpc, SSDistributeTransactionCommitParticipatorReq::descriptor()->full_name(),
        SSDistributeTransactionCommitParticipatorRsp::descriptor()->full_name(),
        [&](const atfw::testing::ss_request_view& request,
            google::protobuf::Message& response) -> rpc::result_code_type {
          const auto& ack = static_cast<const SSDistributeTransactionCommitParticipatorReq&>(request.body);
          CASE_EXPECT_EQ(new_owner, request.head.node_id());
          CASE_EXPECT_EQ(transaction_uuid, ack.metadata().transaction_uuid());
          CASE_EXPECT_EQ(ticket->get_transaction_handle()->get_participator_key(), ack.participator_key());
          *static_cast<SSDistributeTransactionCommitParticipatorRsp&>(response).mutable_metadata() = ack.metadata();
          RPC_RETURN_CODE(0);
        });
    CASE_EXPECT_TRUE(!!query_rule && !!ack_rule);

    auto setup = runtime.run_task(
        "prepare_sale_handoff_owner", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
          const auto environment = logic_config::me()->get_deployment_environment_name();
          if (!outgoing) {
            // The isolated runtimes use separate mock stores. Restore the bytes read after handoff.
            std::vector<rpc::shared_message<slot_table>> slices;
            for (const auto& stored : handed_off_slices) {
              slices.emplace_back(ctx);
              *slices.back() = stored;
              slices.back()->set_deployment_environment(environment.data(), environment.size());
            }
            uint64_t version = 0;
            auto result = RPC_AWAIT_CODE_RESULT(slot_db::replace_by_map_key(ctx, gsl::make_span(slices), version));
            if (result < 0) RPC_RETURN_CODE(result);
            rpc::shared_message<detail_table> detail{ctx};
            *detail = handed_off_detail;
            detail->set_deployment_environment(environment.data(), environment.size());
            version = 0;
            result = RPC_AWAIT_CODE_RESULT(detail_db::replace(ctx, detail, version));
            if (result < 0) RPC_RETURN_CODE(result);
          }
          auto result =
              RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, order_type));
          if (result < 0) RPC_RETURN_CODE(result);
          if (outgoing) {
            const auto sale = make_sale(ctx, area, order_id, 80);
            key = order_key(sale);
            result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
            if (result < 0) RPC_RETURN_CODE(result);
            result = RPC_AWAIT_CODE_RESULT(prepare_sale_settlement(ctx, sale, transaction_uuid, 0x14001,
                                                                   "sale-handoff-worker", 2, confirmation_id));
            if (result < 0) RPC_RETURN_CODE(result);
          }
          result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
          if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
          prepared_event_id = ticket->get_last_event_id();
          if (outgoing) {
            RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(ticket->save(ctx)));
          }
          CASE_EXPECT_EQ(5, ticket->get_meta().sales_order().left_item_count());
          RPC_RETURN_CODE(0);
        });
    const auto loaded = runtime.wait(setup, std::chrono::seconds{5});
    CASE_EXPECT_TRUE(loaded.task_exited);
    CASE_EXPECT_EQ(0, loaded.result_code);
    CASE_EXPECT_TRUE(ticket && ticket->get_transaction_handle());
    if (!loaded.task_exited || loaded.result_code < 0 || !ticket || !ticket->get_transaction_handle()) return;
    const auto& handle = ticket->get_transaction_handle();
    CASE_EXPECT_EQ(1U, handle->get_running_transactions().count(transaction_uuid));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
    while (std::chrono::steady_clock::now() < deadline &&
           (!handle->get_running_transactions().empty() || !handle->get_finished_transactions().empty())) {
      if (handle->has_resolve_custom_timer_for_unit_test()) {
        handle->fire_resolve_custom_timer_for_unit_test(handle->get_resolve_custom_timer_timepoint_for_unit_test());
      }
      if (runtime.pump_once() < 0) break;
    }
    CASE_EXPECT_TRUE(handle->get_running_transactions().empty());
    CASE_EXPECT_TRUE(handle->get_finished_transactions().empty());

    auto verify = runtime.run_task(
        "verify_sale_handoff_owner", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
          const auto environment = logic_config::me()->get_deployment_environment_name();
          detail_table stored;
          uint64_t version = 0;
          if (!outgoing && ticket->is_db_dirty()) {
            const auto result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
            if (result < 0) RPC_RETURN_CODE(result);
          }
          auto result = RPC_AWAIT_CODE_RESULT(detail_db::get_all(ctx, environment, area, order_id, stored, version));
          if (result < 0) RPC_RETURN_CODE(result);
          const auto& unstable = stored.order_detail_unstable();
          const auto& saved = unstable.order_ticket_data_mutable();
          const auto& events = unstable.event_logs();
          const auto confirmation_count = std::count_if(events.begin(), events.end(), [](const auto& event) {
            return event.has_confirmation() &&
                   event.confirmation().confirmation().confirmation_key() == confirmation_id;
          });
          if (outgoing) {
            CASE_EXPECT_GT(handoff_version, 0U);
            CASE_EXPECT_EQ(handoff_version, version);
            CASE_EXPECT_EQ(prepared_event_id, ticket->get_last_event_id());
            CASE_EXPECT_EQ(5, saved.meta().sales_order().left_item_count());
            CASE_EXPECT_TRUE(saved.confirmation().empty());
            CASE_EXPECT_EQ(0, confirmation_count);
            handed_off_detail = std::move(stored);
            std::vector<atfw::util::memory::strong_rc_ptr<rpc::shared_message<slot_table>>> slices;
            result = RPC_AWAIT_CODE_RESULT(
                slot_db::get_all(ctx, environment, area, order_type, kOrderSlot, slices, version));
            if (result < 0) RPC_RETURN_CODE(result);
            for (const auto& slice : slices) {
              if (slice) handed_off_slices.push_back(**slice);
            }
            if (handed_off_slices.empty()) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
          } else {
            CASE_EXPECT_GT(ticket->get_last_event_id(), prepared_event_id);
            CASE_EXPECT_EQ(3, saved.meta().sales_order().left_item_count());
            CASE_EXPECT_EQ(1U, saved.confirmation().size());
            CASE_EXPECT_EQ(1U, saved.confirmation().count(confirmation_id));
            CASE_EXPECT_EQ(1, confirmation_count);
          }
          RPC_RETURN_CODE(0);
        });
    const auto verified = runtime.wait(verify, std::chrono::seconds{5});
    CASE_EXPECT_TRUE(verified.task_exited);
    CASE_EXPECT_EQ(0, verified.result_code);
    if (!verified.task_exited || verified.result_code < 0) return;
  }
}

CASE_TEST(trade_order, purchase_reject_reopens_matching_without_spending_budget) {
  constexpr int32_t area = 103;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder,
      [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
        constexpr int64_t order_id = 10301;
        constexpr int64_t quantity = 5;
        constexpr int64_t budget = 500;
        constexpr char first_transaction[] = "purchase-first-prepare";
        constexpr char next_transaction[] = "purchase-next-prepare";
        const auto server = logic_config::me()->get_local_server_id();
        auto order = make_order_meta(ctx, area, order_id);
        auto* purchase = order.mutable_purchase_order();
        purchase->set_origin_item_count(quantity);
        purchase->set_left_item_count(quantity);
        purchase->set_origin_price(budget);
        purchase->set_left_price(budget);
        purchase->set_current_unit_price(100);
        purchase->mutable_user_key()->set_zone_id(1);
        purchase->mutable_user_key()->set_user_id(kOrderPublisher);
        auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, order, 1, budget));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }

        atfw::trade::SSTradeOrderPublishPurchaseOrderReq publish;
        *publish.mutable_order() = order;
        atfw::trade::SSTradeOrderPublishPurchaseOrderRsp published;
        result = RPC_AWAIT_CODE_RESULT(
            rpc::trade_order::publish_purchase_order(ctx, server, 1, kOrderPublisher, publish, published));
        if (result < 0 || published.result_code() < 0) {
          RPC_RETURN_CODE(result < 0 ? result : published.result_code());
        }

        atfw::trade::SSTradeOrderTransactionRejectReq reject;
        *reject.mutable_ticket_key() = order_key(order);
        const auto reject_transaction = [&](const char* uuid) -> rpc::result_code_type {
          reject.mutable_transaction_request()->set_transaction_uuid(uuid);
          atfw::trade::SSTradeOrderTransactionRejectRsp rejected;
          RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_reject(ctx, server, reject, rejected)));
        };
        atfw::trade::SSTradeOrderFetchPurchaseOrderReq fetch;
        *fetch.mutable_product_key() = order.trade_product_key();
        fetch.add_slot_ids(kOrderSlot);
        fetch.add_price_id_bound_infos()->set_count(1);
        const auto check_availability = [&](bool available) -> rpc::result_code_type {
          atfw::trade::SSTradeOrderFetchPurchaseOrderRsp page;
          const auto code = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, server, fetch, page));
          if (code < 0) {
            RPC_RETURN_CODE(code);
          }
          CASE_EXPECT_EQ(0, page.result_code());
          CASE_EXPECT_EQ(available ? 1 : 0, page.orders_size());
          if (available && page.orders_size() == 1) {
            CASE_EXPECT_EQ(order_id, page.orders(0).trade_order_ticket_id());
            CASE_EXPECT_EQ(quantity, page.orders(0).purchase_order().left_item_count());
            CASE_EXPECT_EQ(budget, page.orders(0).purchase_order().left_price());
            CASE_EXPECT_EQ(100, page.orders(0).purchase_order().current_unit_price());
          }
          RPC_RETURN_CODE(page.result_code());
        };

        result = RPC_AWAIT_CODE_RESULT(
            prepare_order_settlement(ctx, order, first_transaction, 0x14001, "match-worker-a", 2, 180, 10311));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check_availability(false)));
        result = RPC_AWAIT_CODE_RESULT(reject_transaction(first_transaction));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check_availability(true)));

        result = RPC_AWAIT_CODE_RESULT(
            prepare_order_settlement(ctx, order, next_transaction, 0x14001, "match-worker-a", 3, 270, 10312));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(reject_transaction(first_transaction)));
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check_availability(false)));
        result = RPC_AWAIT_CODE_RESULT(reject_transaction(next_transaction));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check_availability(true)));

        atfw::trade::SSTradeOrderGetOrderReq get;
        *get.add_ticket_key() = reject.ticket_key();
        atfw::trade::SSTradeOrderGetOrderRsp details;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        CASE_EXPECT_EQ(1, details.order_detail_size());
        if (details.order_detail_size() == 1) {
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING,
                         details.order_detail(0).meta().ticket_state());
          CASE_EXPECT_TRUE(details.order_detail(0).confirmation().empty());
        }
        RPC_RETURN_CODE(0);
      });
}

CASE_TEST(trade_order, purchase_rejects_entire_batch_with_mismatched_currency) {
  constexpr int32_t area = 90;
  constexpr auto purchases = atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder;
  run_order_case(area, purchases, [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
    constexpr int64_t order_id = 9001, confirmation_id = 9004;
    constexpr int64_t quantity = 4, budget = 440;
    constexpr char rejected_transaction[] = "purchase-mixed-currency";
    constexpr char valid_transaction[] = "purchase-matching-currency";
    const auto server = logic_config::me()->get_local_server_id();
    auto order = make_order_meta(ctx, area, order_id);
    order.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
    auto* purchase = order.mutable_purchase_order();
    purchase->set_origin_item_count(quantity);
    purchase->set_left_item_count(quantity);
    purchase->set_origin_price(budget);
    purchase->set_left_price(budget);
    purchase->set_current_unit_price(budget / quantity);
    purchase->mutable_user_key()->set_zone_id(1);
    purchase->mutable_user_key()->set_user_id(kOrderPublisher);
    auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, order, 1, budget));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }

    const order_settlement_item mixed[] = {{1, 100, 9002}, {1, 110, 9003, 2}};
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_CONFIRMATION,
                   RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, order, rejected_transaction, 0x14001,
                                                                  "currency-check-worker-a", mixed)));

    const auto key = order_key(order);
    const auto commit = [&](const char* uuid) -> rpc::result_code_type {
      atfw::trade::SSTradeOrderTransactionCommitReq request;
      *request.mutable_ticket_key() = key;
      request.mutable_transaction_request()->set_transaction_uuid(uuid);
      atfw::trade::SSTradeOrderTransactionCommitRsp reply;
      RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_commit(ctx, server, request, reply)));
    };
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(commit(rejected_transaction)));

    atfw::trade::SSTradeOrderGetOrderReq get;
    *get.add_ticket_key() = key;
    atfw::trade::SSTradeOrderGetOrderRsp before;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, before));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(0, before.result_code());
    CASE_EXPECT_EQ(1, before.order_detail_size());
    if (before.order_detail_size() == 1) {
      const auto& detail = before.order_detail(0);
      CASE_EXPECT_EQ(quantity, detail.meta().purchase_order().left_item_count());
      CASE_EXPECT_EQ(budget, detail.meta().purchase_order().left_price());
      CASE_EXPECT_TRUE(detail.confirmation().empty());
    }

    result = RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, order, valid_transaction, 0x14002,
                                                            "currency-check-worker-b", 2, 180, confirmation_id));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(commit(valid_transaction)));
    atfw::trade::SSTradeOrderGetOrderRsp after;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, after));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(0, after.result_code());
    CASE_EXPECT_EQ(1, after.order_detail_size());
    if (after.order_detail_size() == 1) {
      const auto& detail = after.order_detail(0);
      CASE_EXPECT_EQ(2, detail.meta().purchase_order().left_item_count());
      CASE_EXPECT_EQ(260, detail.meta().purchase_order().left_price());
      CASE_EXPECT_EQ(1U, detail.confirmation().size());
      const auto confirmation = detail.confirmation().find(confirmation_id);
      CASE_EXPECT_TRUE(confirmation != detail.confirmation().end());
      if (confirmation != detail.confirmation().end()) {
        CASE_EXPECT_EQ(2, confirmation->second.trade_count());
        CASE_EXPECT_EQ(180, confirmation->second.total_price());
      }
    }
    RPC_RETURN_CODE(0);
  });
}

namespace {
void run_purchase_nonpositive_settlement(int64_t invalid_count, bool force_commit, bool recover_prepared) {
  constexpr int32_t area = 91;
  constexpr auto purchases = atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder;
  run_order_case(area, purchases, [=](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
    constexpr int64_t order_id = 9101, quantity = 4, budget = 400;
    constexpr uint64_t worker = 0x14001;
    constexpr char worker_name[] = "purchase-quantity-worker";
    constexpr char transaction[] = "purchase-nonpositive-quantity";
    constexpr char other_prepared_transaction[] = "purchase-prepared-before-invalid-quantity";
    const auto server = logic_config::me()->get_local_server_id();
    const auto environment = logic_config::me()->get_deployment_environment_name();
    auto order = make_order_meta(ctx, area, order_id);
    auto* purchase = order.mutable_purchase_order();
    purchase->set_origin_item_count(quantity);
    purchase->set_left_item_count(quantity);
    purchase->set_origin_price(budget);
    purchase->set_left_price(budget);
    purchase->set_current_unit_price(budget / quantity);
    purchase->mutable_user_key()->set_zone_id(1);
    purchase->mutable_user_key()->set_user_id(kOrderPublisher);
    auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, order, 1, budget));
    if (result < 0) RPC_RETURN_CODE(result);

    atfw::trade::SSTradeOrderPublishPurchaseOrderReq publish;
    *publish.mutable_order() = order;
    atfw::trade::SSTradeOrderPublishPurchaseOrderRsp published;
    result = RPC_AWAIT_CODE_RESULT(
        rpc::trade_order::publish_purchase_order(ctx, server, 1, kOrderPublisher, publish, published));
    if (result < 0) RPC_RETURN_CODE(result);

    atfw::trade::SSTradeOrderFetchPurchaseOrderReq fetch;
    *fetch.mutable_product_key() = order.trade_product_key();
    fetch.add_slot_ids(kOrderSlot);
    fetch.add_price_id_bound_infos()->set_count(1);
    atfw::trade::SSTradeOrderFetchPurchaseOrderRsp before;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, server, fetch, before));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(1, before.orders_size());

    const auto key = order_key(order);
    const auto commit = [&](const char* uuid) -> rpc::result_code_type {
      atfw::trade::SSTradeOrderTransactionCommitReq request;
      *request.mutable_ticket_key() = key;
      request.mutable_transaction_request()->set_transaction_uuid(uuid);
      atfw::trade::SSTradeOrderTransactionCommitRsp reply;
      RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_commit(ctx, server, request, reply)));
    };
    const order_settlement_item settlement[] = {{1, 100, 9102}, {recover_prepared ? 1 : invalid_count, 80, 9103}};
    result = RPC_AWAIT_CODE_RESULT(
        prepare_order_settlement(ctx, order, transaction, worker, worker_name, settlement, force_commit));
    if (recover_prepared) {
      if (result < 0) RPC_RETURN_CODE(result);
      result = RPC_AWAIT_CODE_RESULT(
          prepare_order_settlement(ctx, order, other_prepared_transaction, worker, worker_name, 1, 100, 9105));
      if (result < 0) RPC_RETURN_CODE(result);
      order_ticket::ptr_type ticket;
      result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
      if (result < 0) RPC_RETURN_CODE(result);
      if (!ticket) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
      result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
      if (result < 0) RPC_RETURN_CODE(result);
      ticket.reset();
      trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);

      // 模拟升级前已准备并保存的交易，恢复后直接走 Commit。
      rpc::shared_message<detail_table> stored{ctx};
      uint64_t version = 0;
      result = RPC_AWAIT_CODE_RESULT(
          rpc::db::table_trade_order_ticket_detail::get_all(ctx, environment, area, order_id, *stored, version));
      if (result < 0) RPC_RETURN_CODE(result);
      auto* storage = stored->mutable_order_detail_unstable()->mutable_transaction_storage();
      atfw::distributed_system::transaction_participator_snapshot snapshot;
      if (!storage->UnpackTo(&snapshot)) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK);
      auto& running = *snapshot.mutable_running_transaction();
      const auto invalid_transaction = std::find_if(running.begin(), running.end(), [&](const auto& entry) {
        return entry.metadata().transaction_uuid() == transaction;
      });
      atfw::trade::trade_order_transaction_data prepared;
      if (invalid_transaction == running.end() || !invalid_transaction->participator_data().UnpackTo(&prepared) ||
          prepared.event_data_size() != 2) {
        RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK);
      }
      prepared.mutable_event_data(1)
          ->mutable_confirmation()
          ->mutable_sales_item_data()
          ->mutable_item_basic()
          ->set_count(invalid_count);
      if (!invalid_transaction->mutable_participator_data()->PackFrom(prepared) || !storage->PackFrom(snapshot)) {
        RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PACK);
      }
      result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::partly_save_mutable_data(
          ctx, environment, area, order_id, stored, version));
      if (result < 0) RPC_RETURN_CODE(result);
      result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, purchases));
      if (result < 0) RPC_RETURN_CODE(result);

      result = RPC_AWAIT_CODE_RESULT(commit(transaction));
    }
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM, result);

    detail_table stored;
    uint64_t version = 0;
    result = RPC_AWAIT_CODE_RESULT(
        rpc::db::table_trade_order_ticket_detail::get_all(ctx, environment, area, order_id, stored, version));
    if (result < 0) RPC_RETURN_CODE(result);
    const auto& saved = stored.order_detail_unstable();
    const auto& detail = saved.order_ticket_data_mutable();
    CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION_ERROR, detail.meta().ticket_state());
    CASE_EXPECT_EQ(quantity, detail.meta().purchase_order().left_item_count());
    CASE_EXPECT_EQ(budget, detail.meta().purchase_order().left_price());
    CASE_EXPECT_TRUE(detail.confirmation().empty());
    CASE_EXPECT_TRUE(saved.unchecked_confirmation().empty());

    if (recover_prepared) {
      CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_ALREADY_FINISHED,
                     RPC_AWAIT_CODE_RESULT(commit(other_prepared_transaction)));
    } else {
      CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM,
                     RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, order, transaction, worker, worker_name,
                                                                    settlement, force_commit)));
    }

    atfw::trade::SSTradeOrderFetchPurchaseOrderRsp after;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, server, fetch, after));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(0, after.orders_size());
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_ALREADY_FINISHED,
                   RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, order, "purchase-after-invalid-quantity", worker,
                                                                  worker_name, 1, 100, 9104)));
    RPC_RETURN_CODE(0);
  });
}
}  // namespace

CASE_TEST(trade_order, purchase_prepare_closes_order_for_zero_quantity) {
  run_purchase_nonpositive_settlement(0, false, false);
}

CASE_TEST(trade_order, purchase_force_commit_closes_order_for_negative_quantity) {
  run_purchase_nonpositive_settlement(-2, true, false);
}

CASE_TEST(trade_order, recovered_purchase_commit_closes_order_for_nonpositive_quantity) {
  run_purchase_nonpositive_settlement(-2, false, true);
}

CASE_TEST(trade_order, purchase_invalid_quantity_retries_closing_after_detail_write_timeout) {
  constexpr int32_t area = 92;
  constexpr auto purchases = atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder;
  run_order_case(area, purchases, [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
    constexpr int64_t order_id = 9201, quantity = 4, budget = 400;
    constexpr char transaction[] = "purchase-invalid-quantity-with-write-timeout";
    const auto server = logic_config::me()->get_local_server_id();
    const auto environment = logic_config::me()->get_deployment_environment_name();
    auto order = make_order_meta(ctx, area, order_id);
    auto* purchase = order.mutable_purchase_order();
    purchase->set_origin_item_count(quantity);
    purchase->set_left_item_count(quantity);
    purchase->set_origin_price(budget);
    purchase->set_left_price(budget);
    purchase->set_current_unit_price(budget / quantity);
    purchase->mutable_user_key()->set_zone_id(1);
    purchase->mutable_user_key()->set_user_id(kOrderPublisher);
    auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, order, 1, budget));
    if (result < 0) RPC_RETURN_CODE(result);

    atfw::trade::SSTradeOrderPublishPurchaseOrderReq publish;
    *publish.mutable_order() = order;
    atfw::trade::SSTradeOrderPublishPurchaseOrderRsp published;
    result = RPC_AWAIT_CODE_RESULT(
        rpc::trade_order::publish_purchase_order(ctx, server, 1, kOrderPublisher, publish, published));
    if (result < 0) RPC_RETURN_CODE(result);

    atfw::trade::SSTradeOrderFetchPurchaseOrderReq fetch;
    *fetch.mutable_product_key() = order.trade_product_key();
    fetch.add_slot_ids(kOrderSlot);
    fetch.add_price_id_bound_infos()->set_count(1);
    atfw::trade::SSTradeOrderFetchPurchaseOrderRsp before_fetch;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, server, fetch, before_fetch));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(1, before_fetch.orders_size());

    int closing_writes = 0;
    auto detail_db = runtime.db().mock_table("table_trade_order_ticket_detail");
    detail_db.on(atfw::testing::mock_db::op_type::kv_partly_set, [&](atfw::testing::db_table_context& call) {
      const auto* written = dynamic_cast<const detail_table*>(call.input_table);
      if (written == nullptr || written->trade_order_tick_id() != order_id ||
          written->order_detail_unstable().order_ticket_data_mutable().meta().ticket_state() !=
              atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION_ERROR) {
        return false;
      }
      if (++closing_writes != 1) return false;
      call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
      return true;
    });

    const auto prepare_invalid = [&]() -> rpc::result_code_type {
      return prepare_order_settlement(ctx, order, transaction, 0x14001, "purchase-retry-worker", 0, 80, 9202);
    };
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT, RPC_AWAIT_CODE_RESULT(prepare_invalid()));
    CASE_EXPECT_EQ(1, closing_writes);

    detail_table before_retry;
    uint64_t version = 0;
    result = RPC_AWAIT_CODE_RESULT(
        rpc::db::table_trade_order_ticket_detail::get_all(ctx, environment, area, order_id, before_retry, version));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING,
                   before_retry.order_detail_unstable().order_ticket_data_mutable().meta().ticket_state());

    atfw::trade::SSTradeOrderFetchPurchaseOrderRsp fetched;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, server, fetch, fetched));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(0, fetched.orders_size());

    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM, RPC_AWAIT_CODE_RESULT(prepare_invalid()));
    CASE_EXPECT_EQ(2, closing_writes);
    detail_table after_retry;
    result = RPC_AWAIT_CODE_RESULT(
        rpc::db::table_trade_order_ticket_detail::get_all(ctx, environment, area, order_id, after_retry, version));
    if (result < 0) RPC_RETURN_CODE(result);
    const auto& saved = after_retry.order_detail_unstable();
    const auto& detail = saved.order_ticket_data_mutable();
    CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION_ERROR, detail.meta().ticket_state());
    CASE_EXPECT_EQ(quantity, detail.meta().purchase_order().left_item_count());
    CASE_EXPECT_EQ(budget, detail.meta().purchase_order().left_price());
    CASE_EXPECT_TRUE(detail.confirmation().empty());
    CASE_EXPECT_TRUE(saved.unchecked_confirmation().empty());
    CASE_EXPECT_EQ(1, std::count_if(saved.event_logs().begin(), saved.event_logs().end(), [](const auto& event) {
                     return event.has_state() &&
                            event.state().state() == atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION_ERROR;
                   }));
    RPC_RETURN_CODE(0);
  });
}

CASE_TEST(trade_order, purchase_commit_caps_received_quantity_and_charges_prepared_price) {
  constexpr int32_t area = 93;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder,
      [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        constexpr int64_t remaining_count = 3;
        constexpr int64_t budget = 300;
        constexpr char transaction_uuid[] = "purchase-batch-over-quantity";
        const auto server = logic_config::me()->get_local_server_id();
        runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_user_async_jobs>();
        auto order = make_order_meta(ctx, area, 9301);
        order.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
        auto* purchase = order.mutable_purchase_order();
        purchase->set_origin_item_count(remaining_count);
        purchase->set_left_item_count(remaining_count);
        purchase->set_origin_price(budget);
        purchase->set_left_price(budget);
        purchase->set_current_unit_price(budget / remaining_count);
        purchase->mutable_user_key()->set_zone_id(1);
        purchase->mutable_user_key()->set_user_id(kOrderPublisher);
        auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, order, 1, budget));
        if (result < 0) RPC_RETURN_CODE(result);

        // Each row fits by itself. The batch spends only 200 but requests four items.
        constexpr int64_t first_confirmation_id = 9901;
        constexpr int64_t second_confirmation_id = 9902;
        const order_settlement_item batch[] = {{2, 100, first_confirmation_id}, {2, 100, second_confirmation_id}};
        result = RPC_AWAIT_CODE_RESULT(
            prepare_order_settlement(ctx, order, transaction_uuid, 0x14001, "match-worker-a", batch));
        if (result < 0) RPC_RETURN_CODE(result);

        const auto key = order_key(order);
        atfw::trade::SSTradeOrderTransactionCommitReq commit;
        *commit.mutable_ticket_key() = key;
        commit.mutable_transaction_request()->set_transaction_uuid(transaction_uuid);
        atfw::trade::SSTradeOrderTransactionCommitRsp committed;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_commit(ctx, server, commit, committed));
        if (result < 0) RPC_RETURN_CODE(result);

        atfw::trade::SSTradeOrderGetOrderReq get;
        *get.add_ticket_key() = key;
        atfw::trade::SSTradeOrderGetOrderRsp details;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(1, details.order_detail_size());
        if (details.order_detail_size() == 1) {
          const auto& current = details.order_detail(0);
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION, current.meta().ticket_state());
          CASE_EXPECT_EQ(0, current.meta().purchase_order().left_item_count());
          CASE_EXPECT_EQ(100, current.meta().purchase_order().left_price());
          const auto& confirmations = current.confirmation();
          CASE_EXPECT_EQ(2U, confirmations.size());
          const auto first = confirmations.find(first_confirmation_id);
          const auto second = confirmations.find(second_confirmation_id);
          CASE_EXPECT_TRUE(first != confirmations.end() && second != confirmations.end());
          if (first != confirmations.end() && second != confirmations.end()) {
            CASE_EXPECT_EQ(2, first->second.trade_count());
            CASE_EXPECT_EQ(100, first->second.total_price());
            CASE_EXPECT_EQ(1, second->second.trade_count());
            CASE_EXPECT_EQ(100, second->second.total_price());
          }
        }
        RPC_RETURN_CODE(0);
      });
}

CASE_TEST(trade_order, recovered_purchase_expires_after_its_prepared_transaction_is_rejected) {
  constexpr int32_t area = 87;
  constexpr auto purchases = atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder;
  run_order_case(area, purchases, [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
    constexpr int64_t order_id = 8701, confirmation_id = 8702;
    constexpr int64_t quantity = 5, budget = 500;
    constexpr char transaction[] = "purchase-rejected-after-expiration";
    const auto server = logic_config::me()->get_local_server_id();
    const auto expiration = std::chrono::system_clock::to_time_t(ctx.logical_now() + std::chrono::minutes{1});
    auto order = make_order_meta(ctx, area, order_id);
    order.mutable_valid_end_timestamp()->set_seconds(expiration);
    auto* purchase = order.mutable_purchase_order();
    purchase->set_origin_item_count(quantity);
    purchase->set_left_item_count(quantity);
    purchase->set_origin_price(budget);
    purchase->set_left_price(budget);
    purchase->set_current_unit_price(budget / quantity);
    purchase->mutable_user_key()->set_zone_id(1);
    purchase->mutable_user_key()->set_user_id(kOrderPublisher);
    auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, order, 1, budget));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    atfw::trade::SSTradeOrderPublishPurchaseOrderReq publish;
    *publish.mutable_order() = order;
    atfw::trade::SSTradeOrderPublishPurchaseOrderRsp published;
    result = RPC_AWAIT_CODE_RESULT(
        rpc::trade_order::publish_purchase_order(ctx, server, 1, kOrderPublisher, publish, published));
    if (result < 0 || published.result_code() < 0) {
      RPC_RETURN_CODE(result < 0 ? result : published.result_code());
    }
    result = RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, order, transaction, 0x14001,
                                                            "purchase-expiration-worker", 2, 180, confirmation_id));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }

    const auto key = order_key(order);
    order_ticket::ptr_type ticket;
    result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
    if (result < 0 || !ticket) {
      RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    }
    result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    ticket.reset();
    trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
    result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, purchases));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }

    atfw::trade::SSTradeOrderGetOrderReq get;
    *get.add_ticket_key() = key;
    const auto check_detail = [&](atfw::trade::EnTradeOrderTicketState state) -> rpc::result_code_type {
      atfw::trade::SSTradeOrderGetOrderRsp response;
      const auto code = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, response));
      if (code < 0) {
        RPC_RETURN_CODE(code);
      }
      CASE_EXPECT_EQ(0, response.result_code());
      CASE_EXPECT_EQ(1, response.order_detail_size());
      if (response.order_detail_size() == 1) {
        const auto& detail = response.order_detail(0);
        CASE_EXPECT_EQ(state, detail.meta().ticket_state());
        CASE_EXPECT_EQ(quantity, detail.meta().purchase_order().left_item_count());
        CASE_EXPECT_EQ(budget, detail.meta().purchase_order().left_price());
        CASE_EXPECT_TRUE(detail.confirmation().empty());
      }
      RPC_RETURN_CODE(response.result_code());
    };
    result = RPC_AWAIT_CODE_RESULT(check_detail(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }

    atfw::trade::SSTradeOrderFetchPurchaseOrderReq fetch;
    *fetch.mutable_product_key() = order.trade_product_key();
    fetch.add_slot_ids(kOrderSlot);
    fetch.add_price_id_bound_infos()->set_count(1);
    const auto check_no_match = [&]() -> rpc::result_code_type {
      atfw::trade::SSTradeOrderFetchPurchaseOrderRsp page;
      const auto status = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, server, fetch, page));
      if (status < 0) {
        RPC_RETURN_CODE(status);
      }
      CASE_EXPECT_EQ(0, page.result_code());
      CASE_EXPECT_TRUE(page.orders().empty());
      CASE_EXPECT_FALSE(page.has_more_data());
      RPC_RETURN_CODE(page.result_code());
    };

    using clock = atfw::util::time::time_utility;
    const auto original_offset = clock::get_global_now_offset();
    auto restore_clock = gsl::finally([original_offset] { clock::set_global_now_offset(original_offset); });
    const auto past_expiration = std::chrono::system_clock::from_time_t(expiration) + std::chrono::seconds{1};
    clock::set_global_now_offset(original_offset + (past_expiration - ctx.logical_now()));
    trade_order_slot_recovery_test::run_due_order_timers(ctx, key);
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check_detail(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING)));
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check_no_match()));

    atfw::trade::SSTradeOrderTransactionRejectReq reject;
    *reject.mutable_ticket_key() = key;
    reject.mutable_transaction_request()->set_transaction_uuid(transaction);
    atfw::trade::SSTradeOrderTransactionRejectRsp rejected;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_reject(ctx, server, reject, rejected));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    trade_order_slot_recovery_test::run_due_order_timers(ctx, key);
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check_detail(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_EXPIRATION)));

    atfw::trade::SSTradeOrderTransactionCommitReq commit;
    *commit.mutable_ticket_key() = key;
    commit.mutable_transaction_request()->set_transaction_uuid(transaction);
    atfw::trade::SSTradeOrderTransactionCommitRsp committed;
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_commit(ctx, server, commit, committed)));
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check_detail(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_EXPIRATION)));
    RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(check_no_match()));
  });
}

CASE_TEST(trade_order, purchase_is_matchable_only_during_its_valid_time_window) {
  constexpr int32_t area = 85;
  constexpr auto purchases = atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder;
  run_order_case(area, purchases, [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
    constexpr int64_t order_id = 8501;
    constexpr int64_t quantity = 3, unit_price = 90, budget = quantity * unit_price;
    const auto server = logic_config::me()->get_local_server_id();
    const auto current_second = std::chrono::system_clock::to_time_t(ctx.logical_now());
    const auto begins = std::chrono::system_clock::from_time_t(current_second) + std::chrono::minutes{2};
    const auto expires = begins + std::chrono::minutes{1};
    auto order = make_order_meta(ctx, area, order_id);
    *order.mutable_valid_begin_timestamp() = protobuf_from_system_clock(begins);
    *order.mutable_valid_end_timestamp() = protobuf_from_system_clock(expires);
    auto* purchase = order.mutable_purchase_order();
    purchase->set_origin_item_count(quantity);
    purchase->set_left_item_count(quantity);
    purchase->set_origin_price(budget);
    purchase->set_left_price(budget);
    purchase->set_current_unit_price(unit_price);
    purchase->mutable_user_key()->set_zone_id(1);
    purchase->mutable_user_key()->set_user_id(kOrderPublisher);
    auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, order, 1, budget));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    atfw::trade::SSTradeOrderPublishPurchaseOrderReq publish;
    *publish.mutable_order() = order;
    atfw::trade::SSTradeOrderPublishPurchaseOrderRsp published;
    result = RPC_AWAIT_CODE_RESULT(
        rpc::trade_order::publish_purchase_order(ctx, server, 1, kOrderPublisher, publish, published));
    if (result < 0 || published.result_code() < 0) {
      RPC_RETURN_CODE(result < 0 ? result : published.result_code());
    }

    const auto key = order_key(order);
    atfw::trade::SSTradeOrderFetchPurchaseOrderReq fetch;
    *fetch.mutable_product_key() = order.trade_product_key();
    fetch.add_slot_ids(kOrderSlot);
    fetch.add_price_id_bound_infos()->set_count(1);
    atfw::trade::SSTradeOrderGetOrderReq get;
    *get.add_ticket_key() = key;
    const auto check_stage = [&](atfw::trade::EnTradeOrderTicketState expected_state) -> rpc::result_code_type {
      atfw::trade::SSTradeOrderFetchPurchaseOrderRsp page;
      auto code = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, server, fetch, page));
      if (code < 0) {
        RPC_RETURN_CODE(code);
      }
      CASE_EXPECT_EQ(0, page.result_code());
      const bool matchable = expected_state == atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING;
      CASE_EXPECT_EQ(matchable ? 1 : 0, page.orders_size());
      CASE_EXPECT_FALSE(page.has_more_data());
      if (matchable && page.orders_size() == 1) {
        CASE_EXPECT_EQ(order_id, page.orders(0).trade_order_ticket_id());
        CASE_EXPECT_EQ(unit_price, page.orders(0).purchase_order().current_unit_price());
      }

      atfw::trade::SSTradeOrderGetOrderRsp details;
      code = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details));
      if (code < 0) {
        RPC_RETURN_CODE(code);
      }
      CASE_EXPECT_EQ(0, details.result_code());
      CASE_EXPECT_EQ(1, details.order_detail_size());
      if (details.order_detail_size() == 1) {
        const auto& detail = details.order_detail(0);
        CASE_EXPECT_EQ(expected_state, detail.meta().ticket_state());
        CASE_EXPECT_EQ(quantity, detail.meta().purchase_order().left_item_count());
        CASE_EXPECT_EQ(budget, detail.meta().purchase_order().left_price());
        CASE_EXPECT_TRUE(detail.confirmation().empty());
      }
      RPC_RETURN_CODE(0);
    };

    using clock = atfw::util::time::time_utility;
    const auto original_offset = clock::get_global_now_offset();
    auto restore_clock = gsl::finally([original_offset] { clock::set_global_now_offset(original_offset); });
    const auto advance_to = [&](std::chrono::system_clock::time_point timepoint) {
      clock::set_global_now_offset(clock::get_global_now_offset() + (timepoint - ctx.logical_now()));
      trade_order_slot_recovery_test::run_due_order_timers(ctx, key);
    };
    advance_to(begins - std::chrono::seconds{1});
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check_stage(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_INEFFECTIVE)));
    advance_to(begins);
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check_stage(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING)));
    advance_to(expires - std::chrono::seconds{1});
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check_stage(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING)));
    advance_to(expires);
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check_stage(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_EXPIRATION)));
    RPC_RETURN_CODE(0);
  });
}

CASE_TEST(trade_order, cancelled_pending_purchase_stays_closed_after_its_effective_time) {
  constexpr int32_t area = 79;
  constexpr auto purchases = atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder;
  run_order_case(area, purchases, [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
    const auto server = logic_config::me()->get_local_server_id();
    const auto effective_time = ctx.logical_now() + std::chrono::minutes{1};
    auto order = make_order_meta(ctx, area, 7901);
    *order.mutable_valid_begin_timestamp() = protobuf_from_system_clock(effective_time);
    auto* purchase = order.mutable_purchase_order();
    purchase->set_origin_item_count(3);
    purchase->set_left_item_count(3);
    purchase->set_origin_price(270);
    purchase->set_left_price(270);
    purchase->set_current_unit_price(90);
    purchase->mutable_user_key()->set_zone_id(1);
    purchase->mutable_user_key()->set_user_id(kOrderPublisher);
    auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, order, 1, 270));
    if (result < 0) RPC_RETURN_CODE(result);

    atfw::trade::SSTradeOrderPublishPurchaseOrderReq publish;
    *publish.mutable_order() = order;
    atfw::trade::SSTradeOrderPublishPurchaseOrderRsp published;
    result = RPC_AWAIT_CODE_RESULT(
        rpc::trade_order::publish_purchase_order(ctx, server, 1, kOrderPublisher, publish, published));
    if (result < 0 || published.result_code() < 0) RPC_RETURN_CODE(result < 0 ? result : published.result_code());

    const auto key = order_key(order);
    atfw::trade::SSTradeOrderGetOrderReq get;
    *get.add_ticket_key() = key;
    atfw::trade::SSTradeOrderGetOrderRsp details;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(1, details.order_detail_size());
    if (details.order_detail_size() != 1) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_INEFFECTIVE, details.order_detail(0).meta().ticket_state());

    atfw::trade::SSTradeOrderCancelOrderReq cancel;
    *cancel.mutable_ticket_key() = key;
    atfw::trade::SSTradeOrderCancelOrderRsp cancelled;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::cancel_order(ctx, server, 1, kOrderPublisher, cancel, cancelled));
    if (result < 0 || cancelled.result_code() < 0) RPC_RETURN_CODE(result < 0 ? result : cancelled.result_code());

    order_ticket::ptr_type ticket;
    result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
    if (result < 0 || !ticket) {
      RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    }
    // This fixture force-removes the slot, so persist the cancellation before testing reload.
    if (ticket->is_db_dirty()) {
      result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
      if (result < 0) {
        RPC_RETURN_CODE(result);
      }
    }
    ticket.reset();

    detail_table stored;
    uint64_t version = 0;
    result = RPC_AWAIT_CODE_RESULT(
        rpc::db::table_trade_order_ticket_detail::get_all(ctx, logic_config::me()->get_deployment_environment_name(),
                                                          area, order.trade_order_ticket_id(), stored, version));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL,
                   stored.order_detail_unstable().order_ticket_data_mutable().meta().ticket_state());
    trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);

    using clock = atfw::util::time::time_utility;
    const auto offset = clock::get_global_now_offset();
    auto restore_clock = gsl::finally([offset] { clock::set_global_now_offset(offset); });
    const auto after_effective_time = effective_time + std::chrono::seconds{1};
    clock::set_global_now_offset(offset + (after_effective_time - ctx.logical_now()));
    result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, purchases));
    if (result < 0) RPC_RETURN_CODE(result);

    details.Clear();
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(1, details.order_detail_size());
    if (details.order_detail_size() != 1) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    const auto& snapshot = details.order_detail(0);
    CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL, snapshot.meta().ticket_state());
    CASE_EXPECT_EQ(3, snapshot.meta().purchase_order().left_item_count());
    CASE_EXPECT_EQ(270, snapshot.meta().purchase_order().left_price());
    CASE_EXPECT_TRUE(snapshot.confirmation().empty());

    atfw::trade::SSTradeOrderFetchPurchaseOrderReq fetch;
    *fetch.mutable_product_key() = order.trade_product_key();
    fetch.add_slot_ids(kOrderSlot);
    auto* range = fetch.add_price_id_bound_infos();
    range->set_count(1);
    range->mutable_bound_min()->set_price(90);
    range->mutable_bound_max()->set_price(91);
    atfw::trade::SSTradeOrderFetchPurchaseOrderRsp page;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, server, fetch, page));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(0, page.result_code());
    CASE_EXPECT_TRUE(page.orders().empty());
    CASE_EXPECT_FALSE(page.has_more_data());
    RPC_RETURN_CODE(0);
  });
}

CASE_TEST(trade_order, purchase_settlement_tracks_budget_and_quantity) {
  constexpr int32_t area = 23;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder,
      [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        constexpr int64_t order_id = 2101;
        constexpr int64_t initial_budget = 500;
        constexpr int64_t partial_cost = 171;
        constexpr int64_t remaining_budget = initial_budget - partial_cost;
        constexpr int64_t partial_confirmation = 9311;
        constexpr int64_t final_confirmation = 9312;
        const order_settlement_item partial_batch[] = {{1, 85, partial_confirmation}, {1, partial_cost - 85, 9314}};
        const auto server = logic_config::me()->get_local_server_id();
        runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_user_async_jobs>();
        auto order = make_order_meta(ctx, area, order_id);
        auto* purchase = order.mutable_purchase_order();
        purchase->set_origin_item_count(5);
        purchase->set_left_item_count(5);
        purchase->set_origin_price(initial_budget);
        purchase->set_left_price(initial_budget);
        purchase->set_current_unit_price(100);
        purchase->mutable_user_key()->set_zone_id(1);
        purchase->mutable_user_key()->set_user_id(kOrderPublisher);
        auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, order, 1, initial_budget));
        if (result < 0) RPC_RETURN_CODE(result);
        atfw::trade::SSTradeOrderPublishPurchaseOrderReq publish;
        *publish.mutable_order() = order;
        atfw::trade::SSTradeOrderPublishPurchaseOrderRsp published;
        result = RPC_AWAIT_CODE_RESULT(
            rpc::trade_order::publish_purchase_order(ctx, server, 1, kOrderPublisher, publish, published));
        if (result < 0 || published.result_code() < 0) RPC_RETURN_CODE(result < 0 ? result : published.result_code());

        const auto key = order_key(order);
        auto commit = [&](const char* transaction_uuid) -> rpc::result_code_type {
          atfw::trade::SSTradeOrderTransactionCommitReq request;
          *request.mutable_ticket_key() = key;
          request.mutable_transaction_request()->set_transaction_uuid(transaction_uuid);
          atfw::trade::SSTradeOrderTransactionCommitRsp response;
          RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_commit(ctx, server, request, response)));
        };
        result = RPC_AWAIT_CODE_RESULT(
            prepare_order_settlement(ctx, order, "purchase-partial", 0x14001, "match-worker-a", partial_batch));
        if (result < 0) RPC_RETURN_CODE(result);
        result = RPC_AWAIT_CODE_RESULT(commit("purchase-partial"));
        if (result < 0) RPC_RETURN_CODE(result);
        order_ticket::ptr_type ticket;
        result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
        if (result < 0) RPC_RETURN_CODE(result);
        if (!ticket) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
        if (result < 0) RPC_RETURN_CODE(result);
        auto previous = atfw::util::memory::weak_rc_ptr<order_ticket>{ticket};
        ticket.reset();
        trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
        CASE_EXPECT_TRUE(previous.expired());
        result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(
            ctx, area, kOrderSlot, atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(commit("purchase-partial")));

        atfw::trade::SSTradeOrderFetchPurchaseOrderReq fetch;
        *fetch.mutable_product_key() = order.trade_product_key();
        fetch.add_slot_ids(kOrderSlot);
        auto* price_range = fetch.add_price_id_bound_infos();
        price_range->set_count(1);
        price_range->mutable_bound_min()->set_price(100);
        price_range->mutable_bound_max()->set_price(101);
        atfw::trade::SSTradeOrderFetchPurchaseOrderRsp old_price_page;
        CASE_EXPECT_EQ(
            0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, server, fetch, old_price_page)));
        CASE_EXPECT_EQ(0, old_price_page.result_code());
        CASE_EXPECT_TRUE(old_price_page.orders().empty());
        CASE_EXPECT_FALSE(old_price_page.has_more_data());

        price_range->mutable_bound_min()->set_price(109);
        price_range->mutable_bound_max()->set_price(110);
        atfw::trade::SSTradeOrderFetchPurchaseOrderRsp page;
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, server, fetch, page)));
        CASE_EXPECT_EQ(0, page.result_code());
        CASE_EXPECT_EQ(1, page.orders_size());
        if (page.orders_size() == 1) {
          const auto& active = page.orders(0);
          CASE_EXPECT_EQ(order_id, active.trade_order_ticket_id());
          CASE_EXPECT_EQ(3, active.purchase_order().left_item_count());
          CASE_EXPECT_EQ(remaining_budget, active.purchase_order().left_price());
          CASE_EXPECT_EQ(109, active.purchase_order().current_unit_price());
        }
        std::vector<rpc::db::async_jobs::table_user_async_jobs_list_message> jobs;
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND,
                       RPC_AWAIT_CODE_RESULT(rpc::async_jobs::get_jobs(ctx, PROJECT_NAMESPACE_ID::EN_PAJT_NORMAL,
                                                                       kOrderPublisher, 1, jobs)));
        CASE_EXPECT_TRUE(jobs.empty());

        const order_settlement_item over_budget_batch[] = {{1, 110, 9315}, {2, remaining_budget - 109, 9316}};
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_LEFT_ITEM_NOT_ENOUGH,
                       RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, order, "purchase-batch-over-budget", 0x14001,
                                                                      "match-worker-a", over_budget_batch)));
        CASE_EXPECT_EQ(
            PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_LEFT_ITEM_NOT_ENOUGH,
            RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, order, "purchase-over-budget", 0x14001,
                                                           "match-worker-a", 3, remaining_budget + 1, 9313)));
        const order_settlement_item duplicate_batch[] = {{1, 100, 9317}, {1, 90, 9318}, {1, 101, 9317}};
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_CONFIRMATION,
                       RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, order, "duplicate-purchase-batch", 0x14001,
                                                                      "match-worker-a", duplicate_batch)));
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(commit("duplicate-purchase-batch")));
        result = RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, order, "purchase-final", 0x14002, "match-worker-b",
                                                                3, remaining_budget, final_confirmation));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(commit("purchase-final")));

        price_range->clear_bound_min();
        price_range->clear_bound_max();
        page.Clear();
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, server, fetch, page)));
        CASE_EXPECT_EQ(0, page.result_code());
        CASE_EXPECT_EQ(0, page.orders_size());
        atfw::trade::SSTradeOrderGetOrderReq get;
        *get.add_ticket_key() = key;
        atfw::trade::SSTradeOrderGetOrderRsp detail;
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, detail)));
        CASE_EXPECT_EQ(1, detail.order_detail_size());
        if (detail.order_detail_size() == 1) {
          const auto& completed = detail.order_detail(0);
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION, completed.meta().ticket_state());
          CASE_EXPECT_EQ(0, completed.meta().purchase_order().left_item_count());
          CASE_EXPECT_EQ(0, completed.meta().purchase_order().left_price());
          CASE_EXPECT_EQ(3U, completed.confirmation().size());
          for (const auto& item : partial_batch) {
            const auto confirmation = completed.confirmation().find(item.confirmation_id);
            CASE_EXPECT_TRUE(confirmation != completed.confirmation().end());
            if (confirmation == completed.confirmation().end()) continue;
            CASE_EXPECT_EQ(item.count, confirmation->second.trade_count());
            CASE_EXPECT_EQ(item.total_price, confirmation->second.total_price());
          }
          const auto confirmation = completed.confirmation().find(final_confirmation);
          CASE_EXPECT_TRUE(confirmation != completed.confirmation().end());
          if (confirmation != completed.confirmation().end()) {
            CASE_EXPECT_EQ(remaining_budget, confirmation->second.total_price());
            CASE_EXPECT_EQ(3, confirmation->second.trade_count());
          }
        }
        result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
        if (result < 0) RPC_RETURN_CODE(result);
        if (!ticket) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        if (ticket->is_writeable() && ticket->is_db_dirty()) {
          result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
          if (result < 0) RPC_RETURN_CODE(result);
        }
        result = RPC_AWAIT_CODE_RESULT(
            rpc::async_jobs::get_jobs(ctx, PROJECT_NAMESPACE_ID::EN_PAJT_NORMAL, kOrderPublisher, 1, jobs));
        CASE_EXPECT_EQ(0, result);
        CASE_EXPECT_EQ(1U, jobs.size());
        if (jobs.size() == 1 && jobs.front().message) {
          const auto& job = **jobs.front().message;
          CASE_EXPECT_EQ(kOrderPublisher, job.user_id());
          CASE_EXPECT_EQ(1U, job.zone_id());
          const auto& update = job.job_data().trade_order().data();
          CASE_EXPECT_EQ(order_id, update.ticket_key().trade_order_ticket_id());
          CASE_EXPECT_EQ(kOrderMarket, update.ticket_martet_id());
          CASE_EXPECT_TRUE(update.has_snapshot());
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION,
                         update.snapshot().meta().ticket_state());
          CASE_EXPECT_EQ(0, update.snapshot().meta().purchase_order().left_item_count());
          CASE_EXPECT_EQ(0, update.snapshot().meta().purchase_order().left_price());
          CASE_EXPECT_EQ(1U, update.snapshot().confirmation().count(final_confirmation));
        }
        RPC_RETURN_CODE(0);
      });
}

CASE_TEST(trade_order, cancelling_a_partially_filled_purchase_preserves_budget_and_confirmation) {
  constexpr int32_t area = 111;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder,
      [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
        constexpr int64_t order_id = 11101, confirmation_id = 11102;
        constexpr int64_t budget = 500, quantity = 5, traded = 2, cost = 180;
        constexpr char transaction[] = "purchase-before-cancel";
        const auto server = logic_config::me()->get_local_server_id();
        auto order = make_order_meta(ctx, area, order_id);
        order.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
        auto* purchase = order.mutable_purchase_order();
        purchase->set_origin_item_count(quantity);
        purchase->set_left_item_count(quantity);
        purchase->set_origin_price(budget);
        purchase->set_left_price(budget);
        purchase->set_current_unit_price(budget / quantity);
        purchase->mutable_user_key()->set_zone_id(1);
        purchase->mutable_user_key()->set_user_id(kOrderPublisher);
        auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, order, 1, budget));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        result = RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, order, transaction, 0x14001, "match-worker-a",
                                                                traded, cost, confirmation_id));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        atfw::trade::SSTradeOrderTransactionCommitReq commit;
        *commit.mutable_ticket_key() = order_key(order);
        commit.mutable_transaction_request()->set_transaction_uuid(transaction);
        atfw::trade::SSTradeOrderTransactionCommitRsp committed;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_commit(ctx, server, commit, committed));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }

        atfw::trade::SSTradeOrderCancelOrderReq cancel;
        *cancel.mutable_ticket_key() = commit.ticket_key();
        const int32_t cancel_results[] = {0, PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_ALREADY_FINISHED};
        for (const auto expected : cancel_results) {
          atfw::trade::SSTradeOrderCancelOrderRsp cancelled;
          result =
              RPC_AWAIT_CODE_RESULT(rpc::trade_order::cancel_order(ctx, server, 1, kOrderPublisher, cancel, cancelled));
          if (result < 0) {
            RPC_RETURN_CODE(result);
          }
          CASE_EXPECT_EQ(expected, cancelled.result_code());
        }

        atfw::trade::SSTradeOrderFetchPurchaseOrderReq fetch;
        *fetch.mutable_product_key() = order.trade_product_key();
        fetch.add_slot_ids(kOrderSlot);
        fetch.add_price_id_bound_infos()->set_count(1);
        atfw::trade::SSTradeOrderFetchPurchaseOrderRsp page;
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, server, fetch, page)));
        CASE_EXPECT_EQ(0, page.result_code());
        CASE_EXPECT_TRUE(page.orders().empty());

        order_ticket::ptr_type ticket;
        result = RPC_AWAIT_CODE_RESULT(
            global_order_manager::me()->mutable_writeable_order_ticket(ctx, cancel.ticket_key(), ticket));
        if (result < 0 || !ticket) {
          RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        }
        if (ticket->is_writeable() && ticket->is_db_dirty()) {
          result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
          if (result < 0) {
            RPC_RETURN_CODE(result);
          }
        }

        detail_table stored;
        uint64_t version = 0;
        result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
            ctx, logic_config::me()->get_deployment_environment_name(), area, order_id, stored, version));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        const auto& data = stored.order_detail_unstable();
        const auto& detail = data.order_ticket_data_mutable();
        CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL, detail.meta().ticket_state());
        CASE_EXPECT_EQ(budget - cost, detail.meta().purchase_order().left_price());
        CASE_EXPECT_EQ(quantity - traded, detail.meta().purchase_order().left_item_count());
        CASE_EXPECT_TRUE(data.unchecked_confirmation().empty());
        CASE_EXPECT_EQ(1U, detail.confirmation().size());
        const auto confirmation = detail.confirmation().find(confirmation_id);
        CASE_EXPECT_TRUE(confirmation != detail.confirmation().end());
        if (confirmation != detail.confirmation().end()) {
          CASE_EXPECT_EQ(traded, confirmation->second.trade_count());
          CASE_EXPECT_EQ(cost, confirmation->second.total_price());
        }
        const auto& events = data.event_logs();
        CASE_EXPECT_EQ(1, std::count_if(events.begin(), events.end(), [](const auto& event) {
                         return event.has_state() &&
                                event.state().state() == atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL;
                       }));
        RPC_RETURN_CODE(0);
      });
}

namespace {
enum class purchase_retry_action { kConfirm, kMoveOut, kCancel, kRejectInvalidQuantity };

void check_recovered_purchase_guid_split(int32_t area, purchase_retry_action action) {
  rpc::db::uuid::reset_global_unique_id_pools_for_test();
  auto reset_allocator = gsl::finally([] { rpc::db::uuid::reset_global_unique_id_pools_for_test(); });
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder,
      [area, action](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
        constexpr int64_t order_id = 5201, confirmation_id = 9801, original_guid = 500001;
        constexpr int64_t trace_id = 9811, count = 2, total_price = 201;
        const bool cancel_during_retry = action == purchase_retry_action::kCancel;
        const bool reject_invalid_quantity = action == purchase_retry_action::kRejectInvalidQuantity;
        const bool partial_order = cancel_during_retry || reject_invalid_quantity;
        const int64_t remaining_count = partial_order ? 1 : 0;
        const int64_t remaining_price = partial_order ? 100 : 0;
        const auto initial_state = partial_order ? atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING
                                                 : atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMING;
        auto final_state = atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION;
        const auto now = std::chrono::system_clock::to_time_t(ctx.logical_now());
        const auto checkpoint = now + 30;
        auto order = make_order_meta(ctx, area, order_id);
        order.set_ticket_state(initial_state);
        order.mutable_next_confirmation_checkpoint()->set_seconds(checkpoint);
        auto* purchase = order.mutable_purchase_order();
        purchase->set_origin_item_count(count + remaining_count);
        purchase->set_origin_price(total_price + remaining_price);
        purchase->set_left_item_count(remaining_count);
        purchase->set_left_price(remaining_price);
        purchase->set_current_unit_price(remaining_price);
        purchase->mutable_user_key()->set_zone_id(1);
        purchase->mutable_user_key()->set_user_id(kOrderPublisher);
        auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, order, 1, purchase->origin_price()));
        if (result < 0) RPC_RETURN_CODE(result);

        const auto environment = logic_config::me()->get_deployment_environment_name();
        rpc::shared_message<detail_table> record{ctx};
        uint64_t version = 0;
        result = RPC_AWAIT_CODE_RESULT(
            rpc::db::table_trade_order_ticket_detail::get_all(ctx, environment, area, order_id, *record, version));
        if (result < 0) RPC_RETURN_CODE(result);
        auto* detail = record->mutable_order_detail_unstable();
        if (!partial_order) detail->set_delay_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION);
        auto& pending = (*detail->mutable_unchecked_confirmation())[confirmation_id];
        pending.set_confirmation_key(confirmation_id);
        pending.set_trace_confirmation_key(trace_id);
        pending.set_confirmation_type(atfw::trade::EN_TRADE_CONFIRMATION_TYPE_MATCHMAKING);
        pending.mutable_confirm_timepoint()->set_seconds(now);
        pending.mutable_next_checkpoint()->set_seconds(checkpoint);
        auto* sold_item = pending.mutable_sales_item_data()->mutable_item_basic();
        sold_item->set_type_id(kOrderProduct);
        sold_item->set_count(count);
        sold_item->set_guid(original_guid);
        pending.mutable_purchase_item_data()->mutable_item_basic()->set_type_id(1);
        pending.mutable_purchase_item_data()->mutable_item_basic()->set_count(total_price);
        result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::partly_save_mutable_data(
            ctx, environment, area, order_id, record, version));
        if (result < 0) RPC_RETURN_CODE(result);

        bool allow_confirmation_key = false;
        bool pause_allocation = action != purchase_retry_action::kConfirm;
        order_detail_read_gate pending_allocation;
        uint64_t guid_allocations = 0;
        int key_attempts = 0;
        auto allocator = rpc::db::uuid_allocator::mock::inc_field_auto_inc_id(
            [&](rpc::context& allocation_ctx, const PROJECT_NAMESPACE_ID::table_uuid_allocator& request,
                uint64_t& value, rpc::unit_test::db_mock_meta&) -> rpc::result_code_type {
              if (request.major_type() == PROJECT_NAMESPACE_ID::EN_GLOBAL_UUID_MAT_ITEM_GUID) {
                value = ++guid_allocations;
                RPC_RETURN_CODE(0);
              }
              CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_GLOBAL_UUID_MAT_TRADE_ORDER, request.major_type());
              ++key_attempts;
              if (!allow_confirmation_key) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT);
              if (pause_allocation) {
                const auto hold_result = RPC_AWAIT_CODE_RESULT(pending_allocation.hold(allocation_ctx));
                if (hold_result < 0) RPC_RETURN_CODE(hold_result);
              }
              value = 1;
              RPC_RETURN_CODE(0);
            });
        CASE_EXPECT_TRUE(!!allocator);
        order_ticket::ptr_type ticket;
        const auto key = order_key(order);
        result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
        if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        CASE_EXPECT_EQ(0, key_attempts);
        CASE_EXPECT_EQ(checkpoint, ticket->get_stored_slot_timer().first);

        using clock = atfw::util::time::time_utility;
        const auto offset = clock::get_global_now_offset();
        auto restore_time = gsl::finally([offset] { clock::set_global_now_offset(offset); });
        const auto advance_to = [&](time_t deadline) {
          const auto now_sec = std::chrono::system_clock::to_time_t(ctx.logical_now());
          clock::set_global_now_offset(clock::get_global_now_offset() + std::chrono::seconds{deadline - now_sec});
        };
        advance_to(checkpoint);
        trade_order_slot_recovery_test::run_due_order_timers(ctx, key);
        CASE_EXPECT_EQ(1, guid_allocations);
        CASE_EXPECT_GT(key_attempts, 0);
        const auto failed_attempts = key_attempts;
        trade_order_slot_recovery_test::run_due_order_timers(ctx, key);
        CASE_EXPECT_EQ(failed_attempts, key_attempts);
        atfw::trade::table_trade_order_ticket_detail_mutable_blob_data waiting;
        CASE_EXPECT_EQ(0, ticket->dump_mutable(ctx, waiting));
        CASE_EXPECT_EQ(1U, waiting.unchecked_confirmation().count(confirmation_id));
        CASE_EXPECT_TRUE(waiting.order_ticket_data_mutable().confirmation().empty());
        CASE_EXPECT_EQ(initial_state, ticket->get_state());
        for (const auto& event : waiting.event_logs()) CASE_EXPECT_FALSE(event.has_confirmation());
        const auto retry = ticket->get_next_confirmation_checkpoint().first;
        CASE_EXPECT_GT(retry, checkpoint);
        if (retry <= checkpoint) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_UNKNOWN);

        allow_confirmation_key = true;
        advance_to(retry);
        trade_order_slot_recovery_test::run_due_order_timers(ctx, key);
        trade_order_slot_recovery_test::run_due_order_timers(ctx, key);
        CASE_EXPECT_EQ(failed_attempts + 1, key_attempts);
        CASE_EXPECT_EQ(1, guid_allocations);

        if (pause_allocation) {
          CASE_EXPECT_TRUE(pending_allocation.entered());
          if (!pending_allocation.entered()) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
          if (cancel_during_retry) {
            final_state = atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL;
            atfw::trade::SSTradeOrderCancelOrderReq cancel;
            *cancel.mutable_ticket_key() = key;
            atfw::trade::SSTradeOrderCancelOrderRsp cancelled;
            result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::cancel_order(
                ctx, logic_config::me()->get_local_server_id(), 1, kOrderPublisher, cancel, cancelled));
            if (result < 0) RPC_RETURN_CODE(result);
            CASE_EXPECT_EQ(0, cancelled.result_code());
            CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMING, ticket->get_state());
          } else if (reject_invalid_quantity) {
            final_state = atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION_ERROR;
            const auto server = logic_config::me()->get_local_server_id();
            atfw::trade::SSTradeOrderFetchPurchaseOrderReq fetch;
            *fetch.mutable_product_key() = order.trade_product_key();
            fetch.add_slot_ids(kOrderSlot);
            fetch.add_price_id_bound_infos()->set_count(1);
            atfw::trade::SSTradeOrderFetchPurchaseOrderRsp before_fetch;
            result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, server, fetch, before_fetch));
            if (result < 0) RPC_RETURN_CODE(result);
            CASE_EXPECT_EQ(1, before_fetch.orders_size());

            result = RPC_AWAIT_CODE_RESULT(
                prepare_order_settlement(ctx, order, "purchase-invalid-quantity-with-pending-confirmation", 0x14001,
                                         "purchase-quantity-worker", 0, remaining_price, confirmation_id + 1));
            CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM, result);

            detail_table awaiting_confirmation;
            result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
                ctx, environment, area, order_id, awaiting_confirmation, version));
            if (result < 0) RPC_RETURN_CODE(result);
            const auto& saved = awaiting_confirmation.order_detail_unstable();
            CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMING,
                           saved.order_ticket_data_mutable().meta().ticket_state());
            CASE_EXPECT_EQ(final_state, saved.delay_ticket_state());
            CASE_EXPECT_EQ(1U, saved.unchecked_confirmation().size());
            CASE_EXPECT_EQ(1U, saved.unchecked_confirmation().count(confirmation_id));
            CASE_EXPECT_TRUE(saved.order_ticket_data_mutable().confirmation().empty());

            atfw::trade::SSTradeOrderFetchPurchaseOrderRsp fetched;
            result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, server, fetch, fetched));
            if (result < 0) RPC_RETURN_CODE(result);
            CASE_EXPECT_EQ(0, fetched.orders_size());
          } else {
            constexpr uint64_t next_owner = 0x15011;
            result = trade_order_slot_recovery_test::reassign_order_slot(ctx, key, next_owner);
            if (result < 0) RPC_RETURN_CODE(result);
            CASE_EXPECT_TRUE(ticket->is_writeable());
          }
          pause_allocation = false;
          result = pending_allocation.release();
          if (result < 0) RPC_RETURN_CODE(result);
        }

        if (action == purchase_retry_action::kMoveOut) {
          atfw::trade::table_trade_order_ticket_detail_mutable_blob_data detached;
          CASE_EXPECT_EQ(0, ticket->dump_mutable(ctx, detached));
          CASE_EXPECT_EQ(1U, detached.unchecked_confirmation().count(confirmation_id));
          CASE_EXPECT_TRUE(detached.order_ticket_data_mutable().confirmation().empty());
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMING, ticket->get_state());
          for (const auto& event : detached.event_logs()) CASE_EXPECT_FALSE(event.has_confirmation());
          const auto retired = atfw::util::memory::weak_rc_ptr<order_ticket>{ticket};
          ticket.reset();
          trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
          CASE_EXPECT_TRUE(retired.expired());

          result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(
              ctx, area, kOrderSlot, atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder));
          if (result < 0) RPC_RETURN_CODE(result);
          result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
          if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        }

        if (ticket->is_writeable() && ticket->is_db_dirty()) {
          result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
          if (result < 0) RPC_RETURN_CODE(result);
        }
        detail_table stored;
        result = RPC_AWAIT_CODE_RESULT(
            rpc::db::table_trade_order_ticket_detail::get_all(ctx, environment, area, order_id, stored, version));
        if (result < 0) RPC_RETURN_CODE(result);
        const auto& data = stored.order_detail_unstable();
        const auto& settled = data.order_ticket_data_mutable();
        CASE_EXPECT_EQ(final_state, settled.meta().ticket_state());
        CASE_EXPECT_EQ(remaining_count, settled.meta().purchase_order().left_item_count());
        CASE_EXPECT_EQ(remaining_price, settled.meta().purchase_order().left_price());
        CASE_EXPECT_TRUE(data.unchecked_confirmation().empty());
        CASE_EXPECT_EQ(2U, settled.confirmation().size());
        CASE_EXPECT_EQ(1U, settled.confirmation().count(confirmation_id));
        std::map<int64_t, int64_t> guid_by_confirmation;
        int64_t virtual_price = 0;
        for (const auto& item : settled.confirmation()) {
          const auto& confirmation = item.second;
          const auto& delivered = confirmation.item_data().item_basic();
          CASE_EXPECT_EQ(kOrderProduct, delivered.type_id());
          CASE_EXPECT_EQ(1, delivered.count());
          CASE_EXPECT_GT(delivered.guid(), 0);
          CASE_EXPECT_NE(original_guid, delivered.guid());
          CASE_EXPECT_EQ(trace_id, confirmation.virtual_refer_confirmation_key());
          CASE_EXPECT_EQ(1, confirmation.virtual_trade_count());
          virtual_price += confirmation.virtual_total_price();
          guid_by_confirmation.emplace(item.first, delivered.guid());
        }
        CASE_EXPECT_EQ(total_price, virtual_price);
        if (guid_by_confirmation.size() == 2)
          CASE_EXPECT_NE(guid_by_confirmation.begin()->second, guid_by_confirmation.rbegin()->second);
        int confirmation_events = 0;
        int terminal_events = 0;
        for (const auto& event : data.event_logs()) {
          if (event.has_state() && event.state().state() == final_state) ++terminal_events;
          if (!event.has_confirmation()) continue;
          ++confirmation_events;
          const auto& confirmation = event.confirmation().confirmation();
          const auto parsed = guid_by_confirmation.find(confirmation.confirmation_key());
          CASE_EXPECT_TRUE(parsed != guid_by_confirmation.end());
          if (parsed != guid_by_confirmation.end())
            CASE_EXPECT_EQ(parsed->second, confirmation.item_data().item_basic().guid());
        }
        CASE_EXPECT_EQ(2, confirmation_events);
        CASE_EXPECT_EQ(1, terminal_events);
        RPC_RETURN_CODE(0);
      });
}
}  // namespace

CASE_TEST(trade_order, recovered_purchase_retries_guid_split_without_partial_confirmation) {
  check_recovered_purchase_guid_split(54, purchase_retry_action::kConfirm);
}

CASE_TEST(trade_order, purchase_guid_split_discards_late_allocator_reply_after_slot_move_out) {
  check_recovered_purchase_guid_split(88, purchase_retry_action::kMoveOut);
}

CASE_TEST(trade_order, partial_purchase_preserves_cancellation_during_confirmation_id_allocation) {
  check_recovered_purchase_guid_split(91, purchase_retry_action::kCancel);
}

CASE_TEST(trade_order, invalid_quantity_closes_partial_purchase_without_discarding_pending_confirmation) {
  check_recovered_purchase_guid_split(92, purchase_retry_action::kRejectInvalidQuantity);
}

CASE_TEST(trade_order, auction_rejects_matchmaking_settlement_and_stays_open_for_bids) {
  constexpr int32_t area = 84;
  constexpr auto auctions = atfw::trade::DTradeOrderTicketMeta::kAuctionOrder;
  run_order_case(area, auctions, [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
    constexpr int64_t order_id = 8401, bid_id = 8402;
    constexpr uint64_t bidder = 13002;
    const auto server = logic_config::me()->get_local_server_id();
    auto order = make_order_meta(ctx, area, order_id);
    order.mutable_trade_product_key()->set_trade_market_id(kAuctionMarket);
    auto* auction = order.mutable_auction_order()->mutable_auction_order_meta();
    auction->set_auction_trade_order_ticket_id(order_id);
    auction->mutable_user_key()->set_zone_id(1);
    auction->mutable_user_key()->set_user_id(kOrderPublisher);
    auction->set_origin_price(100);
    auction->set_current_price(100);
    auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, order, kOrderProduct, 1));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    atfw::trade::SSTradeOrderPublishAuctionOrderReq publish;
    *publish.mutable_order() = order;
    atfw::trade::SSTradeOrderPublishAuctionOrderRsp published;
    result = RPC_AWAIT_CODE_RESULT(
        rpc::trade_order::publish_auction_order(ctx, server, 1, kOrderPublisher, publish, published));
    if (result < 0 || published.result_code() < 0) {
      RPC_RETURN_CODE(result < 0 ? result : published.result_code());
    }

    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_INVAILD_DATA,
                   RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, order, "unexpected-auction-settlement", 0x14001,
                                                                  "matchmaking-worker", 1, 100, 8403)));

    atfw::trade::SSTradeOrderPublishBidOrderReq bid;
    *bid.mutable_ticket_key() = order_key(order);
    auto* offer = bid.mutable_bid_data();
    offer->set_bid_trade_order_ticket_id(bid_id);
    offer->mutable_user_key()->set_zone_id(1);
    offer->mutable_user_key()->set_user_id(bidder);
    offer->set_price(120);
    atfw::trade::SSTradeOrderPublishBidOrderRsp accepted;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::publish_bid_order(ctx, server, 1, bidder, bid, accepted));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(0, accepted.result_code());
    CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING, accepted.meta().ticket_state());
    CASE_EXPECT_EQ(bid_id, accepted.meta().auction_order().bid_order_meta().bid_trade_order_ticket_id());
    CASE_EXPECT_EQ(100, accepted.meta().auction_order().auction_order_meta().current_price());

    atfw::trade::SSTradeOrderGetOrderReq get;
    *get.add_ticket_key() = bid.ticket_key();
    atfw::trade::SSTradeOrderGetOrderRsp details;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(0, details.result_code());
    CASE_EXPECT_EQ(1, details.order_detail_size());
    if (details.order_detail_size() == 1) {
      CASE_EXPECT_TRUE(details.order_detail(0).confirmation().empty());
    }
    RPC_RETURN_CODE(0);
  });
}

CASE_TEST(trade_order, auction_rejects_all_bids_until_effective) {
  constexpr int32_t area = 86;
  constexpr auto auctions = atfw::trade::DTradeOrderTicketMeta::kAuctionOrder;
  run_order_case(area, auctions, [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
    constexpr int64_t order_id = 8601, bid_id = 8602, buyout_id = 8603;
    constexpr int64_t opening_price = 100, bid_price = 120, buyout_price = 150;
    runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_user_async_jobs>();
    const auto server = logic_config::me()->get_local_server_id();
    const auto current_second = std::chrono::system_clock::to_time_t(ctx.logical_now());
    const auto effective_time = std::chrono::system_clock::from_time_t(current_second) + std::chrono::minutes{10};
    auto order = make_order_meta(ctx, area, order_id);
    *order.mutable_valid_begin_timestamp() = protobuf_from_system_clock(effective_time);
    order.mutable_trade_product_key()->set_trade_market_id(kAuctionMarket);
    auto* auction = order.mutable_auction_order()->mutable_auction_order_meta();
    auction->set_auction_trade_order_ticket_id(order_id);
    auction->mutable_user_key()->set_zone_id(1);
    auction->mutable_user_key()->set_user_id(kOrderPublisher);
    auction->set_origin_price(opening_price);
    auction->set_current_price(opening_price);
    auction->set_fixed_price(buyout_price);
    auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, order, kOrderProduct, 1));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    atfw::trade::SSTradeOrderPublishAuctionOrderReq publish;
    *publish.mutable_order() = order;
    atfw::trade::SSTradeOrderPublishAuctionOrderRsp published;
    result = RPC_AWAIT_CODE_RESULT(
        rpc::trade_order::publish_auction_order(ctx, server, 1, kOrderPublisher, publish, published));
    if (result < 0 || published.result_code() < 0) {
      RPC_RETURN_CODE(result < 0 ? result : published.result_code());
    }

    const auto key = order_key(order);
    atfw::trade::SSTradeOrderGetOrderReq get;
    *get.add_ticket_key() = key;
    atfw::trade::SSTradeOrderGetOrderRsp details;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(0, details.result_code());
    CASE_EXPECT_EQ(1, details.order_detail_size());
    if (details.order_detail_size() != 1) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    }
    const auto& pending = details.order_detail(0).meta();
    CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_INEFFECTIVE, pending.ticket_state());

    const auto submit = [&](int64_t id, int64_t price,
                            atfw::trade::SSTradeOrderPublishBidOrderRsp& response) -> rpc::result_code_type {
      atfw::trade::SSTradeOrderPublishBidOrderReq request;
      *request.mutable_ticket_key() = key;
      auto* bid = request.mutable_bid_data();
      bid->set_bid_trade_order_ticket_id(id);
      bid->mutable_user_key()->set_zone_id(1);
      bid->mutable_user_key()->set_user_id(13002);
      bid->set_price(price);
      RPC_RETURN_CODE(
          RPC_AWAIT_CODE_RESULT(rpc::trade_order::publish_bid_order(ctx, server, 1, 13002, request, response)));
    };

    const std::pair<int64_t, int64_t> offers[] = {{bid_id, bid_price}, {buyout_id, buyout_price}};
    bool rejected_all = true;
    for (const auto& offer : offers) {
      atfw::trade::SSTradeOrderPublishBidOrderRsp rejected;
      result = RPC_AWAIT_CODE_RESULT(submit(offer.first, offer.second, rejected));
      if (result < 0) {
        RPC_RETURN_CODE(result);
      }
      CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_UNAVAILABLE, rejected.result_code());
      rejected_all =
          rejected_all && rejected.result_code() == PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_UNAVAILABLE;
      CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_INEFFECTIVE, rejected.meta().ticket_state());
      CASE_EXPECT_EQ(pending.event_id(), rejected.meta().event_id());
      CASE_EXPECT_EQ(opening_price, rejected.meta().auction_order().auction_order_meta().current_price());
      CASE_EXPECT_FALSE(rejected.meta().auction_order().has_bid_order_meta());
    }
    if (!rejected_all) {
      RPC_RETURN_CODE(0);
    }

    using clock = atfw::util::time::time_utility;
    const auto original_offset = clock::get_global_now_offset();
    auto restore_clock = gsl::finally([original_offset] { clock::set_global_now_offset(original_offset); });
    clock::set_global_now_offset(original_offset + (effective_time - ctx.logical_now()));
    trade_order_slot_recovery_test::run_due_order_timers(ctx, key);

    atfw::trade::SSTradeOrderPublishBidOrderRsp accepted;
    result = RPC_AWAIT_CODE_RESULT(submit(bid_id, bid_price, accepted));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(0, accepted.result_code());
    CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING, accepted.meta().ticket_state());
    CASE_EXPECT_EQ(bid_id, accepted.meta().auction_order().bid_order_meta().bid_trade_order_ticket_id());

    atfw::trade::SSTradeOrderPublishBidOrderRsp bought;
    result = RPC_AWAIT_CODE_RESULT(submit(buyout_id, buyout_price, bought));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(0, bought.result_code());
    CASE_EXPECT_EQ(buyout_id, bought.meta().auction_order().bid_order_meta().bid_trade_order_ticket_id());
    CASE_EXPECT_EQ(buyout_price, bought.meta().auction_order().auction_order_meta().current_price());
    CASE_EXPECT_TRUE(bought.meta().ticket_state() == atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMING ||
                     bought.meta().ticket_state() == atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION);
    RPC_RETURN_CODE(0);
  });
}

CASE_TEST(trade_order, auction_rejects_bids_at_expiration_before_the_timer_runs) {
  constexpr int32_t area = 88;
  constexpr auto auctions = atfw::trade::DTradeOrderTicketMeta::kAuctionOrder;
  run_order_case(area, auctions, [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
    constexpr int64_t order_id = 8801, leading_bid_id = 8802;
    constexpr int64_t opening_price = 100, leading_price = 120, buyout_price = 150;
    constexpr uint64_t leader = 13002, challenger = 13003;
    runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_user_async_jobs>();
    const auto server = logic_config::me()->get_local_server_id();
    const auto expiration = std::chrono::system_clock::to_time_t(ctx.logical_now() + std::chrono::minutes{1});
    auto order = make_order_meta(ctx, area, order_id);
    order.mutable_valid_end_timestamp()->set_seconds(expiration);
    order.mutable_trade_product_key()->set_trade_market_id(kAuctionMarket);
    auto* auction = order.mutable_auction_order()->mutable_auction_order_meta();
    auction->set_auction_trade_order_ticket_id(order_id);
    auction->mutable_user_key()->set_zone_id(1);
    auction->mutable_user_key()->set_user_id(kOrderPublisher);
    auction->set_origin_price(opening_price);
    auction->set_current_price(opening_price);
    auction->set_fixed_price(buyout_price);
    auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, order, kOrderProduct, 1));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    atfw::trade::SSTradeOrderPublishAuctionOrderReq publish;
    *publish.mutable_order() = order;
    atfw::trade::SSTradeOrderPublishAuctionOrderRsp published;
    result = RPC_AWAIT_CODE_RESULT(
        rpc::trade_order::publish_auction_order(ctx, server, 1, kOrderPublisher, publish, published));
    if (result < 0 || published.result_code() < 0) {
      RPC_RETURN_CODE(result < 0 ? result : published.result_code());
    }

    using clock = atfw::util::time::time_utility;
    const auto original_offset = clock::get_global_now_offset();
    auto restore_clock = gsl::finally([original_offset] { clock::set_global_now_offset(original_offset); });
    const auto deadline = std::chrono::system_clock::from_time_t(expiration);
    const auto advance_to = [&](std::chrono::system_clock::time_point timepoint) {
      clock::set_global_now_offset(clock::get_global_now_offset() + (timepoint - ctx.logical_now()));
    };

    atfw::trade::SSTradeOrderPublishBidOrderReq bid;
    *bid.mutable_ticket_key() = order_key(order);
    auto* offer = bid.mutable_bid_data();
    offer->set_bid_trade_order_ticket_id(leading_bid_id);
    offer->mutable_user_key()->set_zone_id(1);
    offer->mutable_user_key()->set_user_id(leader);
    offer->set_price(leading_price);
    advance_to(deadline - std::chrono::seconds{1});
    atfw::trade::SSTradeOrderPublishBidOrderRsp accepted;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::publish_bid_order(ctx, server, 1, leader, bid, accepted));
    if (result < 0 || accepted.result_code() < 0) {
      RPC_RETURN_CODE(result < 0 ? result : accepted.result_code());
    }
    CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING, accepted.meta().ticket_state());
    CASE_EXPECT_EQ(leading_bid_id, accepted.meta().auction_order().bid_order_meta().bid_trade_order_ticket_id());

    // Reach the deadline without running the slot timer that settles the current leader.
    advance_to(deadline);
    offer->mutable_user_key()->set_user_id(challenger);
    const std::pair<int64_t, int64_t> late_offers[] = {{8803, 130}, {8804, buyout_price}};
    for (const auto& late_offer : late_offers) {
      offer->set_bid_trade_order_ticket_id(late_offer.first);
      offer->set_price(late_offer.second);
      atfw::trade::SSTradeOrderPublishBidOrderRsp rejected;
      CASE_EXPECT_EQ(expiration, std::chrono::system_clock::to_time_t(ctx.logical_now()));
      result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::publish_bid_order(ctx, server, 1, challenger, bid, rejected));
      if (result < 0) {
        RPC_RETURN_CODE(result);
      }
      CASE_EXPECT_EQ(expiration, std::chrono::system_clock::to_time_t(ctx.logical_now()));
      CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_ALREADY_FINISHED, rejected.result_code());
      CASE_EXPECT_EQ(accepted.meta().ticket_state(), rejected.meta().ticket_state());
      CASE_EXPECT_EQ(accepted.meta().event_id(), rejected.meta().event_id());
      CASE_EXPECT_EQ(opening_price, rejected.meta().auction_order().auction_order_meta().current_price());
      const auto& current_bid = rejected.meta().auction_order().bid_order_meta();
      CASE_EXPECT_EQ(leading_bid_id, current_bid.bid_trade_order_ticket_id());
      CASE_EXPECT_EQ(leader, current_bid.user_key().user_id());
      CASE_EXPECT_EQ(leading_price, current_bid.price());
    }
    RPC_RETURN_CODE(0);
  });
}

CASE_TEST(trade_order, auction_product_minimum_follows_live_orders) {
  constexpr int32_t area = 190;
  constexpr auto order_type = atfw::trade::DTradeOrderTicketMeta::kAuctionOrder;
  atfw::trade::DTradeMarketProductKey product;
  product.set_area_code(area);
  product.set_trade_market_id(kAuctionMarket);
  product.set_trade_product_id(kOrderProduct);
  const auto slot_id = atfw::trade_api::get_auction_slot_id(product, 0);
  run_order_case(
      area, order_type,
      [product, slot_id](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        if (!add_local_order_node(runtime)) {
          RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);
        }
        logic_server_last_common_module()->reload();
        runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_user_async_jobs>();
        const auto server = logic_config::me()->get_local_server_id();
        const std::pair<int64_t, int64_t> offers[] = {{19001, 150}, {19002, 200}, {19003, 0}};
        for (const auto& offer : offers) {
          auto order = make_order_meta(ctx, area, offer.first);
          *order.mutable_trade_product_key() = product;
          order.set_slot_id(slot_id);
          auto& auction = *order.mutable_auction_order()->mutable_auction_order_meta();
          auction.set_auction_trade_order_ticket_id(offer.first);
          auction.mutable_user_key()->set_zone_id(1);
          auction.mutable_user_key()->set_user_id(kOrderPublisher);
          auction.set_origin_price(100);
          auction.set_current_price(100);
          auction.set_fixed_price(offer.second);
          auto status = RPC_AWAIT_CODE_RESULT(seed_order(ctx, order, kOrderProduct, 1));
          if (status < 0) {
            RPC_RETURN_CODE(status);
          }
          atfw::trade::SSTradeOrderPublishAuctionOrderReq publish;
          *publish.mutable_order() = order;
          atfw::trade::SSTradeOrderPublishAuctionOrderRsp response;
          status = RPC_AWAIT_CODE_RESULT(
              rpc::trade_order::publish_auction_order(ctx, server, 1, kOrderPublisher, publish, response));
          if (status < 0 || response.result_code() < 0) {
            RPC_RETURN_CODE(status < 0 ? status : response.result_code());
          }
        }

        atfw::trade::SSTradeOrderGetProductStatisticsReq statistics;
        *statistics.mutable_product_key() = product;
        statistics.set_slot_id(slot_id);
        statistics.set_order_type(order_type);
        atfw::trade::SSTradeOrderGetProductStatisticsRsp statistics_response;
        const auto status = RPC_AWAIT_CODE_RESULT(
            rpc::trade_order::get_product_stat_info(ctx, server, statistics, statistics_response));
        if (status < 0 || statistics_response.error_code() < 0) {
          RPC_RETURN_CODE(status < 0 ? status : statistics_response.error_code());
        }

        atfw::trade::SSTradeOrderProductLoadReq pull;
        auto& product_order = *pull.add_product_order_key();
        *product_order.mutable_product_key() = product;
        product_order.set_order_slot_id(slot_id);
        product_order.set_order_type(order_type);

        const int64_t expected_minimums[] = {150, 200, 100, 0};
        int64_t previous_version = 0;
        for (size_t step = 0; step < sizeof(expected_minimums) / sizeof(expected_minimums[0]); ++step) {
          if (step > 0) {
            atfw::trade::SSTradeOrderCancelOrderReq cancel;
            auto& key = *cancel.mutable_ticket_key();
            key.set_area_code(area);
            key.set_slot_id(slot_id);
            key.set_order_type(order_type);
            key.set_trade_order_ticket_id(offers[step - 1].first);
            atfw::trade::SSTradeOrderCancelOrderRsp cancelled;
            const auto cancel_status = RPC_AWAIT_CODE_RESULT(
                rpc::trade_order::cancel_order(ctx, server, 1, kOrderPublisher, cancel, cancelled));
            if (cancel_status < 0 || cancelled.result_code() < 0) {
              RPC_RETURN_CODE(cancel_status < 0 ? cancel_status : cancelled.result_code());
            }
          }
          for (size_t index = 0; index < sizeof(offers) / sizeof(offers[0]); ++index) {
            const auto& offer = offers[index];
            CASE_EXPECT_EQ(index >= step,
                           trade_order_slot_recovery_test::slot_contains_price(
                               ctx, product, slot_id, {atfw::trade::EN_TRADE_PRICE_MODE_CURRENT, 100, offer.first}));
            CASE_EXPECT_EQ(
                index >= step && offer.second > 0,
                trade_order_slot_recovery_test::slot_contains_price(
                    ctx, product, slot_id, {atfw::trade::EN_TRADE_PRICE_MODE_FIXED, offer.second, offer.first}));
          }
          atfw::trade::SSTradeOrderProductLoadRsp response;
          CASE_EXPECT_EQ(0,
                         RPC_AWAIT_CODE_RESULT(rpc::trade_order::load_product_from_order(ctx, server, pull, response)));
          CASE_EXPECT_EQ(0, response.result_code());
          CASE_EXPECT_EQ(1, response.product_detail_size());
          if (response.product_detail_size() == 1) {
            const auto& detail = response.product_detail(0);
            CASE_EXPECT_EQ(expected_minimums[step], detail.product_single_price_statistics().min_price());
            CASE_EXPECT_EQ(0, detail.price_ranges_size());
            CASE_EXPECT_TRUE(detail.order_slot_data_version() > previous_version);
            previous_version = detail.order_slot_data_version();
          }
        }
        RPC_RETURN_CODE(0);
      },
      slot_id);
}

CASE_TEST(trade_order, auction_bid_and_buyout_update_search_results) {
  constexpr int32_t area = 11;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder,
      [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
        const auto server = logic_config::me()->get_local_server_id();
        constexpr int64_t auction_id = 1001;
        const int64_t order_ids[] = {1002, auction_id};
        for (int64_t id : order_ids) {
          auto meta = make_order_meta(ctx, area, id);
          meta.mutable_trade_product_key()->set_trade_market_id(kAuctionMarket);
          auto* auction = meta.mutable_auction_order()->mutable_auction_order_meta();
          auction->set_auction_trade_order_ticket_id(id);
          auction->mutable_user_key()->set_zone_id(1);
          auction->mutable_user_key()->set_user_id(kOrderPublisher);
          auction->set_origin_price(100);
          auction->set_current_price(100);
          auction->set_fixed_price(id == auction_id ? 150 : 0);
          auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, meta, kOrderProduct, 1));
          if (result < 0) RPC_RETURN_CODE(result);
          atfw::trade::SSTradeOrderPublishAuctionOrderReq publish;
          atfw::trade::SSTradeOrderPublishAuctionOrderRsp published;
          *publish.mutable_order() = meta;
          CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::publish_auction_order(
                                ctx, server, 1, kOrderPublisher, publish, published)));
          CASE_EXPECT_EQ(0, published.result_code());
        }

        atfw::trade::SSTradeOrderGetOrderReq get;
        auto* key = get.add_ticket_key();
        key->set_area_code(area);
        key->set_slot_id(kOrderSlot);
        key->set_trade_order_ticket_id(auction_id);
        key->set_order_type(atfw::trade::DTradeOrderTicketMeta::kAuctionOrder);
        atfw::trade::SSTradeOrderGetOrderRsp order;
        auto result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, order));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(1, order.order_detail_size());
        if (order.order_detail_size() != 1) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        const auto preallocated_key = order.order_detail(0).auction_confirmation_key();
        CASE_EXPECT_GT(preallocated_key, 0);
        CASE_EXPECT_TRUE(order.order_detail(0).confirmation().empty());

        atfw::trade::SSTradeOrderSearchReq search;
        search.set_area_code(area);
        search.set_order_type(atfw::trade::DTradeOrderTicketMeta::kAuctionOrder);
        auto* query = search.mutable_query();
        query->set_trade_market_id(kAuctionMarket);
        query->set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT);
        query->set_max_price(-1);

        constexpr int64_t oversized_page = int64_t{std::numeric_limits<int32_t>::max()} + 1;
        for (const auto count : {int64_t{0}, oversized_page}) {
          search.set_count(count);
          atfw::trade::SSTradeOrderSearchRsp rejected;
          CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, search, rejected)));
          CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM, rejected.result_code());
          CASE_EXPECT_TRUE(rejected.orders().empty());
          CASE_EXPECT_FALSE(rejected.query_has_more_data());
        }

        search.set_count(1);
        atfw::trade::SSTradeOrderSearchRsp matches;
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, search, matches)));
        CASE_EXPECT_EQ(0, matches.result_code());
        CASE_EXPECT_TRUE(matches.query_has_more_data());
        CASE_EXPECT_EQ(1, matches.orders_size());
        if (matches.orders_size() == 1) CASE_EXPECT_EQ(auction_id, matches.orders(0).trade_order_ticket_id());

        auto* cursor = query->mutable_bound_exclude();
        cursor->set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT);
        cursor->set_price(100);
        cursor->set_trade_order_ticket_id(auction_id);
        matches.Clear();
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, search, matches)));
        CASE_EXPECT_EQ(0, matches.result_code());
        CASE_EXPECT_FALSE(matches.query_has_more_data());
        CASE_EXPECT_EQ(1, matches.orders_size());
        if (matches.orders_size() == 1) CASE_EXPECT_EQ(1002, matches.orders(0).trade_order_ticket_id());

        auto fixed_search = search;
        auto* fixed_query = fixed_search.mutable_query();
        fixed_query->set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_FIXED);
        fixed_query->clear_bound_exclude();
        atfw::trade::SSTradeOrderSearchRsp fixed_matches;
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, fixed_search, fixed_matches)));
        CASE_EXPECT_EQ(0, fixed_matches.result_code());
        CASE_EXPECT_FALSE(fixed_matches.query_has_more_data());
        CASE_EXPECT_EQ(1, fixed_matches.orders_size());
        if (fixed_matches.orders_size() == 1)
          CASE_EXPECT_EQ(auction_id, fixed_matches.orders(0).trade_order_ticket_id());

        fixed_query->set_min_price(150);
        fixed_query->set_max_price(150);
        fixed_matches.Clear();
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, fixed_search, fixed_matches)));
        CASE_EXPECT_EQ(0, fixed_matches.result_code());
        CASE_EXPECT_EQ(1, fixed_matches.orders_size());
        if (fixed_matches.orders_size() == 1)
          CASE_EXPECT_EQ(auction_id, fixed_matches.orders(0).trade_order_ticket_id());

        atfw::trade::SSTradeOrderPublishBidOrderReq bid;
        *bid.mutable_ticket_key() = *key;
        auto* offer = bid.mutable_bid_data();
        offer->set_bid_trade_order_ticket_id(2001);
        offer->mutable_user_key()->set_zone_id(1);
        offer->mutable_user_key()->set_user_id(kOrderPublisher);
        offer->set_price(120);
        bid.mutable_client_profile()->set_device_id("first-bidder");
        atfw::trade::SSTradeOrderPublishBidOrderRsp bid_result;
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(
                              rpc::trade_order::publish_bid_order(ctx, server, 1, kOrderPublisher, bid, bid_result)));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_AUCTION_BID_SELF, bid_result.result_code());
        CASE_EXPECT_FALSE(bid_result.meta().auction_order().has_bid_order_meta());

        constexpr uint64_t bidder = 13002;
        offer->mutable_user_key()->set_user_id(bidder);
        offer->set_price(99);
        bid_result.Clear();
        CASE_EXPECT_EQ(
            0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::publish_bid_order(ctx, server, 1, bidder, bid, bid_result)));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PRICE_INVAILD, bid_result.result_code());
        CASE_EXPECT_FALSE(bid_result.meta().auction_order().has_bid_order_meta());
        CASE_EXPECT_EQ(100, bid_result.meta().auction_order().auction_order_meta().current_price());

        offer->set_price(120);
        bid_result.Clear();
        CASE_EXPECT_EQ(
            0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::publish_bid_order(ctx, server, 1, bidder, bid, bid_result)));
        CASE_EXPECT_EQ(0, bid_result.result_code());
        CASE_EXPECT_EQ(2001, bid_result.meta().auction_order().bid_order_meta().bid_trade_order_ticket_id());
        CASE_EXPECT_EQ(120, bid_result.meta().auction_order().bid_order_meta().price());
        CASE_EXPECT_EQ(100, bid_result.meta().auction_order().auction_order_meta().current_price());

        atfw::trade::SSTradeOrderCancelOrderReq cancel;
        *cancel.mutable_ticket_key() = bid.ticket_key();
        cancel.mutable_options()->set_auction_no_bidder(true);
        atfw::trade::SSTradeOrderCancelOrderRsp cancelled;
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(
                              rpc::trade_order::cancel_order(ctx, server, 1, kOrderPublisher, cancel, cancelled)));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_AUCTION_CAN_NOT_CANCEL_WITH_BIDDER, cancelled.result_code());

        constexpr uint64_t buyer = 13003;
        offer->set_bid_trade_order_ticket_id(2002);
        offer->mutable_user_key()->set_user_id(buyer);
        offer->set_price(150);
        bid.mutable_client_profile()->set_device_id("buyout-bidder");
        bid_result.Clear();
        CASE_EXPECT_EQ(
            0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::publish_bid_order(ctx, server, 1, buyer, bid, bid_result)));
        CASE_EXPECT_EQ(0, bid_result.result_code());
        CASE_EXPECT_EQ(150, bid_result.meta().auction_order().auction_order_meta().current_price());
        CASE_EXPECT_EQ(buyer, bid_result.meta().auction_order().bid_order_meta().user_key().user_id());
        CASE_EXPECT_TRUE(bid_result.meta().ticket_state() == atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMING ||
                         bid_result.meta().ticket_state() == atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION);

        // A second buyer cannot replace the winner while the buyout is being confirmed.
        offer->set_bid_trade_order_ticket_id(2003);
        offer->mutable_user_key()->set_user_id(bidder);
        offer->set_price(200);
        bid_result.Clear();
        CASE_EXPECT_EQ(
            0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::publish_bid_order(ctx, server, 1, bidder, bid, bid_result)));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_ALREADY_FINISHED, bid_result.result_code());
        CASE_EXPECT_EQ(buyer, bid_result.meta().auction_order().bid_order_meta().user_key().user_id());
        CASE_EXPECT_EQ(150, bid_result.meta().auction_order().auction_order_meta().current_price());

        order.Clear();
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, order));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(1, order.order_detail_size());
        if (order.order_detail_size() == 1) {
          CASE_EXPECT_EQ(preallocated_key, order.order_detail(0).auction_confirmation_key());
          CASE_EXPECT_EQ(2002,
                         order.order_detail(0).meta().auction_order().bid_order_meta().bid_trade_order_ticket_id());
        }

        query->clear_bound_exclude();
        matches.Clear();
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, search, matches)));
        CASE_EXPECT_EQ(0, matches.result_code());
        CASE_EXPECT_FALSE(matches.query_has_more_data());
        CASE_EXPECT_EQ(1, matches.orders_size());
        if (matches.orders_size() == 1) CASE_EXPECT_EQ(1002, matches.orders(0).trade_order_ticket_id());
        fixed_matches.Clear();
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, fixed_search, fixed_matches)));
        CASE_EXPECT_EQ(0, fixed_matches.result_code());
        CASE_EXPECT_FALSE(fixed_matches.query_has_more_data());
        CASE_EXPECT_TRUE(fixed_matches.orders().empty());
        RPC_RETURN_CODE(0);
      });
}

namespace {
static void check_auction_bid_price_boundary(int32_t area, int64_t opening_price, int64_t leading_bid,
                                             int64_t buyout_price, int64_t challenger_bid, int32_t expected_result,
                                             int64_t expected_current_price) {
  run_order_case(area, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder,
                 [&](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
                   constexpr int64_t order_id = 6401;
                   constexpr int64_t winning_bid_id = 7401;
                   constexpr int64_t challenger_bid_id = 7402;
                   constexpr uint64_t winner = 13002;
                   constexpr uint64_t challenger = 13003;
                   runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_user_async_jobs>();
                   auto meta = make_order_meta(ctx, area, order_id);
                   meta.mutable_trade_product_key()->set_trade_market_id(kAuctionMarket);
                   meta.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
                   auto* auction = meta.mutable_auction_order()->mutable_auction_order_meta();
                   auction->set_auction_trade_order_ticket_id(order_id);
                   auction->mutable_user_key()->set_zone_id(1);
                   auction->mutable_user_key()->set_user_id(kOrderPublisher);
                   auction->set_origin_price(opening_price);
                   auction->set_current_price(opening_price);
                   auction->set_fixed_price(buyout_price);
                   auto* winning_bid = meta.mutable_auction_order()->mutable_bid_order_meta();
                   winning_bid->set_bid_trade_order_ticket_id(winning_bid_id);
                   winning_bid->set_price(leading_bid);
                   winning_bid->mutable_user_key()->set_zone_id(1);
                   winning_bid->mutable_user_key()->set_user_id(winner);
                   auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, meta, kOrderProduct, 1));
                   if (result < 0) RPC_RETURN_CODE(result);

                   atfw::trade::SSTradeOrderPublishBidOrderReq request;
                   *request.mutable_ticket_key() = order_key(meta);
                   auto* bid = request.mutable_bid_data();
                   bid->set_bid_trade_order_ticket_id(challenger_bid_id);
                   bid->mutable_user_key()->set_zone_id(1);
                   bid->mutable_user_key()->set_user_id(challenger);
                   bid->set_price(challenger_bid);
                   atfw::trade::SSTradeOrderPublishBidOrderRsp response;
                   result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::publish_bid_order(
                       ctx, logic_config::me()->get_local_server_id(), 1, challenger, request, response));
                   if (result < 0) RPC_RETURN_CODE(result);
                   CASE_EXPECT_EQ(expected_result, response.result_code());
                   const auto& returned = response.meta().auction_order();
                   CASE_EXPECT_EQ(expected_current_price, returned.auction_order_meta().current_price());
                   const bool should_win = expected_result == 0;
                   CASE_EXPECT_EQ(should_win ? challenger_bid_id : winning_bid_id,
                                  returned.bid_order_meta().bid_trade_order_ticket_id());
                   CASE_EXPECT_EQ(should_win ? challenger : winner, returned.bid_order_meta().user_key().user_id());
                   CASE_EXPECT_EQ(should_win ? challenger_bid : leading_bid, returned.bid_order_meta().price());
                   RPC_RETURN_CODE(0);
                 });
}
}  // namespace

CASE_TEST(trade_order, auction_saves_new_bid_after_previous_bid_write_loses_reply) {
  constexpr int32_t area = 11;
  constexpr auto order_type = atfw::trade::DTradeOrderTicketMeta::kAuctionOrder;
  run_order_case(area, order_type, [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
    using operation = atfw::testing::mock_db::op_type;
    namespace database = rpc::db::table_trade_order_ticket_detail;
    constexpr const char* table = "table_trade_order_ticket_detail";
    constexpr int64_t order_id = 1004;
    constexpr int64_t first_bid_id = 2004;
    constexpr int64_t next_bid_id = 2005;
    constexpr uint64_t first_bidder = 13002;
    constexpr uint64_t next_bidder = 13003;
    const auto server = logic_config::me()->get_local_server_id();
    const auto environment = logic_config::me()->get_deployment_environment_name();
    auto meta = make_order_meta(ctx, area, order_id);
    meta.mutable_trade_product_key()->set_trade_market_id(kAuctionMarket);
    meta.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
    auto* auction = meta.mutable_auction_order()->mutable_auction_order_meta();
    auction->set_auction_trade_order_ticket_id(order_id);
    auction->mutable_user_key()->set_zone_id(1);
    auction->mutable_user_key()->set_user_id(kOrderPublisher);
    auction->set_origin_price(100);
    auction->set_current_price(100);
    const auto key = order_key(meta);
    auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, meta, kOrderProduct, 1));
    if (result < 0) RPC_RETURN_CODE(result);
    order_ticket::ptr_type ticket;
    result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
    if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    if (ticket->is_db_dirty()) {
      result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
      if (result < 0) RPC_RETURN_CODE(result);
    }
    auto bid = [&](uint64_t bidder, int64_t bid_id, int64_t price,
                   atfw::trade::SSTradeOrderPublishBidOrderRsp& response) -> rpc::result_code_type {
      atfw::trade::SSTradeOrderPublishBidOrderReq request;
      *request.mutable_ticket_key() = key;
      auto* offer = request.mutable_bid_data();
      offer->set_bid_trade_order_ticket_id(bid_id);
      offer->mutable_user_key()->set_zone_id(1);
      offer->mutable_user_key()->set_user_id(bidder);
      offer->set_price(price);
      const auto status =
          RPC_AWAIT_CODE_RESULT(rpc::trade_order::publish_bid_order(ctx, server, 1, bidder, request, response));
      RPC_RETURN_CODE(status < 0 ? status : response.result_code());
    };

    detail_table committed;
    uint64_t version = 0;
    result = RPC_AWAIT_CODE_RESULT(database::get_all(ctx, environment, area, order_id, committed, version));
    if (result < 0) RPC_RETURN_CODE(result);
    const auto initial_version = version;
    // Save after each bid RPC completes so the snapshot includes its subscription changes.
    auto defer_bid_saves =
        rpc::unit_test::mock_async_invoke([](gsl::string_view name, std::chrono::system_clock::duration&) {
          return name == "global_order_manager.async_save_order_ticket" ? PROJECT_NAMESPACE_ID::err::EN_SYS_BUSY : 0;
        });
    CASE_EXPECT_TRUE(!!defer_bid_saves);
    int lost_replies = 0;
    auto lose_reply = runtime.db().mock_table(table);
    lose_reply.on(operation::kv_partly_set, [&](atfw::testing::db_table_context& call) {
      const auto* update = dynamic_cast<const detail_table*>(call.input_table);
      if (update == nullptr || lost_replies != 0) return false;
      const auto& stored_bid =
          update->order_detail_unstable().order_ticket_data_mutable().meta().auction_order().bid_order_meta();
      if (stored_bid.bid_trade_order_ticket_id() != first_bid_id) return false;
      ++lost_replies;
      CASE_EXPECT_EQ(initial_version, runtime.db().get_version(call.key));
      *committed.mutable_order_detail_unstable() = update->order_detail_unstable();
      runtime.db().set_raw_kv(call.key, committed.GetTypeName(), committed.SerializeAsString(), initial_version + 1);
      call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
      return true;
    });
    atfw::trade::SSTradeOrderPublishBidOrderRsp first_response;
    result = RPC_AWAIT_CODE_RESULT(bid(first_bidder, first_bid_id, 120, first_response));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT, RPC_AWAIT_CODE_RESULT(ticket->save(ctx)));
    CASE_EXPECT_EQ(1, lost_replies);
    CASE_EXPECT_TRUE(ticket->is_db_dirty());
    lose_reply.reset();
    const auto first_event_id = ticket->get_last_event_id();
    const auto& subscribers_at_timeout = committed.order_detail_unstable().subscriber();
    CASE_EXPECT_EQ(1,
                   std::count_if(subscribers_at_timeout.begin(), subscribers_at_timeout.end(),
                                 [first_bidder](const auto& sub) { return sub.user_key().user_id() == first_bidder; }));

    const auto reads = runtime.db().calls(table, operation::kv_get_all);
    atfw::trade::SSTradeOrderPublishBidOrderRsp next_response;
    result = RPC_AWAIT_CODE_RESULT(bid(next_bidder, next_bid_id, 180, next_response));
    if (result < 0) RPC_RETURN_CODE(result);
    const auto clearing_price = ticket->get_current_price();
    CASE_EXPECT_GT(clearing_price, 100);
    result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
    if (result < 0) RPC_RETURN_CODE(result);
    defer_bid_saves.reset();
    CASE_EXPECT_FALSE(ticket->is_db_dirty());
    CASE_EXPECT_EQ(reads + 1, runtime.db().calls(table, operation::kv_get_all));

    detail_table stored;
    result = RPC_AWAIT_CODE_RESULT(database::get_all(ctx, environment, area, order_id, stored, version));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(initial_version + 2, version);
    const auto& saved = stored.order_detail_unstable();
    const auto& detail = saved.order_ticket_data_mutable();
    CASE_EXPECT_TRUE(detail.confirmation().empty());
    CASE_EXPECT_EQ(next_bid_id, detail.meta().auction_order().bid_order_meta().bid_trade_order_ticket_id());
    CASE_EXPECT_EQ(0,
                   std::count_if(saved.subscriber().begin(), saved.subscriber().end(),
                                 [first_bidder](const auto& sub) { return sub.user_key().user_id() == first_bidder; }));
    CASE_EXPECT_EQ(1,
                   std::count_if(saved.subscriber().begin(), saved.subscriber().end(),
                                 [next_bidder](const auto& sub) { return sub.user_key().user_id() == next_bidder; }));
    std::vector<std::pair<int64_t, int64_t>> bids;
    for (const auto& event : saved.event_logs()) {
      if (event.has_auction())
        bids.emplace_back(event.auction().bid_meta().bid_trade_order_ticket_id(), event.event_id());
    }
    CASE_EXPECT_EQ(1, std::count(bids.begin(), bids.end(), std::make_pair(first_bid_id, first_event_id)));
    CASE_EXPECT_EQ(2U, bids.size());
    if (bids.size() == 2) {
      CASE_EXPECT_EQ(first_bid_id, bids[0].first);
      CASE_EXPECT_EQ(first_event_id, bids[0].second);
      CASE_EXPECT_EQ(next_bid_id, bids[1].first);
      CASE_EXPECT_GT(bids[1].second, bids[0].second);
    }

    ticket.reset();
    trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
    result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, order_type));
    if (result < 0) RPC_RETURN_CODE(result);
    atfw::trade::SSTradeOrderGetOrderReq get;
    *get.add_ticket_key() = key;
    atfw::trade::SSTradeOrderGetOrderRsp recovered;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, recovered));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(1, recovered.order_detail_size());
    if (recovered.order_detail_size() == 1) {
      const auto& order = recovered.order_detail(0).meta();
      const auto& winner = order.auction_order().bid_order_meta();
      CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING, order.ticket_state());
      CASE_EXPECT_EQ(clearing_price, order.auction_order().auction_order_meta().current_price());
      CASE_EXPECT_EQ(180, winner.price());
      CASE_EXPECT_EQ(next_bid_id, winner.bid_trade_order_ticket_id());
      CASE_EXPECT_EQ(next_bidder, winner.user_key().user_id());
    }
    constexpr uint64_t lobby_id = 0x130068;
    atfw::testing::mock_node lobby;
    lobby.set_id(lobby_id).set_name("bid-version-replay-lobby").set_type_name("lobbysvr").set_zone_id(1);
    if (!runtime.discovery().add_node(lobby)) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);
    auto load = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_readable_order_ticket(ctx, key, ticket));
    if (load < 0 || !ticket) RPC_RETURN_CODE(load < 0 ? load : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    const auto begin = runtime.transport().outbound_count();
    ticket->subscribe(ctx, lobby_id, auction->user_key(), first_event_id);
    const auto replay = outbound_streams<PROJECT_NAMESPACE_ID::SSTradeOrderTicketEventSync>(
        runtime.transport(), begin, lobby_id, rpc::lobby::packer::get_full_name_of_trade_order_ticket_event_sync());
    CASE_EXPECT_EQ(1U, replay.size());
    if (replay.size() == 1) {
      const auto& payload = replay.front().data();
      CASE_EXPECT_FALSE(payload.has_snapshot());
      CASE_EXPECT_EQ(1, payload.event_data_size());
      for (const auto& event : payload.event_data()) CASE_EXPECT_GT(event.event_id(), first_event_id);
      if (payload.event_data_size() == 1) {
        CASE_EXPECT_TRUE(payload.event_data(0).has_auction());
        CASE_EXPECT_EQ(next_bid_id, payload.event_data(0).auction().bid_meta().bid_trade_order_ticket_id());
      }
    }
    RPC_RETURN_CODE(0);
  });
}

CASE_TEST(trade_order, auction_rejects_bid_below_large_minimum_increment) {
  // The market adds 10% to the displayed price, so the minimum is 2,200,000,000.
  check_auction_bid_price_boundary(66, 2'000'000'000, 2'100'000'000, 0, 2'140'000'000,
                                   PROJECT_NAMESPACE_ID::EN_ERR_TRADE_CURRENT_PRICE_BID_FAILED, 2'000'000'000);
}

CASE_TEST(trade_order, auction_accepts_int64_bid_at_minimum_increment) {
  check_auction_bid_price_boundary(67, 2'000'000'000, 2'100'000'000, 0, 2'200'000'000, 0, 2'200'000'000);
}

CASE_TEST(trade_order, auction_losing_bid_raises_price_up_to_the_leading_bid) {
  constexpr auto lost_bid = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_BID_FAILED;
  // The 10% increment takes 120 to 132. The existing bidder remains the leader in both cases.
  check_auction_bid_price_boundary(108, 100, 150, 0, 120, lost_bid, 132);
  check_auction_bid_price_boundary(109, 100, 125, 0, 120, lost_bid, 125);
}

CASE_TEST(trade_order, auction_minimum_increment_rounds_to_nearest_and_advances_price) {
  constexpr auto below_minimum = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_CURRENT_PRICE_BID_FAILED;
  // At 10%, the minimums are 114 from 114.4 and 116 from 115.5.
  check_auction_bid_price_boundary(74, 104, 110, 0, 114, 0, 114);
  check_auction_bid_price_boundary(75, 105, 110, 0, 115, below_minimum, 105);
  // Rounding 4.4 to 4 still requires a one-unit increase.
  check_auction_bid_price_boundary(76, 4, 4, 0, 4, below_minimum, 4);
}

CASE_TEST(trade_order, auction_accepts_bid_when_minimum_equals_int64_max) {
  // Adding the rounded 10% increment gives exactly INT64_MAX.
  constexpr int64_t opening_price = 8'384'883'669'867'978'006;
  constexpr auto max_price = std::numeric_limits<int64_t>::max();
  check_auction_bid_price_boundary(71, opening_price, opening_price + 1, 0, max_price, 0, max_price);
}

CASE_TEST(trade_order, auction_caps_minimum_bid_at_int64_max) {
  constexpr auto max_price = std::numeric_limits<int64_t>::max();
  check_auction_bid_price_boundary(68, max_price - 100, max_price - 10, 0, max_price, 0, max_price);
  check_auction_bid_price_boundary(77, max_price - 100, max_price - 10, 0, max_price - 1,
                                   PROJECT_NAMESPACE_ID::EN_ERR_TRADE_CURRENT_PRICE_BID_FAILED, max_price - 100);
}

CASE_TEST(trade_order, auction_buyout_can_override_unrepresentable_minimum_increment) {
  constexpr auto max_price = std::numeric_limits<int64_t>::max();
  constexpr auto buyout_price = max_price - 5;
  check_auction_bid_price_boundary(69, max_price - 100, max_price - 10, buyout_price, buyout_price, 0, buyout_price);
}

CASE_TEST(trade_order, auction_losing_bid_reorders_an_existing_search_view) {
  constexpr int32_t area = 81;
  constexpr auto auctions = atfw::trade::DTradeOrderTicketMeta::kAuctionOrder;
  run_order_case(area, auctions, [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
    constexpr int64_t repriced_id = 8101, other_id = 8102, leading_bid_id = 8111;
    constexpr int64_t buyout_price = 180;
    constexpr uint64_t leader = 13002, challenger = 13003;
    const auto server = logic_config::me()->get_local_server_id();
    atfw::trade::SSTradeOrderGetOrderReq load;
    for (const auto id : {repriced_id, other_id}) {
      const int64_t price = id == repriced_id ? 100 : 110;
      auto meta = make_order_meta(ctx, area, id);
      meta.mutable_trade_product_key()->set_trade_market_id(kAuctionMarket);
      meta.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
      auto* auction = meta.mutable_auction_order()->mutable_auction_order_meta();
      auction->set_auction_trade_order_ticket_id(id);
      auction->mutable_user_key()->set_zone_id(1);
      auction->mutable_user_key()->set_user_id(kOrderPublisher);
      auction->set_origin_price(price);
      auction->set_current_price(price);
      if (id == repriced_id) {
        auction->set_fixed_price(buyout_price);
        auto* bid = meta.mutable_auction_order()->mutable_bid_order_meta();
        bid->set_bid_trade_order_ticket_id(leading_bid_id);
        bid->mutable_user_key()->set_zone_id(1);
        bid->mutable_user_key()->set_user_id(leader);
        bid->set_price(140);
      }
      const auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, meta, kOrderProduct, 1));
      if (result < 0) {
        RPC_RETURN_CODE(result);
      }
      *load.add_ticket_key() = order_key(meta);
    }
    atfw::trade::SSTradeOrderGetOrderRsp loaded;
    auto result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, load, loaded));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(0, loaded.result_code());
    CASE_EXPECT_EQ(2, loaded.order_detail_size());

    atfw::trade::SSTradeOrderSearchReq search;
    search.set_area_code(area);
    search.set_order_type(auctions);
    search.set_count(3);
    auto* query = search.mutable_query();
    query->set_trade_market_id(kAuctionMarket);
    query->set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT);
    query->set_max_price(-1);
    atfw::trade::SSTradeOrderSearchRsp before;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, search, before));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(0, before.result_code());
    CASE_EXPECT_EQ(2, before.orders_size());
    CASE_EXPECT_FALSE(before.query_has_more_data());
    if (before.orders_size() == 2) {
      CASE_EXPECT_EQ(repriced_id, before.orders(0).trade_order_ticket_id());
      CASE_EXPECT_EQ(other_id, before.orders(1).trade_order_ticket_id());
    }

    auto fixed_search = search;
    fixed_search.mutable_query()->set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_FIXED);
    fixed_search.mutable_query()->set_min_price(buyout_price);
    fixed_search.mutable_query()->set_max_price(buyout_price);
    atfw::trade::SSTradeOrderSearchRsp fixed;
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, fixed_search, fixed)));
    CASE_EXPECT_EQ(0, fixed.result_code());
    CASE_EXPECT_EQ(1, fixed.orders_size());
    if (fixed.orders_size() == 1) {
      CASE_EXPECT_EQ(repriced_id, fixed.orders(0).trade_order_ticket_id());
    }

    atfw::trade::SSTradeOrderPublishBidOrderReq bid;
    *bid.mutable_ticket_key() = load.ticket_key(0);
    bid.mutable_bid_data()->set_bid_trade_order_ticket_id(8112);
    bid.mutable_bid_data()->mutable_user_key()->set_zone_id(1);
    bid.mutable_bid_data()->mutable_user_key()->set_user_id(challenger);
    bid.mutable_bid_data()->set_price(110);
    atfw::trade::SSTradeOrderPublishBidOrderRsp published;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::publish_bid_order(ctx, server, 1, challenger, bid, published));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_BID_FAILED, published.result_code());

    atfw::trade::SSTradeOrderSearchRsp after;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, search, after));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(0, after.result_code());
    CASE_EXPECT_EQ(2, after.orders_size());
    CASE_EXPECT_FALSE(after.query_has_more_data());
    if (after.orders_size() == 2) {
      CASE_EXPECT_EQ(other_id, after.orders(0).trade_order_ticket_id());
      const auto& repriced = after.orders(1);
      CASE_EXPECT_EQ(repriced_id, repriced.trade_order_ticket_id());
      CASE_EXPECT_EQ(121, repriced.auction_order().auction_order_meta().current_price());
      CASE_EXPECT_EQ(leading_bid_id, repriced.auction_order().bid_order_meta().bid_trade_order_ticket_id());
      const auto& product = repriced.trade_product_key();
      CASE_EXPECT_FALSE(trade_order_slot_recovery_test::slot_contains_price(
          ctx, product, repriced.slot_id(), {atfw::trade::EN_TRADE_PRICE_MODE_CURRENT, 100, repriced_id}));
      CASE_EXPECT_TRUE(trade_order_slot_recovery_test::slot_contains_price(
          ctx, product, repriced.slot_id(), {atfw::trade::EN_TRADE_PRICE_MODE_CURRENT, 121, repriced_id}));
      CASE_EXPECT_TRUE(trade_order_slot_recovery_test::slot_contains_price(
          ctx, product, repriced.slot_id(), {atfw::trade::EN_TRADE_PRICE_MODE_FIXED, buyout_price, repriced_id}));
    }

    fixed.Clear();
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, fixed_search, fixed)));
    CASE_EXPECT_EQ(0, fixed.result_code());
    CASE_EXPECT_EQ(1, fixed.orders_size());
    if (fixed.orders_size() == 1) {
      CASE_EXPECT_EQ(repriced_id, fixed.orders(0).trade_order_ticket_id());
      CASE_EXPECT_EQ(buyout_price, fixed.orders(0).auction_order().auction_order_meta().fixed_price());
    }
    RPC_RETURN_CODE(0);
  });
}

CASE_TEST(trade_order, auction_search_bounds_and_reclaims_cached_views) {
  constexpr int32_t area = 49;
  constexpr int64_t order_id = 4801;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder,
      [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        auto restore_config = gsl::finally([] { logic_config::me()->set_server_instance_config_loader(nullptr); });
        logic_config::me()->set_server_instance_config_loader(
            [](atfw::atapp::app&, logic_config&, logic_config::server_instance_config_ptr& config) {
              auto settings = atfw::component::memory::stl::make_strong_rc<atfw::trade::config::tradesvr_order_cfg>();
              settings->set_index_view_cache_min_count(1);
              settings->set_index_view_cache_max_count(2);
              config = atfw::util::memory::static_pointer_cast<google::protobuf::Message>(settings);
            });
        auto result = logic_config::me()->reload(*runtime.get_app());
        if (result < 0) RPC_RETURN_CODE(result);

        auto meta = make_order_meta(ctx, area, order_id);
        meta.mutable_trade_product_key()->set_trade_market_id(kAuctionMarket);
        meta.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
        auto* order = meta.mutable_auction_order()->mutable_auction_order_meta();
        order->set_auction_trade_order_ticket_id(order_id);
        order->mutable_user_key()->set_zone_id(1);
        order->mutable_user_key()->set_user_id(kOrderPublisher);
        order->set_origin_price(80);
        order->set_current_price(80);
        result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, meta, kOrderProduct, 1));
        if (result < 0) RPC_RETURN_CODE(result);
        order_ticket::ptr_type ticket;
        result = RPC_AWAIT_CODE_RESULT(
            global_order_manager::me()->mutable_writeable_order_ticket(ctx, order_key(meta), ticket));
        if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        global_order_manager::me()->refresh_order_index(ctx);
        RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::check_search_view_collection(ctx, meta)));
      });
}

CASE_TEST(trade_order, auction_search_applies_tag_presence_filters_across_equal_price_pages) {
  constexpr int32_t area = 78;
  constexpr auto auctions = atfw::trade::DTradeOrderTicketMeta::kAuctionOrder;
  run_order_case(area, auctions, [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
    constexpr int32_t element_tag = 1, required_tag = 2, excluded_tag = 3;
    const auto server = logic_config::me()->get_local_server_id();
    const auto environment = logic_config::me()->get_deployment_environment_name();
    struct auction_fixture {
      int64_t id;
      int64_t price;
      bool has_element_tag;
      bool has_required_tag;
      bool has_excluded_tag;
    };
    const auction_fixture fixtures[] = {{7801, 80, true, true, false},  {7802, 80, true, true, false},
                                        {7803, 80, true, true, true},   {7804, 80, true, false, false},
                                        {7805, 80, false, true, false}, {7806, 70, false, true, false}};
    atfw::trade::SSTradeOrderGetOrderReq load;
    for (const auto& fixture : fixtures) {
      auto meta = make_order_meta(ctx, area, fixture.id);
      meta.mutable_trade_product_key()->set_trade_market_id(kAuctionMarket);
      meta.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
      auto* auction = meta.mutable_auction_order()->mutable_auction_order_meta();
      auction->set_auction_trade_order_ticket_id(fixture.id);
      auction->mutable_user_key()->set_zone_id(1);
      auction->mutable_user_key()->set_user_id(kOrderPublisher);
      auction->set_origin_price(fixture.price);
      auction->set_current_price(fixture.price);
      auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, meta, kOrderProduct, 1));
      if (result < 0) RPC_RETURN_CODE(result);

      rpc::shared_message<detail_table> row{ctx};
      uint64_t version = 0;
      result = RPC_AWAIT_CODE_RESULT(
          rpc::db::table_trade_order_ticket_detail::get_all(ctx, environment, area, fixture.id, *row, version));
      if (result < 0) RPC_RETURN_CODE(result);
      auto* label = row->mutable_order_detail_stable()->mutable_order_ticket_data_immutable()->mutable_label();
      if (fixture.has_element_tag) {
        auto* tag = label->add_item_tag();
        tag->set_label_type(element_tag);
        tag->add_label_value(11);
      }
      if (fixture.has_required_tag) {
        auto* tag = label->add_item_tag();
        tag->set_label_type(required_tag);
        tag->add_label_value(21);
      }
      if (fixture.has_excluded_tag) {
        auto* tag = label->add_item_tag();
        tag->set_label_type(excluded_tag);
        tag->add_label_value(31);
      }
      result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::replace(ctx, row, version));
      if (result < 0) RPC_RETURN_CODE(result);
      *load.add_ticket_key() = order_key(meta);
    }
    atfw::trade::SSTradeOrderGetOrderRsp loaded;
    auto result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, load, loaded));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(6, loaded.order_detail_size());

    atfw::trade::SSTradeOrderSearchReq request;
    request.set_area_code(area);
    request.set_order_type(auctions);
    request.set_count(1);
    auto* query = request.mutable_query();
    query->set_trade_market_id(kAuctionMarket);
    query->set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT);
    query->set_max_price(-1);
    query->add_item_tag()->set_label_type(required_tag);
    query->add_item_tag()->set_label_type(element_tag);
    query->add_exclude_item_tag()->set_label_type(excluded_tag);

    for (const int64_t expected : {7801, 7802}) {
      atfw::trade::SSTradeOrderSearchRsp page;
      result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, request, page));
      if (result < 0) RPC_RETURN_CODE(result);
      CASE_EXPECT_EQ(0, page.result_code());
      CASE_EXPECT_EQ(1, page.orders_size());
      CASE_EXPECT_EQ(expected == 7801, page.query_has_more_data());
      if (page.orders_size() == 1) CASE_EXPECT_EQ(expected, page.orders(0).trade_order_ticket_id());
      auto* cursor = query->mutable_bound_exclude();
      cursor->set_price_mode(query->price_mode());
      cursor->set_price(80);
      cursor->set_trade_order_ticket_id(expected);
    }

    atfw::trade::SSTradeOrderSearchRsp exhausted;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, request, exhausted));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(0, exhausted.result_code());
    CASE_EXPECT_TRUE(exhausted.orders().empty());
    CASE_EXPECT_FALSE(exhausted.query_has_more_data());

    // Probe a cold market view after a first request with a lower price bound.
    query->Clear();
    query->set_trade_market_id(kAuctionMarket);
    query->set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT);
    query->set_min_price(80);
    query->set_max_price(-1);
    request.set_count(10);
    atfw::trade::SSTradeOrderSearchRsp bounded;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, request, bounded));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(0, bounded.result_code());
    CASE_EXPECT_EQ(5, bounded.orders_size());
    CASE_EXPECT_FALSE(bounded.query_has_more_data());
    for (const auto& order : bounded.orders()) {
      CASE_EXPECT_GE(order.auction_order().auction_order_meta().current_price(), 80);
    }
    query->clear_min_price();
    atfw::trade::SSTradeOrderSearchRsp unbounded;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, request, unbounded));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(0, unbounded.result_code());
    CASE_EXPECT_EQ(6, unbounded.orders_size());
    CASE_EXPECT_FALSE(unbounded.query_has_more_data());
    if (!unbounded.orders().empty()) CASE_EXPECT_EQ(7806, unbounded.orders(0).trade_order_ticket_id());
    RPC_RETURN_CODE(0);
  });
}

CASE_TEST(trade_order, auction_search_keeps_price_and_cursor_bounds_past_the_cached_prefix) {
  constexpr int32_t area = 82;
  constexpr auto auctions = atfw::trade::DTradeOrderTicketMeta::kAuctionOrder;
  run_order_case(area, auctions, [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
    constexpr int32_t cache_limit = 16;
    constexpr int64_t first_id = 8201;
    constexpr int64_t first_match = first_id + cache_limit - 1;
    constexpr int64_t last_match = first_match + 1;
    constexpr int64_t last_id = last_match + 1;
    logic_config::me()->set_server_instance_config_loader(
        [](atfw::atapp::app&, logic_config&, logic_config::server_instance_config_ptr& config) {
          auto settings = atfw::component::memory::stl::make_strong_rc<atfw::trade::config::tradesvr_order_cfg>();
          settings->set_index_view_cache_max_order_count(cache_limit);
          config = atfw::util::memory::static_pointer_cast<google::protobuf::Message>(settings);
        });
    logic_config::me()->reload(*runtime.get_app());
    CASE_EXPECT_EQ(cache_limit, tradesvr_order_get_service_cfg().index_view_cache_max_order_count());

    const auto server = logic_config::me()->get_local_server_id();
    const auto make_auction = [&ctx](int64_t id, int64_t price) {
      auto meta = make_order_meta(ctx, area, id);
      meta.mutable_trade_product_key()->set_trade_market_id(kAuctionMarket);
      meta.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
      auto* auction = meta.mutable_auction_order()->mutable_auction_order_meta();
      auction->set_auction_trade_order_ticket_id(id);
      auction->mutable_user_key()->set_zone_id(1);
      auction->mutable_user_key()->set_user_id(kOrderPublisher);
      auction->set_origin_price(price);
      auction->set_current_price(price);
      return meta;
    };
    atfw::trade::SSTradeOrderGetOrderReq load;
    for (int64_t id = first_id; id <= last_id; ++id) {
      int64_t price = 80;
      if (id < first_match) {
        price = 70;
      } else if (id > last_match) {
        price = 90;
      }
      const auto meta = make_auction(id, price);
      const auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, meta, kOrderProduct, 1));
      if (result < 0) {
        RPC_RETURN_CODE(result);
      }
      *load.add_ticket_key() = order_key(meta);
    }
    atfw::trade::SSTradeOrderGetOrderRsp loaded;
    auto result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, load, loaded));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(0, loaded.result_code());
    CASE_EXPECT_EQ(last_id - first_id + 1, loaded.order_detail_size());

    atfw::trade::SSTradeOrderSearchReq request;
    request.set_area_code(area);
    request.set_order_type(auctions);
    request.set_count(1);
    auto* query = request.mutable_query();
    query->set_trade_market_id(kAuctionMarket);
    query->set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT);
    query->set_min_price(80);
    query->set_max_price(80);
    for (const auto expected : {first_match, last_match}) {
      atfw::trade::SSTradeOrderSearchRsp page;
      result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, request, page));
      if (result < 0) {
        RPC_RETURN_CODE(result);
      }
      CASE_EXPECT_EQ(0, page.result_code());
      CASE_EXPECT_EQ(1, page.orders_size());
      CASE_EXPECT_EQ(expected == first_match, page.query_has_more_data());
      if (expected == first_match) {
        CASE_EXPECT_EQ(1U, trade_order_slot_recovery_test::count_search_views(area, auctions));
      }
      if (page.orders_size() == 1) {
        CASE_EXPECT_EQ(expected, page.orders(0).trade_order_ticket_id());
        CASE_EXPECT_EQ(80, page.orders(0).auction_order().auction_order_meta().current_price());
      }
      query->mutable_bound_exclude()->set_price_mode(query->price_mode());
      query->mutable_bound_exclude()->set_price(80);
      query->mutable_bound_exclude()->set_trade_order_ticket_id(expected);
    }

    atfw::trade::SSTradeOrderSearchRsp exhausted;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, request, exhausted));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(0, exhausted.result_code());
    CASE_EXPECT_TRUE(exhausted.orders().empty());
    CASE_EXPECT_FALSE(exhausted.query_has_more_data());

    query->clear_bound_exclude();
    query->set_max_price(79);
    atfw::trade::SSTradeOrderSearchRsp normalized;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, request, normalized));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(0, normalized.result_code());
    CASE_EXPECT_EQ(1, normalized.orders_size());
    CASE_EXPECT_TRUE(normalized.query_has_more_data());
    if (normalized.orders_size() == 1) {
      CASE_EXPECT_EQ(first_match, normalized.orders(0).trade_order_ticket_id());
    }

    query->clear_min_price();
    query->set_max_price(-1);
    request.set_count(last_id - first_id + 1);
    atfw::trade::SSTradeOrderSearchRsp all;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, request, all));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(0, all.result_code());
    CASE_EXPECT_EQ(last_id - first_id + 1, all.orders_size());
    CASE_EXPECT_FALSE(all.query_has_more_data());
    for (int index = 0; index < all.orders_size(); ++index) {
      CASE_EXPECT_EQ(first_id + index, all.orders(index).trade_order_ticket_id());
    }

    // Remove the cached 80-price order, then add a more expensive order beyond the uncached one.
    atfw::trade::SSTradeOrderCancelOrderReq cancel;
    *cancel.mutable_ticket_key() = load.ticket_key(cache_limit - 1);
    atfw::trade::SSTradeOrderCancelOrderRsp cancelled;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::cancel_order(ctx, server, 1, kOrderPublisher, cancel, cancelled));
    if (result < 0 || cancelled.result_code() < 0) {
      RPC_RETURN_CODE(result < 0 ? result : cancelled.result_code());
    }

    auto added = make_auction(last_id + 1, 100);
    added.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_UNPROCESSED);
    result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, added, kOrderProduct, 1));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    atfw::trade::SSTradeOrderPublishAuctionOrderReq publish;
    *publish.mutable_order() = added;
    atfw::trade::SSTradeOrderPublishAuctionOrderRsp published;
    result = RPC_AWAIT_CODE_RESULT(
        rpc::trade_order::publish_auction_order(ctx, server, 1, kOrderPublisher, publish, published));
    if (result < 0 || published.result_code() < 0) {
      RPC_RETURN_CODE(result < 0 ? result : published.result_code());
    }

    query->set_min_price(80);
    query->set_max_price(80);
    request.set_count(1);
    atfw::trade::SSTradeOrderSearchRsp remaining;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, request, remaining));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(0, remaining.result_code());
    CASE_EXPECT_EQ(1, remaining.orders_size());
    CASE_EXPECT_FALSE(remaining.query_has_more_data());
    if (remaining.orders_size() == 1) {
      CASE_EXPECT_EQ(last_match, remaining.orders(0).trade_order_ticket_id());
      CASE_EXPECT_EQ(80, remaining.orders(0).auction_order().auction_order_meta().current_price());
    }

    query->set_max_price(-1);
    request.set_count(3);
    atfw::trade::SSTradeOrderSearchRsp widened;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, request, widened));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(0, widened.result_code());
    CASE_EXPECT_EQ(3, widened.orders_size());
    CASE_EXPECT_FALSE(widened.query_has_more_data());
    for (int index = 0; index < widened.orders_size(); ++index) {
      CASE_EXPECT_EQ(last_match + index, widened.orders(index).trade_order_ticket_id());
    }
    RPC_RETURN_CODE(0);
  });
}

namespace {
void run_auction_label_filters(bool different_category) {
  static constexpr int32_t area = 192;
  static constexpr int32_t market = 3;
  static constexpr int32_t product = 3010000;
  static constexpr int64_t ticket = 3701;
  static constexpr auto order_type = atfw::trade::DTradeOrderTicketMeta::kAuctionOrder;
  atfw::trade::DTradeMarketProductKey key;
  key.set_area_code(area);
  key.set_trade_market_id(market);
  key.set_trade_product_id(product);
  const auto slot = atfw::trade_api::get_auction_slot_id(key, 0);
  run_order_case(
      area, order_type,
      [key, slot, different_category](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        // Replace the fixture market with the generated market, commodity and item tables.
        runtime.resource().unbind();
        auto* config = logic_config::me()->mutable_logic_cfg()->mutable_excel();
        const bool enabled = config->enable();
        config->set_enable(true);
        auto status = excel_config_wrapper_reload_all(false);
        config->set_enable(enabled);
        if (status < 0) RPC_RETURN_CODE(status);
        const auto commodity = excel::get_ExcelTradeCommodity_by_id_market_id(product, market);
        if (!commodity) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        atfw::trade::DTradeStandardPriceKey price_key;
        price_key.set_area_code(area);
        price_key.set_price_pool_id(2);
        price_key.set_trade_product_id(product);
        auto cleanup = gsl::finally([&] { trade_order_slot_recovery_test::clear_standard_price(price_key); });

        atfw::trade::DTradeOrderTicketDetail detail;
        auto& meta = *detail.mutable_meta();
        meta = make_order_meta(ctx, area, ticket);
        *meta.mutable_trade_product_key() = key;
        meta.set_slot_id(slot);
        detail.mutable_publisher()->set_zone_id(1);
        detail.mutable_publisher()->set_user_id(kOrderPublisher);
        auto* auction = meta.mutable_auction_order()->mutable_auction_order_meta();
        auction->set_auction_trade_order_ticket_id(ticket);
        *auction->mutable_user_key() = detail.publisher();
        auction->set_origin_price(commodity->price_def());
        detail.set_auction_confirmation_key(ticket + 1);
        auto* item = detail.mutable_item_data()->mutable_item_basic();
        item->set_type_id(commodity->item_id());
        item->set_count(1);
        CASE_EXPECT_TRUE(atfw::trade_api::initialize_product_label_and_custom_index(key, detail));
        const auto* type = ItemAlgorithmTypeOption::GetItemType(commodity->item_id());
        if (!type) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM);
        CASE_EXPECT_EQ(type->item_type, detail.label().major_index_type());
        CASE_EXPECT_EQ(20, detail.label().rarity());
        // 模拟挂单后大类配置发生变化。订单索引必须沿用入库时的标签。
        if (different_category) {
          detail.mutable_label()->set_major_index_type(PROJECT_NAMESPACE_ID::EN_ITEM_TYPE_EQUIPMENT);
          CASE_EXPECT_NE(type->item_type, detail.label().major_index_type());
        }
        const int32_t stored_major = detail.label().major_index_type();
        const int32_t excluded_major =
            different_category ? type->item_type : PROJECT_NAMESPACE_ID::EN_ITEM_TYPE_VIRTUAL;
        status = RPC_AWAIT_CODE_RESULT(rpc::trade_common_api::save_trade_detail_to_db(ctx, detail));
        if (status < 0) RPC_RETURN_CODE(status);

        const auto server = logic_config::me()->get_local_server_id();
        atfw::trade::SSTradeOrderPublishAuctionOrderReq publish;
        *publish.mutable_order() = meta;
        atfw::trade::SSTradeOrderPublishAuctionOrderRsp published;
        status = RPC_AWAIT_CODE_RESULT(
            rpc::trade_order::publish_auction_order(ctx, server, 1, kOrderPublisher, publish, published));
        if (status < 0) RPC_RETURN_CODE(status);
        CASE_EXPECT_EQ(0, published.result_code());

        atfw::trade::SSTradeOrderSearchReq search;
        search.set_area_code(area);
        search.set_order_type(order_type);
        search.set_count(1);
        auto* filter = search.mutable_query();
        filter->set_trade_market_id(market);
        struct filter_case {
          int32_t major;
          int32_t min_rarity;
          int32_t max_rarity;
          int32_t expected;
        };
        const filter_case cases[] = {
            {stored_major, 0, 0, 1}, {stored_major, 20, 20, 1},  {0, 20, 20, 1}, {0, 20, 40, 1}, {0, 40, 40, 0},
            {0, 0, 19, 0},           {excluded_major, 20, 20, 0}};
        for (const auto& test : cases) {
          filter->set_major_index_type(test.major);
          filter->set_min_rarity(test.min_rarity);
          filter->set_max_rarity(test.max_rarity);
          filter->set_max_price(-1);
          atfw::trade::SSTradeOrderSearchRsp found;
          status = RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, search, found));
          if (status < 0) RPC_RETURN_CODE(status);
          CASE_EXPECT_EQ(0, found.result_code());
          CASE_EXPECT_EQ(test.expected, found.orders_size());
          if (found.orders_size() == 1) CASE_EXPECT_EQ(ticket, found.orders(0).trade_order_ticket_id());

          atfw::trade::SSTradeOrderGetRecommendOrderTicketReq recommend;
          auto* query = recommend.mutable_query();
          query->set_area_code(area);
          query->set_trade_market_id(market);
          query->set_order_ticket_type(order_type);
          auto* rule = query->add_batch_recommend_score_rule()->mutable_rule();
          rule->set_count(1);
          *rule->mutable_filter_rule() = *filter;
          atfw::trade::SSTradeOrderGetRecommendOrderTicketRsp response;
          status =
              RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_recommend_order_ticket(ctx, server, recommend, response));
          if (status < 0) RPC_RETURN_CODE(status);
          CASE_EXPECT_EQ(1, response.result().batch_recommend_score_result_size());
          if (response.result().batch_recommend_score_result_size() == 1) {
            const auto& orders = response.result().batch_recommend_score_result(0).result().order_ticket();
            CASE_EXPECT_EQ(test.expected, orders.size());
            if (orders.size() == 1) {
              CASE_EXPECT_EQ(ticket, orders.Get(0).trade_order_ticket_id());
              CASE_EXPECT_EQ(1, orders.Get(0).recommend_score());
            }
          }
        }
        RPC_RETURN_CODE(0);
      },
      slot);
}
}  // namespace

CASE_TEST(trade_order, published_auction_uses_item_table_for_search_and_recommendations) {
  run_auction_label_filters(false);
}

CASE_TEST(trade_order, auction_search_and_recommendations_use_persisted_category) { run_auction_label_filters(true); }

namespace {
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_order, current_price_recommendation_view_updates_beyond_the_cached_prefix) {
  constexpr int32_t area = 104;
  constexpr int32_t limit = 16;
  constexpr int64_t first = 10401;
  constexpr int64_t target = first + limit;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder,
      [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        atfw::trade::DTradeStandardPriceKey key;
        key.set_area_code(area);
        key.set_price_pool_id(kPricePool);
        key.set_trade_product_id(kOrderProduct);
        auto cleanup = gsl::finally([&] {
          trade_order_slot_recovery_test::clear_standard_price(key);
          logic_config::me()->set_server_instance_config_loader(nullptr);
        });
        configure_standard_price_retention<0, limit>(runtime);
        runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_trade_product_price_pool>();
        auto status = RPC_AWAIT_CODE_RESULT(persist_standard_price(ctx, key, 1710000060, 97, 12));
        if (status < 0) {
          RPC_RETURN_CODE(status);
        }
        status = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::load_standard_price(ctx, key));
        if (status < 0) {
          RPC_RETURN_CODE(status);
        }
        const auto server = logic_config::me()->get_local_server_id();
        // 前 16 张拍品占满不限价视图，只有后面的拍品满足当前价筛选。
        atfw::trade::DTradeOrderTicketMeta first_order;
        auto load = [&](int64_t begin, int64_t end) -> rpc::result_code_type {
          atfw::trade::SSTradeOrderGetOrderReq get;
          for (auto id = begin; id <= end; ++id) {
            auto meta = make_order_meta(ctx, area, id);
            meta.mutable_trade_product_key()->set_trade_market_id(kAuctionMarket);
            meta.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
            auto* auction = meta.mutable_auction_order()->mutable_auction_order_meta();
            auction->set_auction_trade_order_ticket_id(id);
            auction->mutable_user_key()->set_zone_id(1);
            auction->mutable_user_key()->set_user_id(kOrderPublisher);
            auction->set_origin_price(id < target ? 70 : 80);
            auction->set_current_price(auction->origin_price());
            auction->set_fixed_price(id < target ? 200 : 150);
            if (id == first) {
              first_order = meta;
            }
            atfw::trade::DTradeOrderTicketLabel label;
            label.set_recommend_score(100);
            label.set_rarity(5);
            auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, meta, kOrderProduct, 1, nullptr, 0, &label));
            if (result < 0) {
              RPC_RETURN_CODE(result);
            }
            *get.add_ticket_key() = order_key(meta);
          }
          atfw::trade::SSTradeOrderGetOrderRsp loaded;
          RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, loaded)));
        };
        atfw::trade::SSTradeOrderGetRecommendOrderTicketReq request;
        auto* query = request.mutable_query();
        query->set_area_code(area);
        query->set_trade_market_id(kAuctionMarket);
        query->set_order_ticket_type(atfw::trade::DTradeOrderTicketMeta::kAuctionOrder);
        auto* rule = query->add_batch_recommend_score_rule()->mutable_rule();
        rule->set_count(3);
        auto* filter = rule->mutable_filter_rule();
        filter->set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT);
        filter->set_min_price(80);
        filter->set_max_price(80);

        for (int64_t id = target; id <= target + 1; ++id) {
          status = RPC_AWAIT_CODE_RESULT(load(id == target ? first : id, id));
          if (status < 0) {
            RPC_RETURN_CODE(status);
          }
          atfw::trade::SSTradeOrderGetRecommendOrderTicketRsp response;
          status = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_recommend_order_ticket(ctx, server, request, response));
          if (status < 0) {
            RPC_RETURN_CODE(status);
          }
          const auto& pages = response.result().batch_recommend_score_result();
          CASE_EXPECT_EQ(1, pages.size());
          if (pages.size() != 1) {
            RPC_RETURN_CODE(0);
          }
          const auto& page = pages.Get(0).result();
          CASE_EXPECT_FALSE(page.has_more());
          CASE_EXPECT_EQ(1, page.order_ticket_size());
          if (page.order_ticket_size() == 1) {
            CASE_EXPECT_EQ(id, page.order_ticket(0).trade_order_ticket_id());
            if (id == target) {
              // 游标恰好指向缓存前缀后的首单，回退全局索引也要跳过它。
              auto after = request;
              auto* cursor =
                  after.mutable_query()->mutable_batch_recommend_score_rule(0)->mutable_rule()->mutable_filter_rule();
              cursor->set_min_price(0);
              cursor->set_max_price(-1);
              const auto& last = page.order_ticket(0);
              CASE_EXPECT_EQ(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT, last.recommend_price_mode());
              auto* bound = cursor->mutable_bound_exclude();
              bound->set_recommend_score(last.recommend_score());
              bound->set_rarity(last.label_cache_rarity());
              bound->set_price_mode(last.recommend_price_mode());
              bound->set_price(last.auction_order().auction_order_meta().current_price());
              bound->set_trade_order_ticket_id(last.trade_order_ticket_id());
              atfw::trade::SSTradeOrderGetRecommendOrderTicketRsp tail;
              status = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_recommend_order_ticket(ctx, server, after, tail));
              if (status < 0) {
                RPC_RETURN_CODE(status);
              }
              CASE_EXPECT_EQ(1, tail.result().batch_recommend_score_result_size());
              for (const auto& batch : tail.result().batch_recommend_score_result()) {
                CASE_EXPECT_TRUE(batch.result().order_ticket().empty());
                CASE_EXPECT_FALSE(batch.result().has_more());
              }

              // 同一拍品按当前价 80 可见，按一口价筛选则只命中 150。删除时须释放两种视图的引用。
              cursor->set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_FIXED);
              bound->set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_FIXED);
              bound->set_price(last.auction_order().auction_order_meta().fixed_price());
              bound->set_trade_order_ticket_id(target - 1);
              for (const auto price : {80, 150, 160}) {
                cursor->set_min_price(price);
                cursor->set_max_price(price);
                tail.Clear();
                status = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_recommend_order_ticket(ctx, server, after, tail));
                if (status < 0) {
                  RPC_RETURN_CODE(status);
                }
                CASE_EXPECT_EQ(1, tail.result().batch_recommend_score_result_size());
                for (const auto& batch : tail.result().batch_recommend_score_result()) {
                  CASE_EXPECT_FALSE(batch.result().has_more());
                  CASE_EXPECT_EQ(price == 150 ? 1 : 0, batch.result().order_ticket_size());
                  for (const auto& order : batch.result().order_ticket()) {
                    CASE_EXPECT_EQ(id, order.trade_order_ticket_id());
                    CASE_EXPECT_EQ(atfw::trade::EN_TRADE_PRICE_MODE_FIXED, order.recommend_price_mode());
                  }
                }
              }
              // 同分同稀有度时，前 16 单当前价更低，目标单一口价更低。两种视图独立翻页。
              auto both = request;
              auto* modes = both.mutable_query();
              auto* current = modes->mutable_batch_recommend_score_rule(0)->mutable_rule();
              current->set_count(1);
              current->mutable_filter_rule()->set_min_price(0);
              current->mutable_filter_rule()->set_max_price(-1);
              auto* fixed = modes->add_batch_recommend_score_rule()->mutable_rule();
              *fixed = *current;
              fixed->mutable_filter_rule()->set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_FIXED);
              for (int page_index : {0, 1}) {
                atfw::trade::SSTradeOrderGetRecommendOrderTicketRsp ranked;
                status = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_recommend_order_ticket(ctx, server, both, ranked));
                if (status < 0) {
                  RPC_RETURN_CODE(status);
                }
                const auto& results = ranked.result().batch_recommend_score_result();
                CASE_EXPECT_EQ(2, results.size());
                if (results.size() != 2) {
                  RPC_RETURN_CODE(0);
                }
                for (auto mode : {atfw::trade::EN_TRADE_PRICE_MODE_CURRENT, atfw::trade::EN_TRADE_PRICE_MODE_FIXED}) {
                  const auto& result = results.Get(mode).result();
                  CASE_EXPECT_TRUE(result.has_more());
                  CASE_EXPECT_EQ(1, result.order_ticket_size());
                  for (const auto& order : result.order_ticket()) {
                    const bool by_current = mode == atfw::trade::EN_TRADE_PRICE_MODE_CURRENT;
                    CASE_EXPECT_EQ(by_current ? first + page_index : (page_index == 0 ? target : first),
                                   order.trade_order_ticket_id());
                    CASE_EXPECT_EQ(mode, order.recommend_price_mode());
                    auto* next = (by_current ? current : fixed)->mutable_filter_rule()->mutable_bound_exclude();
                    next->set_price_mode(mode);
                    next->set_price(atfw::trade_api::get_order_ticket_price(mode, order));
                    next->set_trade_order_ticket_id(order.trade_order_ticket_id());
                    next->set_recommend_score(order.recommend_score());
                    next->set_rarity(order.label_cache_rarity());
                  }
                }
              }
              trade_order_slot_recovery_test::check_recommend_leak_resume(ctx, page.order_ticket(0), limit + 1);
              trade_order_slot_recovery_test::check_orphaned_order_index(ctx, page.order_ticket(0));
            }
          }
        }

        // 缓存前缀删掉一单后，再上架的尾单不能占用空位并跳过原来排在它之前的订单。
        trade_order_slot_recovery_test::check_orphaned_order_index(ctx, first_order);
        status = RPC_AWAIT_CODE_RESULT(load(target + 2, target + 2));
        if (status < 0) {
          RPC_RETURN_CODE(status);
        }
        atfw::trade::SSTradeOrderGetRecommendOrderTicketRsp updated;
        status = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_recommend_order_ticket(ctx, server, request, updated));
        if (status < 0) {
          RPC_RETURN_CODE(status);
        }
        CASE_EXPECT_EQ(1, updated.result().batch_recommend_score_result_size());
        for (const auto& batch : updated.result().batch_recommend_score_result()) {
          const auto& page = batch.result();
          CASE_EXPECT_FALSE(page.has_more());
          CASE_EXPECT_EQ(2, page.order_ticket_size());
          if (page.order_ticket_size() == 2) {
            CASE_EXPECT_EQ(target + 1, page.order_ticket(0).trade_order_ticket_id());
            CASE_EXPECT_EQ(target + 2, page.order_ticket(1).trade_order_ticket_id());
          }
        }
        RPC_RETURN_CODE(0);
      });
}

rpc::result_code_type check_recommendation_views_after_bid(rpc::context& ctx,
                                                           const atfw::trade::trade_order_ticket_key& ticket,
                                                           const atfw::trade::DTradeOrderTicketSearchRule& filter) {
  const auto server = logic_config::me()->get_local_server_id();
  constexpr uint64_t bidder = 13002;
  atfw::trade::SSTradeOrderPublishBidOrderReq bid;
  *bid.mutable_ticket_key() = ticket;
  auto& offer = *bid.mutable_bid_data();
  offer.mutable_user_key()->set_zone_id(1);
  offer.set_price(120);
  for (int i : {0, 1}) {
    offer.mutable_user_key()->set_user_id(bidder + i);
    offer.set_bid_trade_order_ticket_id(3607 + i);
    atfw::trade::SSTradeOrderPublishBidOrderRsp response;
    const auto result =
        RPC_AWAIT_CODE_RESULT(rpc::trade_order::publish_bid_order(ctx, server, 1, bidder + i, bid, response));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    CASE_EXPECT_EQ(i == 0 ? 0 : PROJECT_NAMESPACE_ID::EN_ERR_TRADE_BID_FAILED, response.result_code());
  }

  atfw::trade::SSTradeOrderGetRecommendOrderTicketReq by_price;
  auto* price_query = by_price.mutable_query();
  price_query->set_trade_market_id(filter.trade_market_id());
  price_query->set_area_code(ticket.area_code());
  price_query->set_order_ticket_type(ticket.order_type());
  auto* current_rule = price_query->add_batch_recommend_score_rule()->mutable_rule();
  current_rule->set_count(1);
  *current_rule->mutable_filter_rule() = filter;
  auto* fixed_rule = price_query->add_batch_recommend_score_rule()->mutable_rule();
  *fixed_rule = *current_rule;
  fixed_rule->mutable_filter_rule()->set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_FIXED);
  *price_query->mutable_publish_new_rule() = *fixed_rule;
  for (int64_t price : {80, 120}) {
    current_rule->mutable_filter_rule()->set_min_price(price);
    current_rule->mutable_filter_rule()->set_max_price(price);
    atfw::trade::SSTradeOrderGetRecommendOrderTicketRsp page;
    const auto result =
        RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_recommend_order_ticket(ctx, server, by_price, page));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    const auto& batches = page.result().batch_recommend_score_result();
    CASE_EXPECT_EQ(2, batches.size());
    if (batches.size() != 2) {
      RPC_RETURN_CODE(0);
    }
    const auto& current_page = batches.Get(0).result();
    CASE_EXPECT_EQ(price == 120 ? 1 : 0, current_page.order_ticket_size());
    CASE_EXPECT_FALSE(current_page.has_more());
    for (const auto& order : current_page.order_ticket()) {
      CASE_EXPECT_EQ(ticket.trade_order_ticket_id(), order.trade_order_ticket_id());
      CASE_EXPECT_EQ(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT, order.recommend_price_mode());
    }
    for (const auto* fixed_page : {&batches.Get(1).result(), &page.result().publish_new_result()}) {
      CASE_EXPECT_EQ(1, fixed_page->order_ticket_size());
      CASE_EXPECT_FALSE(fixed_page->has_more());
      for (const auto& order : fixed_page->order_ticket()) {
        CASE_EXPECT_EQ(ticket.trade_order_ticket_id(), order.trade_order_ticket_id());
        CASE_EXPECT_EQ(atfw::trade::EN_TRADE_PRICE_MODE_FIXED, order.recommend_price_mode());
        CASE_EXPECT_EQ(150, order.auction_order().auction_order_meta().fixed_price());
      }
    }
  }
  RPC_RETURN_CODE(0);
}
}  // namespace

CASE_TEST(trade_order, auction_recommendations_apply_custom_filters_and_remove_cancelled_orders) {
  constexpr int32_t area = 37;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder,
      [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        constexpr int64_t first = 3601, second = 3602, excluded = 3603, lower_rarity = 3604;
        constexpr int32_t category_type = 1, variant_type = 2, unique_type = 3;
        constexpr int64_t category_a = 7, category_b = 8, wanted_variant = 11;
        const auto server = logic_config::me()->get_local_server_id();
        const auto environment = logic_config::me()->get_deployment_environment_name();
        atfw::trade::DTradeStandardPriceKey price_key;
        price_key.set_area_code(area);
        price_key.set_price_pool_id(kPricePool);
        price_key.set_trade_product_id(kOrderProduct);
        auto cleanup = gsl::finally([&] {
          trade_order_slot_recovery_test::clear_standard_price(price_key);
          logic_config::me()->set_server_instance_config_loader(nullptr);
        });
        configure_standard_price_retention(runtime);
        runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_trade_product_price_pool>();
        auto result = RPC_AWAIT_CODE_RESULT(persist_standard_price(ctx, price_key, 1710000060, 97, 12));
        if (result < 0) RPC_RETURN_CODE(result);
        result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::load_standard_price(ctx, price_key));
        if (result < 0) RPC_RETURN_CODE(result);

        atfw::trade::SSTradeOrderGetOrderReq get;
        for (const auto id : {first, second, excluded, lower_rarity}) {
          auto meta = make_order_meta(ctx, area, id);
          meta.mutable_trade_product_key()->set_trade_market_id(kAuctionMarket);
          meta.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
          auto* auction = meta.mutable_auction_order()->mutable_auction_order_meta();
          auction->set_auction_trade_order_ticket_id(id);
          auction->mutable_user_key()->set_zone_id(1);
          auction->mutable_user_key()->set_user_id(kOrderPublisher);
          auction->set_origin_price(80);
          auction->set_current_price(80);
          if (id == first || id == second) {
            auction->set_fixed_price(150);
          }
          result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, meta, kOrderProduct, 1));
          if (result < 0) RPC_RETURN_CODE(result);
          rpc::shared_message<detail_table> record{ctx};
          uint64_t version = 0;
          result = RPC_AWAIT_CODE_RESULT(
              rpc::db::table_trade_order_ticket_detail::get_all(ctx, environment, area, id, *record, version));
          if (result < 0) RPC_RETURN_CODE(result);
          auto* immutable = record->mutable_order_detail_stable()->mutable_order_ticket_data_immutable();
          immutable->mutable_label()->set_rarity(id == lower_rarity ? 4 : 5);
          immutable->mutable_label()->set_recommend_score(100 * (id - first + 1));
          auto* category = immutable->add_custom_index_type();
          category->set_type_id(category_type);
          category->add_type_value(id == second ? category_b : category_a);
          if (id == second) {
            auto* extra = immutable->add_custom_index_type();
            extra->set_type_id(unique_type);
            extra->add_type_value(1);
          }
          auto* variant = immutable->add_custom_index_type();
          variant->set_type_id(variant_type);
          // 已存订单的多值索引未必有序，加载后仍需匹配其中任一值。
          variant->add_type_value(wanted_variant + 2);
          variant->add_type_value(id == excluded ? wanted_variant + 1 : wanted_variant);
          result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::replace(ctx, record, version));
          if (result < 0) RPC_RETURN_CODE(result);
          *get.add_ticket_key() = order_key(meta);
        }
        atfw::trade::SSTradeOrderGetOrderRsp details;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(4, details.order_detail_size());

        atfw::trade::SSTradeOrderGetRecommendOrderTicketReq request;
        auto* query = request.mutable_query();
        query->set_area_code(area);
        query->set_trade_market_id(kAuctionMarket);
        query->set_order_ticket_type(atfw::trade::DTradeOrderTicketMeta::kAuctionOrder);
        auto* batch = query->add_batch_recommend_score_rule();
        batch->set_sequence(51);
        auto* rule = batch->mutable_rule();
        rule->set_count(1);
        auto* filter = rule->mutable_filter_rule();
        filter->set_min_rarity(5);
        filter->set_max_rarity(5);
        filter->set_max_price(-1);
        filter->set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT);
        auto* category = filter->add_custom_index_type();
        category->set_type_id(category_type);
        category->add_type_value(category_a);
        auto* variant = filter->add_custom_index_type();
        variant->set_type_id(variant_type);
        variant->add_type_value(wanted_variant);

        atfw::trade::SSTradeOrderSearchReq search;
        search.set_area_code(area);
        search.set_order_type(atfw::trade::DTradeOrderTicketMeta::kAuctionOrder);
        search.set_count(4);
        *search.mutable_query() = *filter;
        search.mutable_query()->set_trade_market_id(kAuctionMarket);
        atfw::trade::SSTradeOrderSearchRsp found;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, search, found));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(0, found.result_code());
        CASE_EXPECT_EQ(1, found.orders_size());
        if (found.orders_size() == 1) CASE_EXPECT_EQ(first, found.orders(0).trade_order_ticket_id());

        auto* alternate_batch = query->add_batch_recommend_score_rule();
        alternate_batch->set_sequence(17);
        if (!alternate_batch->mutable_private_data()->PackFrom(price_key)) {
          RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PACK);
        }
        alternate_batch->mutable_rule()->set_count(1);
        auto* alternate_filter = alternate_batch->mutable_rule()->mutable_filter_rule();
        *alternate_filter = *filter;
        alternate_filter->mutable_custom_index_type(0)->set_type_value(0, category_b);
        // 一口价使用独立的自定义索引。取消时两个价格索引都必须移除该订单。
        auto fixed_search = search;
        auto* fixed_query = fixed_search.mutable_query();
        fixed_query->mutable_custom_index_type(0)->set_type_value(0, category_b);
        fixed_query->set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_FIXED);
        fixed_query->set_min_price(150);
        fixed_query->set_max_price(150);
        atfw::trade::SSTradeOrderSearchRsp fixed_matches;
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, fixed_search, fixed_matches)));
        CASE_EXPECT_EQ(0, fixed_matches.result_code());
        CASE_EXPECT_EQ(1, fixed_matches.orders_size());
        if (fixed_matches.orders_size() == 1) {
          CASE_EXPECT_EQ(second, fixed_matches.orders(0).trade_order_ticket_id());
        }

        auto* by_new = query->mutable_publish_new_rule();
        by_new->set_count(1);
        *by_new->mutable_filter_rule() = *filter;

        const auto recommend = [&](int64_t expected, bool has_more, bool alternate_available) -> rpc::result_code_type {
          atfw::trade::SSTradeOrderGetRecommendOrderTicketRsp reply;
          const auto status =
              RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_recommend_order_ticket(ctx, server, request, reply));
          if (status < 0) RPC_RETURN_CODE(status);
          const auto& output = reply.result();
          const auto expect_order = [&](const auto& page) {
            CASE_EXPECT_EQ(1, page.order_ticket_size());
            CASE_EXPECT_EQ(has_more, page.has_more());
            if (page.order_ticket_size() == 1) CASE_EXPECT_EQ(expected, page.order_ticket(0).trade_order_ticket_id());
          };
          CASE_EXPECT_EQ(2, output.batch_recommend_score_result_size());
          if (output.batch_recommend_score_result_size() == 2) {
            const auto& primary = output.batch_recommend_score_result(0);
            CASE_EXPECT_EQ(51U, primary.sequence());
            CASE_EXPECT_FALSE(primary.has_private_data());
            CASE_EXPECT_EQ(5, primary.result().min_rarity());
            CASE_EXPECT_EQ(5, primary.result().max_rarity());
            expect_order(primary.result());
            const auto& alternate = output.batch_recommend_score_result(1);
            CASE_EXPECT_EQ(17U, alternate.sequence());
            CASE_EXPECT_EQ(alternate_batch->private_data().SerializeAsString(),
                           alternate.private_data().SerializeAsString());
            CASE_EXPECT_FALSE(alternate.result().has_more());
            CASE_EXPECT_EQ(alternate_available ? 1 : 0, alternate.result().order_ticket_size());
            if (alternate.result().order_ticket_size() == 1) {
              CASE_EXPECT_EQ(second, alternate.result().order_ticket(0).trade_order_ticket_id());
            }
          }
          expect_order(output.publish_new_result());
          RPC_RETURN_CODE(0);
        };
        result = RPC_AWAIT_CODE_RESULT(recommend(first, false, true));
        if (result < 0) RPC_RETURN_CODE(result);
        filter->mutable_custom_index_type(0)->add_type_value(category_b);
        *by_new->mutable_filter_rule() = *filter;
        result = RPC_AWAIT_CODE_RESULT(recommend(second, true, true));
        if (result < 0) RPC_RETURN_CODE(result);

        // 新建和复用视图时都使用本次查询的价格模式翻页。
        auto after_second = request;
        auto& cursor_rule = *after_second.mutable_query()->mutable_batch_recommend_score_rule(0)->mutable_rule();
        auto& cursor_filter = *cursor_rule.mutable_filter_rule();
        cursor_filter.clear_custom_index_type();
        auto& cursor = *cursor_filter.mutable_bound_exclude();
        cursor.set_trade_order_ticket_id(second);
        cursor.set_recommend_score(200);
        cursor.set_rarity(5);
        for (const auto mode : {atfw::trade::EN_TRADE_PRICE_MODE_FIXED, atfw::trade::EN_TRADE_PRICE_MODE_CURRENT}) {
          cursor_filter.set_price_mode(mode);
          cursor.set_price_mode(mode);
          cursor.set_price(mode == atfw::trade::EN_TRADE_PRICE_MODE_CURRENT ? 80 : 150);
          for (int pass = 0; pass < 2; ++pass) {
            atfw::trade::SSTradeOrderGetRecommendOrderTicketRsp response;
            result = RPC_AWAIT_CODE_RESULT(
                rpc::trade_order::get_recommend_order_ticket(ctx, server, after_second, response));
            if (result < 0) {
              RPC_RETURN_CODE(result);
            }
            CASE_EXPECT_EQ(2, response.result().batch_recommend_score_result_size());
            if (response.result().batch_recommend_score_result_size() == 2) {
              const auto& ranked = response.result().batch_recommend_score_result(0).result();
              CASE_EXPECT_EQ(1, ranked.order_ticket_size());
              CASE_EXPECT_FALSE(ranked.has_more());
              for (const auto& order : ranked.order_ticket()) {
                CASE_EXPECT_EQ(first, order.trade_order_ticket_id());
                CASE_EXPECT_EQ(mode, order.recommend_price_mode());
              }
            }
          }
        }

        // 只有第二张订单属于 B 类。撤单后，市场仍有其他订单，但 B 类的索引应释放。
        auto check_categories = [&](size_t expected_b) {
          const auto* market = trade_order_slot_recovery_test::auction_market_indexes(area, kAuctionMarket);
          CASE_EXPECT_TRUE(market != nullptr);
          if (market == nullptr) {
            return;
          }
          const auto& indexes = *market;
          for (const auto mode : {atfw::trade::EN_TRADE_PRICE_MODE_CURRENT, atfw::trade::EN_TRADE_PRICE_MODE_FIXED}) {
            const auto& prices = indexes.price_mode_price_index.at(mode);
            CASE_EXPECT_EQ(1U, prices.custom_price_index.at(category_type).count(category_a));
            CASE_EXPECT_EQ(expected_b, prices.custom_price_index.at(category_type).count(category_b));
            CASE_EXPECT_EQ(expected_b, prices.custom_price_index.count(unique_type));
            CASE_EXPECT_EQ(expected_b, prices.rarity_custom_price_index.count(unique_type));
            CASE_EXPECT_EQ(expected_b, prices.rarity_custom_price_index.at(category_type).at(5)->count(category_b));
            const auto& scores = indexes.recommend_indexes[mode];
            CASE_EXPECT_EQ(expected_b, scores.recommend_custom_recommend_score_index.count(unique_type));
            CASE_EXPECT_EQ(expected_b, scores.recommend_rarity_custom_recommend_score_index.count(unique_type));
            CASE_EXPECT_EQ(1U, scores.recommend_custom_recommend_score_index.at(category_type).count(category_a));
            CASE_EXPECT_EQ(expected_b,
                           scores.recommend_custom_recommend_score_index.at(category_type).count(category_b));
            CASE_EXPECT_EQ(
                expected_b,
                scores.recommend_rarity_custom_recommend_score_index.at(category_type).at(5)->count(category_b));
          }
        };
        check_categories(1);

        atfw::trade::SSTradeOrderCancelOrderReq cancel;
        *cancel.mutable_ticket_key() = get.ticket_key(1);
        cancel.mutable_options()->set_auction_no_bidder(true);
        atfw::trade::SSTradeOrderCancelOrderRsp cancelled;
        result =
            RPC_AWAIT_CODE_RESULT(rpc::trade_order::cancel_order(ctx, server, 1, kOrderPublisher, cancel, cancelled));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(0, cancelled.result_code());
        atfw::trade::SSTradeOrderGetOrderReq get_cancelled;
        *get_cancelled.add_ticket_key() = cancel.ticket_key();
        atfw::trade::SSTradeOrderGetOrderRsp cancelled_details;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get_cancelled, cancelled_details));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(1, cancelled_details.order_detail_size());
        if (cancelled_details.order_detail_size() == 1) {
          const auto& detail = cancelled_details.order_detail(0);
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL, detail.meta().ticket_state());
          CASE_EXPECT_TRUE(detail.confirmation().empty());
        }
        check_categories(0);
        result = RPC_AWAIT_CODE_RESULT(recommend(first, false, false));
        if (result < 0) RPC_RETURN_CODE(result);
        fixed_matches.Clear();
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, fixed_search, fixed_matches)));
        CASE_EXPECT_EQ(0, fixed_matches.result_code());
        CASE_EXPECT_TRUE(fixed_matches.orders().empty());

        query->clear_publish_new_rule();
        rule->clear_filter_rule();
        atfw::trade::SSTradeOrderGetRecommendOrderTicketRsp page;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_recommend_order_ticket(ctx, server, request, page));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(2, page.result().batch_recommend_score_result_size());
        if (page.result().batch_recommend_score_result_size() == 2) {
          const auto& unfiltered = page.result().batch_recommend_score_result(0).result();
          CASE_EXPECT_TRUE(unfiltered.has_more());
          CASE_EXPECT_EQ(1, unfiltered.order_ticket_size());
          if (unfiltered.order_ticket_size() == 1) {
            CASE_EXPECT_EQ(lower_rarity, unfiltered.order_ticket(0).trade_order_ticket_id());
          }
        }

        filter = rule->mutable_filter_rule();
        filter->set_max_price(-1);
        filter->set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT);
        auto* bound = filter->mutable_bound_exclude();
        bound->set_trade_order_ticket_id(lower_rarity);
        bound->set_recommend_score(400);
        bound->set_rarity(4);
        bound->set_price(80);
        bound->set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT);
        page.Clear();
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_recommend_order_ticket(ctx, server, request, page));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(2, page.result().batch_recommend_score_result_size());
        if (page.result().batch_recommend_score_result_size() == 2) {
          const auto& paginated = page.result().batch_recommend_score_result(0).result();
          CASE_EXPECT_TRUE(paginated.has_more());
          CASE_EXPECT_EQ(1, paginated.order_ticket_size());
          if (paginated.order_ticket_size() == 1) {
            CASE_EXPECT_EQ(excluded, paginated.order_ticket(0).trade_order_ticket_id());
          }
        }

        // 没有一口价的拍品抬价时，稀有度不变，推荐索引中的价格仍须更新。
        auto check_rarity = [&](int64_t expected_price) {
          const auto* market = trade_order_slot_recovery_test::auction_market_indexes(area, kAuctionMarket);
          CASE_EXPECT_TRUE(market != nullptr);
          if (market == nullptr) {
            return;
          }
          const auto& indexes = market->recommend_indexes[atfw::trade::EN_TRADE_PRICE_MODE_CURRENT];
          CASE_EXPECT_EQ(0U, market->recommend_indexes[atfw::trade::EN_TRADE_PRICE_MODE_FIXED]
                                 .recommend_rarity_recommend_score_index.count(4));
          const auto& bucket = *indexes.recommend_rarity_recommend_score_index.at(4);
          CASE_EXPECT_EQ(1U, bucket.size());
          for (const auto& entry : bucket) {
            CASE_EXPECT_EQ(lower_rarity, entry.first.order_ticket_id);
            CASE_EXPECT_EQ(expected_price, entry.first.price);
          }
        };
        check_rarity(80);
        constexpr uint64_t bidder = 13002;
        atfw::trade::SSTradeOrderPublishBidOrderReq bid;
        *bid.mutable_ticket_key() = get.ticket_key(3);
        auto& offer = *bid.mutable_bid_data();
        offer.mutable_user_key()->set_zone_id(1);
        offer.mutable_user_key()->set_user_id(bidder);
        offer.set_bid_trade_order_ticket_id(3605);
        offer.set_price(120);
        atfw::trade::SSTradeOrderPublishBidOrderRsp accepted;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::publish_bid_order(ctx, server, 1, bidder, bid, accepted));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        CASE_EXPECT_EQ(0, accepted.result_code());
        // 首次出价只设置最高委托价。另一位买家出相同价格会抬高当前价，原买家仍领先。
        CASE_EXPECT_EQ(80, accepted.meta().auction_order().auction_order_meta().current_price());
        check_rarity(80);
        offer.mutable_user_key()->set_user_id(bidder + 1);
        offer.set_bid_trade_order_ticket_id(3606);
        atfw::trade::SSTradeOrderPublishBidOrderRsp challenged;
        result =
            RPC_AWAIT_CODE_RESULT(rpc::trade_order::publish_bid_order(ctx, server, 1, bidder + 1, bid, challenged));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_BID_FAILED, challenged.result_code());
        CASE_EXPECT_EQ(120, challenged.meta().auction_order().auction_order_meta().current_price());
        check_rarity(120);

        auto by_rarity = request;
        auto& rarity_rule = *by_rarity.mutable_query()->mutable_batch_recommend_score_rule(0)->mutable_rule();
        rarity_rule.set_count(3);
        auto& rarity_filter = *rarity_rule.mutable_filter_rule();
        rarity_filter.Clear();
        rarity_filter.set_min_rarity(4);
        rarity_filter.set_max_rarity(4);
        rarity_filter.set_max_price(-1);
        page.Clear();
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_recommend_order_ticket(ctx, server, by_rarity, page));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        CASE_EXPECT_EQ(2, page.result().batch_recommend_score_result_size());
        if (page.result().batch_recommend_score_result_size() == 2) {
          const auto& ranked = page.result().batch_recommend_score_result(0).result();
          CASE_EXPECT_FALSE(ranked.has_more());
          CASE_EXPECT_EQ(1, ranked.order_ticket_size());
          for (const auto& order : ranked.order_ticket()) {
            CASE_EXPECT_EQ(lower_rarity, order.trade_order_ticket_id());
            CASE_EXPECT_EQ(120, order.auction_order().auction_order_meta().current_price());
          }
        }

        // 有一口价的拍品被抬价后，当前价旧键必须消失，一口价和新上架索引仍各只有一条。
        result = RPC_AWAIT_CODE_RESULT(check_recommendation_views_after_bid(ctx, get.ticket_key(0), search.query()));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }

        // 已经进入评分视图的拍品丢失分片归属后，回收不能再把它挂回推荐视图。
        for (const auto& detail : details.order_detail()) {
          if (detail.meta().trade_order_ticket_id() == first) {
            trade_order_slot_recovery_test::check_orphaned_order_index(ctx, detail.meta());
          }
        }
        *rule->mutable_filter_rule() = search.query();
        page.Clear();
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_recommend_order_ticket(ctx, server, request, page));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        CASE_EXPECT_EQ(2, page.result().batch_recommend_score_result_size());
        for (const auto& ranked : page.result().batch_recommend_score_result()) {
          CASE_EXPECT_TRUE(ranked.result().order_ticket().empty());
        }

        // 订单仍在新上架索引中，到期时即应从结果消失，不依赖定时器清理。
        using clock = atfw::util::time::time_utility;
        const auto offset = clock::get_global_now_offset();
        auto restore_clock = gsl::finally([offset] { clock::set_global_now_offset(offset); });
        clock::set_global_now_offset(offset + std::chrono::hours{1});
        query->mutable_publish_new_rule()->set_count(1);
        page.Clear();
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_recommend_order_ticket(ctx, server, request, page));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        CASE_EXPECT_TRUE(page.result().publish_new_result().order_ticket().empty());
        CASE_EXPECT_FALSE(page.result().publish_new_result().has_more());

        query->set_area_code(area + 1);
        page.Clear();
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_recommend_order_ticket(ctx, server, request, page));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(2, page.result().batch_recommend_score_result_size());
        if (page.result().batch_recommend_score_result_size() == 2) {
          CASE_EXPECT_EQ(51U, page.result().batch_recommend_score_result(0).sequence());
          const auto& empty = page.result().batch_recommend_score_result(1);
          CASE_EXPECT_EQ(17U, empty.sequence());
          CASE_EXPECT_EQ(alternate_batch->private_data().SerializeAsString(), empty.private_data().SerializeAsString());
          CASE_EXPECT_EQ(0, empty.result().order_ticket_size());
          CASE_EXPECT_FALSE(empty.result().has_more());
        }
        RPC_RETURN_CODE(0);
      });
}

namespace {
enum class auction_bidder_replacement_outcome { kKeepTrading, kBuyout, kCancel };

void run_auction_bidder_replacement(auction_bidder_replacement_outcome outcome) {
  constexpr int32_t area = 24;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder,
      [outcome](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        using notification = PROJECT_NAMESPACE_ID::SSTradeOrderTicketEventSync;
        const bool verify_buyout = outcome == auction_bidder_replacement_outcome::kBuyout;
        constexpr int64_t order_id = 2201;
        constexpr uint64_t previous_bidder = 13002;
        constexpr uint64_t current_bidder = 13003;
        constexpr uint64_t challenger = 13004;
        constexpr uint64_t publisher_lobby = 0x130061;
        constexpr uint64_t previous_lobby = 0x130062;
        constexpr uint64_t current_lobby = 0x130063;
        const auto server = logic_config::me()->get_local_server_id();
        for (const auto id : {publisher_lobby, previous_lobby, current_lobby}) {
          atfw::testing::mock_node lobby;
          lobby.set_id(id).set_name("auction-lobby-" + std::to_string(id)).set_type_name("lobbysvr").set_zone_id(1);
          if (!runtime.discovery().add_node(lobby)) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);
        }

        auto meta = make_order_meta(ctx, area, order_id);
        meta.mutable_trade_product_key()->set_trade_market_id(kAuctionMarket);
        auto* auction = meta.mutable_auction_order()->mutable_auction_order_meta();
        auction->set_auction_trade_order_ticket_id(order_id);
        auction->mutable_user_key()->set_zone_id(1);
        auction->mutable_user_key()->set_user_id(kOrderPublisher);
        auction->set_origin_price(100);
        auction->set_current_price(100);
        auction->set_fixed_price(500);
        auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, meta, kOrderProduct, 1));
        if (result < 0) RPC_RETURN_CODE(result);
        atfw::trade::SSTradeOrderPublishAuctionOrderReq publish;
        *publish.mutable_order() = meta;
        atfw::trade::SSTradeOrderPublishAuctionOrderRsp published;
        result = RPC_AWAIT_CODE_RESULT(
            rpc::trade_order::publish_auction_order(ctx, server, 1, kOrderPublisher, publish, published));
        if (result < 0 || published.result_code() < 0) RPC_RETURN_CODE(result < 0 ? result : published.result_code());

        const auto key = order_key(meta);
        auto bid = [&](uint64_t bidder, int64_t bid_id, int64_t price) -> rpc::result_code_type {
          atfw::trade::SSTradeOrderPublishBidOrderReq request;
          *request.mutable_ticket_key() = key;
          auto* offer = request.mutable_bid_data();
          offer->mutable_user_key()->set_zone_id(1);
          offer->mutable_user_key()->set_user_id(bidder);
          offer->set_bid_trade_order_ticket_id(bid_id);
          offer->set_price(price);
          atfw::trade::SSTradeOrderPublishBidOrderRsp response;
          const auto status =
              RPC_AWAIT_CODE_RESULT(rpc::trade_order::publish_bid_order(ctx, server, 1, bidder, request, response));
          RPC_RETURN_CODE(status < 0 ? status : response.result_code());
        };
        result = RPC_AWAIT_CODE_RESULT(bid(previous_bidder, 3201, 150));
        if (result < 0) RPC_RETURN_CODE(result);
        order_ticket::ptr_type ticket;
        result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
        if (result < 0) RPC_RETURN_CODE(result);
        if (!ticket) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        auto subscribe = [&](uint64_t user, uint64_t lobby) {
          PROJECT_NAMESPACE_ID::DUserIDKey user_key;
          user_key.set_zone_id(1);
          user_key.set_user_id(user);
          ticket->subscribe(ctx, lobby, user_key, ticket->get_last_event_id());
        };
        subscribe(kOrderPublisher, publisher_lobby);
        subscribe(previous_bidder, previous_lobby);

        const auto event_rpc = rpc::lobby::packer::get_full_name_of_trade_order_ticket_event_sync();
        auto expect_bid_push = [&](size_t begin, uint64_t lobby, std::initializer_list<uint64_t> users, int64_t price) {
          auto pushes = outbound_streams<PROJECT_NAMESPACE_ID::SSTradeOrderTicketEventSync>(runtime.transport(), begin,
                                                                                            lobby, event_rpc);
          CASE_EXPECT_EQ(1U, pushes.size());
          if (pushes.size() != 1) return;
          const auto& push = pushes.front();
          CASE_EXPECT_EQ(users.size(), static_cast<size_t>(push.user_keys_size()));
          for (const auto user : users) {
            const auto deliveries = std::count_if(push.user_keys().begin(), push.user_keys().end(),
                                                  [user](const PROJECT_NAMESPACE_ID::DUserIDKey& recipient) {
                                                    return recipient.zone_id() == 1 && recipient.user_id() == user;
                                                  });
            CASE_EXPECT_EQ(1, deliveries);
          }
          CASE_EXPECT_EQ(order_id, push.data().ticket_key().trade_order_ticket_id());
          CASE_EXPECT_FALSE(push.data().has_snapshot());
          CASE_EXPECT_EQ(1, push.data().event_data_size());
          if (push.data().event_data_size() != 1) return;
          const auto& event = push.data().event_data(0);
          CASE_EXPECT_TRUE(event.has_auction());
          CASE_EXPECT_EQ(price, event.auction().current_price());
          CASE_EXPECT_EQ(current_bidder, event.auction().bid_meta().user_key().user_id());
          CASE_EXPECT_EQ(3202, event.auction().bid_meta().bid_trade_order_ticket_id());
        };

        const auto before_replacement = runtime.transport().outbound_count();
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(bid(current_bidder, 3202, 230)));
        expect_bid_push(before_replacement, publisher_lobby, {kOrderPublisher}, 165);
        expect_bid_push(before_replacement, previous_lobby, {previous_bidder}, 165);
        subscribe(current_bidder, current_lobby);

        result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
        if (result < 0) RPC_RETURN_CODE(result);
        const auto retired = atfw::util::memory::weak_rc_ptr<order_ticket>{ticket};
        ticket.reset();
        trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
        CASE_EXPECT_TRUE(retired.expired());
        result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(
            ctx, area, kOrderSlot, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder));
        if (result < 0) RPC_RETURN_CODE(result);
        const auto before_reload = runtime.transport().outbound_count();
        result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
        if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        CASE_EXPECT_EQ(current_bidder, ticket->get_auction_meta().bid_order_meta().user_key().user_id());
        CASE_EXPECT_EQ(165, ticket->get_current_price());

        const auto check_search_price = [&](atfw::trade::EnTradePriceMode mode, int64_t price,
                                            int64_t expected_display_price) -> rpc::result_code_type {
          atfw::trade::SSTradeOrderSearchReq search;
          search.set_area_code(key.area_code());
          search.set_order_type(key.order_type());
          search.set_count(1);
          auto* query = search.mutable_query();
          query->set_trade_market_id(kAuctionMarket);
          query->set_price_mode(mode);
          query->set_min_price(price);
          query->set_max_price(price);
          atfw::trade::SSTradeOrderSearchRsp reply;
          const auto code = RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, search, reply));
          if (code < 0) {
            RPC_RETURN_CODE(code);
          }
          CASE_EXPECT_EQ(0, reply.result_code());
          CASE_EXPECT_FALSE(reply.query_has_more_data());
          CASE_EXPECT_EQ(expected_display_price > 0 ? 1 : 0, reply.orders_size());
          if (reply.orders_size() == 1) {
            CASE_EXPECT_EQ(order_id, reply.orders(0).trade_order_ticket_id());
            CASE_EXPECT_EQ(expected_display_price,
                           reply.orders(0).auction_order().auction_order_meta().current_price());
          }
          RPC_RETURN_CODE(reply.result_code());
        };
        if (!verify_buyout) {
          result = RPC_AWAIT_CODE_RESULT(check_search_price(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT, 165, 165));
          if (result < 0) {
            RPC_RETURN_CODE(result);
          }
        }

        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_CURRENT_PRICE_BID_FAILED,
                       RPC_AWAIT_CODE_RESULT(bid(challenger, 3203, 181)));
        for (const auto lobby : {publisher_lobby, previous_lobby, current_lobby}) {
          CASE_EXPECT_TRUE(outbound_streams<PROJECT_NAMESPACE_ID::SSTradeOrderTicketEventSync>(
                               runtime.transport(), before_reload, lobby, event_rpc)
                               .empty());
        }

        const auto before_price_increase = runtime.transport().outbound_count();
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_BID_FAILED,
                       RPC_AWAIT_CODE_RESULT(bid(challenger, 3204, 190)));
        expect_bid_push(before_price_increase, publisher_lobby, {kOrderPublisher}, 209);
        expect_bid_push(before_price_increase, current_lobby, {current_bidder}, 209);
        CASE_EXPECT_TRUE(outbound_streams<PROJECT_NAMESPACE_ID::SSTradeOrderTicketEventSync>(
                             runtime.transport(), before_price_increase, previous_lobby, event_rpc)
                             .empty());

        subscribe(kOrderPublisher, current_lobby);
        const auto before_shared_lobby_bid = runtime.transport().outbound_count();
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_BID_FAILED,
                       RPC_AWAIT_CODE_RESULT(bid(challenger, 3205, 230)));
        expect_bid_push(before_shared_lobby_bid, current_lobby, {kOrderPublisher, current_bidder}, 230);
        for (const auto lobby : {publisher_lobby, previous_lobby}) {
          CASE_EXPECT_TRUE(outbound_streams<PROJECT_NAMESPACE_ID::SSTradeOrderTicketEventSync>(
                               runtime.transport(), before_shared_lobby_bid, lobby, event_rpc)
                               .empty());
        }
        if (outcome == auction_bidder_replacement_outcome::kCancel) {
          atfw::trade::SSTradeOrderCancelOrderReq cancel;
          *cancel.mutable_ticket_key() = key;
          const auto before_cancel = runtime.transport().outbound_count();
          atfw::trade::SSTradeOrderCancelOrderRsp cancelled;
          result =
              RPC_AWAIT_CODE_RESULT(rpc::trade_order::cancel_order(ctx, server, 1, kOrderPublisher, cancel, cancelled));
          if (result < 0 || cancelled.result_code() < 0) {
            RPC_RETURN_CODE(result < 0 ? result : cancelled.result_code());
          }

          const auto pushes =
              outbound_streams<notification>(runtime.transport(), before_cancel, current_lobby, event_rpc);
          CASE_EXPECT_EQ(1U, pushes.size());
          if (pushes.size() == 1) {
            const auto& push = pushes.front();
            CASE_EXPECT_EQ(2, push.user_keys_size());
            for (const auto user : {kOrderPublisher, current_bidder}) {
              CASE_EXPECT_EQ(
                  1, std::count_if(push.user_keys().begin(), push.user_keys().end(), [user](const auto& recipient) {
                    return recipient.zone_id() == 1 && recipient.user_id() == user;
                  }));
            }
            CASE_EXPECT_EQ(order_id, push.data().ticket_key().trade_order_ticket_id());
            CASE_EXPECT_FALSE(push.data().has_snapshot());
            CASE_EXPECT_EQ(1, push.data().event_data_size());
            if (push.data().event_data_size() == 1) {
              const auto& event = push.data().event_data(0);
              CASE_EXPECT_TRUE(event.has_state());
              CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL, event.state().state());
              CASE_EXPECT_EQ(3202, event.state().bid_order_ticket_id());
            }
          }
          for (const auto lobby : {publisher_lobby, previous_lobby}) {
            CASE_EXPECT_TRUE(
                outbound_streams<notification>(runtime.transport(), before_cancel, lobby, event_rpc).empty());
          }

          const auto before_replay = runtime.transport().outbound_count();
          atfw::trade::SSTradeOrderCancelOrderRsp replayed;
          result =
              RPC_AWAIT_CODE_RESULT(rpc::trade_order::cancel_order(ctx, server, 1, kOrderPublisher, cancel, replayed));
          if (result < 0) {
            RPC_RETURN_CODE(result);
          }
          CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_ALREADY_FINISHED, replayed.result_code());
          for (const auto lobby : {publisher_lobby, previous_lobby, current_lobby}) {
            CASE_EXPECT_TRUE(
                outbound_streams<notification>(runtime.transport(), before_replay, lobby, event_rpc).empty());
          }

          atfw::trade::SSTradeOrderGetOrderReq get;
          *get.add_ticket_key() = key;
          atfw::trade::SSTradeOrderGetOrderRsp details;
          result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details));
          if (result < 0) {
            RPC_RETURN_CODE(result);
          }
          CASE_EXPECT_EQ(0, details.result_code());
          CASE_EXPECT_EQ(1, details.order_detail_size());
          if (details.order_detail_size() == 1) {
            CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL,
                           details.order_detail(0).meta().ticket_state());
            CASE_EXPECT_TRUE(details.order_detail(0).confirmation().empty());
          }
          RPC_RETURN_CODE(0);
        }
        if (verify_buyout) {
          constexpr int64_t buyout_bid_id = 3206;
          constexpr int64_t buyout_price = 500;
          runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_user_async_jobs>();
          const auto before_buyout = runtime.transport().outbound_count();
          result = RPC_AWAIT_CODE_RESULT(bid(challenger, buyout_bid_id, buyout_price));
          if (result < 0) RPC_RETURN_CODE(result);
          if (ticket->is_writeable() && ticket->is_db_dirty()) {
            result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
            if (result < 0) RPC_RETURN_CODE(result);
          }
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION, ticket->get_state());
          const auto before_replay = runtime.transport().outbound_count();
          CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_ALREADY_FINISHED,
                         RPC_AWAIT_CODE_RESULT(bid(challenger, buyout_bid_id, buyout_price)));
          CASE_EXPECT_TRUE(
              outbound_streams<notification>(runtime.transport(), before_replay, current_lobby, event_rpc).empty());
          for (const auto lobby : {publisher_lobby, previous_lobby}) {
            CASE_EXPECT_TRUE(
                outbound_streams<notification>(runtime.transport(), before_buyout, lobby, event_rpc).empty());
          }
          int outbid_events = 0;
          int settlement_events = 0;
          int terminal_events = 0;
          int64_t confirmation_id = 0;
          for (const auto& push :
               outbound_streams<notification>(runtime.transport(), before_buyout, current_lobby, event_rpc)) {
            CASE_EXPECT_EQ(order_id, push.data().ticket_key().trade_order_ticket_id());
            CASE_EXPECT_FALSE(push.data().has_snapshot());
            for (const auto& event : push.data().event_data()) {
              if (event.has_auction() && event.auction().bid_meta().bid_trade_order_ticket_id() == buyout_bid_id) {
                outbid_events += static_cast<int>(
                    std::count_if(push.user_keys().begin(), push.user_keys().end(),
                                  [current_bidder](const auto& user) { return user.user_id() == current_bidder; }));
              }
              const bool terminal =
                  event.has_state() && event.state().state() == atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION;
              if (terminal || event.has_confirmation()) {
                CASE_EXPECT_EQ(1, push.user_keys_size());
                if (push.user_keys_size() == 1) CASE_EXPECT_EQ(kOrderPublisher, push.user_keys(0).user_id());
              }
              if (terminal) ++terminal_events;
              if (event.has_confirmation()) {
                ++settlement_events;
                CASE_EXPECT_EQ(buyout_bid_id, event.confirmation().bid_order_ticket_id());
                const auto& confirmation = event.confirmation().confirmation();
                CASE_EXPECT_EQ(buyout_price, confirmation.total_price());
                confirmation_id = confirmation.confirmation_key();
              }
            }
          }
          CASE_EXPECT_EQ(1, outbid_events);
          CASE_EXPECT_EQ(1, settlement_events);
          CASE_EXPECT_EQ(1, terminal_events);
          CASE_EXPECT_GT(confirmation_id, 0);

          for (const auto user_id : {previous_bidder, current_bidder, challenger, kOrderPublisher}) {
            std::vector<rpc::db::async_jobs::table_user_async_jobs_list_message> jobs;
            result = RPC_AWAIT_CODE_RESULT(
                rpc::async_jobs::get_jobs(ctx, PROJECT_NAMESPACE_ID::EN_PAJT_NORMAL, user_id, 1, jobs));
            if (user_id != challenger) {
              CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND, result);
              CASE_EXPECT_TRUE(jobs.empty());
              continue;
            }
            if (result < 0) RPC_RETURN_CODE(result);
            CASE_EXPECT_EQ(1U, jobs.size());
            if (jobs.size() == 1) CASE_EXPECT_TRUE(!!jobs.front().message);
            if (jobs.size() == 1 && jobs.front().message) {
              const auto& job = **jobs.front().message;
              CASE_EXPECT_EQ(challenger, job.user_id());
              const auto& update = job.job_data().trade_order().data();
              CASE_EXPECT_EQ(order_id, update.ticket_key().trade_order_ticket_id());
              CASE_EXPECT_TRUE(update.has_snapshot());
              const auto& final = update.snapshot();
              CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION, final.meta().ticket_state());
              CASE_EXPECT_EQ(buyout_bid_id, final.meta().auction_order().bid_order_meta().bid_trade_order_ticket_id());
              CASE_EXPECT_EQ(1U, final.confirmation().size());
              CASE_EXPECT_EQ(1U, final.confirmation().count(confirmation_id));
            }
          }
        } else {
          using clock = atfw::util::time::time_utility;
          const auto offset = clock::get_global_now_offset();
          auto restore_time = gsl::finally([offset] { clock::set_global_now_offset(offset); });
          const auto now = std::chrono::system_clock::to_time_t(ctx.logical_now());
          const auto due = ticket->get_stored_slot_timer().first;
          if (due > 0 && due < ticket->get_expire_timepoint().first) {
            if (due > now) {
              clock::set_global_now_offset(offset + std::chrono::seconds{due - now});
            }
            trade_order_slot_recovery_test::run_due_order_timers(ctx, key);
          }
          CASE_EXPECT_EQ(0,
                         RPC_AWAIT_CODE_RESULT(check_search_price(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT, 165, 0)));
          CASE_EXPECT_EQ(0,
                         RPC_AWAIT_CODE_RESULT(check_search_price(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT, 230, 230)));
          CASE_EXPECT_EQ(0,
                         RPC_AWAIT_CODE_RESULT(check_search_price(atfw::trade::EN_TRADE_PRICE_MODE_FIXED, 500, 230)));

          result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
          if (result < 0) {
            RPC_RETURN_CODE(result);
          }
          detail_table stored;
          uint64_t version = 0;
          result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
              ctx, logic_config::me()->get_deployment_environment_name(), area, order_id, stored, version));
          if (result < 0) {
            RPC_RETURN_CODE(result);
          }
          const auto& data = stored.order_detail_unstable();
          const auto& detail = data.order_ticket_data_mutable();
          const auto& persisted_auction = detail.meta().auction_order();
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING, detail.meta().ticket_state());
          CASE_EXPECT_EQ(230, persisted_auction.auction_order_meta().current_price());
          CASE_EXPECT_EQ(3202, persisted_auction.bid_order_meta().bid_trade_order_ticket_id());
          CASE_EXPECT_EQ(current_bidder, persisted_auction.bid_order_meta().user_key().user_id());
          CASE_EXPECT_TRUE(detail.confirmation().empty());
          const auto& events = data.event_logs();
          CASE_EXPECT_EQ(1, std::count_if(events.begin(), events.end(), [](const auto& event) {
                           return event.has_auction() && event.auction().current_price() == 230 &&
                                  event.auction().bid_meta().bid_trade_order_ticket_id() == 3202;
                         }));
        }
        RPC_RETURN_CODE(0);
      });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_order, recommend_view_removal_uses_unique_key_without_label_match) {
  constexpr int32_t area = 108;
  constexpr int64_t order_id = 10801;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder,
      [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        constexpr int32_t major_type = 17;
        constexpr int32_t minor_type = 23;
        constexpr int32_t rarity = 5;
        constexpr int64_t custom_type = 7;
        constexpr int64_t custom_value = 41;
        const auto server = logic_config::me()->get_local_server_id();

        atfw::trade::DTradeStandardPriceKey price_key;
        price_key.set_area_code(area);
        price_key.set_price_pool_id(kPricePool);
        price_key.set_trade_product_id(kOrderProduct);
        auto cleanup = gsl::finally([&] {
          trade_order_slot_recovery_test::clear_standard_price(price_key);
          logic_config::me()->set_server_instance_config_loader(nullptr);
        });
        configure_standard_price_retention(runtime);
        runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_trade_product_price_pool>();
        auto result = RPC_AWAIT_CODE_RESULT(persist_standard_price(ctx, price_key, 1710000060, 97, 12));
        if (result < 0) RPC_RETURN_CODE(result);
        result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::load_standard_price(ctx, price_key));
        if (result < 0) RPC_RETURN_CODE(result);

        auto meta = make_order_meta(ctx, area, order_id);
        meta.mutable_trade_product_key()->set_trade_market_id(kAuctionMarket);
        meta.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
        auto* auction = meta.mutable_auction_order()->mutable_auction_order_meta();
        auction->set_auction_trade_order_ticket_id(order_id);
        auction->mutable_user_key()->set_zone_id(1);
        auction->mutable_user_key()->set_user_id(kOrderPublisher);
        auction->set_origin_price(80);
        auction->set_current_price(80);

        atfw::trade::DTradeOrderTicketLabel label;
        label.set_major_index_type(major_type);
        label.set_minor_index_type(minor_type);
        label.set_rarity(rarity);
        label.set_recommend_score(100);
        google::protobuf::RepeatedPtrField<atfw::trade::DTradeIndexCustomTypeKey> custom_indexes;
        auto* category = custom_indexes.Add();
        category->set_type_id(custom_type);
        category->add_type_value(custom_value);
        result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, meta, kOrderProduct, 1, nullptr, 0, &label, &custom_indexes));
        if (result < 0) RPC_RETURN_CODE(result);

        // 先准备一个匹配当前标签的推荐视图，首次注册推荐索引时会写入该视图并记录 state.view。
        atfw::trade::DTradeOrderTicketSearchRule matching_rule;
        matching_rule.set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT);
        matching_rule.set_major_index_type(major_type);
        matching_rule.set_minor_index_type(minor_type);
        matching_rule.set_min_rarity(rarity);
        matching_rule.set_max_rarity(rarity);
        matching_rule.set_min_price(0);
        matching_rule.set_max_price(-1);
        auto matching_cache = trade_order_slot_recovery_test::ensure_recommend_view_cache(
            area, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder, kAuctionMarket, matching_rule);
        CASE_EXPECT_TRUE(!!matching_cache);
        if (!matching_cache) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);

        atfw::trade::SSTradeOrderGetOrderReq get;
        *get.add_ticket_key() = order_key(meta);
        atfw::trade::SSTradeOrderGetOrderRsp details;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(1, details.order_detail_size());
        global_order_manager::me()->refresh_order_index(ctx);

        auto ticket = trade_order_slot_recovery_test::find_global_order_ticket(order_id);
        CASE_EXPECT_TRUE(!!ticket);
        if (!ticket) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        const auto stored_key =
            ticket->get_stored_global_recommend_score_index(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT);
        CASE_EXPECT_TRUE(stored_key.is_valid());
        if (!stored_key.is_valid()) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_INVAILD_DATA);
        CASE_EXPECT_EQ(1U, matching_cache->view_index.count(stored_key));

        // 再注入一个同市场、同模式但标签过滤条件不匹配的视图缓存，并放入同一推荐键。
        auto wrong_rule = matching_rule;
        wrong_rule.set_major_index_type(major_type + 100);
        auto wrong_cache = trade_order_slot_recovery_test::ensure_recommend_view_cache(
            area, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder, kAuctionMarket, wrong_rule);
        CASE_EXPECT_TRUE(!!wrong_cache);
        if (!wrong_cache) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        atfw::trade_api::product_label_view_key::ctor_reset_options ctor_options;
        ctor_options.trade_market_id = kAuctionMarket;
        atfw::trade_api::product_label_view_key wrong_view{ctor_options, wrong_rule};
        CASE_EXPECT_FALSE(wrong_view.match(ticket->get_label(), ticket->get_label_custom_indexes()));
        wrong_cache->view_index[stored_key] = ticket;
        CASE_EXPECT_EQ(1U, wrong_cache->view_index.count(stored_key));

        // 撤单移除推荐索引；推荐键含 order_ticket_id，移除时不能再依赖当前标签 match。
        atfw::trade::SSTradeOrderCancelOrderReq cancel;
        *cancel.mutable_ticket_key() = get.ticket_key(0);
        cancel.mutable_options()->set_auction_no_bidder(true);
        atfw::trade::SSTradeOrderCancelOrderRsp cancelled;
        result =
            RPC_AWAIT_CODE_RESULT(rpc::trade_order::cancel_order(ctx, server, 1, kOrderPublisher, cancel, cancelled));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(0, cancelled.result_code());
        CASE_EXPECT_EQ(0U, wrong_cache->view_index.count(stored_key));
        CASE_EXPECT_TRUE(wrong_cache->view_index.empty());
        CASE_EXPECT_EQ(0U, matching_cache->view_index.count(stored_key));
        RPC_RETURN_CODE(0);
      });
}
}  // namespace

CASE_TEST(trade_order, auction_bid_updates_stop_reaching_replaced_bidder) {
  run_auction_bidder_replacement(auction_bidder_replacement_outcome::kKeepTrading);
}

CASE_TEST(trade_order, auction_buyout_delivers_settlement_to_seller_and_winner_only) {
  run_auction_bidder_replacement(auction_bidder_replacement_outcome::kBuyout);
}

CASE_TEST(trade_order, auction_cancel_notifies_seller_and_leading_bidder_once) {
  run_auction_bidder_replacement(auction_bidder_replacement_outcome::kCancel);
}

namespace {
rpc::result_code_type check_split_confirmation_deal(rpc::context& ctx, const atfw::trade::DTradeOrderTicketMeta& meta,
                                                    int64_t original_guid, int64_t quantity, int64_t price) {
  const auto server = logic_config::me()->get_local_server_id();
  atfw::trade::SSTradeOrderGetOrderReq get;
  *get.add_ticket_key() = order_key(meta);
  atfw::trade::SSTradeOrderGetOrderRsp details;
  auto result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details));
  if (result < 0 || details.order_detail_size() != 1) {
    RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
  }
  const auto& ticket = details.order_detail(0);
  CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION, ticket.meta().ticket_state());
  CASE_EXPECT_EQ(2U, ticket.confirmation().size());
  int64_t paid = 0;
  std::set<int64_t> guids;
  for (const auto& entry : ticket.confirmation()) {
    const auto& item = entry.second.item_data().item_basic();
    CASE_EXPECT_EQ(1, item.count());
    CASE_EXPECT_GT(item.guid(), 0);
    CASE_EXPECT_NE(original_guid, item.guid());
    guids.insert(item.guid());
    paid += entry.second.virtual_total_price();
  }
  CASE_EXPECT_EQ(2U, guids.size());
  CASE_EXPECT_EQ(price, paid);

  atfw::trade::SSTradeOrderGetProductStatisticsReq request;
  *request.mutable_product_key() = meta.trade_product_key();
  request.set_slot_id(meta.slot_id());
  request.set_order_type(meta.type_case());
  atfw::trade::SSTradeOrderGetProductStatisticsRsp response;
  result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_product_stat_info(ctx, server, request, response));
  if (result < 0) {
    RPC_RETURN_CODE(result);
  }
  const auto& summary = response.statistics_info().local_deal_summary();
  CASE_EXPECT_EQ(1, summary.deal_statistics().deal_count());
  CASE_EXPECT_EQ(quantity, summary.local_deal().total_count());
  CASE_EXPECT_EQ(price, summary.local_deal().total_price());
  RPC_RETURN_CODE(0);
}
}  // namespace

// NOLINTNEXTLINE(bugprone-throwing-static-initialization, misc-use-anonymous-namespace)
CASE_TEST(trade_order, sale_guid_split_counts_one_deal_for_the_whole_payment) {
  constexpr int32_t area = 195;
  atfw::trade::DTradeMarketProductKey product;
  product.set_area_code(area);
  product.set_trade_market_id(kOrderMarket);
  product.set_trade_product_id(kOrderProduct);
  const auto slot_id = atfw::trade_api::get_sales_slot_id(product, 0);
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [&](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        auto result =
            load_order_market(runtime, kOrderMarket, PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS);
        if (result < 0 || !add_local_order_node(runtime)) {
          RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);
        }
        logic_server_last_common_module()->reload();
        runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_uuid_allocator>();
        const order_settlement_item payment{1, 2, 9502, 1, 500003};
        auto sale = make_sale(ctx, area, 3302, payment.total_price);
        sale.set_slot_id(slot_id);
        sale.mutable_sales_order()->set_origin_item_count(payment.count);
        sale.mutable_sales_order()->set_left_item_count(payment.count);
        result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        constexpr char transaction[] = "sale-guid-split";
        result = RPC_AWAIT_CODE_RESULT(
            prepare_order_settlement(ctx, sale, transaction, 0x14001, "split-worker", {&payment, 1}));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        atfw::trade::SSTradeOrderTransactionCommitReq commit;
        *commit.mutable_ticket_key() = order_key(sale);
        commit.mutable_transaction_request()->set_transaction_uuid(transaction);
        atfw::trade::SSTradeOrderTransactionCommitRsp committed;
        result = RPC_AWAIT_CODE_RESULT(
            rpc::trade_order::transaction_commit(ctx, logic_config::me()->get_local_server_id(), commit, committed));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(
            check_split_confirmation_deal(ctx, sale, payment.currency_guid, payment.count, payment.total_price)));
      },
      slot_id);
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization, misc-use-anonymous-namespace)
CASE_TEST(trade_order, auction_guid_split_counts_one_deal_for_the_whole_lot) {
  constexpr int32_t area = 194;
  atfw::trade::DTradeMarketProductKey product;
  product.set_area_code(area);
  product.set_trade_market_id(kAuctionMarket);
  product.set_trade_product_id(kOrderProduct);
  const auto slot_id = atfw::trade_api::get_auction_slot_id(product, 0);
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder,
      [&](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        PROJECT_NAMESPACE_ID::config::ExcelTradeCommodity commodity;
        commodity.set_id(kOrderProduct);
        commodity.set_item_id(kOrderProduct);
        commodity.set_market_id(kAuctionMarket);
        commodity.set_is_on_shelf(true);
        commodity.set_force_save_db(false);
        org::xresloader::pb::xresloader_datablocks commodities;
        commodities.mutable_header()->set_hash_code("auction-guid-split");
        commodities.add_data_block(commodity.SerializeAsString());
        runtime.resource().set_file("trade_commodity.bytes", commodities.SerializeAsString());
        auto result = load_order_market(runtime, kAuctionMarket,
                                        PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_AUCTION, "-guid-split");
        if (result < 0 || !add_local_order_node(runtime)) {
          RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);
        }
        logic_server_last_common_module()->reload();
        runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_user_async_jobs>();
        const auto server = logic_config::me()->get_local_server_id();
        constexpr int64_t order_id = 1703, original_guid = 500002, price = 151;
        constexpr uint64_t buyer = 13002;
        auto meta = make_order_meta(ctx, area, order_id);
        *meta.mutable_trade_product_key() = product;
        meta.set_slot_id(slot_id);
        auto& auction = *meta.mutable_auction_order()->mutable_auction_order_meta();
        auction.set_auction_trade_order_ticket_id(order_id);
        auction.mutable_user_key()->set_zone_id(1);
        auction.mutable_user_key()->set_user_id(kOrderPublisher);
        auction.set_origin_price(100);
        auction.set_current_price(100);
        auction.set_fixed_price(price);
        result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, meta, kOrderProduct, 2, nullptr, original_guid));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        atfw::trade::SSTradeOrderPublishAuctionOrderReq publish;
        *publish.mutable_order() = meta;
        atfw::trade::SSTradeOrderPublishAuctionOrderRsp published;
        result = RPC_AWAIT_CODE_RESULT(
            rpc::trade_order::publish_auction_order(ctx, server, 1, kOrderPublisher, publish, published));
        if (result < 0 || published.result_code() < 0) {
          RPC_RETURN_CODE(result < 0 ? result : published.result_code());
        }
        atfw::trade::SSTradeOrderPublishBidOrderReq bid;
        *bid.mutable_ticket_key() = order_key(meta);
        auto& offer = *bid.mutable_bid_data();
        offer.mutable_user_key()->set_zone_id(1);
        offer.mutable_user_key()->set_user_id(buyer);
        offer.set_bid_trade_order_ticket_id(2703);
        offer.set_price(price);
        atfw::trade::SSTradeOrderPublishBidOrderRsp accepted;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::publish_bid_order(ctx, server, 1, buyer, bid, accepted));
        if (result < 0 || accepted.result_code() < 0) {
          RPC_RETURN_CODE(result < 0 ? result : accepted.result_code());
        }

        RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(check_split_confirmation_deal(ctx, meta, original_guid, 2, price)));
      },
      slot_id);
}

namespace {
void run_recovered_auction_expiration(bool duplicate_confirmation_wal) {
  constexpr int32_t area = 19;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder,
      [duplicate_confirmation_wal](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        constexpr int64_t auction_with_bid = 1701;
        constexpr int64_t auction_without_bid = 1702;
        constexpr int64_t bid_id = 2701;
        constexpr int64_t winning_price = 120;
        constexpr uint64_t bidder_id = 13002;
        runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_user_async_jobs>();
        const auto now = std::chrono::system_clock::to_time_t(ctx.logical_now());
        const auto server = logic_config::me()->get_local_server_id();
        const auto environment = logic_config::me()->get_deployment_environment_name();
        atfw::trade::SSTradeOrderGetOrderReq request;

        for (const auto id : {auction_with_bid, auction_without_bid}) {
          auto meta = make_order_meta(ctx, area, id);
          meta.mutable_trade_product_key()->set_trade_market_id(kAuctionMarket);
          meta.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
          meta.mutable_ticket_publish_timestamp()->set_seconds(now - 120);
          meta.mutable_valid_begin_timestamp()->set_seconds(now - 120);
          meta.mutable_valid_end_timestamp()->set_seconds(now - 1);
          auto* auction = meta.mutable_auction_order()->mutable_auction_order_meta();
          auction->set_auction_trade_order_ticket_id(id);
          auction->mutable_user_key()->set_zone_id(1);
          auction->mutable_user_key()->set_user_id(kOrderPublisher);
          auction->set_origin_price(100);
          auction->set_fixed_price(150);
          auction->set_current_price(id == auction_with_bid ? winning_price : 100);
          if (id == auction_with_bid) {
            auto* bid = meta.mutable_auction_order()->mutable_bid_order_meta();
            bid->set_bid_trade_order_ticket_id(bid_id);
            bid->set_price(winning_price);
            bid->mutable_user_key()->set_zone_id(1);
            bid->mutable_user_key()->set_user_id(bidder_id);
          }
          const auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, meta, kOrderProduct, 1));
          if (result < 0) RPC_RETURN_CODE(result);
          *request.add_ticket_key() = order_key(meta);
        }

        for (int reads = 0; reads < 2; ++reads) {
          atfw::trade::SSTradeOrderGetOrderRsp response;
          const auto result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, request, response));
          if (result < 0) RPC_RETURN_CODE(result);
          CASE_EXPECT_EQ(0, response.result_code());
          CASE_EXPECT_EQ(2, response.order_detail_size());
          if (response.order_detail_size() != 2) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
          const auto& winner = response.order_detail(0);
          const auto& unsold = response.order_detail(1);
          CASE_EXPECT_EQ(auction_with_bid, winner.meta().trade_order_ticket_id());
          const auto winner_state = winner.meta().ticket_state();
          CASE_EXPECT_TRUE(winner_state == atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMING ||
                           winner_state == atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION);
          CASE_EXPECT_EQ(auction_without_bid, unsold.meta().trade_order_ticket_id());
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_EXPIRATION, unsold.meta().ticket_state());
          CASE_EXPECT_TRUE(unsold.confirmation().empty());
        }

        order_ticket::ptr_type winner;
        auto result = RPC_AWAIT_CODE_RESULT(
            global_order_manager::me()->mutable_writeable_order_ticket(ctx, request.ticket_key(0), winner));
        if (result < 0) RPC_RETURN_CODE(result);
        if (!winner) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        if (winner->is_writeable() && winner->is_db_dirty()) {
          result = RPC_AWAIT_CODE_RESULT(winner->save(ctx));
          if (result < 0) RPC_RETURN_CODE(result);
        }
        detail_table stored;
        uint64_t version = 0;
        result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
            ctx, environment, area, auction_with_bid, stored, version));
        if (result < 0) RPC_RETURN_CODE(result);
        const auto& data = stored.order_detail_unstable();
        CASE_EXPECT_GT(version, 1U);
        CASE_EXPECT_TRUE(data.unchecked_confirmation().empty());
        const auto& persisted = data.order_ticket_data_mutable();
        CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION, persisted.meta().ticket_state());
        CASE_EXPECT_EQ(1U, persisted.confirmation().size());
        int confirmations = 0;
        for (const auto& event : data.event_logs()) {
          if (!event.has_confirmation()) continue;
          ++confirmations;
          const auto& confirmed = event.confirmation();
          CASE_EXPECT_EQ(persisted.auction_confirmation_key(), confirmed.confirmation().confirmation_key());
          CASE_EXPECT_EQ(bid_id, confirmed.bid_order_ticket_id());
          CASE_EXPECT_EQ(winning_price, confirmed.confirmation().total_price());
          CASE_EXPECT_EQ(1, confirmed.confirmation().trade_count());
        }
        CASE_EXPECT_EQ(1, confirmations);

        order_ticket::ptr_type unsold;
        result = RPC_AWAIT_CODE_RESULT(
            global_order_manager::me()->mutable_writeable_order_ticket(ctx, request.ticket_key(1), unsold));
        if (result < 0 || !unsold) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        if (unsold->is_writeable() && unsold->is_db_dirty()) {
          result = RPC_AWAIT_CODE_RESULT(unsold->save(ctx));
          if (result < 0) RPC_RETURN_CODE(result);
        }
        detail_table stored_unsold;
        uint64_t unsold_version = 0;
        result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
            ctx, environment, area, auction_without_bid, stored_unsold, unsold_version));
        if (result < 0) RPC_RETURN_CODE(result);
        const auto& expired = stored_unsold.order_detail_unstable();
        CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_EXPIRATION,
                       expired.order_ticket_data_mutable().meta().ticket_state());
        CASE_EXPECT_TRUE(expired.order_ticket_data_mutable().confirmation().empty());
        CASE_EXPECT_TRUE(expired.unchecked_confirmation().empty());
        int expiration_events = 0;
        for (const auto& event : expired.event_logs()) {
          CASE_EXPECT_FALSE(event.has_confirmation());
          if (event.has_state() && event.state().state() == atfw::trade::EN_TRADE_ORDER_TICKET_STATE_EXPIRATION) {
            CASE_EXPECT_EQ(0, event.state().bid_order_ticket_id());
            ++expiration_events;
          }
        }
        CASE_EXPECT_EQ(1, expiration_events);

        std::vector<rpc::db::async_jobs::table_user_async_jobs_list_message> jobs;
        result = RPC_AWAIT_CODE_RESULT(
            rpc::async_jobs::get_jobs(ctx, PROJECT_NAMESPACE_ID::EN_PAJT_NORMAL, bidder_id, 1, jobs));
        CASE_EXPECT_EQ(0, result);
        CASE_EXPECT_EQ(1U, jobs.size());
        if (jobs.size() == 1 && jobs.front().message) {
          const auto& job = **jobs.front().message;
          CASE_EXPECT_EQ(bidder_id, job.user_id());
          CASE_EXPECT_EQ(1U, job.zone_id());
          const auto& update = job.job_data().trade_order().data();
          CASE_EXPECT_EQ(auction_with_bid, update.ticket_key().trade_order_ticket_id());
          CASE_EXPECT_EQ(kAuctionMarket, update.ticket_martet_id());
          CASE_EXPECT_TRUE(update.has_snapshot());
          const auto& snapshot = update.snapshot();
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION, snapshot.meta().ticket_state());
          CASE_EXPECT_EQ(bid_id, snapshot.meta().auction_order().bid_order_meta().bid_trade_order_ticket_id());
          CASE_EXPECT_EQ(1U, snapshot.confirmation().count(persisted.auction_confirmation_key()));
        }
        jobs.clear();
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND,
                       RPC_AWAIT_CODE_RESULT(rpc::async_jobs::get_jobs(ctx, PROJECT_NAMESPACE_ID::EN_PAJT_NORMAL,
                                                                       kOrderPublisher, 1, jobs)));
        CASE_EXPECT_TRUE(jobs.empty());
        if (duplicate_confirmation_wal) {
          using operation = atfw::testing::mock_db::op_type;
          const auto& wal = data.event_logs();
          const auto confirmation =
              std::find_if(wal.begin(), wal.end(), [](const auto& event) { return event.has_confirmation(); });
          if (confirmation == wal.end()) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
          auto record = rpc::make_shared_message<detail_table>(ctx);
          *record = stored;
          *record->mutable_order_detail_unstable()->add_event_logs() = *confirmation;
          result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::partly_save_mutable_data(
              ctx, environment, area, auction_with_bid, record, version));
          if (result < 0) RPC_RETURN_CODE(result);
          const auto duplicated_version = version;
          const auto snapshot_writes = runtime.db().calls("async_jobs", operation::kl_add_index);
          const auto confirmation_id = persisted.auction_confirmation_key();
          winner.reset();
          unsold.reset();
          request.mutable_ticket_key()->RemoveLast();
          for (int reload = 0; reload < 2; ++reload) {
            trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
            result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(
                ctx, area, kOrderSlot, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder));
            if (result < 0) RPC_RETURN_CODE(result);
            atfw::trade::SSTradeOrderGetOrderRsp recovered;
            result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, request, recovered));
            if (result < 0) RPC_RETURN_CODE(result);
            CASE_EXPECT_EQ(1, recovered.order_detail_size());
            if (recovered.order_detail_size() == 1) {
              const auto& ticket = recovered.order_detail(0);
              CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION, ticket.meta().ticket_state());
              CASE_EXPECT_EQ(1U, ticket.confirmation().size());
              const auto found = ticket.confirmation().find(confirmation_id);
              CASE_EXPECT_TRUE(found != ticket.confirmation().end());
              if (found != ticket.confirmation().end()) {
                CASE_EXPECT_EQ(winning_price, found->second.total_price());
                CASE_EXPECT_EQ(1, found->second.trade_count());
              }
            }
          }
          result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
              ctx, environment, area, auction_with_bid, stored, version));
          if (result < 0) RPC_RETURN_CODE(result);
          CASE_EXPECT_EQ(duplicated_version, version);
          CASE_EXPECT_EQ(snapshot_writes, runtime.db().calls("async_jobs", operation::kl_add_index));
        }
        RPC_RETURN_CODE(0);
      });
}
}  // namespace

CASE_TEST(trade_order, recovered_auction_settles_once_at_expiration) { run_recovered_auction_expiration(false); }

CASE_TEST(trade_order, duplicate_confirmation_wal_does_not_resettle_reloaded_auction) {
  run_recovered_auction_expiration(true);
}

namespace {
static void run_auction_confirmation_retry_case(int32_t area, bool move_out_during_retry) {
  rpc::db::uuid::reset_global_unique_id_pools_for_test();
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder,
      [area, move_out_during_retry](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        constexpr int64_t order_id = 2701;
        constexpr int64_t open_order_id = 2702;
        constexpr int64_t buyout_price = 150;
        constexpr int64_t winning_bid_id = 3701;
        constexpr uint64_t winner_id = 13002;
        const auto server = logic_config::me()->get_local_server_id();
        const auto environment = logic_config::me()->get_deployment_environment_name();
        runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_user_async_jobs>();
        auto meta = make_order_meta(ctx, area, order_id);
        meta.mutable_trade_product_key()->set_trade_market_id(kAuctionMarket);
        meta.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
        auto* auction = meta.mutable_auction_order()->mutable_auction_order_meta();
        auction->set_auction_trade_order_ticket_id(order_id);
        auction->mutable_user_key()->set_zone_id(1);
        auction->mutable_user_key()->set_user_id(kOrderPublisher);
        auction->set_origin_price(100);
        auction->set_fixed_price(buyout_price);
        auction->set_current_price(buyout_price);
        auto* bid = meta.mutable_auction_order()->mutable_bid_order_meta();
        bid->set_bid_trade_order_ticket_id(winning_bid_id);
        bid->set_price(buyout_price);
        bid->mutable_user_key()->set_zone_id(1);
        bid->mutable_user_key()->set_user_id(winner_id);
        auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, meta, kOrderProduct, 1));
        if (result < 0) RPC_RETURN_CODE(result);

        auto open_order = meta;
        open_order.set_trade_order_ticket_id(open_order_id);
        open_order.mutable_auction_order()->clear_bid_order_meta();
        auto* open_auction = open_order.mutable_auction_order()->mutable_auction_order_meta();
        open_auction->set_auction_trade_order_ticket_id(open_order_id);
        open_auction->set_current_price(open_auction->origin_price());
        result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, open_order, kOrderProduct, 1));
        if (result < 0) RPC_RETURN_CODE(result);

        auto allocator = runtime.db().mock_table("uuid_allocator");
        int allocation_attempts = 0;
        allocator.on(atfw::testing::mock_db::op_type::kv_inc_field, [&](atfw::testing::db_table_context& call) {
          ++allocation_attempts;
          call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
          return true;
        });
        atfw::trade::SSTradeOrderGetOrderReq request;
        *request.add_ticket_key() = order_key(meta);
        atfw::trade::SSTradeOrderGetOrderRsp response;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, request, response));
        CASE_EXPECT_EQ(0, result);
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(1, response.order_detail_size());
        if (response.order_detail_size() != 1) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING,
                       response.order_detail(0).meta().ticket_state());
        CASE_EXPECT_EQ(0, response.order_detail(0).auction_confirmation_key());
        CASE_EXPECT_TRUE(response.order_detail(0).confirmation().empty());

        order_ticket::ptr_type ticket;
        result = RPC_AWAIT_CODE_RESULT(
            global_order_manager::me()->mutable_writeable_order_ticket(ctx, request.ticket_key(0), ticket));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_TRUE(ticket && ticket->is_writeable());
        if (!ticket) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);

        detail_table stored;
        uint64_t version = 0;
        result = RPC_AWAIT_CODE_RESULT(
            rpc::db::table_trade_order_ticket_detail::get_all(ctx, environment, area, order_id, stored, version));
        if (result < 0) RPC_RETURN_CODE(result);
        const auto& pending = stored.order_detail_unstable().order_ticket_data_mutable();
        CASE_EXPECT_EQ(1U, version);
        CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING, pending.meta().ticket_state());
        CASE_EXPECT_EQ(0, pending.auction_confirmation_key());
        CASE_EXPECT_TRUE(pending.confirmation().empty());
        CASE_EXPECT_GT(allocation_attempts, 0);

        constexpr uint64_t later_bidder = 13003;
        atfw::trade::SSTradeOrderPublishBidOrderReq later_bid;
        *later_bid.mutable_ticket_key() = request.ticket_key(0);
        *later_bid.mutable_bid_data() = *bid;
        later_bid.mutable_bid_data()->set_bid_trade_order_ticket_id(3702);
        later_bid.mutable_bid_data()->mutable_user_key()->set_user_id(later_bidder);
        later_bid.mutable_bid_data()->set_price(buyout_price + 10);
        atfw::trade::SSTradeOrderPublishBidOrderRsp bid_response;
        result = RPC_AWAIT_CODE_RESULT(
            rpc::trade_order::publish_bid_order(ctx, server, 1, later_bidder, later_bid, bid_response));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_ALREADY_FINISHED, bid_response.result_code());
        CASE_EXPECT_EQ(winning_bid_id,
                       bid_response.meta().auction_order().bid_order_meta().bid_trade_order_ticket_id());

        atfw::trade::SSTradeOrderCancelOrderReq cancel;
        *cancel.mutable_ticket_key() = request.ticket_key(0);
        atfw::trade::SSTradeOrderCancelOrderRsp cancel_response;
        result = RPC_AWAIT_CODE_RESULT(
            rpc::trade_order::cancel_order(ctx, server, 1, kOrderPublisher, cancel, cancel_response));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_ALREADY_FINISHED, cancel_response.result_code());

        const auto settlement_attempts = allocation_attempts;
        *cancel.mutable_ticket_key() = order_key(open_order);
        cancel_response.Clear();
        result = RPC_AWAIT_CODE_RESULT(
            rpc::trade_order::cancel_order(ctx, server, 1, kOrderPublisher, cancel, cancel_response));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(0, cancel_response.result_code());
        CASE_EXPECT_GT(allocation_attempts, settlement_attempts);

        atfw::trade::SSTradeOrderGetOrderReq cancelled_request;
        *cancelled_request.add_ticket_key() = cancel.ticket_key();
        response.Clear();
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, cancelled_request, response));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(1, response.order_detail_size());
        if (response.order_detail_size() == 1) {
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL,
                         response.order_detail(0).meta().ticket_state());
        }

        const auto retry_time = ticket->get_stored_slot_timer().first;
        const auto now = std::chrono::system_clock::to_time_t(ctx.logical_now());
        CASE_EXPECT_GT(retry_time, now);
        CASE_EXPECT_LT(retry_time, meta.valid_end_timestamp().seconds());
        if (retry_time <= now || retry_time >= meta.valid_end_timestamp().seconds()) {
          RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT);
        }
        allocator.reset();
        order_detail_read_gate pending_allocation;
        rpc::unit_test::mock_rule_handle late_allocation;
        if (move_out_during_retry) {
          late_allocation = rpc::db::uuid_allocator::mock::inc_field_auto_inc_id(
              [&](rpc::context& allocation_ctx, const PROJECT_NAMESPACE_ID::table_uuid_allocator& allocation,
                  uint64_t& value, rpc::unit_test::db_mock_meta&) -> rpc::result_code_type {
                CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_GLOBAL_UUID_MAT_TRADE_ORDER, allocation.major_type());
                const auto status = RPC_AWAIT_CODE_RESULT(pending_allocation.hold(allocation_ctx));
                if (status < 0) RPC_RETURN_CODE(status);
                value = 1;
                RPC_RETURN_CODE(0);
              });
          CASE_EXPECT_TRUE(!!late_allocation);
        }
        using clock = atfw::util::time::time_utility;
        const auto offset = clock::get_global_now_offset();
        auto restore_time = gsl::finally([offset] { clock::set_global_now_offset(offset); });
        clock::set_global_now_offset(offset + std::chrono::seconds{retry_time - now});
        trade_order_slot_recovery_test::run_due_order_timers(ctx, request.ticket_key(0));

        if (move_out_during_retry) {
          CASE_EXPECT_TRUE(pending_allocation.entered());
          if (!pending_allocation.entered()) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
          trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
          const auto resumed = pending_allocation.release();
          CASE_EXPECT_EQ(0, resumed);
          if (resumed < 0) RPC_RETURN_CODE(resumed);
          late_allocation.reset();
          atfw::trade::DTradeOrderTicketDetail detached;
          CASE_EXPECT_EQ(0, ticket->dump_snapshot(ctx, detached));
          CASE_EXPECT_EQ(0, detached.auction_confirmation_key());
          CASE_EXPECT_TRUE(detached.confirmation().empty());
          const auto retired = atfw::util::memory::weak_rc_ptr<order_ticket>{ticket};
          ticket.reset();
          trade_order_slot_recovery_test::flush_slot_transfers(ctx);
          CASE_EXPECT_TRUE(retired.expired());

          stored.Clear();
          result = RPC_AWAIT_CODE_RESULT(
              rpc::db::table_trade_order_ticket_detail::get_all(ctx, environment, area, order_id, stored, version));
          if (result < 0) RPC_RETURN_CODE(result);
          CASE_EXPECT_EQ(1U, version);
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING,
                         stored.order_detail_unstable().order_ticket_data_mutable().meta().ticket_state());
          result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(
              ctx, area, kOrderSlot, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder));
          if (result < 0) RPC_RETURN_CODE(result);
          result = RPC_AWAIT_CODE_RESULT(
              global_order_manager::me()->mutable_writeable_order_ticket(ctx, request.ticket_key(0), ticket));
          if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        }

        response.Clear();
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, request, response));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(1, response.order_detail_size());

        if (ticket->is_writeable() && ticket->is_db_dirty()) {
          result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
          if (result < 0) RPC_RETURN_CODE(result);
        }
        stored.Clear();
        result = RPC_AWAIT_CODE_RESULT(
            rpc::db::table_trade_order_ticket_detail::get_all(ctx, environment, area, order_id, stored, version));
        if (result < 0) RPC_RETURN_CODE(result);
        const auto& data = stored.order_detail_unstable();
        const auto& persisted = data.order_ticket_data_mutable();
        const auto confirmation_key = persisted.auction_confirmation_key();
        CASE_EXPECT_GT(version, 1U);
        CASE_EXPECT_GT(confirmation_key, 0);
        CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION, persisted.meta().ticket_state());
        CASE_EXPECT_EQ(1U, persisted.confirmation().size());
        CASE_EXPECT_EQ(1U, persisted.confirmation().count(confirmation_key));
        int confirmation_events = 0;
        for (const auto& event : data.event_logs()) {
          if (!event.has_confirmation()) continue;
          ++confirmation_events;
          CASE_EXPECT_EQ(winning_bid_id, event.confirmation().bid_order_ticket_id());
          CASE_EXPECT_EQ(confirmation_key, event.confirmation().confirmation().confirmation_key());
          CASE_EXPECT_EQ(buyout_price, event.confirmation().confirmation().total_price());
        }
        CASE_EXPECT_EQ(1, confirmation_events);
        RPC_RETURN_CODE(0);
      });
}
}  // namespace

CASE_TEST(trade_order, auction_waits_for_confirmation_key_after_allocator_timeout) {
  run_auction_confirmation_retry_case(29, false);
}

CASE_TEST(trade_order, auction_confirmation_retry_ignores_allocator_reply_after_slot_move_out) {
  run_auction_confirmation_retry_case(65, true);
}

CASE_TEST(trade_order, auction_heartbeat_recovers_compacted_wal_after_reload) {
  constexpr int32_t area = 45;
  constexpr int64_t order_id = 4401;
  constexpr auto order_type = atfw::trade::DTradeOrderTicketMeta::kAuctionOrder;
  atfw::testing::runtime runtime;
  if (!start_order_runtime(runtime)) return;
  atfw::trade::trade_order_ticket_key key;
  std::vector<int64_t> bid_events;
  int64_t last_bid = 0;
  auto cleanup = gsl::finally([&] {
    auto ctx = rpc::context::create_without_task();
    trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
    CASE_EXPECT_EQ(0, runtime.stop());
  });
  const auto market =
      load_order_market(runtime, kAuctionMarket, PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_AUCTION);
  CASE_EXPECT_GE(market, 0);
  if (market < 0) return;
  runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_uuid_allocator>();
  atfw::testing::mock_node lobby;
  lobby.set_id(0x130067).set_name("compacted-wal-heartbeat-lobby").set_type_name("lobbysvr").set_zone_id(1);
  auto sender = runtime.discovery().add_node(lobby);
  CASE_EXPECT_TRUE(!!sender);
  if (!sender) return;

  auto setup = runtime.run_task(
      "save_compacted_auction_wal", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        auto result =
            RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, order_type));
        if (result < 0) RPC_RETURN_CODE(result);
        auto meta = make_order_meta(ctx, area, order_id);
        meta.mutable_trade_product_key()->set_trade_market_id(kAuctionMarket);
        auto* auction = meta.mutable_auction_order()->mutable_auction_order_meta();
        auction->set_auction_trade_order_ticket_id(order_id);
        auction->mutable_user_key()->set_zone_id(1);
        auction->mutable_user_key()->set_user_id(kOrderPublisher);
        auction->set_origin_price(100);
        auction->set_current_price(100);
        key = order_key(meta);
        result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, meta, kOrderProduct, 1));
        if (result < 0) RPC_RETURN_CODE(result);
        const auto server = logic_config::me()->get_local_server_id();
        atfw::trade::SSTradeOrderPublishAuctionOrderReq publish;
        *publish.mutable_order() = meta;
        atfw::trade::SSTradeOrderPublishAuctionOrderRsp published;
        result = RPC_AWAIT_CODE_RESULT(
            rpc::trade_order::publish_auction_order(ctx, server, 1, kOrderPublisher, publish, published));
        if (result < 0 || published.result_code() < 0) RPC_RETURN_CODE(result < 0 ? result : published.result_code());

        order_ticket::ptr_type ticket;
        result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
        if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        const auto log_limit = ticket->get_wal_publisher().get_configure().max_log_size;
        last_bid = auction->origin_price();
        for (size_t i = 0; i < log_limit + 2; ++i) {
          const auto bidder = kOrderPublisher + 1 + i % 2;
          last_bid += last_bid / 10 + 1;
          atfw::trade::SSTradeOrderPublishBidOrderReq request;
          *request.mutable_ticket_key() = key;
          auto* bid = request.mutable_bid_data();
          bid->mutable_user_key()->set_zone_id(1);
          bid->mutable_user_key()->set_user_id(bidder);
          bid->set_bid_trade_order_ticket_id(5000 + static_cast<int64_t>(i));
          bid->set_price(last_bid);
          atfw::trade::SSTradeOrderPublishBidOrderRsp reply;
          result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::publish_bid_order(ctx, server, 1, bidder, request, reply));
          if (result < 0 || reply.result_code() < 0) RPC_RETURN_CODE(result < 0 ? result : reply.result_code());
          bid_events.push_back(ticket->get_last_event_id());
        }
        result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
        if (result < 0) RPC_RETURN_CODE(result);
        ticket.reset();
        trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
        RPC_RETURN_CODE(
            RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, order_type)));
      });
  const auto saved = runtime.wait(setup, std::chrono::seconds{5});
  CASE_EXPECT_TRUE(saved.task_exited);
  CASE_EXPECT_EQ(0, saved.result_code);
  CASE_EXPECT_GT(bid_events.size(), 2U);
  if (!saved.task_exited || saved.result_code < 0 || bid_events.size() <= 2) return;

  atfw::trade::SSTradeUpdateOrderHeartbeatReq heartbeat;
  *heartbeat.add_heartbeat_data()->mutable_ticket_key() = key;
  atfw::trade::SSTradeUpdateOrderHeartbeatRsp reply;
  std::vector<PROJECT_NAMESPACE_ID::SSTradeOrderTicketEventSync> pushes;
  auto acknowledge = [&](int64_t event_id) {
    heartbeat.mutable_heartbeat_data(0)->set_event_id(event_id);
    CASE_EXPECT_TRUE(send_heartbeat(runtime, sender, kOrderPublisher, heartbeat, reply, pushes));
    CASE_EXPECT_EQ(0, reply.result_code());
    CASE_EXPECT_TRUE(reply.not_found_ticket_key().empty());
    CASE_EXPECT_TRUE(reply.event_id_error_ticket_key().empty());
  };
  acknowledge(bid_events.front());
  CASE_EXPECT_EQ(1U, pushes.size());
  if (pushes.size() == 1) {
    const auto& data = pushes[0].data();
    CASE_EXPECT_TRUE(data.has_snapshot());
    CASE_EXPECT_TRUE(data.event_data().empty());
    CASE_EXPECT_EQ(order_id, data.snapshot().meta().trade_order_ticket_id());
    CASE_EXPECT_EQ(last_bid, data.snapshot().meta().auction_order().bid_order_meta().price());
  }
  acknowledge(bid_events[1]);
  CASE_EXPECT_EQ(1U, pushes.size());
  if (pushes.size() == 1) {
    const auto& data = pushes[0].data();
    CASE_EXPECT_FALSE(data.has_snapshot());
    CASE_EXPECT_EQ(bid_events.size() - 2, static_cast<size_t>(data.event_data_size()));
    for (int i = 0; i < data.event_data_size() && static_cast<size_t>(i) < bid_events.size() - 2; ++i) {
      const auto& entry = data.event_data(i);
      CASE_EXPECT_EQ(bid_events[static_cast<size_t>(i) + 2], entry.event_id());
      CASE_EXPECT_TRUE(entry.has_auction());
    }
  }
  acknowledge(bid_events.back());
  CASE_EXPECT_TRUE(pushes.empty());

  atfw::testing::mock_node previous_bidder_node;
  previous_bidder_node.set_id(0x130068).set_name("replaced-bidder-lobby").set_type_name("lobbysvr").set_zone_id(1);
  const auto previous_bidder_lobby = runtime.discovery().add_node(previous_bidder_node);
  CASE_EXPECT_TRUE(!!previous_bidder_lobby);
  if (!previous_bidder_lobby) return;
  const auto previous_bidder = kOrderPublisher + 1 + (bid_events.size() - 2) % 2;
  heartbeat.mutable_heartbeat_data(0)->set_event_id(bid_events[bid_events.size() - 2]);
  CASE_EXPECT_TRUE(send_heartbeat(runtime, previous_bidder_lobby, previous_bidder, heartbeat, reply, pushes));
  CASE_EXPECT_EQ(0, reply.result_code());
  CASE_EXPECT_EQ(1U, pushes.size());
  if (pushes.size() == 1) {
    CASE_EXPECT_EQ(1, pushes.front().user_keys_size());
    if (pushes.front().user_keys_size() == 1) CASE_EXPECT_EQ(previous_bidder, pushes.front().user_keys(0).user_id());
    const auto& data = pushes.front().data();
    CASE_EXPECT_EQ(order_id, data.ticket_key().trade_order_ticket_id());
    CASE_EXPECT_FALSE(data.has_snapshot());
    CASE_EXPECT_EQ(1, data.event_data_size());
    if (data.event_data_size() == 1) CASE_EXPECT_EQ(bid_events.back(), data.event_data(0).event_id());
  }

  const auto before_cancel = runtime.transport().outbound_count();
  auto cancel_task =
      runtime.run_task("cancel_auction_after_one_time_heartbeat", std::chrono::seconds{3},
                       [&](rpc::context& ctx) -> rpc::result_code_type {
                         atfw::trade::SSTradeOrderCancelOrderReq cancel;
                         *cancel.mutable_ticket_key() = key;
                         atfw::trade::SSTradeOrderCancelOrderRsp cancelled;
                         const auto result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::cancel_order(
                             ctx, logic_config::me()->get_local_server_id(), 1, kOrderPublisher, cancel, cancelled));
                         RPC_RETURN_CODE(result < 0 ? result : cancelled.result_code());
                       });
  const auto cancelled = runtime.wait(cancel_task, std::chrono::seconds{5});
  CASE_EXPECT_TRUE(cancelled.task_exited);
  CASE_EXPECT_EQ(0, cancelled.result_code);
  using notification_type = PROJECT_NAMESPACE_ID::SSTradeOrderTicketEventSync;
  const auto event_rpc = rpc::lobby::packer::get_full_name_of_trade_order_ticket_event_sync();
  CASE_EXPECT_TRUE(outbound_streams<notification_type>(runtime.transport(), before_cancel,
                                                       previous_bidder_lobby->get_discovery_info().id(), event_rpc)
                       .empty());
  const auto owner_pushes = outbound_streams<notification_type>(runtime.transport(), before_cancel,
                                                                sender->get_discovery_info().id(), event_rpc);
  CASE_EXPECT_EQ(1U, owner_pushes.size());
  if (owner_pushes.size() == 1) {
    const auto& data = owner_pushes.front().data();
    CASE_EXPECT_EQ(order_id, data.ticket_key().trade_order_ticket_id());
    CASE_EXPECT_EQ(1, data.event_data_size());
    if (data.event_data_size() == 1) {
      CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL, data.event_data(0).state().state());
    }
  }
}

namespace {
enum class lobby_change_delivery { kNormal, kSendError, kSubscriptionExpires };

void run_lobby_change_wal_delivery(lobby_change_delivery delivery) {
  constexpr int32_t area = 35;
  constexpr int64_t order_id = 3401;
  constexpr uint64_t first_lobby_id = 0x130058;
  constexpr uint64_t second_lobby_id = 0x130059;
  constexpr auto order_type = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  const bool fail_push = delivery == lobby_change_delivery::kSendError;
  const bool expire_subscription = delivery == lobby_change_delivery::kSubscriptionExpires;
  atfw::testing::runtime runtime;
  if (!start_order_runtime(runtime)) return;
  auto cleanup = gsl::finally([&] {
    auto ctx = rpc::context::create_without_task();
    trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
    CASE_EXPECT_EQ(0, runtime.stop());
  });
  auto add_lobby = [&](uint64_t id, const char* name) {
    atfw::testing::mock_node lobby;
    lobby.set_id(id).set_name(name).set_type_name("lobbysvr").set_zone_id(1);
    return runtime.discovery().add_node(lobby);
  };
  auto first_lobby = add_lobby(first_lobby_id, "previous-owner-lobby");
  auto second_lobby = add_lobby(second_lobby_id, "current-owner-lobby");
  CASE_EXPECT_TRUE(first_lobby && second_lobby);
  if (!first_lobby || !second_lobby) return;

  using clock = atfw::util::time::time_utility;
  const auto offset = clock::get_global_now_offset();
  auto restore_clock = gsl::finally([offset] { clock::set_global_now_offset(offset); });
  atfw::trade::SSTradeUpdateOrderHeartbeatReq heartbeat;
  auto setup = runtime.run_task(
      "publish_order_for_lobby_change", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        auto result =
            RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, order_type));
        if (result < 0) RPC_RETURN_CODE(result);
        auto sale = make_sale(ctx, area, order_id, 119);
        if (expire_subscription) {
          sale.mutable_valid_end_timestamp()->set_seconds(
              std::chrono::system_clock::to_time_t(ctx.logical_now() + std::chrono::hours{2}));
        }
        result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
        if (result < 0) RPC_RETURN_CODE(result);
        auto* data = heartbeat.add_heartbeat_data();
        *data->mutable_ticket_key() = order_key(sale);
        order_ticket::ptr_type ticket;
        result = RPC_AWAIT_CODE_RESULT(
            global_order_manager::me()->mutable_readable_order_ticket(ctx, data->ticket_key(), ticket));
        if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        data->set_event_id(ticket->get_last_event_id());
        RPC_RETURN_CODE(0);
      });
  const auto setup_result = runtime.wait(setup, std::chrono::seconds{5});
  CASE_EXPECT_TRUE(setup_result.task_exited);
  CASE_EXPECT_EQ(0, setup_result.result_code);
  if (!setup_result.task_exited || setup_result.result_code < 0) return;

  using notification_type = PROJECT_NAMESPACE_ID::SSTradeOrderTicketEventSync;
  atfw::trade::SSTradeUpdateOrderHeartbeatRsp response;
  std::vector<notification_type> pushes;
  for (const auto& lobby : {first_lobby, second_lobby, second_lobby}) {
    CASE_EXPECT_TRUE(send_heartbeat(runtime, lobby, kOrderPublisher, heartbeat, response, pushes));
    CASE_EXPECT_EQ(0, response.result_code());
    CASE_EXPECT_TRUE(response.not_found_ticket_key().empty());
    CASE_EXPECT_TRUE(response.event_id_error_ticket_key().empty());
    CASE_EXPECT_TRUE(pushes.empty());
  }

  auto& transport = runtime.transport();
  const auto begin = transport.outbound_count();
  constexpr int32_t send_error = atfw::atapp::EN_ATAPP_ERR_SEND_FAILED;
  atfw::testing::transport_rule_handle failure;
  if (fail_push) {
    atfw::testing::transport_send_behavior behavior;
    behavior.immediate_error = send_error;
    failure = transport.add_rule(second_lobby_id, static_cast<int32_t>(atfw::component::message_type::kInServerMessage),
                                 behavior);
  }
  auto cancel_task = runtime.run_task(
      "cancel_order_after_lobby_change", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        atfw::trade::SSTradeOrderCancelOrderReq cancel;
        atfw::trade::SSTradeOrderCancelOrderRsp cancelled;
        *cancel.mutable_ticket_key() = heartbeat.heartbeat_data(0).ticket_key();
        if (expire_subscription) {
          order_ticket::ptr_type ticket;
          const auto result = RPC_AWAIT_CODE_RESULT(
              global_order_manager::me()->mutable_writeable_order_ticket(ctx, cancel.ticket_key(), ticket));
          if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
          atfw::trade::table_trade_order_ticket_detail_mutable_blob_data before;
          CASE_EXPECT_EQ(0, ticket->dump_mutable(ctx, before));
          CASE_EXPECT_EQ(1, before.subscriber_size());
          if (before.subscriber_size() == 1) CASE_EXPECT_EQ(second_lobby_id, before.subscriber(0).server_instance_id());
          const auto idle = ticket->get_wal_publisher().get_configure().subscriber_timeout + std::chrono::seconds{2};
          CASE_EXPECT_TRUE(protobuf_to_system_clock(ticket->get_meta().valid_end_timestamp()) >
                           ctx.logical_now() + idle);
          clock::set_global_now_offset(offset + idle);
          ticket->refresh_feature_limit(ctx);
          atfw::trade::table_trade_order_ticket_detail_mutable_blob_data after;
          CASE_EXPECT_EQ(0, ticket->dump_mutable(ctx, after));
          CASE_EXPECT_TRUE(after.subscriber().empty());
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING, ticket->get_state());
        }
        const auto result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::cancel_order(
            ctx, logic_config::me()->get_local_server_id(), 1, kOrderPublisher, cancel, cancelled));
        RPC_RETURN_CODE(result < 0 ? result : cancelled.result_code());
      });
  const auto cancelled = runtime.wait(cancel_task, std::chrono::seconds{5});
  CASE_EXPECT_TRUE(cancelled.task_exited);
  CASE_EXPECT_EQ(0, cancelled.result_code);
  failure.reset();

  const auto event_rpc = rpc::lobby::packer::get_full_name_of_trade_order_ticket_event_sync();
  CASE_EXPECT_TRUE(outbound_streams<notification_type>(transport, begin, first_lobby_id, event_rpc).empty());
  const auto attempted = outbound_streams<notification_type>(transport, begin, second_lobby_id, event_rpc);
  const auto expected_attempts = expire_subscription ? 0U : 1U;
  CASE_EXPECT_EQ(expected_attempts, attempted.size());
  if (attempted.size() != expected_attempts) return;
  for (size_t i = begin; i < transport.outbound_count(); ++i) {
    const auto* record = transport.outbound_at(i);
    if (record != nullptr && record->target_node_id == second_lobby_id) {
      CASE_EXPECT_EQ(fail_push ? send_error : 0, record->immediate_error);
    }
  }

  const auto expect_cancellation = [&](const notification_type& push) {
    CASE_EXPECT_EQ(1, push.user_keys_size());
    if (push.user_keys_size() == 1) CASE_EXPECT_EQ(kOrderPublisher, push.user_keys(0).user_id());
    CASE_EXPECT_EQ(order_id, push.data().ticket_key().trade_order_ticket_id());
    CASE_EXPECT_FALSE(push.data().has_snapshot());
    CASE_EXPECT_EQ(1, push.data().event_data_size());
    if (push.data().event_data_size() != 1) return int64_t{0};
    const auto& event = push.data().event_data(0);
    CASE_EXPECT_GT(event.event_id(), heartbeat.heartbeat_data(0).event_id());
    CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL, event.state().state());
    return event.event_id();
  };
  const auto first_event_id = attempted.empty() ? int64_t{0} : expect_cancellation(attempted.front());
  if (delivery == lobby_change_delivery::kNormal) return;

  CASE_EXPECT_TRUE(send_heartbeat(runtime, second_lobby, kOrderPublisher, heartbeat, response, pushes));
  CASE_EXPECT_EQ(0, response.result_code());
  CASE_EXPECT_TRUE(response.not_found_ticket_key().empty());
  CASE_EXPECT_TRUE(response.event_id_error_ticket_key().empty());
  CASE_EXPECT_EQ(1U, pushes.size());
  if (pushes.size() != 1) return;
  const auto event_id = expect_cancellation(pushes.front());
  if (fail_push) {
    CASE_EXPECT_EQ(first_event_id, event_id);
    if (first_event_id != 0 && event_id != 0)
      CASE_EXPECT_EQ(attempted.front().data().event_data(0).SerializeAsString(),
                     pushes.front().data().event_data(0).SerializeAsString());
  }
  if (event_id == 0) return;

  heartbeat.mutable_heartbeat_data(0)->set_event_id(event_id);
  CASE_EXPECT_TRUE(send_heartbeat(runtime, second_lobby, kOrderPublisher, heartbeat, response, pushes));
  CASE_EXPECT_EQ(0, response.result_code());
  CASE_EXPECT_TRUE(response.not_found_ticket_key().empty());
  CASE_EXPECT_TRUE(response.event_id_error_ticket_key().empty());
  CASE_EXPECT_TRUE(pushes.empty());
}
}  // namespace

CASE_TEST(trade_order, owner_heartbeat_moves_future_wal_to_new_lobby) {
  run_lobby_change_wal_delivery(lobby_change_delivery::kNormal);
}

CASE_TEST(trade_order, owner_heartbeat_replays_cancel_after_live_wal_send_fails) {
  run_lobby_change_wal_delivery(lobby_change_delivery::kSendError);
}

CASE_TEST(trade_order, owner_heartbeat_recovers_cancel_after_subscription_expires) {
  run_lobby_change_wal_delivery(lobby_change_delivery::kSubscriptionExpires);
}

CASE_TEST(trade_order, observer_heartbeat_does_not_subscribe_to_cancellation) {
  constexpr int32_t area = 105;
  constexpr int64_t order_id = 10501;
  constexpr uint64_t lobby_id = 0x130105;
  constexpr uint64_t observer_id = 13105;
  atfw::testing::runtime runtime;
  if (!start_order_runtime(runtime)) {
    return;
  }
  auto cleanup = gsl::finally([&] {
    auto ctx = rpc::context::create_without_task();
    trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
    CASE_EXPECT_EQ(0, runtime.stop());
  });
  atfw::testing::mock_node lobby;
  lobby.set_id(lobby_id).set_name("order-observer-lobby").set_type_name("lobbysvr").set_zone_id(1);
  const auto sender = runtime.discovery().add_node(lobby);
  CASE_EXPECT_TRUE(!!sender);
  if (!sender) {
    return;
  }

  atfw::trade::SSTradeUpdateOrderHeartbeatReq heartbeat;
  auto prepare = runtime.run_task(
      "publish_order_for_observer", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        auto result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(
            ctx, area, kOrderSlot, atfw::trade::DTradeOrderTicketMeta::kSalesOrder));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        const auto sale = make_sale(ctx, area, order_id, 119);
        result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        atfw::trade::SSTradeOrderGetOrderReq get;
        *get.add_ticket_key() = order_key(sale);
        atfw::trade::SSTradeOrderGetOrderRsp details;
        result = RPC_AWAIT_CODE_RESULT(
            rpc::trade_order::get_order(ctx, logic_config::me()->get_local_server_id(), get, details));
        if (result < 0 || details.order_detail_size() != 1) {
          RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        }
        auto* data = heartbeat.add_heartbeat_data();
        *data->mutable_ticket_key() = get.ticket_key(0);
        data->set_event_id(details.order_detail(0).meta().event_id());
        RPC_RETURN_CODE(0);
      });
  const auto prepared = runtime.wait(prepare, std::chrono::seconds{5});
  CASE_EXPECT_TRUE(prepared.task_exited);
  CASE_EXPECT_EQ(0, prepared.result_code);
  if (!prepared.task_exited || prepared.result_code < 0) {
    return;
  }
  const auto publish_event_id = heartbeat.heartbeat_data(0).event_id();
  CASE_EXPECT_GT(publish_event_id, 0);
  atfw::trade::SSTradeUpdateOrderHeartbeatRsp response;
  using notification_type = PROJECT_NAMESPACE_ID::SSTradeOrderTicketEventSync;
  std::vector<notification_type> pushes;
  CASE_EXPECT_TRUE(send_heartbeat(runtime, sender, kOrderPublisher, heartbeat, response, pushes));
  CASE_EXPECT_EQ(0, response.result_code());
  CASE_EXPECT_TRUE(response.not_found_ticket_key().empty());
  CASE_EXPECT_TRUE(response.event_id_error_ticket_key().empty());
  CASE_EXPECT_TRUE(pushes.empty());

  heartbeat.mutable_heartbeat_data(0)->set_event_id(0);
  CASE_EXPECT_TRUE(send_heartbeat(runtime, sender, observer_id, heartbeat, response, pushes));
  CASE_EXPECT_EQ(0, response.result_code());
  CASE_EXPECT_TRUE(response.not_found_ticket_key().empty());
  CASE_EXPECT_TRUE(response.event_id_error_ticket_key().empty());
  CASE_EXPECT_EQ(1U, pushes.size());
  if (pushes.size() == 1) {
    const auto& snapshot = pushes.front();
    CASE_EXPECT_EQ(1, snapshot.user_keys_size());
    if (snapshot.user_keys_size() == 1) {
      CASE_EXPECT_EQ(observer_id, snapshot.user_keys(0).user_id());
    }
    CASE_EXPECT_EQ(order_id, snapshot.data().ticket_key().trade_order_ticket_id());
    CASE_EXPECT_TRUE(snapshot.data().has_snapshot());
    CASE_EXPECT_EQ(119, snapshot.data().snapshot().meta().sales_order().unit_price());
  }

  const auto begin = runtime.transport().outbound_count();
  auto cancel = runtime.run_task(
      "cancel_order_seen_by_observer", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        atfw::trade::SSTradeOrderCancelOrderReq request;
        *request.mutable_ticket_key() = heartbeat.heartbeat_data(0).ticket_key();
        atfw::trade::SSTradeOrderCancelOrderRsp reply;
        const auto result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::cancel_order(
            ctx, logic_config::me()->get_local_server_id(), 1, kOrderPublisher, request, reply));
        RPC_RETURN_CODE(result < 0 ? result : reply.result_code());
      });
  const auto cancelled = runtime.wait(cancel, std::chrono::seconds{5});
  CASE_EXPECT_TRUE(cancelled.task_exited);
  CASE_EXPECT_EQ(0, cancelled.result_code);

  const auto updates = outbound_streams<notification_type>(
      runtime.transport(), begin, lobby_id, rpc::lobby::packer::get_full_name_of_trade_order_ticket_event_sync());
  CASE_EXPECT_EQ(1U, updates.size());
  int64_t cancel_event_id = 0;
  if (updates.size() == 1) {
    const auto& update = updates.front();
    CASE_EXPECT_EQ(1, update.user_keys_size());
    if (update.user_keys_size() == 1) {
      CASE_EXPECT_EQ(kOrderPublisher, update.user_keys(0).user_id());
    }
    CASE_EXPECT_EQ(order_id, update.data().ticket_key().trade_order_ticket_id());
    CASE_EXPECT_FALSE(update.data().has_snapshot());
    CASE_EXPECT_EQ(1, update.data().event_data_size());
    if (update.data().event_data_size() == 1) {
      const auto& event = update.data().event_data(0);
      cancel_event_id = event.event_id();
      CASE_EXPECT_GT(cancel_event_id, publish_event_id);
      CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL, event.state().state());
    }
  }
  if (cancel_event_id <= publish_event_id) {
    return;
  }

  heartbeat.mutable_heartbeat_data(0)->set_event_id(publish_event_id);
  CASE_EXPECT_TRUE(send_heartbeat(runtime, sender, observer_id, heartbeat, response, pushes));
  CASE_EXPECT_EQ(0, response.result_code());
  CASE_EXPECT_TRUE(response.not_found_ticket_key().empty());
  CASE_EXPECT_TRUE(response.event_id_error_ticket_key().empty());
  CASE_EXPECT_EQ(1U, pushes.size());
  if (pushes.size() == 1) {
    const auto& replay = pushes.front();
    CASE_EXPECT_EQ(1, replay.user_keys_size());
    if (replay.user_keys_size() == 1) {
      CASE_EXPECT_EQ(observer_id, replay.user_keys(0).user_id());
    }
    CASE_EXPECT_EQ(order_id, replay.data().ticket_key().trade_order_ticket_id());
    CASE_EXPECT_FALSE(replay.data().has_snapshot());
    CASE_EXPECT_EQ(1, replay.data().event_data_size());
    if (replay.data().event_data_size() == 1) {
      const auto& event = replay.data().event_data(0);
      CASE_EXPECT_EQ(cancel_event_id, event.event_id());
      CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL, event.state().state());
    }
  }

  heartbeat.mutable_heartbeat_data(0)->set_event_id(cancel_event_id);
  CASE_EXPECT_TRUE(send_heartbeat(runtime, sender, observer_id, heartbeat, response, pushes));
  CASE_EXPECT_EQ(0, response.result_code());
  CASE_EXPECT_TRUE(response.not_found_ticket_key().empty());
  CASE_EXPECT_TRUE(response.event_id_error_ticket_key().empty());
  CASE_EXPECT_TRUE(pushes.empty());
}

CASE_TEST(trade_order, recovered_orders_notify_only_live_subscribers) {
  constexpr int32_t area = 31;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        constexpr int64_t live_order_id = 2901;
        constexpr int64_t stale_order_id = 2902;
        constexpr uint64_t live_lobby_id = 0x130056;
        constexpr uint64_t stale_lobby_id = 0x130057;
        const auto server = logic_config::me()->get_local_server_id();
        const auto environment = logic_config::me()->get_deployment_environment_name();
        const auto now = ctx.logical_now();
        atfw::trade::SSTradeOrderGetOrderReq get;
        for (const auto id : {live_order_id, stale_order_id}) {
          const bool live = id == live_order_id;
          const auto lobby_id = live ? live_lobby_id : stale_lobby_id;
          atfw::testing::mock_node lobby;
          lobby.set_id(lobby_id).set_name(live ? "resumed-lobby" : "expired-lobby").set_type_name("lobbysvr");
          lobby.set_zone_id(1);
          if (!runtime.discovery().add_node(lobby)) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);

          auto sale = make_sale(ctx, area, id, 119);
          sale.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
          auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, sale, kOrderProduct, 5));
          if (result < 0) RPC_RETURN_CODE(result);
          uint64_t version = 0;
          rpc::shared_message<detail_table> record{ctx};
          result = RPC_AWAIT_CODE_RESULT(
              rpc::db::table_trade_order_ticket_detail::get_all(ctx, environment, area, id, *record, version));
          if (result < 0) RPC_RETURN_CODE(result);
          auto* subscriber = record->mutable_order_detail_unstable()->add_subscriber();
          *subscriber->mutable_user_key() = sale.sales_order().user_key();
          subscriber->set_server_instance_id(lobby_id);
          *subscriber->mutable_last_heartbeat_time_point() =
              protobuf_from_system_clock(live ? now : now - std::chrono::hours{24});
          result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::partly_save_mutable_data(
              ctx, environment, area, id, record, version));
          if (result < 0) RPC_RETURN_CODE(result);
          *get.add_ticket_key() = order_key(sale);
        }

        const auto initial_messages = runtime.transport().outbound_count();
        atfw::trade::SSTradeOrderGetOrderRsp details;
        auto result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(2, details.order_detail_size());

        for (const auto& key : get.ticket_key()) {
          order_ticket::ptr_type ticket;
          result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
          if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
          atfw::trade::table_trade_order_ticket_detail_mutable_blob_data dump;
          CASE_EXPECT_EQ(0, ticket->dump_mutable(ctx, dump));
          const bool live = key.trade_order_ticket_id() == live_order_id;
          CASE_EXPECT_EQ(live ? 1 : 0, dump.subscriber_size());
          if (live && dump.subscriber_size() == 1) {
            CASE_EXPECT_EQ(live_lobby_id, dump.subscriber(0).server_instance_id());
            CASE_EXPECT_EQ(kOrderPublisher, dump.subscriber(0).user_key().user_id());
          }

          atfw::trade::SSTradeOrderCancelOrderReq cancel;
          *cancel.mutable_ticket_key() = key;
          atfw::trade::SSTradeOrderCancelOrderRsp cancelled;
          result =
              RPC_AWAIT_CODE_RESULT(rpc::trade_order::cancel_order(ctx, server, 1, kOrderPublisher, cancel, cancelled));
          if (result < 0) RPC_RETURN_CODE(result);
          CASE_EXPECT_EQ(0, cancelled.result_code());
          ticket->broadcast_event_logs(ctx);
        }

        using notification_type = PROJECT_NAMESPACE_ID::SSTradeOrderTicketEventSync;
        const auto event_rpc = rpc::lobby::packer::get_full_name_of_trade_order_ticket_event_sync();
        const auto live_pushes =
            outbound_streams<notification_type>(runtime.transport(), initial_messages, live_lobby_id, event_rpc);
        const auto stale_pushes =
            outbound_streams<notification_type>(runtime.transport(), initial_messages, stale_lobby_id, event_rpc);
        CASE_EXPECT_TRUE(stale_pushes.empty());
        CASE_EXPECT_EQ(1U, live_pushes.size());
        if (live_pushes.size() == 1) {
          const auto& notification = live_pushes.front();
          CASE_EXPECT_EQ(live_order_id, notification.data().ticket_key().trade_order_ticket_id());
          CASE_EXPECT_EQ(1, notification.user_keys_size());
          if (notification.user_keys_size() == 1) CASE_EXPECT_EQ(kOrderPublisher, notification.user_keys(0).user_id());
          CASE_EXPECT_FALSE(notification.data().has_snapshot());
          CASE_EXPECT_EQ(1, notification.data().event_data_size());
          if (notification.data().event_data_size() == 1) {
            CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL,
                           notification.data().event_data(0).state().state());
          }
        }
        RPC_RETURN_CODE(0);
      });
}

CASE_TEST(trade_order, repeated_unsubscribe_suppresses_only_that_orders_cancel_push) {
  constexpr int32_t area = 12;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        const auto server = logic_config::me()->get_local_server_id();
        auto destination = add_local_order_node(runtime);
        constexpr uint64_t lobby_id = 0x130052;
        atfw::testing::mock_node lobby;
        lobby.set_id(lobby_id).set_name("unsubscribe-lobby").set_type_name("lobbysvr").set_zone_id(1);
        if (!destination || !runtime.discovery().add_node(lobby)) {
          RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);
        }

        PROJECT_NAMESPACE_ID::DUserIDKey publisher;
        publisher.set_zone_id(1);
        publisher.set_user_id(kOrderPublisher);
        const auto subscribed = make_sale(ctx, area, 1101, 80);
        const auto unsubscribed = make_sale(ctx, area, 1102, 96);
        for (const auto* sale : {&subscribed, &unsubscribed}) {
          auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, *sale));
          if (result < 0) RPC_RETURN_CODE(result);
          order_ticket::ptr_type ticket;
          result = RPC_AWAIT_CODE_RESULT(
              global_order_manager::me()->mutable_readable_order_ticket(ctx, order_key(*sale), ticket));
          if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
          ticket->subscribe(ctx, lobby_id, publisher, ticket->get_last_event_id());
        }
        const auto initial_messages = runtime.transport().outbound_count();
        atfw::trade::SSTradeOrderUnsubscribeReq unsubscribe;
        *unsubscribe.add_ticket_key() = order_key(unsubscribed);
        CASE_EXPECT_EQ(0,
                       rpc::trade_order::oneway::order_unsubscribe(ctx, *destination, 1, kOrderPublisher, unsubscribe));
        CASE_EXPECT_EQ(0,
                       rpc::trade_order::oneway::order_unsubscribe(ctx, *destination, 1, kOrderPublisher, unsubscribe));

        for (const auto* sale : {&unsubscribed, &subscribed}) {
          atfw::trade::SSTradeOrderCancelOrderReq cancel;
          atfw::trade::SSTradeOrderCancelOrderRsp cancelled;
          *cancel.mutable_ticket_key() = order_key(*sale);
          CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(
                                rpc::trade_order::cancel_order(ctx, server, 1, kOrderPublisher, cancel, cancelled)));
          CASE_EXPECT_EQ(0, cancelled.result_code());
        }

        const auto event_rpc = rpc::lobby::packer::get_full_name_of_trade_order_ticket_event_sync();
        size_t pushes = 0;
        for (size_t i = initial_messages; i < runtime.transport().outbound_count(); ++i) {
          const auto* record = runtime.transport().outbound_at(i);
          if (record == nullptr || record->target_node_id != lobby_id) continue;
          atfw::SSMsg envelope;
          CASE_EXPECT_TRUE(envelope.ParseFromArray(record->payload.data(), static_cast<int>(record->payload.size())));
          if (envelope.head().rpc_stream().rpc_name() != event_rpc) continue;
          ++pushes;
          PROJECT_NAMESPACE_ID::SSTradeOrderTicketEventSync notification;
          CASE_EXPECT_TRUE(notification.ParseFromString(envelope.body_bin()));
          CASE_EXPECT_EQ(1, notification.user_keys_size());
          if (notification.user_keys_size() == 1) CASE_EXPECT_EQ(kOrderPublisher, notification.user_keys(0).user_id());
          CASE_EXPECT_EQ(1101, notification.data().ticket_key().trade_order_ticket_id());
          CASE_EXPECT_EQ(1, notification.data().event_data_size());
          if (notification.data().event_data_size() == 1) {
            CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL,
                           notification.data().event_data(0).state().state());
          }
        }
        CASE_EXPECT_EQ(1U, pushes);
        RPC_RETURN_CODE(0);
      });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization, misc-use-anonymous-namespace)
CASE_TEST(trade_order, auction_price_statistics_guard_invalid_premiums) {
  constexpr int32_t area = 84;
  run_order_case(area, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder,
                 [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
                   auto order = make_order_meta(ctx, area, 8401);
                   order.mutable_trade_product_key()->set_trade_market_id(kAuctionMarket);
                   order.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
                   auto* auction = order.mutable_auction_order()->mutable_auction_order_meta();
                   auction->set_auction_trade_order_ticket_id(order.trade_order_ticket_id());
                   auction->mutable_user_key()->set_zone_id(1);
                   auction->mutable_user_key()->set_user_id(kOrderPublisher);
                   auction->set_origin_price(100);
                   auction->set_current_price(100);
                   auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, order, kOrderProduct, 1));
                   if (result < 0) RPC_RETURN_CODE(result);
                   order_ticket::ptr_type ticket;
                   result = RPC_AWAIT_CODE_RESULT(
                       global_order_manager::me()->mutable_writeable_order_ticket(ctx, order_key(order), ticket));
                   if (result < 0) RPC_RETURN_CODE(result);
                   CASE_EXPECT_TRUE(ticket != nullptr);
                   if (ticket) trade_order_slot_recovery_test::check_auction_premium_limits(ctx, ticket);
                   RPC_RETURN_CODE(0);
                 });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization, misc-use-anonymous-namespace)
CASE_TEST(trade_order, deal_statistics_saturate_on_update_and_merge) {
  constexpr int32_t area = 13;
  run_order_case(area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
                 [&](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
                   auto result = load_order_market(runtime, kOrderMarket,
                                                   PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS);
                   if (result < 0) {
                     RPC_RETURN_CODE(result);
                   }
                   const auto sale = make_sale(ctx, area, 1203, 80);
                   result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
                   if (result < 0) {
                     RPC_RETURN_CODE(result);
                   }
                   trade_order_slot_recovery_test::check_deal_statistics_limits(ctx, sale);
                   RPC_RETURN_CODE(0);
                 });
}

namespace {
void run_price_settlement_replay(bool revisit_cycles, bool change_interval = false) {
  constexpr int32_t area = 193;
  atfw::trade::DTradeMarketProductKey product;
  product.set_area_code(area);
  product.set_trade_market_id(kOrderMarket);
  product.set_trade_product_id(kOrderProduct);
  const auto slot_id = atfw::trade_api::get_sales_slot_id(product, 0);
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [&](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        auto destination = add_local_order_node(runtime);
        if (!destination) {
          RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);
        }
        logic_server_last_common_module()->reload();
        constexpr int64_t interval = 60;
        PROJECT_NAMESPACE_ID::config::ExcelTradeStandardPrice pool;
        pool.set_id(kPricePool);
        pool.mutable_update_interval()->set_seconds(interval);
        org::xresloader::pb::xresloader_datablocks prices;
        prices.mutable_header()->set_hash_code("order-settlement-period");
        prices.add_data_block(pool.SerializeAsString());
        runtime.resource().set_file("trade_standard_price.bytes", prices.SerializeAsString());
        auto result = load_order_market(runtime, kOrderMarket,
                                        PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS, "-settlement");
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        configure_standard_price_retention(runtime);
        using clock = atfw::util::time::time_utility;
        const auto offset = clock::get_global_now_offset();
        const int64_t now = clock::get_now();
        const int64_t start = tradesvr_order_get_service_cfg().global_standard_price_calculate_cycle_start_time_point();
        // 第一笔成交落在奇数分钟，周期改为两分钟后，旧起点不再对齐。
        const int64_t cycle = start + ((now - start) / (2 * interval) * 2 + 3) * interval;
        atfw::trade::DTradeStandardPriceKey price_key;
        price_key.set_area_code(area);
        price_key.set_price_pool_id(kPricePool);
        price_key.set_trade_product_id(kOrderProduct);
        auto cleanup = gsl::finally([&] {
          clock::set_global_now_offset(offset);
          trade_order_slot_recovery_test::clear_standard_price(price_key);
          logic_config::me()->set_server_instance_config_loader(nullptr);
        });
        const auto server = logic_config::me()->get_local_server_id();
        // 调时回到尚未结算的周期后，两笔新成交仍应分别归入原来的两个周期。
        const int64_t sale_count = revisit_cycles ? 4 : 2;
        for (int64_t step = 0; step < sale_count; ++step) {
          clock::set_global_now_offset(offset + std::chrono::seconds{cycle + ((step % 2) * interval) + 1 - now});
          auto sale = make_sale(ctx, area, 1210 + step, 80 + (10 * step));
          sale.set_slot_id(slot_id);
          result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
          if (result < 0) {
            RPC_RETURN_CODE(result);
          }
          const auto transaction = "price-cycle-" + std::to_string(step);
          result = RPC_AWAIT_CODE_RESULT(
              prepare_sale_settlement(ctx, sale, transaction.c_str(), 0x14001, "statistics-worker", 1, 1310 + step));
          if (result < 0) {
            RPC_RETURN_CODE(result);
          }
          atfw::trade::SSTradeOrderTransactionCommitReq commit;
          *commit.mutable_ticket_key() = order_key(sale);
          commit.mutable_transaction_request()->set_transaction_uuid(transaction);
          atfw::trade::SSTradeOrderTransactionCommitRsp committed;
          result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_commit(ctx, server, commit, committed));
          if (result < 0) {
            RPC_RETURN_CODE(result);
          }
        }
        atfw::trade::SSTradeOrderGetProductStatisticsReq request;
        *request.mutable_product_key() = product;
        request.set_slot_id(slot_id);
        request.set_order_type(atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
        request.set_calculate_cycle_idx(cycle);
        if (change_interval) {
          pool.mutable_update_interval()->set_seconds(2 * interval);
          prices.mutable_header()->set_hash_code("order-settlement-longer-period");
          prices.set_data_block(0, pool.SerializeAsString());
          runtime.resource().set_file("trade_standard_price.bytes", prices.SerializeAsString());
          result = load_order_market(runtime, kOrderMarket,
                                     PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS, "-longer-period");
          if (result < 0) {
            RPC_RETURN_CODE(result);
          }
          const auto reloaded = excel::get_ExcelTradeStandardPrice_by_id(kPricePool);
          CASE_EXPECT_TRUE(reloaded && reloaded->update_interval().seconds() == 2 * interval);
        }
        for (const int64_t invalid_cycle :
             {start - (2 * interval), cycle, cycle + 1, cycle + interval, cycle + (2 * interval)}) {
          auto invalid = request;
          invalid.set_calculate_cycle_idx(invalid_cycle);
          invalid.set_need_clear_cache(invalid_cycle == cycle || invalid_cycle == cycle + interval);
          atfw::trade::SSTradeOrderGetProductStatisticsRsp rejected;
          result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_product_stat_info(ctx, server, invalid, rejected));
          CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM, result);
          CASE_EXPECT_FALSE(rejected.statistics_info().has_local_deal_summary());
        }
        auto current = request;
        current.set_calculate_cycle_idx(cycle + interval);
        atfw::trade::SSTradeOrderGetProductStatisticsRsp snapshot;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_product_stat_info(ctx, server, current, snapshot));
        CASE_EXPECT_EQ(0, result);
        CASE_EXPECT_FALSE(snapshot.cycle_finished());
        CASE_EXPECT_EQ(cycle + interval, snapshot.statistics_info().timestamp().seconds());
        CASE_EXPECT_EQ(revisit_cycles ? 200 : 90,
                       snapshot.statistics_info().local_deal_summary().local_deal().total_price());
        for (int pass = 0; pass < 2; ++pass) {
          atfw::trade::SSTradeOrderGetProductStatisticsRsp response;
          result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_product_stat_info(ctx, server, request, response));
          if (result < 0) {
            RPC_RETURN_CODE(result);
          }
          CASE_EXPECT_TRUE(response.cycle_finished());
          CASE_EXPECT_EQ(cycle, response.statistics_info().timestamp().seconds());
          const auto& summary = response.statistics_info().local_deal_summary();
          CASE_EXPECT_EQ(revisit_cycles ? 180 : 80, summary.local_deal().total_price());
          CASE_EXPECT_EQ(revisit_cycles ? 2 : 1, summary.local_deal().total_count());
          CASE_EXPECT_EQ(revisit_cycles ? 2 : 1, summary.deal_statistics().deal_count());
          CASE_EXPECT_EQ(80, summary.local_deal().min_price());
          CASE_EXPECT_EQ(revisit_cycles ? 100 : 80, summary.local_deal().max_price());
        }
        atfw::trade::SSTradeOrderProductStandardPriceSync sync;
        auto* update = sync.add_product_standard_price_list();
        *update->mutable_product_key() = product;
        update->set_slot_id(slot_id);
        update->set_order_type(request.order_type());
        update->mutable_standard_price_info()->set_version(2);
        auto* total = update->mutable_standard_price_info()->mutable_total_standard_price();
        total->mutable_timestamp()->set_seconds(cycle + interval);
        total->set_standard_price(85);
        CASE_EXPECT_EQ(0, rpc::trade_order::oneway::product_standard_price_sync(ctx, *destination, sync));
        atfw::trade::SSTradeOrderGetProductStatisticsRsp settled;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_product_stat_info(ctx, server, request, settled));
        // 回收后只有符合当前配置的起点才表示合法的空周期。
        CASE_EXPECT_EQ(change_interval ? PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM : 0, result);
        CASE_EXPECT_EQ(!change_interval, settled.cycle_finished());
        CASE_EXPECT_FALSE(settled.statistics_info().has_local_deal_summary());
        request.clear_calculate_cycle_idx();
        atfw::trade::SSTradeOrderGetProductStatisticsRsp live;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_product_stat_info(ctx, server, request, live));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        const auto& summary = live.statistics_info().local_deal_summary();
        CASE_EXPECT_EQ(revisit_cycles ? 200 : 90, summary.local_deal().total_price());
        CASE_EXPECT_EQ(revisit_cycles ? 2 : 1, summary.deal_statistics().deal_count());
        RPC_RETURN_CODE(0);
      },
      slot_id);
}
}  // namespace

// NOLINTNEXTLINE(bugprone-throwing-static-initialization, misc-use-anonymous-namespace)
CASE_TEST(trade_order, price_settlement_keeps_new_deals_during_closed_cycle_replay) {
  run_price_settlement_replay(false);
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization, misc-use-anonymous-namespace)
CASE_TEST(trade_order, price_settlement_accumulates_deals_after_clock_moves_back) { run_price_settlement_replay(true); }

// NOLINTNEXTLINE(bugprone-throwing-static-initialization, misc-use-anonymous-namespace)
CASE_TEST(trade_order, price_settlement_reads_retained_deals_after_interval_change) {
  run_price_settlement_replay(false, true);
}

CASE_TEST(trade_order, clearing_product_statistics_retains_live_orders_for_index_pull) {
  constexpr int32_t area = 13;
  atfw::trade::DTradeMarketProductKey product;
  product.set_area_code(area);
  product.set_trade_market_id(kOrderMarket);
  product.set_trade_product_id(kOrderProduct);
  const auto slot_id = atfw::trade_api::get_sales_slot_id(product, 0);
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [&](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        if (!add_local_order_node(runtime)) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);
        logic_server_last_common_module()->reload();
        auto result =
            load_order_market(runtime, kOrderMarket, PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS);
        if (result < 0) RPC_RETURN_CODE(result);

        constexpr int64_t unit_price = 4'700'000'000'000'000'000;
        const auto server = logic_config::me()->get_local_server_id();
        auto configured = make_sale(ctx, area, 1202, 80);
        configured.set_slot_id(slot_id);
        configured.mutable_sales_order()->set_origin_item_count(3);
        configured.mutable_sales_order()->set_left_item_count(3);
        result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, configured));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        auto sale = make_sale(ctx, area, 1201, unit_price);
        sale.set_slot_id(slot_id);
        result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
        if (result < 0) RPC_RETURN_CODE(result);
        atfw::trade::SSTradeOrderTransactionCommitReq commit;
        *commit.mutable_ticket_key() = order_key(sale);
        int64_t confirmation_id = 1301;
        for (const auto* transaction : {"statistics-first-sale", "statistics-second-sale"}) {
          result = RPC_AWAIT_CODE_RESULT(
              prepare_sale_settlement(ctx, sale, transaction, 0x14001, "statistics-worker", 1, confirmation_id++));
          if (result < 0) RPC_RETURN_CODE(result);
          commit.mutable_transaction_request()->set_transaction_uuid(transaction);
          atfw::trade::SSTradeOrderTransactionCommitRsp committed;
          result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_commit(ctx, server, commit, committed));
          if (result < 0) RPC_RETURN_CODE(result);
        }

        atfw::trade::SSTradeOrderGetProductStatisticsReq statistics;
        *statistics.mutable_product_key() = product;
        statistics.set_slot_id(slot_id);
        statistics.set_order_type(sale.type_case());
        atfw::trade::SSTradeOrderGetProductStatisticsRsp response;
        CASE_EXPECT_EQ(
            0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_product_stat_info(ctx, server, statistics, response)));
        CASE_EXPECT_EQ(0, response.error_code());
        CASE_EXPECT_EQ(slot_id, response.ss_req().slot_id());
        const auto& summary = response.statistics_info().local_deal_summary();
        CASE_EXPECT_EQ(2, summary.deal_statistics().deal_count());
        CASE_EXPECT_EQ(2, summary.local_deal().total_count());
        CASE_EXPECT_EQ(std::numeric_limits<int64_t>::max(), summary.local_deal().total_price());
        CASE_EXPECT_EQ(unit_price, summary.local_deal().min_price());
        CASE_EXPECT_EQ(unit_price, summary.local_deal().max_price());
        const auto& ranges = response.statistics_info().order_price().price_ranges();
        CASE_EXPECT_EQ(1, ranges.size());
        if (ranges.size() == 1) {
          CASE_EXPECT_EQ(80, ranges.Get(0).lowest_price());
          CASE_EXPECT_EQ(99, ranges.Get(0).highest_price());
          CASE_EXPECT_EQ(1, ranges.Get(0).order_ticket_count());
          CASE_EXPECT_EQ(3, ranges.Get(0).item_count());
        }

        atfw::trade::SSTradeOrderProductLoadReq pull;
        auto* key = pull.add_product_order_key();
        *key->mutable_product_key() = product;
        key->set_order_slot_id(slot_id);
        key->set_order_type(sale.type_case());
        atfw::trade::SSTradeOrderProductLoadRsp before;
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::load_product_from_order(ctx, server, pull, before)));
        CASE_EXPECT_EQ(0, before.result_code());
        CASE_EXPECT_EQ(1, before.product_detail_size());
        if (before.product_detail_size() != 1) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        const auto version = before.product_detail(0).order_slot_data_version();
        CASE_EXPECT_TRUE(version > 0);

        statistics.set_need_clear_cache(true);
        response.Clear();
        CASE_EXPECT_EQ(
            0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_product_stat_info(ctx, server, statistics, response)));
        CASE_EXPECT_EQ(0, response.error_code());
        CASE_EXPECT_EQ(2, response.statistics_info().local_deal_summary().deal_statistics().deal_count());
        atfw::trade::SSTradeOrderProductLoadRsp after;
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::load_product_from_order(ctx, server, pull, after)));
        CASE_EXPECT_EQ(0, after.result_code());
        CASE_EXPECT_EQ(1, after.product_detail_size());
        if (after.product_detail_size() == 1) {
          const auto& updated = after.product_detail(0);
          CASE_EXPECT_EQ(version + 1, updated.order_slot_data_version());
          CASE_EXPECT_EQ(kOrderProduct, updated.product_key().trade_product_id());
          CASE_EXPECT_EQ(slot_id, updated.order_slot_id());
          CASE_EXPECT_EQ(1, updated.price_ranges_size());
          if (updated.price_ranges_size() == 1) {
            CASE_EXPECT_EQ(1, updated.price_ranges(0).order_ticket_count());
            CASE_EXPECT_EQ(3, updated.price_ranges(0).item_count());
          }
        }
        statistics.set_need_clear_cache(false);
        response.Clear();
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_product_stat_info(ctx, server, statistics, response));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_FALSE(response.statistics_info().has_local_deal_summary());

        // Restoring a missing row reuses the live order. An equivalent reload preserves the rules and slot version.
        auto current_version = version + 1;
        int64_t previous_step = 20;
        for (int64_t step : {0, 10, 10}) {
          const auto previous_rules = trade_order_slot_recovery_test::cached_price_rules(kOrderMarket);
          result =
              load_order_market(runtime, kOrderMarket, PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS,
                                "-step-" + std::to_string(step) + "-" + std::to_string(current_version), step);
          if (result < 0) {
            RPC_RETURN_CODE(result);
          }
          const auto current_rules = trade_order_slot_recovery_test::cached_price_rules(kOrderMarket);
          CASE_EXPECT_EQ(step > 0, current_rules != nullptr);
          CASE_EXPECT_EQ(previous_step == step, previous_rules == current_rules);
          after.Clear();
          result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::load_product_from_order(ctx, server, pull, after));
          if (result < 0) {
            RPC_RETURN_CODE(result);
          }
          CASE_EXPECT_EQ(1, after.product_detail_size());
          if (after.product_detail_size() != 1) {
            RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
          }
          const auto& updated = after.product_detail(0);
          if (previous_step != step) {
            ++current_version;
          }
          previous_step = step;
          CASE_EXPECT_EQ(current_version, updated.order_slot_data_version());
          CASE_EXPECT_EQ(step == 0 ? 0 : 1, updated.price_ranges_size());
          if (updated.price_ranges_size() == 1) {
            CASE_EXPECT_EQ(80, updated.price_ranges(0).lowest_price());
            CASE_EXPECT_EQ(89, updated.price_ranges(0).highest_price());
            CASE_EXPECT_EQ(1, updated.price_ranges(0).order_ticket_count());
            CASE_EXPECT_EQ(3, updated.price_ranges(0).item_count());
          }
        }
        RPC_RETURN_CODE(0);
      },
      slot_id);
}

CASE_TEST(trade_order, order_discovery_refreshes_cached_ready_nodes_after_etcd_update) {
  using discovery_module = atfw::atapp::service_discovery_module;
  constexpr uint64_t type_id = PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber;
  constexpr uint64_t realm = 17;
  constexpr uint64_t old_owner = 0x21005101;
  constexpr uint64_t new_owner = 0x21005102;
  const std::string type_name = "tradesvr-order";

  atfw::atapp::app app;
  auto discovery = app.get_service_discovery_module();
  auto index = atfw::component::service_discovery_index::create(discovery);
  CASE_EXPECT_TRUE(!!index);
  if (!index) return;
  index->initialize();
  auto cluster = std::make_shared<discovery_module::service_discovery_cluster_context>();
  auto watch = discovery->create_discovery_watcher_callback_list_wrapper(cluster);

  auto put_node = [&](uint64_t id, int64_t create_revision, int64_t revision, const char* ready) {
    atfw::atapp::etcd_response_header header{};
    header.revision = revision;
    atfw::atapp::etcd_watcher::response_t response{};
    response.events.emplace_back();
    auto& event = response.events.back();
    event.evt_type = atfw::atapp::etcd_watch_event::kPut;
    const auto name = "order-" + std::to_string(id);
    event.kv.key = "/test/by_id/" + name + "-" + std::to_string(id);
    event.kv.create_revision = create_revision;
    event.kv.mod_revision = revision;
    event.kv.version = create_revision == revision ? 1 : 2;
    event.kv.value = "{\"id\":" + std::to_string(id) + ",\"name\":\"" + name +
                     "\",\"type_id\":" + std::to_string(type_id) + ",\"type_name\":\"" + type_name +
                     "\",\"area\":{\"zone_id\":" + std::to_string(realm) +
                     "},\"metadata\":{\"labels\":{\"hpa_scaling_ready\":\"" + ready + "\"}}}";
    (*watch)(header, response);
  };

  put_node(old_owner, 1, 1, "1");
  put_node(new_owner, 2, 2, "0");
  auto original_node = index->get_discovery_by_id(new_owner);
  CASE_EXPECT_TRUE(!!original_node);

  atfw::atapp::protocol::atapp_metadata ready;
  (*ready.mutable_labels())["hpa_scaling_ready"] = "1";
  const auto expect_ready_nodes = [&](const std::vector<uint64_t>& expected) {
    for (const auto& nodes :
         {index->get_discovery_index_by_type(type_id), index->get_discovery_index_by_type(type_name),
          index->get_discovery_index_by_realm_type(realm, type_id),
          index->get_discovery_index_by_realm_type(realm, type_name)}) {
      CASE_EXPECT_TRUE(!!nodes);
      if (!nodes) continue;
      std::vector<uint64_t> actual;
      for (const auto& node : nodes->get_sorted_nodes(&ready)) {
        actual.push_back(node->get_discovery_info().id());
      }
      CASE_EXPECT_TRUE(expected == actual);
    }
  };
  expect_ready_nodes({old_owner});
  put_node(new_owner, 2, 3, "1");
  CASE_EXPECT_TRUE(original_node == index->get_discovery_by_id(new_owner));
  expect_ready_nodes({old_owner, new_owner});
  put_node(old_owner, 1, 4, "0");
  expect_ready_nodes({new_owner});
}

CASE_TEST(trade_order, slot_transfer_sync_releases_write_protection_for_known_revision) {
  constexpr int32_t area = 14;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        auto destination = add_local_order_node(runtime);
        if (!destination) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);
        logic_server_last_common_module()->reload();
        const auto server = logic_config::me()->get_local_server_id();
        const auto sale = make_sale(ctx, area, 1301, 80);
        const auto key = order_key(sale);
        auto result =
            RPC_AWAIT_CODE_RESULT(seed_order(ctx, sale, kOrderProduct, sale.sales_order().origin_item_count()));
        if (result < 0) RPC_RETURN_CODE(result);
        constexpr auto purchases = atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder;
        result =
            RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, purchases));
        if (result < 0) RPC_RETURN_CODE(result);
        auto purchase = make_order_meta(ctx, area, 1302);
        auto* demand = purchase.mutable_purchase_order();
        demand->set_origin_item_count(5);
        demand->set_left_item_count(5);
        demand->set_origin_price(450);
        demand->set_left_price(450);
        demand->set_current_unit_price(90);
        demand->mutable_user_key()->set_zone_id(1);
        demand->mutable_user_key()->set_user_id(kOrderPublisher);
        result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, purchase, 1, demand->origin_price()));
        if (result < 0) RPC_RETURN_CODE(result);
        const auto current_revision = trade_order_slot_recovery_test::protect_slot_order_type(ctx, key);
        if (current_revision < 0) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);
        const auto purchase_key = order_key(purchase);
        CASE_EXPECT_EQ(current_revision, trade_order_slot_recovery_test::protect_slot_order_type(ctx, purchase_key));

        atfw::trade::SSTradeOrderSlotTransferSync transfer;
        auto* entry = transfer.add_transfer_data();
        entry->set_area_code(area);
        entry->set_slot_id(key.slot_id());
        entry->set_order_type(key.order_type());
        entry->set_etcd_revision(current_revision + 1);
        CASE_EXPECT_EQ(0, rpc::trade_order::oneway::trade_slot_transfer_sync(ctx, *destination, transfer));

        atfw::trade::SSTradeOrderGetOrderReq get;
        *get.add_ticket_key() = key;
        atfw::trade::SSTradeOrderGetOrderRsp details;
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY,
                       RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details)));
        CASE_EXPECT_EQ(0, details.order_detail_size());
        CASE_EXPECT_EQ(0, details.not_found_ticket_key_size());

        entry->set_etcd_revision(current_revision);
        CASE_EXPECT_EQ(0, rpc::trade_order::oneway::trade_slot_transfer_sync(ctx, *destination, transfer));
        details.Clear();
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details)));
        CASE_EXPECT_EQ(0, details.result_code());
        CASE_EXPECT_EQ(1, details.order_detail_size());
        if (details.order_detail_size() == 1) {
          CASE_EXPECT_EQ(1301, details.order_detail(0).meta().trade_order_ticket_id());
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING,
                         details.order_detail(0).meta().ticket_state());
        }

        // A retried sale handoff cannot clear the purchase side's write protection.
        CASE_EXPECT_EQ(0, rpc::trade_order::oneway::trade_slot_transfer_sync(ctx, *destination, transfer));
        *get.mutable_ticket_key(0) = purchase_key;
        details.Clear();
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY,
                       RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details)));
        CASE_EXPECT_TRUE(details.order_detail().empty());
        CASE_EXPECT_TRUE(details.not_found_ticket_key().empty());

        entry->set_order_type(purchases);
        CASE_EXPECT_EQ(0, rpc::trade_order::oneway::trade_slot_transfer_sync(ctx, *destination, transfer));
        details.Clear();
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details)));
        CASE_EXPECT_EQ(0, details.result_code());
        CASE_EXPECT_EQ(1, details.order_detail_size());
        if (details.order_detail_size() == 1) {
          CASE_EXPECT_EQ(1302, details.order_detail(0).meta().trade_order_ticket_id());
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING,
                         details.order_detail(0).meta().ticket_state());
        }
        RPC_RETURN_CODE(0);
      });
}

CASE_TEST(trade_order, slot_transfer_sync_batches_forwarding_to_the_current_owner) {
  constexpr int32_t area = 52;
  constexpr uint64_t owner_id = 0x11000052;
  atfw::testing::runtime runtime;
  if (!start_order_runtime(runtime)) return;
  auto cleanup = gsl::finally([&] { CASE_EXPECT_EQ(0, runtime.stop()); });

  atfw::testing::mock_node source;
  source.set_id(0x11000053).set_name("previous-order-owner").set_zone_id(1);
  const auto sender = runtime.discovery().add_node(source);
  atfw::testing::mock_node owner;
  owner.set_id(owner_id)
      .set_name("ready-order-owner")
      .set_type_id(PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber)
      .set_type_name("tradesvr-order")
      .add_label("hpa_scaling_ready", "1");
  const auto destination = runtime.discovery().add_node(owner);
  CASE_EXPECT_TRUE(sender && destination);
  if (!sender || !destination) return;
  CASE_EXPECT_EQ(0, logic_server_last_common_module()->reload());

  atfw::trade::SSTradeOrderSlotTransferSync request;
  for (const auto type :
       {atfw::trade::DTradeOrderTicketMeta::kSalesOrder, atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder,
        atfw::trade::DTradeOrderTicketMeta::kAuctionOrder}) {
    auto* entry = request.add_transfer_data();
    entry->set_area_code(area);
    entry->set_slot_id(kOrderSlot + request.transfer_data_size() - 1);
    entry->set_order_type(type);
  }
  const auto supported = request;
  auto* future = request.add_transfer_data();
  *future = supported.transfer_data(0);
  future->set_etcd_revision(std::numeric_limits<int64_t>::max());

  const auto rpc_name = rpc::trade_order::packer::get_full_name_of_trade_slot_transfer_sync();
  constexpr uint64_t sequence = 104;
  atfw::SSMsg envelope;
  auto* head = envelope.mutable_head();
  head->set_node_id(sender->get_discovery_info().id());
  head->set_node_name(sender->get_discovery_info().name());
  head->set_sequence(sequence);
  head->mutable_rpc_stream()->set_rpc_name(rpc_name.data(), rpc_name.size());
  head->mutable_rpc_stream()->set_type_url(request.GetTypeName());
  std::string payload;
  const bool packed = rpc::trade_order::packer::pack_trade_slot_transfer_sync(*envelope.mutable_body_bin(), request) &&
                      envelope.SerializeToString(&payload);
  CASE_EXPECT_TRUE(packed);
  if (!packed) return;
  auto& transport = runtime.transport();
  const auto injected =
      transport.inject_inbound(sender, static_cast<int32_t>(atfw::component::message_type::kInServerMessage),
                               {reinterpret_cast<const unsigned char*>(payload.data()), payload.size()}, sequence);
  CASE_EXPECT_EQ(0, injected);
  if (injected < 0) return;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
  while (trade_order_slot_recovery_test::pending_slot_transfers_for_area(area) == 0 &&
         std::chrono::steady_clock::now() < deadline && runtime.pump_once() >= 0) {
  }
  CASE_EXPECT_EQ(supported.transfer_data_size(), trade_order_slot_recovery_test::pending_slot_transfers_for_area(area));

  const auto begin = transport.outbound_count();
  auto ctx = rpc::context::create_without_task();
  trade_order_slot_recovery_test::flush_slot_transfers(ctx);
  trade_order_slot_recovery_test::flush_slot_transfers(ctx);
  CASE_EXPECT_EQ(0, trade_order_slot_recovery_test::pending_slot_transfers_for_area(area));
  const auto sent = outbound_streams<atfw::trade::SSTradeOrderSlotTransferSync>(transport, begin, owner_id, rpc_name);
  CASE_EXPECT_EQ(1U, sent.size());
  if (sent.size() != 1) return;
  const auto& forwarded = sent.front();
  CASE_EXPECT_EQ(supported.transfer_data_size(), forwarded.transfer_data_size());
  if (supported.transfer_data_size() != forwarded.transfer_data_size()) return;
  for (int i = 0; i < supported.transfer_data_size(); ++i) {
    const auto& entry = forwarded.transfer_data(i);
    CASE_EXPECT_EQ(area, entry.area_code());
    CASE_EXPECT_EQ(supported.transfer_data(i).slot_id(), entry.slot_id());
    CASE_EXPECT_EQ(supported.transfer_data(i).order_type(), entry.order_type());
    CASE_EXPECT_EQ(supported.transfer_data(i).etcd_revision(), entry.etcd_revision());
  }
}

namespace {
void run_product_heartbeat_and_standard_price_sync(bool lose_removal) {
  constexpr int32_t area = 15;
  atfw::trade::DTradeMarketProductKey product;
  product.set_area_code(area);
  product.set_trade_market_id(kProductSyncMarket);
  product.set_trade_product_id(kOrderProduct);
  const auto slot_id = atfw::trade_api::get_sales_slot_id(product, 0);
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [&](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        auto result = load_order_market(runtime, kProductSyncMarket,
                                        PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS);
        if (result < 0) RPC_RETURN_CODE(result);
        auto destination = add_local_order_node(runtime);
        constexpr uint64_t index_id = 0x350015;
        atfw::testing::mock_node index_node;
        index_node.set_id(index_id)
            .set_name("product-sync-index")
            .set_type_id(PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrIndexFieldNumber)
            .set_type_name("tradesvr-index")
            .add_label("hpa_scaling_ready", "1");
        if (!destination || !runtime.discovery().add_node(index_node)) {
          RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);
        }
        logic_server_last_common_module()->reload();

        const auto server = logic_config::me()->get_local_server_id();
        constexpr int64_t price_cycle = 1710000060, price = 97, price_version = 12;
        constexpr int64_t historical_cycle = price_cycle - 60, historical_price = 81;
        atfw::trade::DTradeStandardPriceKey price_key;
        price_key.set_area_code(area);
        price_key.set_price_pool_id(kPricePool);
        price_key.set_trade_product_id(kOrderProduct);
        auto cleanup = gsl::finally([&] {
          trade_order_slot_recovery_test::clear_standard_price(price_key);
          logic_config::me()->set_server_instance_config_loader(nullptr);
        });
        configure_standard_price_retention<2>(runtime);
        runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_trade_product_price_pool>();
        result = RPC_AWAIT_CODE_RESULT(persist_standard_price(ctx, price_key, price_cycle, price, price_version));
        if (result < 0) RPC_RETURN_CODE(result);
        result = RPC_AWAIT_CODE_RESULT(
            persist_standard_price(ctx, price_key, historical_cycle, historical_price, price_version - 1));
        if (result < 0) RPC_RETURN_CODE(result);
        result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::load_standard_price(ctx, price_key));
        if (result < 0) RPC_RETURN_CODE(result);

        auto sale = make_sale(ctx, area, 1401, 80);
        *sale.mutable_trade_product_key() = product;
        sale.set_slot_id(slot_id);
        result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
        if (result < 0) RPC_RETURN_CODE(result);
        atfw::trade::SSTradeOrderGetProductStatisticsReq statistics;
        *statistics.mutable_product_key() = product;
        statistics.set_slot_id(slot_id);
        statistics.set_order_type(sale.type_case());
        atfw::trade::SSTradeOrderGetProductStatisticsRsp stats;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_product_stat_info(ctx, server, statistics, stats));
        if (result < 0) RPC_RETURN_CODE(result);

        atfw::trade::SSTradeOrderProductLoadReq pull;
        auto* product_order = pull.add_product_order_key();
        *product_order->mutable_product_key() = product;
        product_order->set_order_slot_id(slot_id);
        product_order->set_order_type(sale.type_case());
        atfw::trade::SSTradeOrderProductLoadRsp initial;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::load_product_from_order(ctx, server, pull, initial));
        if (result < 0 || initial.result_code() < 0 || initial.product_detail_size() != 1) {
          RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        }
        const auto slot_version = initial.product_detail(0).order_slot_data_version();
        CASE_EXPECT_TRUE(slot_version > 0);
        CASE_EXPECT_EQ(price_cycle, initial.product_detail(0).cycle_id());
        CASE_EXPECT_EQ(price_cycle, initial.product_detail(0).cycle_begin_time().seconds());

        // 最新价尚未跟上服务时间时，按相同周期回查也应得到同一组起止时间。
        auto by_cycle = pull;
        by_cycle.mutable_product_order_key(0)->set_cycle_id(price_cycle);
        atfw::trade::SSTradeOrderProductLoadRsp replay;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::load_product_from_order(ctx, server, by_cycle, replay));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        CASE_EXPECT_EQ(0, replay.result_code());
        CASE_EXPECT_EQ(1, replay.product_detail_size());
        if (replay.product_detail_size() == 1) {
          const auto& snapshot = replay.product_detail(0);
          CASE_EXPECT_EQ(price_cycle, snapshot.cycle_id());
          CASE_EXPECT_EQ(price_cycle, snapshot.cycle_begin_time().seconds());
          CASE_EXPECT_GT(snapshot.cycle_end_time().seconds(), price_cycle);
          CASE_EXPECT_EQ(snapshot.cycle_end_time().seconds(), initial.product_detail(0).cycle_end_time().seconds());
        }

        auto mixed_slots = pull;
        mixed_slots.mutable_product_order_key(0)->set_order_slot_id(0);
        *mixed_slots.add_product_order_key() = *product_order;
        atfw::trade::SSTradeOrderProductLoadRsp partial;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::load_product_from_order(ctx, server, mixed_slots, partial));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM, partial.result_code());
        CASE_EXPECT_EQ(1, partial.product_detail_size());
        if (partial.product_detail_size() == 1) {
          const auto& snapshot = partial.product_detail(0);
          CASE_EXPECT_EQ(slot_id, snapshot.order_slot_id());
          CASE_EXPECT_EQ(slot_version, snapshot.order_slot_data_version());
          CASE_EXPECT_EQ(kOrderProduct, snapshot.product_key().trade_product_id());
        }

        auto mixed_cycles = pull;
        mixed_cycles.mutable_product_order_key(0)->set_need_price_pool(true);
        auto* previous_cycle = mixed_cycles.add_product_order_key();
        *previous_cycle = *product_order;
        previous_cycle->set_cycle_id(historical_cycle);
        atfw::trade::SSTradeOrderProductLoadRsp prices;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::load_product_from_order(ctx, server, mixed_cycles, prices));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(0, prices.result_code());
        CASE_EXPECT_EQ(2, prices.product_detail_size());
        if (prices.product_detail_size() == 2) {
          const int64_t expected_cycles[] = {price_cycle, historical_cycle};
          const int64_t expected_prices[] = {price, historical_price};
          for (int i = 0; i < 2; ++i) {
            const auto& snapshot = prices.product_detail(i);
            CASE_EXPECT_EQ(slot_version, snapshot.order_slot_data_version());
            CASE_EXPECT_EQ(expected_cycles[i], snapshot.cycle_id());
            CASE_EXPECT_TRUE(snapshot.has_price_pool());
            CASE_EXPECT_EQ(expected_cycles[i], snapshot.price_pool().total_standard_price().timestamp().seconds());
            CASE_EXPECT_EQ(expected_prices[i], snapshot.price_pool().total_standard_price().standard_price());
          }
        }
        trade_order_slot_recovery_test::flush_product_stat_sync(ctx);

        auto& transport = runtime.transport();
        size_t begin = transport.outbound_count();
        auto flush = [&]() -> rpc::result_code_type {
          // The unary request completes after the preceding local stream actions.
          atfw::trade::SSTradeOrderProductLoadRsp barrier;
          auto status = RPC_AWAIT_CODE_RESULT(rpc::trade_order::load_product_from_order(ctx, server, pull, barrier));
          if (status < 0 || barrier.result_code() < 0) RPC_RETURN_CODE(status < 0 ? status : barrier.result_code());
          trade_order_slot_recovery_test::flush_product_stat_sync(ctx);
          trade_order_slot_recovery_test::flush_product_stat_sync(ctx);
          RPC_RETURN_CODE(0);
        };
        auto flush_and_check = [&](size_t expected_count, bool include_price) -> rpc::result_code_type {
          const auto status = RPC_AWAIT_CODE_RESULT(flush());
          if (status < 0) RPC_RETURN_CODE(status);
          auto messages = outbound_streams<atfw::trade::SSTradeProductDistributionOrderSlotChangeSync>(
              transport, begin, index_id,
              rpc::trade_index::packer::get_full_name_of_sync_product_distribution_order_slot());
          begin = transport.outbound_count();
          CASE_EXPECT_EQ(expected_count, messages.size());
          for (const auto& message : messages) {
            CASE_EXPECT_EQ(1, message.product_order_slot_size());
            if (message.product_order_slot_size() != 1) continue;
            const auto& snapshot = message.product_order_slot(0);
            CASE_EXPECT_EQ(area, snapshot.product_key().area_code());
            CASE_EXPECT_EQ(kProductSyncMarket, snapshot.product_key().trade_market_id());
            CASE_EXPECT_EQ(kOrderProduct, snapshot.product_key().trade_product_id());
            CASE_EXPECT_EQ(slot_id, snapshot.order_slot_id());
            CASE_EXPECT_EQ(slot_version, snapshot.order_slot_data_version());
            CASE_EXPECT_EQ(price_cycle, snapshot.cycle_id());
            CASE_EXPECT_EQ(1, snapshot.price_ranges_size());
            if (snapshot.price_ranges_size() == 1) {
              CASE_EXPECT_EQ(1, snapshot.price_ranges(0).order_ticket_count());
              CASE_EXPECT_EQ(5, snapshot.price_ranges(0).item_count());
            }
            CASE_EXPECT_EQ(include_price, snapshot.has_price_pool());
            if (include_price) {
              CASE_EXPECT_EQ(price_version, snapshot.price_pool().version());
              CASE_EXPECT_EQ(price, snapshot.price_pool().total_standard_price().standard_price());
              CASE_EXPECT_EQ(price_cycle, snapshot.price_pool().total_standard_price().timestamp().seconds());
            }
          }
          RPC_RETURN_CODE(0);
        };

        atfw::trade::SSTradeOrderProductHeartbeatSync heartbeat;
        CASE_EXPECT_EQ(0, rpc::trade_order::oneway::heartbeat_product_to_order(ctx, *destination, heartbeat));
        auto* state = heartbeat.add_product_hearteat();
        *state->mutable_product_order_key() = *product_order;
        state->set_order_slot_data_version(slot_version);
        state->set_price_pool_cycle_id(price_cycle);
        CASE_EXPECT_EQ(0, rpc::trade_order::oneway::heartbeat_product_to_order(ctx, *destination, heartbeat));
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(flush_and_check(0, false)));

        state->set_order_slot_data_version(slot_version - 1);
        runtime.discovery().remove_node(index_id);
        CASE_EXPECT_EQ(0, logic_server_last_common_module()->reload());
        CASE_EXPECT_EQ(0, rpc::trade_order::oneway::heartbeat_product_to_order(ctx, *destination, heartbeat));
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(flush_and_check(0, false)));

        if (!runtime.discovery().add_node(index_node)) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);
        CASE_EXPECT_EQ(0, logic_server_last_common_module()->reload());
        CASE_EXPECT_EQ(0, rpc::trade_order::oneway::heartbeat_product_to_order(ctx, *destination, heartbeat));
        CASE_EXPECT_EQ(0, rpc::trade_order::oneway::heartbeat_product_to_order(ctx, *destination, heartbeat));
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(flush_and_check(1, false)));

        state->set_order_slot_data_version(slot_version);
        state->set_price_pool_cycle_id(price_cycle - 1);
        CASE_EXPECT_EQ(0, rpc::trade_order::oneway::heartbeat_product_to_order(ctx, *destination, heartbeat));
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(flush_and_check(1, true)));

        auto combined_heartbeat = heartbeat;
        auto* stale_statistics = combined_heartbeat.add_product_hearteat();
        *stale_statistics = *state;
        stale_statistics->set_price_pool_cycle_id(price_cycle);
        stale_statistics->set_order_slot_data_version(slot_version - 1);
        CASE_EXPECT_EQ(0, rpc::trade_order::oneway::heartbeat_product_to_order(ctx, *destination, combined_heartbeat));
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(flush_and_check(1, true)));
        combined_heartbeat.mutable_product_hearteat()->SwapElements(0, 1);
        CASE_EXPECT_EQ(0, rpc::trade_order::oneway::heartbeat_product_to_order(ctx, *destination, combined_heartbeat));
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(flush_and_check(1, true)));

        atfw::trade::SSTradeOrderProductStandardPriceSync sync;
        CASE_EXPECT_EQ(0, rpc::trade_order::oneway::product_standard_price_sync(ctx, *destination, sync));
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(flush_and_check(0, false)));
        auto* update = sync.add_product_standard_price_list();
        *update->mutable_product_key() = product;
        update->set_slot_id(slot_id);
        update->set_order_type(sale.type_case());
        update->mutable_standard_price_info()->set_version(price_version);
        auto* total = update->mutable_standard_price_info()->mutable_total_standard_price();
        total->mutable_timestamp()->set_seconds(price_cycle);
        total->set_standard_price(price);
        total->set_total_count(3);
        total->set_total_price(price * 3);
        CASE_EXPECT_EQ(0, rpc::trade_order::oneway::product_standard_price_sync(ctx, *destination, sync));
        CASE_EXPECT_EQ(0, rpc::trade_order::oneway::product_standard_price_sync(ctx, *destination, sync));
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(flush_and_check(1, true)));

        const auto standard_price_update = sync.product_standard_price_list(0);
        std::map<int32_t, int> delivered{{slot_id, 0}};
        auto close_extra_slots = gsl::finally([&] {
          for (const auto& entry : delivered) {
            if (entry.first != slot_id) trade_order_slot_recovery_test::close_order_slot(ctx, area, entry.first);
          }
        });
        for (size_t i = 1; i < atfw::trade_api::get_sales_slot_count(product) && delivered.size() < 3; ++i) {
          const auto extra_slot = atfw::trade_api::get_sales_slot_id(product, i);
          if (!delivered.emplace(extra_slot, 0).second) continue;
          auto* extra = sync.add_product_standard_price_list();
          *extra = standard_price_update;
          extra->set_slot_id(extra_slot);
        }
        CASE_EXPECT_EQ(3U, delivered.size());
        if (delivered.size() != 3) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        CASE_EXPECT_EQ(0, rpc::trade_order::oneway::product_standard_price_sync(ctx, *destination, sync));
        result = RPC_AWAIT_CODE_RESULT(flush());
        if (result < 0) RPC_RETURN_CODE(result);
        const auto messages = outbound_streams<atfw::trade::SSTradeProductDistributionOrderSlotChangeSync>(
            transport, begin, index_id,
            rpc::trade_index::packer::get_full_name_of_sync_product_distribution_order_slot());
        CASE_EXPECT_EQ(2U, messages.size());
        if (messages.size() == 2) {
          CASE_EXPECT_EQ(2, messages[0].product_order_slot_size());
          CASE_EXPECT_EQ(1, messages[1].product_order_slot_size());
        }
        for (const auto& message : messages) {
          for (const auto& snapshot : message.product_order_slot()) {
            const auto found = delivered.find(snapshot.order_slot_id());
            CASE_EXPECT_TRUE(found != delivered.end());
            if (found != delivered.end()) ++found->second;
            CASE_EXPECT_EQ(kOrderProduct, snapshot.product_key().trade_product_id());
            CASE_EXPECT_EQ(sale.type_case(), snapshot.order_type());
            CASE_EXPECT_EQ(price_version, snapshot.price_pool().version());
          }
        }
        for (const auto& entry : delivered) CASE_EXPECT_EQ(1, entry.second);

        // A correction and an out-of-order replay must flush the new price once.
        begin = transport.outbound_count();
        sync.clear_product_standard_price_list();
        *sync.add_product_standard_price_list() = standard_price_update;
        auto* corrected = sync.mutable_product_standard_price_list(0)->mutable_standard_price_info();
        corrected->set_version(price_version + 1);
        corrected->mutable_total_standard_price()->set_standard_price(103);
        CASE_EXPECT_EQ(0, rpc::trade_order::oneway::product_standard_price_sync(ctx, *destination, sync));
        *sync.mutable_product_standard_price_list(0) = standard_price_update;
        CASE_EXPECT_EQ(0, rpc::trade_order::oneway::product_standard_price_sync(ctx, *destination, sync));
        result = RPC_AWAIT_CODE_RESULT(flush());
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        const auto corrections = outbound_streams<atfw::trade::SSTradeProductDistributionOrderSlotChangeSync>(
            transport, begin, index_id,
            rpc::trade_index::packer::get_full_name_of_sync_product_distribution_order_slot());
        CASE_EXPECT_EQ(1U, corrections.size());
        if (corrections.size() == 1) {
          CASE_EXPECT_EQ(1, corrections.front().product_order_slot_size());
          if (corrections.front().product_order_slot_size() == 1) {
            const auto& refreshed = corrections.front().product_order_slot(0).price_pool();
            CASE_EXPECT_EQ(price_version + 1, refreshed.version());
            CASE_EXPECT_EQ(103, refreshed.total_standard_price().standard_price());
          }
        }

        // 数据库仍是修正前的版本。重载后按周期拉取，新价和上一周期的历史价应同时保留。
        result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::load_standard_price(ctx, price_key));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        prices.Clear();
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::load_product_from_order(ctx, server, mixed_cycles, prices));
        if (result < 0) {
          RPC_RETURN_CODE(result);
        }
        CASE_EXPECT_EQ(0, prices.result_code());
        CASE_EXPECT_EQ(2, prices.product_detail_size());
        if (prices.product_detail_size() == 2) {
          const auto& latest = prices.product_detail(0).price_pool();
          const auto& previous = prices.product_detail(1).price_pool();
          CASE_EXPECT_EQ(price_cycle, latest.total_standard_price().timestamp().seconds());
          CASE_EXPECT_EQ(price_version + 1, latest.version());
          CASE_EXPECT_EQ(103, latest.total_standard_price().standard_price());
          CASE_EXPECT_EQ(historical_cycle, previous.total_standard_price().timestamp().seconds());
          CASE_EXPECT_EQ(price_version - 1, previous.version());
          CASE_EXPECT_EQ(historical_price, previous.total_standard_price().standard_price());
        }

        begin = transport.outbound_count();
        atfw::testing::transport_rule_handle drop_removal;
        if (lose_removal) {
          atfw::testing::transport_send_behavior behavior;
          behavior.immediate_error = atfw::atapp::EN_ATAPP_ERR_SEND_FAILED;
          drop_removal = transport.add_rule(
              index_id, static_cast<int32_t>(atfw::component::message_type::kInServerMessage), behavior);
        }
        atfw::trade::SSTradeOrderCancelOrderReq cancel;
        *cancel.mutable_ticket_key() = order_key(sale);
        atfw::trade::SSTradeOrderCancelOrderRsp cancelled;
        result =
            RPC_AWAIT_CODE_RESULT(rpc::trade_order::cancel_order(ctx, server, 1, kOrderPublisher, cancel, cancelled));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(0, cancelled.result_code());
        result = RPC_AWAIT_CODE_RESULT(flush());
        if (result < 0) RPC_RETURN_CODE(result);
        const auto sync_rpc = rpc::trade_index::packer::get_full_name_of_sync_product_distribution_order_slot();
        const auto removals = outbound_streams<atfw::trade::SSTradeProductDistributionOrderSlotChangeSync>(
            transport, begin, index_id, sync_rpc);
        trade_order_slot_recovery_test::check_empty_onsale_snapshot(ctx, product, slot_id);
        CASE_EXPECT_EQ(1U, removals.size());
        int64_t removal_version = 0;
        if (removals.size() == 1) {
          CASE_EXPECT_EQ(1, removals.front().product_order_slot_size());
          if (removals.front().product_order_slot_size() == 1) {
            const auto& removal = removals.front().product_order_slot(0);
            CASE_EXPECT_EQ(slot_id, removal.order_slot_id());
            CASE_EXPECT_EQ(kOrderProduct, removal.product_key().trade_product_id());
            CASE_EXPECT_GT(removal.order_slot_data_version(), slot_version);
            CASE_EXPECT_TRUE(removal.price_ranges().empty());
            removal_version = removal.order_slot_data_version();
          }
        }
        if (lose_removal) {
          for (size_t i = begin; i < transport.outbound_count(); ++i) {
            const auto* record = transport.outbound_at(i);
            if (record != nullptr && record->target_node_id == index_id)
              CASE_EXPECT_EQ(atfw::atapp::EN_ATAPP_ERR_SEND_FAILED, record->immediate_error);
          }
          drop_removal.reset();
        }
        begin = transport.outbound_count();
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(flush_and_check(0, false)));
        if (lose_removal && removal_version > slot_version) {
          state->set_order_slot_data_version(slot_version);
          state->set_price_pool_cycle_id(price_cycle);
          CASE_EXPECT_EQ(0, rpc::trade_order::oneway::heartbeat_product_to_order(ctx, *destination, heartbeat));
          result = RPC_AWAIT_CODE_RESULT(flush());
          if (result < 0) RPC_RETURN_CODE(result);
          const auto recovered = outbound_streams<atfw::trade::SSTradeProductDistributionOrderSlotChangeSync>(
              transport, begin, index_id, sync_rpc);
          CASE_EXPECT_EQ(1U, recovered.size());
          if (recovered.size() == 1) {
            CASE_EXPECT_EQ(1, recovered.front().product_order_slot_size());
            if (recovered.front().product_order_slot_size() == 1) {
              CASE_EXPECT_EQ(removals.front().product_order_slot(0).SerializeAsString(),
                             recovered.front().product_order_slot(0).SerializeAsString());
            }
          }
          for (size_t i = begin; i < transport.outbound_count(); ++i) {
            const auto* record = transport.outbound_at(i);
            if (record != nullptr && record->target_node_id == index_id) CASE_EXPECT_EQ(0, record->immediate_error);
          }
          state->set_order_slot_data_version(removal_version);
          begin = transport.outbound_count();
          CASE_EXPECT_EQ(0, rpc::trade_order::oneway::heartbeat_product_to_order(ctx, *destination, heartbeat));
          CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(flush_and_check(0, false)));
        }
        RPC_RETURN_CODE(0);
      },
      slot_id);
}
}  // namespace

CASE_TEST(trade_order, product_heartbeat_and_standard_price_sync_flush_to_index) {
  run_product_heartbeat_and_standard_price_sync(false);
}

CASE_TEST(trade_order, product_heartbeat_replays_removal_after_index_send_fails) {
  run_product_heartbeat_and_standard_price_sync(true);
}

CASE_TEST(trade_order, product_load_supplies_cycle_and_price_before_first_order) {
  constexpr int32_t area = 191;
  static constexpr auto order_type = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  constexpr int32_t market_id = 1;
  constexpr int32_t product_id = 3010000;
  static constexpr int64_t standard_price = 50;
  atfw::trade::DTradeMarketProductKey product;
  product.set_area_code(area);
  product.set_trade_market_id(market_id);
  product.set_trade_product_id(product_id);
  const auto slot_id = atfw::trade_api::get_sales_slot_id(product, 0);
  run_order_case(
      area, order_type,
      [product, slot_id](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        if (!add_local_order_node(runtime)) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);
        logic_server_last_common_module()->reload();
        // Load the generated TradeMarket.xlsx data through the production group-loaded hooks.
        {
          auto* excel_config = logic_config::me()->mutable_logic_cfg()->mutable_excel();
          const bool was_enabled = excel_config->enable();
          excel_config->set_enable(true);
          const auto configured = excel_config_wrapper_reload_all(false);
          excel_config->set_enable(was_enabled);
          if (configured < 0) RPC_RETURN_CODE(configured);
        }
        if (!excel::get_ExcelTradeCommodity_by_id_market_id(product_id, market_id)) {
          RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        }
        auto price_config = excel::get_trade_product_cfg_by_calculate_pool_id_and_product_id(kPricePool, product_id);
        CASE_EXPECT_TRUE(static_cast<bool>(price_config));

        atfw::trade::DTradeStandardPriceKey price_key;
        price_key.set_area_code(product.area_code());
        price_key.set_price_pool_id(kPricePool);
        price_key.set_trade_product_id(product.trade_product_id());
        auto cleanup = gsl::finally([&] { trade_order_slot_recovery_test::clear_standard_price(price_key); });

        atfw::trade::SSTradeOrderProductLoadReq pull;
        auto* requested = pull.add_product_order_key();
        *requested->mutable_product_key() = product;
        requested->set_order_slot_id(slot_id);
        requested->set_order_type(order_type);
        requested->set_need_price_pool(true);
        const auto server = logic_config::me()->get_local_server_id();
        atfw::trade::SSTradeOrderProductLoadRsp response;
        auto result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::load_product_from_order(ctx, server, pull, response));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(0, response.result_code());
        CASE_EXPECT_EQ(1, response.product_detail_size());
        if (response.product_detail_size() != 1) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
        const auto& snapshot = response.product_detail(0);
        const auto version = snapshot.order_slot_data_version();
        CASE_EXPECT_TRUE(version > 0);
        CASE_EXPECT_EQ(slot_id, snapshot.order_slot_id());
        CASE_EXPECT_EQ(order_type, snapshot.order_type());
        CASE_EXPECT_EQ(product.trade_product_id(), snapshot.product_key().trade_product_id());
        CASE_EXPECT_TRUE(snapshot.cycle_id() > 0);
        CASE_EXPECT_EQ(snapshot.cycle_id(), snapshot.cycle_begin_time().seconds());
        CASE_EXPECT_TRUE(snapshot.cycle_end_time().seconds() > snapshot.cycle_id());
        CASE_EXPECT_EQ(0, snapshot.price_ranges_size());
        CASE_EXPECT_EQ(0, snapshot.order_deal_statistics().deal_count());
        CASE_EXPECT_EQ(0, snapshot.product_single_price_statistics().min_price());
        CASE_EXPECT_TRUE(snapshot.has_price_pool());
        CASE_EXPECT_EQ(snapshot.cycle_id(), snapshot.price_pool().total_standard_price().timestamp().seconds());
        CASE_EXPECT_EQ(standard_price, snapshot.price_pool().total_standard_price().standard_price());
        // 价格服首次落库的版本是 1，尚未结算的默认价必须排在它之前。
        CASE_EXPECT_EQ(0, snapshot.price_pool().version());

        atfw::trade::SSTradeOrderProductLoadRsp repeated;
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::load_product_from_order(ctx, server, pull, repeated));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(0, repeated.result_code());
        CASE_EXPECT_EQ(1, repeated.product_detail_size());
        if (repeated.product_detail_size() == 1) {
          CASE_EXPECT_EQ(version, repeated.product_detail(0).order_slot_data_version());
        }
        RPC_RETURN_CODE(0);
      },
      slot_id);
}

CASE_TEST(trade_order, empty_product_stat_flush_does_not_recreate_collected_area) {
  constexpr int32_t area = 53;
  run_order_case(area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
                 [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
                   const auto configured = load_order_market(
                       runtime, kProductSyncMarket, PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS);
                   if (configured < 0) RPC_RETURN_CODE(configured);
                   auto sale = make_sale(ctx, area, 5101, 80);
                   sale.mutable_trade_product_key()->set_trade_market_id(kProductSyncMarket);
                   const auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
                   if (result < 0) RPC_RETURN_CODE(result);
                   RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(
                       trade_order_slot_recovery_test::check_stat_flush_after_area_collection(ctx, sale)));
                 });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization, misc-use-anonymous-namespace)
CASE_TEST(trade_order, standard_price_reload_drops_removed_area) {
  constexpr int32_t area = 192;
  run_order_case(area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
                 [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
                   configure_standard_price_retention(runtime);
                   auto cleanup = gsl::finally([] { logic_config::me()->set_server_instance_config_loader(nullptr); });
                   logic_server_last_common_module()->reload();
                   auto* config = logic_config::me()->mutable_logic_cfg()->mutable_excel();
                   const bool enabled = config->enable();
                   config->set_enable(true);
                   auto result = excel_config_wrapper_reload_all(false);
                   config->set_enable(enabled);
                   if (result < 0) {
                     RPC_RETURN_CODE(result);
                   }

                   atfw::trade::DTradeStandardPriceKey key;
                   key.set_area_code(area);
                   key.set_price_pool_id(kPricePool);
                   key.set_trade_product_id(3010000);
                   runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_trade_product_price_pool>();
                   result = RPC_AWAIT_CODE_RESULT(persist_standard_price(ctx, key, 1710000060, 97, 12));
                   if (result < 0) {
                     RPC_RETURN_CODE(result);
                   }
                   trade_order_slot_recovery_test::check_standard_price_area_reload(ctx, runtime.db(), key);
                   RPC_RETURN_CODE(0);
                 });
}

CASE_TEST(trade_order, gm_reads_latest_standard_price_from_loaded_history) {
  constexpr int32_t area = 16;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [area](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
        configure_standard_price_retention(runtime);
        atfw::trade::DTradeStandardPriceKey key;
        key.set_area_code(area);
        key.set_price_pool_id(kPricePool);
        key.set_trade_product_id(kOrderProduct);
        auto cleanup = gsl::finally([&] {
          trade_order_slot_recovery_test::clear_standard_price(key);
          logic_config::me()->set_server_instance_config_loader(nullptr);
        });
        runtime.db().register_message_type<PROJECT_NAMESPACE_ID::table_trade_product_price_pool>();
        constexpr int64_t latest_cycle = 1710000060;
        auto result = RPC_AWAIT_CODE_RESULT(persist_standard_price(ctx, key, latest_cycle, 97, 12));
        if (result < 0) RPC_RETURN_CODE(result);
        result = RPC_AWAIT_CODE_RESULT(persist_standard_price(ctx, key, latest_cycle - 60, 81, 11));
        if (result < 0) RPC_RETURN_CODE(result);
        result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::load_standard_price(ctx, key));
        if (result < 0) RPC_RETURN_CODE(result);

        atfw::trade::SSTradeOrderGmReq query;
        *query.mutable_get_standard_price()->mutable_price_key() = key;
        atfw::trade::SSTradeOrderGmRsp response;
        const auto server = logic_config::me()->get_local_server_id();
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::trade_gm_set(ctx, server, query, response)));
        CASE_EXPECT_EQ(0, response.error_code());
        CASE_EXPECT_TRUE(response.has_standard_price());
        const auto& info = response.standard_price();
        CASE_EXPECT_EQ(area, info.price_key().area_code());
        CASE_EXPECT_EQ(kPricePool, info.price_key().price_pool_id());
        CASE_EXPECT_EQ(kOrderProduct, info.price_key().trade_product_id());
        CASE_EXPECT_EQ(latest_cycle, info.standard_price().timestamp().seconds());
        CASE_EXPECT_EQ(97, info.standard_price().standard_price());
        CASE_EXPECT_EQ(3, info.standard_price().total_count());
        CASE_EXPECT_EQ(291, info.standard_price().total_price());

        constexpr int64_t new_cycle = latest_cycle + 60;
        result = RPC_AWAIT_CODE_RESULT(persist_standard_price(ctx, key, new_cycle, 110, 13));
        if (result < 0) RPC_RETURN_CODE(result);
        trade_order_slot_recovery_test::check_standard_price_reload_with_retry(ctx, runtime.db(), key);
        response.Clear();
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::trade_gm_set(ctx, server, query, response)));
        CASE_EXPECT_EQ(0, response.error_code());
        CASE_EXPECT_EQ(new_cycle, response.standard_price().standard_price().timestamp().seconds());
        CASE_EXPECT_EQ(110, response.standard_price().standard_price().standard_price());

        query.mutable_get_standard_price()->mutable_price_key()->set_trade_product_id(0);
        response.Clear();
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::trade_gm_set(ctx, server, query, response)));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM, response.error_code());
        RPC_RETURN_CODE(0);
      });
}

CASE_TEST(trade_order, moving_sales_slot_preserves_purchase_orders_in_the_same_slot) {
  constexpr int32_t area = 63;
  constexpr auto sales = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  constexpr auto purchases = atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder;
  run_order_case(area, sales, [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
    constexpr uint64_t next_owner = 0x21000063;
    const auto server = logic_config::me()->get_local_server_id();
    auto result =
        RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, purchases));
    if (result < 0) RPC_RETURN_CODE(result);
    const auto sale = make_sale(ctx, area, 6101, 80);
    result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
    if (result < 0) RPC_RETURN_CODE(result);

    auto purchase = make_order_meta(ctx, area, 6102);
    auto* demand = purchase.mutable_purchase_order();
    demand->set_origin_item_count(5);
    demand->set_left_item_count(5);
    demand->set_origin_price(475);
    demand->set_left_price(475);
    demand->set_current_unit_price(95);
    demand->mutable_user_key()->set_zone_id(1);
    demand->mutable_user_key()->set_user_id(kOrderPublisher);
    result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, purchase, 1, demand->origin_price()));
    if (result < 0) RPC_RETURN_CODE(result);
    atfw::trade::SSTradeOrderPublishPurchaseOrderReq publish;
    *publish.mutable_order() = purchase;
    atfw::trade::SSTradeOrderPublishPurchaseOrderRsp published;
    result = RPC_AWAIT_CODE_RESULT(
        rpc::trade_order::publish_purchase_order(ctx, server, 1, kOrderPublisher, publish, published));
    if (result < 0 || published.result_code() < 0) RPC_RETURN_CODE(result < 0 ? result : published.result_code());

    auto& manager = *global_order_manager::me();
    order_ticket::ptr_type old_sale, current_purchase;
    result = RPC_AWAIT_CODE_RESULT(manager.mutable_writeable_order_ticket(ctx, order_key(sale), old_sale));
    if (result < 0 || !old_sale) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    result = RPC_AWAIT_CODE_RESULT(manager.mutable_writeable_order_ticket(ctx, order_key(purchase), current_purchase));
    if (result < 0 || !current_purchase)
      RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    result = trade_order_slot_recovery_test::begin_sales_move_out(ctx, old_sale, next_owner);
    if (result < 0) RPC_RETURN_CODE(result);
    result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::save_moving_sales_slot(ctx, area, kOrderSlot));
    if (result < 0) RPC_RETURN_CODE(result);
    const auto retired = atfw::util::memory::weak_rc_ptr<order_ticket>{old_sale};
    old_sale.reset();
    trade_order_slot_recovery_test::collect_order_at_recycle_deadline(ctx, order_key(sale));
    trade_order_slot_recovery_test::flush_slot_transfers(ctx);
    CASE_EXPECT_TRUE(retired.expired());
    CASE_EXPECT_TRUE(current_purchase->is_writeable());
    order_ticket::ptr_type still_local;
    CASE_EXPECT_EQ(
        0, RPC_AWAIT_CODE_RESULT(manager.mutable_writeable_order_ticket(ctx, order_key(purchase), still_local)));
    CASE_EXPECT_TRUE(still_local == current_purchase);

    atfw::trade::SSTradeOrderFetchPurchaseOrderReq fetch;
    *fetch.mutable_product_key() = purchase.trade_product_key();
    fetch.add_slot_ids(kOrderSlot);
    fetch.add_price_id_bound_infos()->set_count(1);
    atfw::trade::SSTradeOrderFetchPurchaseOrderRsp selected;
    result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, server, fetch, selected));
    if (result < 0) RPC_RETURN_CODE(result);
    CASE_EXPECT_EQ(0, selected.result_code());
    CASE_EXPECT_EQ(1, selected.orders_size());
    if (selected.orders_size() == 1) {
      const auto& order = selected.orders(0);
      CASE_EXPECT_EQ(6102, order.trade_order_ticket_id());
      CASE_EXPECT_EQ(95, order.purchase_order().current_unit_price());
    }
    atfw::trade::SSTradeOrderGetOrderReq get_sale;
    *get_sale.add_ticket_key() = order_key(sale);
    atfw::trade::SSTradeOrderGetOrderRsp unavailable;
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY,
                   RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get_sale, unavailable)));
    CASE_EXPECT_TRUE(unavailable.order_detail().empty());
    RPC_RETURN_CODE(0);
  });
}

CASE_TEST(trade_order, slot_handoff_replays_persisted_state_at_the_new_owner) {
  using slot_table = PROJECT_NAMESPACE_ID::table_trade_order_ticket_slot;
  namespace slot_database = rpc::db::table_trade_order_ticket_slot;
  constexpr int32_t area = 17;
  constexpr auto order_type = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  constexpr int64_t order_id = 1501;
  constexpr uint64_t next_owner = 0x11000017;
  uint64_t old_owner = 0;
  atfw::testing::outbound_message handoff;
  atfw::trade::trade_order_ticket_key key;
  detail_table stored_detail;
  std::vector<slot_table> stored_slices;

  run_order_case(area, order_type, [&](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
    old_owner = logic_config::me()->get_local_server_id();
    auto sale = make_sale(ctx, area, order_id, 86);
    key = order_key(sale);
    auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
    if (result < 0) RPC_RETURN_CODE(result);
    order_ticket::ptr_type ticket;
    result = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
    if (result < 0 || !ticket) RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    result = RPC_AWAIT_CODE_RESULT(ticket->save(ctx));
    if (result < 0) RPC_RETURN_CODE(result);

    atfw::testing::mock_node successor;
    successor.set_id(next_owner)
        .set_name("slot-handoff-new-owner")
        .set_type_id(PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber)
        .set_type_name("tradesvr-order")
        .add_label("hpa_scaling_ready", "1");
    if (!runtime.discovery().add_node(successor)) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);
    logic_server_last_common_module()->reload();
    trade_order_slot_recovery_test::flush_slot_transfers(ctx);
    const auto begin = runtime.transport().outbound_count();
    auto old_ticket = atfw::util::memory::weak_rc_ptr<order_ticket>{ticket};
    result = trade_order_slot_recovery_test::begin_sales_move_out(ctx, ticket, next_owner);
    if (result < 0) RPC_RETURN_CODE(result);
    ticket.reset();

    auto unavailable = runtime.db().mock_table("table_trade_order_ticket_slot");
    unavailable.on(atfw::testing::mock_db::op_type::km_replace_by_map_keys, [](atfw::testing::db_table_context& call) {
      call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
      return true;
    });
    result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::save_moving_sales_slot(ctx, area, kOrderSlot));
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT, result);
    unavailable.reset();
    trade_order_slot_recovery_test::flush_slot_transfers(ctx);
    const auto transfer_name = rpc::trade_order::packer::get_full_name_of_trade_slot_transfer_sync();
    CASE_EXPECT_TRUE(outbound_streams<atfw::trade::SSTradeOrderSlotTransferSync>(runtime.transport(), begin, next_owner,
                                                                                 transfer_name)
                         .empty());
    CASE_EXPECT_FALSE(old_ticket.expired());

    result = RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::save_moving_sales_slot(ctx, area, kOrderSlot));
    if (result < 0) RPC_RETURN_CODE(result);
    trade_order_slot_recovery_test::flush_slot_transfers(ctx);
    trade_order_slot_recovery_test::flush_slot_transfers(ctx);
    CASE_EXPECT_TRUE(old_ticket.expired());
    auto notices = outbound_streams<atfw::trade::SSTradeOrderSlotTransferSync>(runtime.transport(), begin, next_owner,
                                                                               transfer_name);
    CASE_EXPECT_EQ(1U, notices.size());
    if (notices.size() != 1 || notices.front().transfer_data_size() != 1) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
    }
    const auto& notice = notices.front().transfer_data(0);
    CASE_EXPECT_EQ(area, notice.area_code());
    CASE_EXPECT_EQ(kOrderSlot, notice.slot_id());
    CASE_EXPECT_EQ(order_type, notice.order_type());
    for (size_t i = begin; i < runtime.transport().outbound_count(); ++i) {
      const auto* record = runtime.transport().outbound_at(i);
      if (record == nullptr || record->target_node_id != next_owner) continue;
      atfw::SSMsg envelope;
      if (envelope.ParseFromArray(record->payload.data(), static_cast<int>(record->payload.size())) &&
          envelope.head().rpc_stream().rpc_name() == transfer_name) {
        CASE_EXPECT_EQ(old_owner, envelope.head().node_id());
        handoff = *record;
        break;
      }
    }

    using slices_type = std::vector<atfw::util::memory::strong_rc_ptr<rpc::shared_message<slot_table>>>;
    slices_type slices;
    uint64_t version = 0;
    const auto environment = logic_config::me()->get_deployment_environment_name();
    result =
        RPC_AWAIT_CODE_RESULT(slot_database::get_all(ctx, environment, area, order_type, kOrderSlot, slices, version));
    if (result < 0) RPC_RETURN_CODE(result);
    for (const auto& slice : slices) {
      if (slice) stored_slices.push_back(**slice);
    }
    CASE_EXPECT_FALSE(stored_slices.empty());
    result = RPC_AWAIT_CODE_RESULT(
        rpc::db::table_trade_order_ticket_detail::get_all(ctx, environment, area, order_id, stored_detail, version));
    RPC_RETURN_CODE(result);
  });
  CASE_EXPECT_FALSE(handoff.payload.empty());
  CASE_EXPECT_FALSE(stored_slices.empty());
  CASE_EXPECT_EQ(order_id, stored_detail.trade_order_tick_id());
  if (handoff.payload.empty() || stored_slices.empty() || stored_detail.trade_order_tick_id() != order_id) return;

  atfw::testing::runtime receiver;
  atfw::testing::runtime_options options;
  options.app_id = next_owner;
  options.app_name = "slot-handoff-new-owner";
  if (!start_order_runtime(receiver, options)) return;
  auto cleanup = gsl::finally([&] {
    auto ctx = rpc::context::create_without_task();
    trade_order_slot_recovery_test::close_order_slot(ctx, area, kOrderSlot);
    CASE_EXPECT_EQ(0, receiver.stop());
  });
  auto destination = add_local_order_node(receiver);
  atfw::testing::mock_node sender;
  sender.set_id(old_owner).set_name("slot-handoff-old-owner").set_zone_id(1);
  auto sender_node = receiver.discovery().add_node(sender);
  CASE_EXPECT_TRUE(destination && sender_node);
  if (!destination || !sender_node) return;
  logic_server_last_common_module()->reload();
  auto prepare = receiver.run_task(
      "prepare_slot_handoff", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        const auto environment = logic_config::me()->get_deployment_environment_name();
        std::vector<rpc::shared_message<slot_table>> slices;
        for (const auto& slice : stored_slices) {
          slices.emplace_back(ctx);
          *slices.back() = slice;
          slices.back()->set_deployment_environment(environment.data(), environment.size());
        }
        uint64_t version = 0;
        auto result = RPC_AWAIT_CODE_RESULT(slot_database::replace_by_map_key(ctx, gsl::make_span(slices), version));
        if (result < 0) RPC_RETURN_CODE(result);
        rpc::shared_message<detail_table> detail{ctx};
        *detail = stored_detail;
        detail->set_deployment_environment(environment.data(), environment.size());
        version = 0;
        result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::replace(ctx, detail, version));
        if (result < 0) RPC_RETURN_CODE(result);
        result =
            RPC_AWAIT_CODE_RESULT(trade_order_slot_recovery_test::open_order_slot(ctx, area, kOrderSlot, order_type));
        if (result < 0) RPC_RETURN_CODE(result);
        trade_order_slot_recovery_test::protect_slot_order_type(ctx, key);
        atfw::trade::SSTradeOrderGetOrderReq get;
        *get.add_ticket_key() = key;
        atfw::trade::SSTradeOrderGetOrderRsp result_before;
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY,
                       RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, next_owner, get, result_before)));
        CASE_EXPECT_EQ(0, result_before.order_detail_size());
        RPC_RETURN_CODE(0);
      });
  const auto prepared = receiver.wait(prepare, std::chrono::seconds{5});
  CASE_EXPECT_TRUE(prepared.task_exited);
  CASE_EXPECT_EQ(0, prepared.result_code);
  if (!prepared.task_exited || prepared.result_code < 0) return;

  const auto injected =
      receiver.transport().inject_inbound(sender_node, handoff.type, gsl::make_span(handoff.payload), handoff.sequence);
  CASE_EXPECT_EQ(0, injected);
  if (injected < 0) return;
  const auto replay_deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
  while (!trade_order_slot_recovery_test::sales_slot_is_running(area, kOrderSlot) &&
         std::chrono::steady_clock::now() < replay_deadline && receiver.pump_once() >= 0) {
  }
  const bool released = trade_order_slot_recovery_test::sales_slot_is_running(area, kOrderSlot);
  CASE_EXPECT_TRUE(released);
  if (!released) return;

  auto check = receiver.run_task(
      "read_handed_off_order", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        atfw::trade::SSTradeOrderGetOrderReq get;
        *get.add_ticket_key() = key;
        atfw::trade::SSTradeOrderGetOrderRsp result_after;
        auto result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, next_owner, get, result_after));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(1, result_after.order_detail_size());
        if (result_after.order_detail_size() == 1) {
          const auto& detail = result_after.order_detail(0);
          CASE_EXPECT_EQ(order_id, detail.meta().trade_order_ticket_id());
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING, detail.meta().ticket_state());
          CASE_EXPECT_EQ(86, detail.meta().sales_order().unit_price());
          CASE_EXPECT_EQ(5, detail.item_data().item_basic().count());
          CASE_EXPECT_EQ(kOrderPublisher, detail.publisher().user_id());
        }
        RPC_RETURN_CODE(0);
      });
  const auto checked = receiver.wait(check, std::chrono::seconds{5});
  CASE_EXPECT_TRUE(checked.task_exited);
  CASE_EXPECT_EQ(0, checked.result_code);
}
