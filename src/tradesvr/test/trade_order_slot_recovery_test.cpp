// Copyright 2026 atframework

#include "logic/global_order_manager.h"

#include <atframework/testing/mock_db.h>
#include <atframework/testing/runtime.h>
#include <config/logic_config.h>
#include <frame/test_macros.h>
#include <protocol/config/trade_order.config.pb.h>
#include <rpc/db/local_db_interface.atfw.gen.h>
#include <rpc/rpc_context.h>

#include <map>

class trade_order_slot_recovery_test {
 public:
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
    rc = RPC_AWAIT_CODE_RESULT(manager.process_slot_load_sales(ctx, lifetime, *slot));
    if (rc < 0) RPC_RETURN_CODE(rc);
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
        config = atfw::util::memory::static_pointer_cast<google::protobuf::Message>(settings);
      });
  logic_config::me()->reload(*runtime.get_app());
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
