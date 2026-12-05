// Copyright 2026 atframework

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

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
#include <atframework/testing/raw_transport.h>
#include <atframework/testing/runtime.h>
#include <atframework/testing/ss_action.h>
#include <config/excel/config_manager.h>
#include <config/extern_service_types.h>
#include <config/logic_config.h>
#include <frame/test_macros.h>
#include <gsl/select-gsl.h>
#include <logic/logic_server_setup.h>
#include <rpc/async_jobs/async_jobs.h>
#include <rpc/db/local_db_interface.atfw.gen.h>
#include <rpc/db/uuid.h>
#include <rpc/lobby/lobbysvrservice.atfw.gen.h>
#include <rpc/rpc_context.h>
#include <rpc/trade_index/tradeindexservice.atfw.gen.h>
#include <rpc/trade_order/tradeorderservice.atfw.gen.h>
#include <time/time_utility.h>
#include <trade/sharding.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "app/handle_ss_rpc_tradeorderservice.atfw.gen.h"
#include "logic/action/task_action_product_sp_sync.h"
#include "logic/action/task_action_trade_gm_set.h"
#include "logic/global_order_manager.h"

class trade_order_slot_recovery_test {
 public:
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

  static int64_t protect_sales_slot(rpc::context& ctx, const atfw::trade::trade_order_ticket_key& key) {
    auto& manager = *global_order_manager::me();
    atfw::util::memory::strong_rc_ptr<global_order_manager::slot_data_group_type> lifetime;
    global_order_manager::slot_data_set_type* slot = nullptr;
    if (manager.mutable_slot_data(ctx, key.area_code(), key.slot_id(), false, lifetime, slot) < 0 || slot == nullptr) {
      return -1;
    }
    slot->sales_db_data.writable_timepoint = ctx.logical_now() + std::chrono::minutes{1};
    return manager.slot_distribute_etcd_next_revision_;
  }

