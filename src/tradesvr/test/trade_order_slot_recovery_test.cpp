// Copyright 2026 atframework

#include <map>
#include <utility>

#include "logic/global_order_manager.h"

#include <atframe/atapp.h>
#include <atframework/testing/mock_db.h>
#include <atframework/testing/mock_discovery.h>
#include <atframework/testing/raw_transport.h>
#include <atframework/testing/runtime.h>
#include <atframework/testing/ss_action.h>
#include <config/logic_config.h>
#include <frame/test_macros.h>
#include <protocol/config/trade_order.config.pb.h>
#include <rpc/db/local_db_interface.atfw.gen.h>
#include <rpc/rpc_context.h>
#include <rpc/trade_order/tradeorderservice.atfw.gen.h>

#include "logic/action/task_action_product_sp_sync.h"
#include "logic/action/task_action_trade_gm_set.h"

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
    check_counts(4, 3);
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
