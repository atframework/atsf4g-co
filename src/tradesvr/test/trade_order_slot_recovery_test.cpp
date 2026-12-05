// Copyright 2026 atframework

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/config/trade_order.config.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <atframe/atapp.h>
#include <atframework/testing/mock_db.h>
#include <atframework/testing/mock_discovery.h>
#include <atframework/testing/raw_transport.h>
#include <atframework/testing/runtime.h>
#include <atframework/testing/ss_action.h>
#include <config/extern_service_types.h>
#include <config/logic_config.h>
#include <frame/test_macros.h>
#include <rpc/db/local_db_interface.atfw.gen.h>
#include <rpc/db/uuid.h>
#include <rpc/lobby/lobbysvrservice.atfw.gen.h>
#include <rpc/rpc_context.h>
#include <rpc/trade_order/tradeorderservice.atfw.gen.h>

#include <chrono>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "app/handle_ss_rpc_tradeorderservice.atfw.gen.h"
#include "logic/action/task_action_product_sp_sync.h"
#include "logic/action/task_action_trade_gm_set.h"
#include "logic/global_order_manager.h"

class trade_order_slot_recovery_test {
 public:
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

  static void check_best_selling_recommendations() {
    auto& manager = *global_order_manager::me();
    auto ctx = rpc::context::create_without_task();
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

    atfw::trade::DTradeRecommendOrderTicketRule query;
    query.set_area_code(area);
    query.set_trade_market_id(market);
    query.set_order_ticket_type(sales);
    auto* amount_rule = query.mutable_best_selling_amount_rule();
    auto* premium_rule = query.mutable_best_selling_price_increase_rule();
    amount_rule->mutable_filter_rule()->set_max_price(100);
    *premium_rule->mutable_filter_rule() = amount_rule->filter_rule();

    const int64_t expected_ids[] = {732, 742, 733};
    for (int count : {1, 2, 3}) {
      amount_rule->set_count(count);
      premium_rule->set_count(count);
      atfw::trade::DTradeRecommendOrderTicketResult output;
      CASE_EXPECT_EQ(0, manager.recommend(ctx, query, output));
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

    manager.global_index_.area_index.erase(area);
    manager.global_top_sale_product_info_.erase(market_key);
    manager.global_top_premium_product_info_.erase(market_key);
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

    // An older detail record still needs a confirmation ID. Reassign the slot back to this node during that request.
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
    CASE_EXPECT_TRUE(snapshot.auction_confirmation_key() > 0);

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
};

namespace {
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_order, best_selling_recommendations_scan_past_filtered_orders) {
  trade_order_slot_recovery_test::check_best_selling_recommendations();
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
  runtime.db().register_message_type<table>();
  auto task = runtime.run_task(
      "detail_save_recovery", std::chrono::seconds{5}, [&](rpc::context& ctx) -> rpc::result_code_type {
        atfw::trade::table_trade_order_ticket_detail_mutable_blob_data detail;
        auto& meta = *detail.mutable_order_ticket_data_mutable()->mutable_meta();
        meta.set_trade_order_ticket_id(123);
        meta.set_slot_id(1);
        meta.mutable_trade_product_key()->set_area_code(1);
        meta.mutable_trade_product_key()->set_trade_market_id(21);
        meta.mutable_trade_product_key()->set_trade_product_id(73);
        meta.mutable_sales_order()->set_unit_price(119);
        atfw::trade::DTradeOrderTicketMeta copy = meta;
        auto order = order_ticket::create(std::move(copy));
        CASE_EXPECT_EQ(0, order->load(ctx, {}, detail));
        auto rc = RPC_AWAIT_CODE_RESULT(order->save(ctx));
        if (rc < 0) RPC_RETURN_CODE(rc);
        rpc::shared_message<table> stored{ctx};
        uint64_t version = 0;
        rc = RPC_AWAIT_CODE_RESULT(
            rpc::db::table_trade_order_ticket_detail::get_all(ctx, "order-recovery", 1, 123, *stored, version));
        CASE_EXPECT_EQ(0, rc);
        CASE_EXPECT_EQ(119,
                       stored->order_detail_unstable().order_ticket_data_mutable().meta().sales_order().unit_price());

        using operation = atfw::testing::mock_db::op_type;
        // The DB commits the write, but the caller loses the reply and retries with its former CAS version.
        auto lost_reply = runtime.db().mock_table("table_trade_order_ticket_detail");
        lost_reply.on(operation::kv_set, [&](atfw::testing::db_table_context& call) {
          if (call.input_table == nullptr) return false;
          runtime.db().set_raw_kv(call.key, call.input_table->GetTypeName(), call.input_table->SerializeAsString(),
                                  version + 1);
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

        auto rule = runtime.db().mock_table("table_trade_order_ticket_detail");
        int writes = 0;
        int32_t write_error = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
        int32_t read_error = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
        rule.on(operation::kv_set, [&](atfw::testing::db_table_context& call) {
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

    request.mutable_heartbeat_data(0)->set_event_id(retained_event);
    CASE_EXPECT_TRUE(send_heartbeat(runtime, sender, owner_user_id, request, response, pushes));
    CASE_EXPECT_EQ(0, response.result_code());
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