  static rpc::result_code_type load_standard_price(rpc::context& ctx, const atfw::trade::DTradeStandardPriceKey& key) {
    RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(
        global_order_manager::me()->load_trade_market_calculate_pool_standard_price_db(ctx, key)));
  }

  static void clear_standard_price(const atfw::trade::DTradeStandardPriceKey& key) {
    global_order_manager::me()->global_calculate_pool_standard_price_history_.erase(key);
  }

  static void flush_product_stat_sync(rpc::context& ctx) {
    global_order_manager::me()->handle_pending_product_stat_info(ctx);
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
    add_price(interval, 10);
    add_price(2 * interval, 20);
    add_price(latest - interval, 30);
    add_price(latest, 40);
    manager.construction_trade_pool_standard_price_info(key);
    const auto& history = manager.global_calculate_pool_standard_price_history_.at(key);
    CASE_EXPECT_EQ(3U, history.size());
    const int64_t expected_prices[] = {40, 30, 20};
    for (int i = 0; i < 3; ++i) {
      const auto cycle = latest - i * interval;
      auto entry = history.find(cycle);
      CASE_EXPECT_TRUE(entry != history.end());
      if (entry == history.end()) continue;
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
      manager.global_top_premium_product_info_[market_key][10].push_back(product);

      auto& index = type_index.product_recommend_score_index[product];
      index = atfw::memory::stl::make_strong_rc<global_order_manager::order_ticket_recommend_score_map_type>();
      auto add_order = [&](int64_t id, int64_t score, int64_t price) {
        atfw::trade::DTradeOrderTicketMeta meta;
        *meta.mutable_trade_product_key() = product;
        meta.set_trade_order_ticket_id(id);
        meta.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
        meta.mutable_sales_order()->set_unit_price(price);
        (*index)[{score, price, id, 0, price_mode}] = order_ticket::create(std::move(meta));
      };
      const int64_t order_id_base = static_cast<int64_t>(product_id) * 10;
      add_order(order_id_base + 1, 3, 150);
      add_order(order_id_base + 2, 2, 100);
      if (product_id == 73) {
        add_order(733, 1, 100);
      }
      add_order(order_id_base + 4, 0, 150);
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

    const auto server = logic_config::me()->get_local_server_id();
    const int64_t expected_ids[] = {732, 742, 733};
    for (int count : {1, 2, 3}) {
      amount_rule->set_count(count);
      premium_rule->set_count(count);
      atfw::trade::SSTradeOrderGetRecommendOrderTicketRsp response;
      CASE_EXPECT_EQ(
          0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_recommend_order_ticket(ctx, server, recommend, response)));
      const auto& output = response.result();
      for (const auto* result : {&output.best_selling_amount_result(), &output.best_selling_price_increase_result()}) {
        CASE_EXPECT_EQ(count, result->order_ticket_size());
        CASE_EXPECT_EQ(count < 3, result->has_more());
        if (result->order_ticket_size() == count) {
          for (int index = 0; index < count; ++index) {
            CASE_EXPECT_EQ(expected_ids[index], result->order_ticket(index).trade_order_ticket_id());
          }
        }
      }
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

    manager.global_index_.area_index.erase(area);
    manager.global_top_sale_product_info_.erase(market_key);
    manager.global_top_premium_product_info_.erase(market_key);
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
    manager.market_onsale_price_rules_[market] = order_onsale_price_statistics::make_price_rules({{100, 200, 20}});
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

    // A failed write resumes at the same slice.
    add_order(5, 100);
    add_order(6, 100);
    writes.clear();
    failing_write_slice = "2";
    rc = RPC_AWAIT_CODE_RESULT(manager.process_slot_save_by_type_internal(ctx, *slot, sales));
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT, rc);
    CASE_EXPECT_TRUE((writes == std::vector<std::string>{"0", "1", "2"}));
    writes.clear();
    failing_write_slice.clear();
    rc = RPC_AWAIT_CODE_RESULT(manager.process_slot_save_by_type_internal(ctx, *slot, sales));
    if (rc < 0) RPC_RETURN_CODE(rc);
    CASE_EXPECT_TRUE((writes == std::vector<std::string>{"2"}));
    reads.clear();
    rc = RPC_AWAIT_CODE_RESULT(manager.process_slot_load_sales(ctx, lifetime, *slot));
    if (rc < 0) RPC_RETURN_CODE(rc);
    CASE_EXPECT_TRUE((reads == std::vector<std::string>{"0", "1", "2"}));
    check_counts(5, 4);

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

  static rpc::result_code_type check_detail_load_move_out(rpc::context& ctx, atfw::testing::mock_db& database) {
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
    detail->set_auction_confirmation_key(901);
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

    // Change the local assignment while the detail request is at the DB boundary.
    using operation = atfw::testing::mock_db::op_type;
    auto rule = database.mock_table("table_trade_order_ticket_detail");
    rule.on(operation::kv_get_all, [&](atfw::testing::db_table_context& call) {
      manager.on_slot_order_type_move_out(*call.rpc_context, *slot, key.order_type());
      slot->auction_db_data.service_instance_id = 0;
      return false;
    });
    order_ticket::ptr_type output;
    result = RPC_AWAIT_CODE_RESULT(manager.mutable_writeable_order_ticket(ctx, key, output));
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
    manager.refresh_order_index(ctx);
    manager.tick_broadcast(ctx);
    CASE_EXPECT_EQ(0U, slot->slot_order_ticket_id_index.count(order_id));
    CASE_EXPECT_EQ(0U, slot->auction_db_data.db_data_version);
    CASE_EXPECT_TRUE(slot->auction_db_data.moving_out_cache.empty());
    CASE_EXPECT_TRUE(old_ticket.expired());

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
        settings->set_max_slot_cache_product_sp_info_records(3);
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

CASE_TEST(trade_order, detail_load_rejects_slot_move_out) {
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
    return trade_order_slot_recovery_test::check_detail_load_move_out(ctx, runtime.db());
  });
  auto result = runtime.wait(task, std::chrono::seconds{5});
  CASE_EXPECT_TRUE(result.task_exited);
  CASE_EXPECT_EQ(0, result.result_code);
  CASE_EXPECT_EQ(0, runtime.stop());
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
        auto rc = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::insert(ctx, initial, &initial_version));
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
  constexpr int64_t compacted_event = 2, retained_event = 3;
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
        order_blob->set_event_id_allocator(retained_event);
        auto* event = order_blob->add_event_logs();
        event->set_event_id(retained_event);
        event->mutable_create_timepoint()->set_seconds(std::chrono::system_clock::to_time_t(ctx.logical_now()));
        event->mutable_state()->set_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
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
      CASE_EXPECT_EQ(1, update.event_data_size());
      if (update.event_data_size() == 1) {
        CASE_EXPECT_EQ(retained_event, update.event_data(0).event_id());
        CASE_EXPECT_EQ(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING, update.event_data(0).state().state());
      }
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

    request.mutable_heartbeat_data(0)->set_event_id(retained_event);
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
  auto task = runtime.run_task("order_actions", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
    atfw::testing::ss_action_invoke_options gm_options{rpc::trade_order::packer::get_full_name_of_trade_gm_set()};
    gm_options.source = {source_id, "order-client", 13, 27};
    atfw::trade::SSTradeOrderGmReq gm;
    gm.mutable_set_standard_price();
    auto rc = RPC_AWAIT_CODE_RESULT(
        atfw::testing::invoke_ss_action<handle::trade_order::task_action_trade_gm_set>(ctx, gm, gm_options));
    if (rc < 0) RPC_RETURN_CODE(rc);

    atfw::testing::ss_action_invoke_options sp_options{rpc::trade_order::packer::get_full_name_of_product_sp_sync()};
    sp_options.source = {source_id, "order-client", 13, 28};
    RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<task_action_product_sp_sync>(
        ctx, atfw::trade::SSTradeOrderProductStandardPriceSync{}, sp_options)));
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

int32_t load_order_market(atfw::testing::runtime& runtime, int32_t market_id,
                          PROJECT_NAMESPACE_ID::config::EnTradeMarketType market_type) {
  const auto version = "order-market-test-" + std::to_string(market_id);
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
  return excel::config_manager::me()->reload();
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

rpc::result_code_type seed_order(rpc::context& ctx, const atfw::trade::DTradeOrderTicketMeta& meta, int32_t item_type,
                                 int64_t item_count,
                                 const atfw::trade::trade_order_fetch_lock_data* fetch_lock = nullptr) {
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
  auto* detail = record->mutable_order_detail_unstable();
  *detail->mutable_order_ticket_data_mutable()->mutable_meta() = meta;
  if (fetch_lock != nullptr) {
    *detail->mutable_fetch_lock() = *fetch_lock;
  }
  uint64_t version = 0;
  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::replace(ctx, record, version)));
}

rpc::result_code_type publish_sale(rpc::context& ctx, const atfw::trade::DTradeOrderTicketMeta& meta) {
  auto result = RPC_AWAIT_CODE_RESULT(seed_order(ctx, meta, kOrderProduct, meta.sales_order().origin_item_count()));
  if (result < 0) RPC_RETURN_CODE(result);
  atfw::trade::SSTradeOrderPublishSalesOrderReq request;
  atfw::trade::SSTradeOrderPublishSalesOrderRsp response;
  *request.mutable_order() = meta;
  result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::publish_sales_order(ctx, logic_config::me()->get_local_server_id(),
                                                                       1, kOrderPublisher, request, response));
  RPC_RETURN_CODE(result < 0 ? result : response.result_code());
}

rpc::result_code_type prepare_order_settlement(rpc::context& ctx, const atfw::trade::DTradeOrderTicketMeta& order,
                                               const char* uuid, uint64_t lock_owner, const char* lock_name,
                                               int64_t count, int64_t total_price, int64_t confirmation_id) {
  atfw::trade::SSTradeOrderTransactionPrepareReq request;
  *request.mutable_ticket_key() = order_key(order);
  auto* storage = request.mutable_transaction_request()->mutable_storage();
  storage->mutable_metadata()->set_transaction_uuid(uuid);
  storage->mutable_metadata()->set_status(atfw::distributed_system::EN_DISTRIBUTED_TRANSACTION_STATUS_PREPARED);
  const auto now = ctx.logical_now();
  *storage->mutable_metadata()->mutable_prepare_timepoint() = protobuf_from_system_clock(now);
  *storage->mutable_metadata()->mutable_expire_timepoint() = protobuf_from_system_clock(now + std::chrono::minutes{5});
  storage->mutable_configure()->set_resolve_max_times(3);
  storage->mutable_configure()->mutable_resolve_retry_interval()->set_seconds(60);

  atfw::trade::trade_order_transaction_data settlement;
  settlement.set_lock_by_server_id(lock_owner);
  settlement.set_lock_by_server_name(lock_name);
  *settlement.mutable_lock_timeout() = storage->metadata().expire_timepoint();
  auto* event = settlement.add_event_data();
  *event->mutable_create_timepoint() = storage->metadata().prepare_timepoint();
  auto* confirmation = event->mutable_confirmation();
  confirmation->set_confirmation_key(confirmation_id);
  confirmation->set_confirmation_type(atfw::trade::EN_TRADE_CONFIRMATION_TYPE_MATCHMAKING);
  *confirmation->mutable_confirm_timepoint() = event->create_timepoint();
  confirmation->mutable_sales_item_data()->mutable_item_basic()->set_type_id(
      order.trade_product_key().trade_product_id());
  confirmation->mutable_sales_item_data()->mutable_item_basic()->set_count(count);
  confirmation->mutable_purchase_item_data()->mutable_item_basic()->set_type_id(1);
  confirmation->mutable_purchase_item_data()->mutable_item_basic()->set_count(total_price);
  if (!storage->mutable_participator_data()->PackFrom(settlement)) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PACK);
  }
  atfw::trade::SSTradeOrderTransactionPrepareRsp response;
  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(
      rpc::trade_order::transaction_prepare(ctx, logic_config::me()->get_local_server_id(), request, response)));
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

void configure_standard_price_retention(atfw::testing::runtime& runtime) {
  logic_config::me()->set_server_instance_config_loader(
      [](atfw::atapp::app&, logic_config&, logic_config::server_instance_config_ptr& config) {
        auto settings = atfw::component::memory::stl::make_strong_rc<atfw::trade::config::tradesvr_order_cfg>();
        settings->set_max_slot_cache_product_sp_info_records(10);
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
  run_order_case(area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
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
                     const auto result =
                         RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_sales_order(ctx, server, request, page));
                     if (result < 0) RPC_RETURN_CODE(result);
                     CASE_EXPECT_EQ(0, page.result_code());
                     CASE_EXPECT_EQ(id == stop ? 0 : 1, page.orders_size());
                     CASE_EXPECT_EQ(id == first, page.has_more_data());
                     if (page.orders_size() == 1) {
                       CASE_EXPECT_EQ(id, page.orders(0).trade_order_ticket_id());
                       CASE_EXPECT_EQ(price, page.orders(0).sales_order().unit_price());
                     }
                   }
                   RPC_RETURN_CODE(0);
                 });
}

CASE_TEST(trade_order, recovered_sales_respect_effective_and_expiration_times) {
  constexpr int32_t area = 22;
  run_order_case(area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
                 [](rpc::context& ctx, atfw::testing::runtime&) -> rpc::result_code_type {
                   constexpr int64_t pending_id = 2001;
                   constexpr int64_t active_id = 2002;
                   constexpr int64_t expired_id = 2003;
                   const auto now = std::chrono::system_clock::to_time_t(ctx.logical_now());
                   const auto server = logic_config::me()->get_local_server_id();
                   atfw::trade::DTradeMarketProductKey product;
                   atfw::trade::SSTradeOrderGetOrderReq request;

                   for (const auto id : {pending_id, active_id, expired_id}) {
                     auto sale = make_sale(ctx, area, id, 80);
                     sale.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_INEFFECTIVE);
                     sale.mutable_ticket_publish_timestamp()->set_seconds(now - 120);
                     sale.mutable_valid_begin_timestamp()->set_seconds(id == pending_id ? now + 120 : now - 60);
                     sale.mutable_valid_end_timestamp()->set_seconds(id == expired_id ? now - 1 : now + 3600);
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
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(prepare("rejected-sale", 0x14002, "match-worker-b", 2, 9002)));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_LOCKED,
                       RPC_AWAIT_CODE_RESULT(prepare("competing-sale", 0x14001, "match-worker-a", 2, 9003)));

        atfw::trade::SSTradeOrderTransactionRejectReq reject;
        atfw::trade::SSTradeOrderTransactionRejectRsp rejected;
        *reject.mutable_ticket_key() = key;
        reject.mutable_transaction_request()->set_transaction_uuid("rejected-sale");
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_reject(ctx, server, reject, rejected)));

        atfw::trade::SSTradeOrderGetOrderReq get;
        *get.add_ticket_key() = key;
        atfw::trade::SSTradeOrderGetOrderRsp details;
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, details)));
        CASE_EXPECT_EQ(1, details.order_detail_size());
        if (details.order_detail_size() == 1) {
          CASE_EXPECT_EQ(5, details.order_detail(0).meta().sales_order().left_item_count());
        }
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(prepare("committed-sale", 0x14001, "match-worker-a", 2, 9004)));

        atfw::trade::SSTradeOrderTransactionCommitReq commit;
        *commit.mutable_ticket_key() = key;
        commit.mutable_transaction_request()->set_transaction_uuid("committed-sale");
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
          }
        }

        atfw::trade::SSTradeOrderFetchSalesOrderReq fetch;
        *fetch.mutable_product_key() = sale.trade_product_key();
        fetch.add_slot_ids(kOrderSlot);
        fetch.mutable_price_id_bound_info()->set_count(1);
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

CASE_TEST(trade_order, sale_completion_delivers_wal_and_one_offline_snapshot) {
  constexpr int32_t area = 25;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
      [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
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

    auto reload_ticket = [&](const char* prepared_uuid) -> rpc::result_code_type {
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
      status = RPC_AWAIT_CODE_RESULT(global_order_manager::me()->mutable_writeable_order_ticket(ctx, key, ticket));
      if (status < 0) RPC_RETURN_CODE(status);
      if (!ticket || !ticket->get_transaction_handle()) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
      CASE_EXPECT_EQ(first_worker, ticket->get_lock().lock_by_server_id());
      CASE_EXPECT_EQ(1U, ticket->get_transaction_handle()->get_running_transactions().count(prepared_uuid));
      RPC_RETURN_CODE(0);
    };

    result = RPC_AWAIT_CODE_RESULT(reload_ticket("recover-commit"));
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
    result = RPC_AWAIT_CODE_RESULT(reload_ticket("recover-reject"));
    if (result < 0) RPC_RETURN_CODE(result);

    atfw::trade::SSTradeOrderTransactionRejectReq reject;
    *reject.mutable_ticket_key() = key;
    reject.mutable_transaction_request()->set_transaction_uuid("recover-reject");
    atfw::trade::SSTradeOrderTransactionRejectRsp rejected;
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_reject(ctx, server, reject, rejected)));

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
        result = RPC_AWAIT_CODE_RESULT(prepare_order_settlement(
            ctx, order, "purchase-partial", 0x14001, "match-worker-a", 2, partial_cost, partial_confirmation));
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
        fetch.add_price_id_bound_infos()->set_count(1);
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

        CASE_EXPECT_EQ(
            PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_LEFT_ITEM_NOT_ENOUGH,
            RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, order, "purchase-over-budget", 0x14001,
                                                           "match-worker-a", 3, remaining_budget + 1, 9313)));
        result = RPC_AWAIT_CODE_RESULT(prepare_order_settlement(ctx, order, "purchase-final", 0x14002, "match-worker-b",
                                                                3, remaining_budget, final_confirmation));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(commit("purchase-final")));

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
          CASE_EXPECT_EQ(2U, completed.confirmation().size());
          CASE_EXPECT_EQ(1U, completed.confirmation().count(partial_confirmation));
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
          auction->set_fixed_price(150);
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
        search.set_count(1);
        auto* query = search.mutable_query();
        query->set_trade_market_id(kAuctionMarket);
        query->set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT);
        query->set_max_price(-1);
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

        order.Clear();
        result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, server, get, order));
        if (result < 0) RPC_RETURN_CODE(result);
        CASE_EXPECT_EQ(1, order.order_detail_size());
        if (order.order_detail_size() == 1) {
          CASE_EXPECT_EQ(preallocated_key, order.order_detail(0).auction_confirmation_key());
        }

        query->clear_bound_exclude();
        matches.Clear();
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::search(ctx, server, search, matches)));
        CASE_EXPECT_EQ(0, matches.result_code());
        CASE_EXPECT_FALSE(matches.query_has_more_data());
        CASE_EXPECT_EQ(1, matches.orders_size());
        if (matches.orders_size() == 1) CASE_EXPECT_EQ(1002, matches.orders(0).trade_order_ticket_id());
        RPC_RETURN_CODE(0);
      });
}

CASE_TEST(trade_order, auction_bid_updates_stop_reaching_replaced_bidder) {
  constexpr int32_t area = 24;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder,
      [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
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
        auto expect_bid_push = [&](size_t begin, uint64_t lobby, uint64_t user, int64_t price) {
          auto pushes = outbound_streams<PROJECT_NAMESPACE_ID::SSTradeOrderTicketEventSync>(runtime.transport(), begin,
                                                                                            lobby, event_rpc);
          CASE_EXPECT_EQ(1U, pushes.size());
          if (pushes.size() != 1) return;
          const auto& push = pushes.front();
          CASE_EXPECT_EQ(1, push.user_keys_size());
          if (push.user_keys_size() == 1) CASE_EXPECT_EQ(user, push.user_keys(0).user_id());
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
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(bid(current_bidder, 3202, 200)));
        expect_bid_push(before_replacement, publisher_lobby, kOrderPublisher, 165);
        expect_bid_push(before_replacement, previous_lobby, previous_bidder, 165);
        subscribe(current_bidder, current_lobby);

        const auto before_too_low = runtime.transport().outbound_count();
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_CURRENT_PRICE_BID_FAILED,
                       RPC_AWAIT_CODE_RESULT(bid(challenger, 3203, 181)));
        for (const auto lobby : {publisher_lobby, previous_lobby, current_lobby}) {
          CASE_EXPECT_TRUE(outbound_streams<PROJECT_NAMESPACE_ID::SSTradeOrderTicketEventSync>(
                               runtime.transport(), before_too_low, lobby, event_rpc)
                               .empty());
        }

        const auto before_price_increase = runtime.transport().outbound_count();
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_BID_FAILED,
                       RPC_AWAIT_CODE_RESULT(bid(challenger, 3204, 190)));
        expect_bid_push(before_price_increase, publisher_lobby, kOrderPublisher, 200);
        expect_bid_push(before_price_increase, current_lobby, current_bidder, 200);
        CASE_EXPECT_TRUE(outbound_streams<PROJECT_NAMESPACE_ID::SSTradeOrderTicketEventSync>(
                             runtime.transport(), before_price_increase, previous_lobby, event_rpc)
                             .empty());
        RPC_RETURN_CODE(0);
      });
}

CASE_TEST(trade_order, recovered_auction_settles_once_at_expiration) {
  constexpr int32_t area = 19;
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder,
      [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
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
        RPC_RETURN_CODE(0);
      });
}

CASE_TEST(trade_order, auction_waits_for_confirmation_key_after_allocator_timeout) {
  constexpr int32_t area = 29;
  rpc::db::uuid::reset_global_unique_id_pools_for_test();
  run_order_case(
      area, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder,
      [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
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
        using clock = atfw::util::time::time_utility;
        const auto offset = clock::get_global_now_offset();
        auto restore_time = gsl::finally([offset] { clock::set_global_now_offset(offset); });
        clock::set_global_now_offset(offset + std::chrono::seconds{retry_time - now});
        trade_order_slot_recovery_test::run_due_order_timers(ctx, request.ticket_key(0));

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
        const auto server = logic_config::me()->get_local_server_id();
        auto sale = make_sale(ctx, area, 1201, 80);
        sale.set_slot_id(slot_id);
        auto result = RPC_AWAIT_CODE_RESULT(publish_sale(ctx, sale));
        if (result < 0) RPC_RETURN_CODE(result);

        atfw::trade::SSTradeOrderGetProductStatisticsReq statistics;
        *statistics.mutable_product_key() = product;
        statistics.set_slot_id(slot_id);
        statistics.set_order_type(sale.type_case());
        atfw::trade::SSTradeOrderGetProductStatisticsRsp response;
        CASE_EXPECT_EQ(
            0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_product_stat_info(ctx, server, statistics, response)));
        CASE_EXPECT_EQ(0, response.error_code());
        CASE_EXPECT_EQ(slot_id, response.ss_req().slot_id());
        const auto& ranges = response.statistics_info().order_price().price_ranges();
        CASE_EXPECT_EQ(1, ranges.size());
        if (ranges.size() == 1) CASE_EXPECT_EQ(1, ranges.Get(0).order_ticket_count());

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
          if (updated.price_ranges_size() == 1) CASE_EXPECT_EQ(1, updated.price_ranges(0).order_ticket_count());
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
    event.kv.value = "{\"id\":" + std::to_string(id) + ",\"name\":\"" + name + "\",\"type_id\":" +
                     std::to_string(type_id) + ",\"type_name\":\"" + type_name + "\",\"area\":{\"zone_id\":" +
                     std::to_string(realm) + "},\"metadata\":{\"labels\":{\"hpa_scaling_ready\":\"" + ready + "\"}}}";
    (*watch)(header, response);
  };

  put_node(old_owner, 1, 1, "1");
  put_node(new_owner, 2, 2, "0");
  auto original_node = index->get_discovery_by_id(new_owner);
  CASE_EXPECT_TRUE(!!original_node);

  atfw::atapp::protocol::atapp_metadata ready;
  (*ready.mutable_labels())["hpa_scaling_ready"] = "1";
  const auto expect_ready_nodes = [&](const std::vector<uint64_t>& expected) {
    for (const auto& nodes : {index->get_discovery_index_by_type(type_id), index->get_discovery_index_by_type(type_name),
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
  run_order_case(area, atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
                 [](rpc::context& ctx, atfw::testing::runtime& runtime) -> rpc::result_code_type {
                   auto destination = add_local_order_node(runtime);
                   if (!destination) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);
                   logic_server_last_common_module()->reload();
                   const auto server = logic_config::me()->get_local_server_id();
                   const auto sale = make_sale(ctx, area, 1301, 80);
                   const auto key = order_key(sale);
                   auto result = RPC_AWAIT_CODE_RESULT(
                       seed_order(ctx, sale, kOrderProduct, sale.sales_order().origin_item_count()));
                   if (result < 0) RPC_RETURN_CODE(result);
                   const auto current_revision = trade_order_slot_recovery_test::protect_sales_slot(ctx, key);
                   if (current_revision < 0) RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_INIT);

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
                   RPC_RETURN_CODE(0);
                 });
}

CASE_TEST(trade_order, product_heartbeat_and_standard_price_sync_flush_to_index) {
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
        result = RPC_AWAIT_CODE_RESULT(persist_standard_price(ctx, price_key, price_cycle, price, price_version));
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
        trade_order_slot_recovery_test::flush_product_stat_sync(ctx);

        auto& transport = runtime.transport();
        size_t begin = transport.outbound_count();
        auto flush_and_check = [&](size_t expected_count, bool include_price) -> rpc::result_code_type {
          // The unary request completes after the preceding local stream actions.
          atfw::trade::SSTradeOrderProductLoadRsp barrier;
          auto status = RPC_AWAIT_CODE_RESULT(rpc::trade_order::load_product_from_order(ctx, server, pull, barrier));
          if (status < 0 || barrier.result_code() < 0) RPC_RETURN_CODE(status < 0 ? status : barrier.result_code());
          trade_order_slot_recovery_test::flush_product_stat_sync(ctx);
          trade_order_slot_recovery_test::flush_product_stat_sync(ctx);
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
        CASE_EXPECT_EQ(0, rpc::trade_order::oneway::heartbeat_product_to_order(ctx, *destination, heartbeat));
        CASE_EXPECT_EQ(0, rpc::trade_order::oneway::heartbeat_product_to_order(ctx, *destination, heartbeat));
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(flush_and_check(1, false)));

        state->set_order_slot_data_version(slot_version);
        state->set_price_pool_cycle_id(price_cycle - 1);
        CASE_EXPECT_EQ(0, rpc::trade_order::oneway::heartbeat_product_to_order(ctx, *destination, heartbeat));
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(flush_and_check(1, true)));

        atfw::trade::SSTradeOrderProductStandardPriceSync sync;
        CASE_EXPECT_EQ(0, rpc::trade_order::oneway::product_sp_sync(ctx, *destination, sync));
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(flush_and_check(0, false)));
        auto* update = sync.add_product_standard_price_list();
        *update->mutable_product_key() = product;
        update->set_slot_id(slot_id);
        update->set_order_type(sale.type_case());
        update->mutable_sp_info()->set_version(price_version);
        auto* total = update->mutable_sp_info()->mutable_total_standard_price();
        total->mutable_timestamp()->set_seconds(price_cycle);
        total->set_standard_price(price);
        total->set_total_count(3);
        total->set_total_price(price * 3);
        CASE_EXPECT_EQ(0, rpc::trade_order::oneway::product_sp_sync(ctx, *destination, sync));
        CASE_EXPECT_EQ(0, rpc::trade_order::oneway::product_sp_sync(ctx, *destination, sync));
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(flush_and_check(1, true)));
        RPC_RETURN_CODE(0);
      },
      slot_id);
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

        query.mutable_get_standard_price()->mutable_price_key()->set_trade_product_id(0);
        response.Clear();
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::trade_order::trade_gm_set(ctx, server, query, response)));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM, response.error_code());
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
        trade_order_slot_recovery_test::protect_sales_slot(ctx, key);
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
