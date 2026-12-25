// Copyright 2026 atframework

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/config/com.struct.trade.config.pb.h>
#include <protocol/config/pb_header_v3.pb.h>
#include <protocol/config/trade_price.config.pb.h>
#include <protocol/pbdesc/svr.local.table.pb.h>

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
#include <config/excel_config_trade_market_index.h>
#include <config/extern_service_types.h>
#include <config/logic_config.h>
#include <frame/test_macros.h>
#include <gsl/select-gsl.h>
#include <logic/logic_server_setup.h>
#include <rpc/db/local_db_interface.atfw.gen.h>
#include <rpc/rpc_async_invoke.h>
#include <rpc/trade_order/tradeorderservice.atfw.gen.h>
#include <rpc/trade_price/tradepriceservice.atfw.gen.h>
#include <time/time_utility.h>
#include <trade/sharding.h>

#include <chrono>
#include <limits>
#include <set>
#include <string>
#include <vector>

#include "logic/action/task_action_update_standard_price.h"
#include "logic/global_price_manager.h"

namespace {
using atfw::util::time::time_utility;
using std::chrono::seconds;
namespace cfg = PROJECT_NAMESPACE_ID::config;
namespace db = rpc::db::table_trade_product_price_pool;
using table = PROJECT_NAMESPACE_ID::table_trade_product_price_pool;
using product_key = atfw::trade::DTradeMarketProductKey;
using statistics_request = atfw::trade::SSTradeOrderGetProductStatisticsReq;
using statistics_response = atfw::trade::SSTradeOrderGetProductStatisticsRsp;
using notification = atfw::trade::SSTradeOrderProductStandardPriceSync;
using order = atfw::trade::DTradeOrderTicketMeta;
constexpr int32_t kPool = 5;
constexpr int32_t kArea = 12;
constexpr int32_t kProduct = 73;
constexpr int32_t kSales = 21;
constexpr int32_t kAuction = 22;
constexpr int32_t kExcluded = 23;
constexpr int64_t kStart = 1692979200;
constexpr int64_t kInterval = 3600;
constexpr uint64_t kOrders = 0x11000902;
constexpr uint64_t kRemote = 0x11000906;
constexpr uint64_t kSender = 0x11000907;

static product_key product(int32_t market) {
  product_key key;
  key.set_area_code(kArea);
  key.set_trade_product_id(kProduct);
  key.set_trade_market_id(market);
  return key;
}

static void configure_routing() {
  CASE_EXPECT_EQ(0, logic_server_last_common_module()->reload());
  auto& trade = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
  trade.clear_available_area_code();
  trade.add_available_area_code(kArea);
  trade.set_sales_order_slot_count(2);
  trade.set_purchase_order_slot_count(1);
  trade.set_auction_order_slot_count(1);
}

template <class Run>
static void with_market(Run run, cfg::EnTradePriceMethod method = cfg::EN_TRADE_PRICE_METHOD_AUTO, bool local = true,
                        int64_t interval = kInterval, int64_t initial_price = 101) {
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss, atfw::testing::feature::db, atfw::testing::feature::resource};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }
  const auto offset = time_utility::get_global_now_offset();
  auto& resource = test.resource();
  auto& manager = *global_price_manager::me();
  auto cleanup = gsl::finally([&] {
    manager.stop();
    time_utility::set_global_now_offset(offset);
    logic_config::me()->set_server_instance_config_loader(nullptr);
    resource.unbind();
    CASE_EXPECT_EQ(0, excel::config_manager::me()->reload());
    CASE_EXPECT_EQ(0, test.stop());
  });
  logic_config::me()->set_server_instance_config_loader(
      [](atfw::atapp::app&, logic_config&, logic_config::server_instance_config_ptr& output) {
        auto settings = atfw::util::memory::make_strong_rc<atfw::trade::config::tradesvr_price_cfg>();
        settings->set_global_standard_price_calculate_cycle_start_time_point(kStart);
        settings->set_max_concurrent_products(2);
        output = atfw::util::memory::static_pointer_cast<google::protobuf::Message>(settings);
      });
  CASE_EXPECT_EQ(0, logic_config::me()->reload(*test.get_app()));
  auto add_node = [&](uint64_t id, gsl::string_view name, uint64_t type, gsl::string_view service) {
    atfw::testing::mock_node node;
    node.set_id(id).set_name(name).set_type_id(type).set_type_name(service).set_zone_id(1).add_label(
        "hpa_scaling_ready", "1");
    CASE_EXPECT_TRUE(test.discovery().add_node(node) != nullptr);
  };
  using selector = cfg::logic_discovery_selector_cfg;
  add_node(kSender, "price-sender", options.type_id, "sender");
  add_node(kOrders, "orders", selector::kTradesvrOrderFieldNumber, "tradesvr-order");
  if (local) {
    add_node(logic_config::me()->get_local_server_id(), logic_config::me()->get_local_server_name(),
             selector::kTradesvrPriceFieldNumber, "tradesvr-price");
  } else {
    add_node(kRemote, "remote", selector::kTradesvrPriceFieldNumber, "tradesvr-price");
  }
  configure_routing();
  resource.bind();
  const auto version = "price-test-" + std::to_string(static_cast<int>(method)) + "-" + std::to_string(interval) + "-" +
                       std::to_string(initial_price);
  resource.set_version(version);
  org::xresloader::pb::xresloader_datablocks markets, commodities, prices, coefficients;
  for (auto* data : {&markets, &commodities, &prices, &coefficients}) {
    data->mutable_header()->set_hash_code(version);
  }
  for (auto market_id : {kSales, kAuction, kExcluded}) {
    cfg::ExcelTradeMarket market;
    market.set_id(market_id);
    market.set_calculate_pool_id(kPool);
    market.set_market_type(market_id == kSales ? cfg::EN_TRADE_MARKET_TYPE_HOMOGENEOUS
                                               : cfg::EN_TRADE_MARKET_TYPE_AUCTION);
    markets.add_data_block(market.SerializeAsString());
    cfg::ExcelTradeCommodity commodity;
    commodity.set_id(kProduct);
    commodity.set_market_id(market_id);
    commodity.set_is_on_shelf(true);
    commodity.set_is_calculate_standard_price(market_id != kExcluded);
    commodity.set_price_method(method);
    commodity.set_price_def(initial_price);
    commodity.set_price_locked(130);
    commodity.set_trade_amount_coefficient(7);
    commodity.set_increse_percentage_limit(20);
    commodity.set_decrease_percentage_limit(10);
    commodities.add_data_block(commodity.SerializeAsString());
  }
  cfg::ExcelTradeStandardPrice pool;
  pool.set_id(kPool);
  pool.mutable_update_interval()->set_seconds(interval);
  prices.add_data_block(pool.SerializeAsString());
  cfg::ExcelTradeAmountCoefficient coefficient;
  coefficient.set_id_group(7);
  coefficient.set_trade_amount(1);
  coefficient.set_trade_amount_cofficient(10);
  coefficients.add_data_block(coefficient.SerializeAsString());
  coefficient.set_trade_amount(5);
  coefficient.set_trade_amount_cofficient(50);
  coefficients.add_data_block(coefficient.SerializeAsString());
  resource.set_file("trade_market.bytes", markets.SerializeAsString());
  resource.set_file("trade_commodity.bytes", commodities.SerializeAsString());
  resource.set_file("trade_standard_price.bytes", prices.SerializeAsString());
  resource.set_file("trade_amount_coefficient.bytes", coefficients.SerializeAsString());
  CASE_EXPECT_EQ(0, excel::config_manager::me()->reload());
  auto group = excel::config_manager::me()->get_current_config_group();
  if (!group) {
    CASE_EXPECT_TRUE(group != nullptr);
    return;
  }
  excel::setup_trade_market_index(*group);
  test.db().register_message_type<table>();
  manager.ready();
  run(test, manager);
}

static int32_t update(atfw::testing::runtime& test, int32_t market = kSales, int32_t ttl = 0) {
  using action = handle::trade_price::task_action_update_standard_price;
  action::rpc_request_type request;
  *request.mutable_trade_product_key() = product(market);
  request.set_ttl(ttl);
  const auto begin = test.transport().outbound_count();
  atfw::testing::ss_action_invoke_options options{rpc::trade_price::packer::get_full_name_of_update_standard_price()};
  options.source.node_id = kSender;
  options.source.node_name = "price-sender";
  options.source.source_task_id = 1;
  options.source.sequence = begin + 1;
  auto task = test.run_task("price_update", seconds{3}, [options, request](rpc::context& ctx) {
    return atfw::testing::invoke_ss_action<action>(ctx, request, options);
  });
  CASE_EXPECT_FALSE(task.empty());
  if (task.empty()) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_INIT;
  }
  auto result = test.wait(task, seconds{5});
  CASE_EXPECT_TRUE(result.task_exited);
  CASE_EXPECT_EQ(0, result.result_code);
  action::rpc_response_type response;
  int replies = 0;
  for (size_t index = begin; index < test.transport().outbound_count(); ++index) {
    const auto* record = test.transport().outbound_at(index);
    if (record == nullptr || record->target_node_id != kSender) {
      continue;
    }
    atfw::SSMsg message;
    CASE_EXPECT_TRUE(message.ParseFromArray(record->payload.data(), static_cast<int>(record->payload.size())));
    CASE_EXPECT_EQ(options.source.sequence, message.head().sequence());
    CASE_EXPECT_TRUE(message.head().has_rpc_response());
    CASE_EXPECT_TRUE(response.ParseFromString(message.body_bin()));
    CASE_EXPECT_EQ(ttl, response.ttl());
    ++replies;
  }
  CASE_EXPECT_EQ(1, replies);
  return response.result_code();
}

static std::vector<table> history(atfw::testing::runtime& test) {
  std::vector<table> records;
  auto task = test.run_task("read_prices", seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
    std::vector<db::table_trade_product_price_pool_list_message> saved;
    const auto environment = static_cast<std::string>(logic_config::me()->get_deployment_environment_name());
    auto result = RPC_AWAIT_CODE_RESULT(db::get_all(ctx, environment, kArea, kPool, kProduct, saved));
    for (const auto& entry : saved) {
      if (entry.message) {
        records.push_back(**entry.message);
      }
    }
    RPC_RETURN_CODE(result);
  });
  CASE_EXPECT_FALSE(task.empty());
  if (!task.empty()) {
    auto result = test.wait(task, seconds{5});
    CASE_EXPECT_TRUE(result.task_exited);
    CASE_EXPECT_EQ(0, result.result_code);
  }
  return records;
}

static void fill_deals(const statistics_request& request, statistics_response& response, int64_t count, int64_t price) {
  *response.mutable_ss_req() = request;
  response.set_cycle_finished(true);
  auto* stats = response.mutable_statistics_info();
  stats->mutable_timestamp()->set_seconds(request.calculate_cycle_idx());
  if (count > 0) {
    auto* data = stats->mutable_local_deal_summary()->mutable_local_deal();
    data->set_total_price(count * price);
    data->set_total_count(count);
    data->set_min_price(price);
    data->set_max_price(price);
  }
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_price, first_cycle_publishes_the_default_price_once_without_collecting_prior_deals) {
  with_market([](atfw::testing::runtime& test, global_price_manager&) {
    const auto start_offset = time_utility::get_global_now_offset() + seconds{kStart - time_utility::get_now()};
    int reads = 0;
    int notifications = 0;
    auto query = rpc::trade_order::mock::get_product_stat_info(
        [&](rpc::context&, const statistics_request&, statistics_response&) -> rpc::result_code_type {
          ++reads;
          RPC_RETURN_CODE(0);
        });
    auto sync = rpc::trade_order::mock::product_standard_price_sync(
        [&](rpc::context&, const notification&, google::protobuf::Empty&) -> rpc::result_code_type {
          ++notifications;
          RPC_RETURN_CODE(0);
        });

    time_utility::set_global_now_offset(start_offset - seconds{10});
    CASE_EXPECT_EQ(0, update(test));
    using operation = atfw::testing::mock_db::op_type;
    CASE_EXPECT_EQ(0U, test.db().calls("table_trade_product_price_pool", operation::kl_get_all));
    CASE_EXPECT_EQ(0U, test.db().calls("table_trade_product_price_pool", operation::kl_add_index));
    CASE_EXPECT_EQ(0, notifications);

    time_utility::set_global_now_offset(start_offset);
    CASE_EXPECT_EQ(0, update(test));
    CASE_EXPECT_EQ(0, update(test, kAuction));
    CASE_EXPECT_EQ(0, reads);
    CASE_EXPECT_EQ(1, notifications);
    CASE_EXPECT_EQ(1U, test.db().calls("table_trade_product_price_pool", operation::kl_add_index));
    const auto saved = history(test);
    CASE_EXPECT_EQ(1U, saved.size());
    if (saved.size() == 1) {
      const auto& info =
          saved.front().product_metric_blob_data().product_standard_price_summary().total_standard_price();
      CASE_EXPECT_EQ(kStart, info.timestamp().seconds());
      CASE_EXPECT_EQ(kStart + kInterval, info.next_calculate_ts());
      CASE_EXPECT_EQ(101, info.standard_price());
      CASE_EXPECT_EQ(0, info.total_count());
    }
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_price, timer_settles_shared_product_once_and_advances_by_cycle) {
  with_market([](atfw::testing::runtime& test, global_price_manager& manager) {
    const auto offset = time_utility::get_global_now_offset();
    const auto now = time_utility::get_now();
    const auto cycle = kStart + ((now - kStart) / kInterval) * kInterval;
    time_utility::set_global_now_offset(offset + seconds{cycle + 10 - now});
    const auto sale = product(kSales);
    const auto price_slot = atfw::trade_api::get_standard_price_controller_slot_id(sale);
    CASE_EXPECT_EQ(price_slot, atfw::trade_api::get_standard_price_controller_slot_id(product(kAuction)));
    auto owner = atfw::trade_api::get_server_node_of_standard_price_controller_slot(kArea, price_slot);
    CASE_EXPECT_TRUE(owner != nullptr);
    if (!owner) {
      return;
    }
    CASE_EXPECT_EQ(logic_config::me()->get_local_server_id(), owner->get_discovery_info().id());

    int reads = 0;
    std::vector<notification> sent;
    auto query = rpc::trade_order::mock::get_product_stat_info(
        [&](rpc::context&, const statistics_request& request, statistics_response& response) -> rpc::result_code_type {
          ++reads;
          const auto market = request.product_key().trade_market_id();
          CASE_EXPECT_TRUE(market == kSales || market == kAuction);
          CASE_EXPECT_EQ(market == kSales ? order::kSalesOrder : order::kAuctionOrder, request.order_type());
          CASE_EXPECT_FALSE(request.need_clear_cache());
          CASE_EXPECT_EQ(cycle + (static_cast<int64_t>(sent.size()) - 1) * kInterval, request.calculate_cycle_idx());
          if (sent.empty()) {
            // Two sales slots sell two units each at 120, one auction sells one at 150.
            fill_deals(request, response, market == kSales ? 2 : 1, market == kSales ? 120 : 150);
          } else if (sent.size() == 1) {
            fill_deals(request, response, 2, 300);
          } else if (sent.size() == 2) {
            fill_deals(request, response, 2, 20);
          } else {
            fill_deals(request, response, 0, 0);
          }
          RPC_RETURN_CODE(0);
        });
    auto sync = rpc::trade_order::mock::product_standard_price_sync(
        [&](rpc::context&, const notification& message, google::protobuf::Empty&) -> rpc::result_code_type {
          sent.push_back(message);
          RPC_RETURN_CODE(0);
        });
    // A failed dispatch must release its concurrency slot and put the same product back on the timer.
    int rejected = 0;
    auto reject = rpc::unit_test::mock_async_invoke([&](gsl::string_view name, std::chrono::system_clock::duration&) {
      if (name != "trade.price") {
        return 0;
      }
      ++rejected;
      return static_cast<int>(PROJECT_NAMESPACE_ID::err::EN_SYS_BUSY);
    });
    for (int second : {4, 7}) {
      time_utility::set_global_now_offset(offset + seconds{cycle + second - now});
      manager.tick();
    }
    reject.reset();
    CASE_EXPECT_EQ(2, rejected);
    CASE_EXPECT_EQ(0, reads);
    CASE_EXPECT_TRUE(sent.empty());
    CASE_EXPECT_EQ(0U,
                   test.db().calls("table_trade_product_price_pool", atfw::testing::mock_db::op_type::kl_add_index));

    const int64_t prices[] = {113, 135, 121, 121};
    for (int64_t step = 0; step < 4; ++step) {
      const auto timestamp = cycle + step * kInterval;
      time_utility::set_global_now_offset(offset + seconds{timestamp + 10 - now});
      manager.tick();
      manager.tick();
      const auto deadline = std::chrono::steady_clock::now() + seconds{5};
      while (sent.size() <= static_cast<size_t>(step) && std::chrono::steady_clock::now() < deadline) {
        test.pump_once();
      }
      CASE_EXPECT_EQ(static_cast<size_t>(step + 1), sent.size());
      if (sent.size() != static_cast<size_t>(step + 1)) {
        return;
      }
      CASE_EXPECT_EQ(3 * (step + 1), reads);
      const auto records = history(test);
      CASE_EXPECT_EQ(sent.size(), records.size());
      const table* stored = nullptr;
      for (const auto& record : records) {
        if (record.timestamp() == timestamp) {
          stored = &record;
        }
      }
      CASE_EXPECT_TRUE(stored != nullptr);
      if (stored == nullptr) {
        return;
      }
      const auto& blob = stored->product_metric_blob_data();
      CASE_EXPECT_EQ(kPool, blob.price_key().price_pool_id());
      CASE_EXPECT_EQ(kProduct, blob.price_key().trade_product_id());
      CASE_EXPECT_EQ(kArea, blob.price_key().area_code());
      const auto& summary = blob.product_standard_price_summary();
      const auto& info = summary.total_standard_price();
      CASE_EXPECT_EQ(step + 1, summary.version());
      CASE_EXPECT_EQ(timestamp, info.timestamp().seconds());
      CASE_EXPECT_EQ(timestamp + kInterval, info.next_calculate_ts());
      CASE_EXPECT_EQ(prices[step], info.standard_price());
      if (step == 0) {
        CASE_EXPECT_EQ(630, info.total_price());
        CASE_EXPECT_EQ(5, info.total_count());
        CASE_EXPECT_EQ(120, info.min_price());
        CASE_EXPECT_EQ(150, info.max_price());
      }
      if (step == 3) {
        CASE_EXPECT_EQ(0, info.total_price());
        CASE_EXPECT_EQ(0, info.total_count());
      }
      std::set<std::pair<int32_t, int32_t>> targets;
      for (const auto& item : sent.back().product_standard_price_list()) {
        CASE_EXPECT_EQ(summary.SerializeAsString(), item.standard_price_info().SerializeAsString());
        CASE_EXPECT_TRUE(targets.emplace(item.product_key().trade_market_id(), item.slot_id()).second);
      }
      CASE_EXPECT_EQ(5U, targets.size());
      CASE_EXPECT_EQ(1U, targets.count({kSales, atfw::trade_api::get_sales_slot_id(sale, 0)}));
      CASE_EXPECT_EQ(1U, targets.count({kSales, atfw::trade_api::get_sales_slot_id(sale, 1)}));
      CASE_EXPECT_EQ(1U, targets.count({kSales, atfw::trade_api::get_purchase_slot_id(sale, 0)}));
      CASE_EXPECT_EQ(1U, targets.count({kAuction, atfw::trade_api::get_auction_slot_id(product(kAuction), 0)}));
      CASE_EXPECT_EQ(1U, targets.count({kExcluded, atfw::trade_api::get_auction_slot_id(product(kExcluded), 0)}));
      CASE_EXPECT_EQ(0, update(test, kExcluded));
      CASE_EXPECT_EQ(static_cast<size_t>(step + 1), sent.size());
    }
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_price, timer_takes_over_a_remote_product_and_catches_up_in_order) {
  with_market(
      [](atfw::testing::runtime& test, global_price_manager& manager) {
        const auto offset = time_utility::get_global_now_offset();
        const auto now = time_utility::get_now();
        const auto cycle = kStart + ((now - kStart) / kInterval + 1) * kInterval;
        int reads = 0;
        int deliveries = 0;
        auto query =
            rpc::trade_order::mock::get_product_stat_info([&](rpc::context&, const statistics_request& request,
                                                              statistics_response& response) -> rpc::result_code_type {
              CASE_EXPECT_EQ(cycle + (reads / 3 - 1) * kInterval, request.calculate_cycle_idx());
              ++reads;
              fill_deals(request, response, 2, 121);
              RPC_RETURN_CODE(0);
            });
        auto sync = rpc::trade_order::mock::product_standard_price_sync(
            [&](rpc::context&, const notification& message, google::protobuf::Empty&) -> rpc::result_code_type {
              const int64_t expected[] = {111, 116, 118};
              CASE_EXPECT_EQ(5, message.product_standard_price_list_size());
              if (deliveries < 3 && !message.product_standard_price_list().empty()) {
                const auto& price = message.product_standard_price_list(0).standard_price_info().total_standard_price();
                CASE_EXPECT_EQ(cycle + deliveries * kInterval, price.timestamp().seconds());
                CASE_EXPECT_EQ(expected[deliveries], price.standard_price());
              }
              ++deliveries;
              RPC_RETURN_CODE(0);
            });
        manager.tick();
        test.discovery().remove_node(kRemote);
        atfw::testing::mock_node local;
        local.set_id(logic_config::me()->get_local_server_id())
            .set_name(logic_config::me()->get_local_server_name())
            .set_type_id(cfg::logic_discovery_selector_cfg::kTradesvrPriceFieldNumber)
            .set_type_name("tradesvr-price")
            .set_zone_id(1)
            .add_label("hpa_scaling_ready", "1");
        CASE_EXPECT_TRUE(test.discovery().add_node(local) != nullptr);
        configure_routing();
        // 只驱动定时器，不能依赖手动刷新价格或重载价格管理器。
        for (int step : {0, 2}) {
          time_utility::set_global_now_offset(offset + seconds{cycle + step * kInterval + 10 - now});
          const auto deadline = std::chrono::steady_clock::now() + seconds{5};
          while (deliveries <= step && std::chrono::steady_clock::now() < deadline) {
            manager.tick();
            test.pump_once();
          }
          CASE_EXPECT_EQ(step + 1, deliveries);
          CASE_EXPECT_EQ(3 * (step + 1), reads);
          if (deliveries <= step) {
            return;
          }
        }
        CASE_EXPECT_EQ(3U, history(test).size());
      },
      cfg::EN_TRADE_PRICE_METHOD_AUTO, false);
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_price, failed_collection_and_write_leave_no_partial_price_and_restart_replays_commit) {
  with_market([](atfw::testing::runtime& test, global_price_manager& manager) {
    bool reject = true;
    int reads = 0;
    auto query = rpc::trade_order::mock::get_product_stat_info(
        [&](rpc::context&, const statistics_request& request, statistics_response& response) -> rpc::result_code_type {
          ++reads;
          fill_deals(request, response, 1, 82);
          if (reject && request.product_key().trade_market_id() == kAuction) {
            response.set_error_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY);
          }
          RPC_RETURN_CODE(0);
        });
    int writes = 0;
    auto storage = test.db().mock_table("table_trade_product_price_pool");
    storage.on(atfw::testing::mock_db::op_type::kl_add_index, [&](atfw::testing::db_table_context& call) {
      if (++writes == 1) {
        call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
        return true;
      }
      return false;
    });
    int sent = 0;
    auto sync = rpc::trade_order::mock::product_standard_price_sync(
        [&](rpc::context&, const notification& message, google::protobuf::Empty&) -> rpc::result_code_type {
          ++sent;
          CASE_EXPECT_EQ(2, writes);
          CASE_EXPECT_EQ(5, message.product_standard_price_list_size());
          for (const auto& item : message.product_standard_price_list()) {
            CASE_EXPECT_EQ(100, item.standard_price_info().total_standard_price().standard_price());
          }
          RPC_RETURN_CODE(0);
        });
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY, update(test));
    CASE_EXPECT_EQ(0, writes);
    reject = false;
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT, update(test));
    CASE_EXPECT_EQ(0, sent);
    auto await_delivery = [&](int count) {
      const auto deadline = std::chrono::steady_clock::now() + seconds{5};
      while (sent < count && std::chrono::steady_clock::now() < deadline) {
        test.pump_once();
      }
    };
    CASE_EXPECT_EQ(0, update(test));
    await_delivery(1);
    CASE_EXPECT_EQ(1, sent);
    CASE_EXPECT_EQ(9, reads);
    manager.stop();
    manager.ready();
    // 重启后读库超时不能当作尚未结算，重试只补发已经落库的结果。
    int loads = 0;
    storage.on(atfw::testing::mock_db::op_type::kl_get_all, [&](atfw::testing::db_table_context& call) {
      if (++loads == 1) {
        call.return_code = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
        return true;
      }
      return false;
    });
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT, update(test, kAuction));
    CASE_EXPECT_EQ(9, reads);
    CASE_EXPECT_EQ(2, writes);
    CASE_EXPECT_EQ(1, sent);
    CASE_EXPECT_EQ(0, update(test, kAuction));
    CASE_EXPECT_EQ(2, loads);
    await_delivery(2);
    CASE_EXPECT_EQ(2, sent);
    CASE_EXPECT_EQ(9, reads);
    CASE_EXPECT_EQ(2, writes);
    CASE_EXPECT_EQ(1U, history(test).size());
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_price, clock_rollback_defers_replay_until_the_latest_cycle_is_current) {
  with_market([](atfw::testing::runtime& test, global_price_manager&) {
    const auto offset = time_utility::get_global_now_offset();
    const auto now = time_utility::get_now();
    const auto cycle = kStart + ((now - kStart) / kInterval * kInterval);
    time_utility::set_global_now_offset(offset + seconds{cycle - now + 10});
    int loads = 0;
    auto history_read =
        db::mock::get_all([&](rpc::context&, const table& key, std::vector<std::pair<uint64_t, table>>& rows,
                              rpc::unit_test::db_mock_meta&) -> rpc::result_code_type {
          ++loads;
          auto append = [&](int64_t timestamp, int64_t version, int64_t price) {
            rows.emplace_back(rows.size(), key);
            auto& row = rows.back().second;
            row.set_timestamp(timestamp);
            auto* summary = row.mutable_product_metric_blob_data()->mutable_product_standard_price_summary();
            summary->set_version(version);
            auto* info = summary->mutable_total_standard_price();
            info->mutable_timestamp()->set_seconds(timestamp);
            info->set_next_calculate_ts(timestamp + kInterval);
            info->set_standard_price(price);
          };
          // 最新周期有一次修正，记录顺序不代表版本顺序。
          append(cycle + kInterval, 7, 120);
          append(cycle, 5, 100);
          append(cycle + kInterval, 6, 110);
          RPC_RETURN_CODE(0);
        });
    int deliveries = 0;
    auto sync = rpc::trade_order::mock::product_standard_price_sync(
        [&](rpc::context&, const notification& message, google::protobuf::Empty&) -> rpc::result_code_type {
          ++deliveries;
          CASE_EXPECT_EQ(5, message.product_standard_price_list_size());
          for (const auto& item : message.product_standard_price_list()) {
            CASE_EXPECT_EQ(7, item.standard_price_info().version());
            CASE_EXPECT_EQ(120, item.standard_price_info().total_standard_price().standard_price());
            CASE_EXPECT_EQ(cycle + kInterval, item.standard_price_info().total_standard_price().timestamp().seconds());
          }
          RPC_RETURN_CODE(0);
        });
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE, update(test));
    CASE_EXPECT_EQ(0U, test.transport().outbound_count_to(kOrders));
    time_utility::set_global_now_offset(offset + seconds{cycle - now + kInterval + 10});
    CASE_EXPECT_EQ(0, update(test, kAuction));
    const auto deadline = std::chrono::steady_clock::now() + seconds{5};
    while (deliveries == 0 && std::chrono::steady_clock::now() < deadline) {
      test.pump_once();
    }
    CASE_EXPECT_EQ(1, deliveries);
    CASE_EXPECT_EQ(0, update(test));
    CASE_EXPECT_EQ(2, loads);
    CASE_EXPECT_EQ(1U, test.transport().outbound_count_to(kOrders));
    CASE_EXPECT_EQ(0U,
                   test.db().calls("table_trade_product_price_pool", atfw::testing::mock_db::op_type::kl_add_index));
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_price, settlement_waits_until_every_order_slot_has_closed_the_cycle) {
  with_market([](atfw::testing::runtime& test, global_price_manager&) {
    bool auction_finished = false;
    auto query = rpc::trade_order::mock::get_product_stat_info(
        [&](rpc::context&, const statistics_request& request, statistics_response& response) -> rpc::result_code_type {
          fill_deals(request, response, 2, 121);
          if (request.product_key().trade_market_id() == kAuction) {
            response.set_cycle_finished(auction_finished);
          }
          RPC_RETURN_CODE(0);
        });
    int writes = 0;
    auto storage = test.db().mock_table("table_trade_product_price_pool");
    storage.on(atfw::testing::mock_db::op_type::kl_add_index, [&](atfw::testing::db_table_context&) {
      ++writes;
      return false;
    });
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY, update(test));
    CASE_EXPECT_EQ(0, writes);
    auction_finished = true;
    CASE_EXPECT_EQ(0, update(test));
    CASE_EXPECT_EQ(1, writes);
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_price, stale_cycle_and_duplicate_slot_replies_cannot_settle) {
  with_market([](atfw::testing::runtime& test, global_price_manager&) {
    const auto sales = product(kSales);
    const auto first = atfw::trade_api::get_sales_slot_id(sales, 0);
    const auto second = atfw::trade_api::get_sales_slot_id(sales, 1);
    CASE_EXPECT_NE(first, second);
    enum class reply { stale, duplicate, valid };
    auto mode = reply::stale;
    auto query = rpc::trade_order::mock::get_product_stat_info(
        [&](rpc::context&, const statistics_request& request, statistics_response& response) -> rpc::result_code_type {
          fill_deals(request, response, 2, 121);
          if (request.product_key().trade_market_id() == kSales && request.slot_id() == second) {
            if (mode == reply::stale) {
              response.mutable_statistics_info()->mutable_timestamp()->set_seconds(request.calculate_cycle_idx() -
                                                                                   kInterval);
            } else if (mode == reply::duplicate) {
              response.mutable_ss_req()->set_slot_id(first);
            }
          }
          RPC_RETURN_CODE(0);
        });
    for (auto invalid : {reply::stale, reply::duplicate}) {
      mode = invalid;
      const auto before = test.transport().outbound_count_to(kOrders);
      CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM, update(test));
      CASE_EXPECT_EQ(before + 3, test.transport().outbound_count_to(kOrders));
      CASE_EXPECT_EQ(0U,
                     test.db().calls("table_trade_product_price_pool", atfw::testing::mock_db::op_type::kl_add_index));
    }
    mode = reply::valid;
    CASE_EXPECT_EQ(0, update(test));
    const auto saved = history(test);
    CASE_EXPECT_EQ(1U, saved.size());
    if (saved.size() == 1) {
      const auto& total =
          saved.front().product_metric_blob_data().product_standard_price_summary().total_standard_price();
      CASE_EXPECT_EQ(6, total.total_count());
      CASE_EXPECT_EQ(726, total.total_price());
    }
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_price, invalid_intervals_never_query_orders_or_write_prices) {
  const int64_t intervals[] = {0, -1, static_cast<int64_t>(std::numeric_limits<int32_t>::max()) + 1};
  for (const auto interval : intervals) {
    with_market(
        [](atfw::testing::runtime& test, global_price_manager&) {
          int reads = 0;
          auto query = rpc::trade_order::mock::get_product_stat_info(
              [&](rpc::context&, const statistics_request&, statistics_response&) -> rpc::result_code_type {
                ++reads;
                RPC_RETURN_CODE(0);
              });
          int writes = 0;
          auto storage = test.db().mock_table("table_trade_product_price_pool");
          storage.on(atfw::testing::mock_db::op_type::kl_add_index, [&](atfw::testing::db_table_context&) {
            ++writes;
            return false;
          });
          CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_PRODUCT, update(test));
          CASE_EXPECT_EQ(0, reads);
          CASE_EXPECT_EQ(0, writes);
        },
        cfg::EN_TRADE_PRICE_METHOD_AUTO, true, interval);
  }
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_price, exhausted_history_version_blocks_write_until_the_record_is_repaired) {
  with_market([](atfw::testing::runtime& test, global_price_manager&) {
    const auto now = time_utility::get_now();
    const auto cycle = kStart + ((now - kStart) / kInterval * kInterval);
    time_utility::set_global_now_offset(time_utility::get_global_now_offset() + seconds{cycle - now + 10});
    auto query = rpc::trade_order::mock::get_product_stat_info(
        [](rpc::context&, const statistics_request& request, statistics_response& response) -> rpc::result_code_type {
          fill_deals(request, response, 1, 100);
          RPC_RETURN_CODE(0);
        });
    {
      int64_t version = std::numeric_limits<int64_t>::max();
      auto history_read =
          db::mock::get_all([&](rpc::context&, const table& key, std::vector<std::pair<uint64_t, table>>& rows,
                                rpc::unit_test::db_mock_meta&) -> rpc::result_code_type {
            rows.emplace_back(1, key);
            auto& row = rows.back().second;
            row.set_timestamp(cycle - kInterval);
            auto* summary = row.mutable_product_metric_blob_data()->mutable_product_standard_price_summary();
            summary->set_version(version);
            auto* info = summary->mutable_total_standard_price();
            info->mutable_timestamp()->set_seconds(row.timestamp());
            info->set_standard_price(100);
            RPC_RETURN_CODE(0);
          });
      CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PRICE_INVAILD, update(test));
      CASE_EXPECT_EQ(0U,
                     test.db().calls("table_trade_product_price_pool", atfw::testing::mock_db::op_type::kl_add_index));
      version = 7;
      CASE_EXPECT_EQ(0, update(test));
    }
    const auto records = history(test);
    CASE_EXPECT_EQ(1U, records.size());
    if (records.size() == 1) {
      const auto& summary = records.front().product_metric_blob_data().product_standard_price_summary();
      CASE_EXPECT_EQ(8, summary.version());
      CASE_EXPECT_EQ(cycle, summary.total_standard_price().timestamp().seconds());
    }
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_price, invalid_deals_do_not_commit_or_block_a_corrected_reply) {
  with_market([](atfw::testing::runtime& test, global_price_manager&) {
    int64_t count = -1;
    auto query = rpc::trade_order::mock::get_product_stat_info(
        [&](rpc::context&, const statistics_request& request, statistics_response& response) -> rpc::result_code_type {
          fill_deals(request, response, 0, 0);
          if (request.product_key().trade_market_id() == kAuction) {
            auto* deals = response.mutable_statistics_info()->mutable_local_deal_summary()->mutable_local_deal();
            deals->set_total_count(count);
            deals->set_total_price(std::numeric_limits<int64_t>::max());
          }
          RPC_RETURN_CODE(0);
        });
    int writes = 0;
    auto storage = test.db().mock_table("table_trade_product_price_pool");
    storage.on(atfw::testing::mock_db::op_type::kl_add_index, [&](atfw::testing::db_table_context&) {
      ++writes;
      return false;
    });
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM, update(test));
    CASE_EXPECT_EQ(0, writes);
    count = 1;
    CASE_EXPECT_EQ(0, update(test));
    CASE_EXPECT_EQ(1, writes);
    const auto records = history(test);
    CASE_EXPECT_EQ(1U, records.size());
    if (records.size() == 1) {
      const auto& summary = records.front().product_metric_blob_data().product_standard_price_summary();
      CASE_EXPECT_EQ(121, summary.total_standard_price().standard_price());
    }
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_price, average_uses_full_totals_before_persisting_bounded_statistics) {
  with_market([](atfw::testing::runtime& test, global_price_manager&) {
    constexpr int64_t quantity = std::numeric_limits<int64_t>::max() / 120;
    auto query = rpc::trade_order::mock::get_product_stat_info(
        [](rpc::context&, const statistics_request& request, statistics_response& response) -> rpc::result_code_type {
          fill_deals(request, response, quantity, 120);
          RPC_RETURN_CODE(0);
        });
    CASE_EXPECT_EQ(0, update(test));
    const auto records = history(test);
    CASE_EXPECT_EQ(1U, records.size());
    if (records.size() == 1) {
      const auto& info =
          records.front().product_metric_blob_data().product_standard_price_summary().total_standard_price();
      CASE_EXPECT_EQ(std::numeric_limits<int64_t>::max(), info.total_price());
      CASE_EXPECT_EQ(3 * quantity, info.total_count());
      // 每个分片的均价都是 120。101 + (120 - 101) * 50 / 100 = 110。
      CASE_EXPECT_EQ(110, info.standard_price());
    }
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_price, average_preserves_integer_boundary_for_high_value_trades) {
  constexpr int64_t unit_price = 2000000000000000000LL;
  for (bool exact : {true, false}) {
    with_market(
        [exact](atfw::testing::runtime& test, global_price_manager&) {
          auto query = rpc::trade_order::mock::get_product_stat_info(
              [exact](rpc::context&, const statistics_request& request,
                      statistics_response& response) -> rpc::result_code_type {
                fill_deals(request, response, 2, unit_price);
                if (!exact && request.product_key().trade_market_id() == kAuction) {
                  // 只有一件商品少卖 1，全池整数均价也应降低 1。
                  auto* deals = response.mutable_statistics_info()->mutable_local_deal_summary()->mutable_local_deal();
                  deals->set_total_price(2 * unit_price - 1);
                  deals->set_min_price(unit_price - 1);
                }
                RPC_RETURN_CODE(0);
              });
          CASE_EXPECT_EQ(0, update(test));
          const auto records = history(test);
          CASE_EXPECT_EQ(1U, records.size());
          if (records.size() == 1) {
            const auto& info =
                records.front().product_metric_blob_data().product_standard_price_summary().total_standard_price();
            CASE_EXPECT_EQ(std::numeric_limits<int64_t>::max(), info.total_price());
            CASE_EXPECT_EQ(6, info.total_count());
            // 系数 50%，价差为 1 时不调整，价差为 2 时下调 1。
            CASE_EXPECT_EQ(exact ? unit_price + 1 : unit_price, info.standard_price());
          }
        },
        cfg::EN_TRADE_PRICE_METHOD_AUTO, true, kInterval, unit_price + 1);
  }
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_price, decrease_limit_truncates_after_scaling_the_maximum_price) {
  with_market(
      [](atfw::testing::runtime& test, global_price_manager&) {
        auto query =
            rpc::trade_order::mock::get_product_stat_info([](rpc::context&, const statistics_request& request,
                                                             statistics_response& response) -> rpc::result_code_type {
              fill_deals(request, response, 2, 1);
              RPC_RETURN_CODE(0);
            });
        CASE_EXPECT_EQ(0, update(test));
        const auto records = history(test);
        CASE_EXPECT_EQ(1U, records.size());
        if (records.size() == 1) {
          const auto& info =
              records.front().product_metric_blob_data().product_standard_price_summary().total_standard_price();
          CASE_EXPECT_EQ(8301034833169298226LL, info.standard_price());  // floor(INT64_MAX * 90 / 100)
        }
      },
      cfg::EN_TRADE_PRICE_METHOD_AUTO, true, kInterval, std::numeric_limits<int64_t>::max());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_price, locked_prices_ignore_market_movement) {
  for (auto method : {cfg::EN_TRADE_PRICE_METHOD_LOCK, cfg::EN_TRADE_PRICE_METHOD_LOCK_BY_CONFIG}) {
    with_market(
        [method](atfw::testing::runtime& test, global_price_manager&) {
          auto query =
              rpc::trade_order::mock::get_product_stat_info([](rpc::context&, const statistics_request& request,
                                                               statistics_response& response) -> rpc::result_code_type {
                fill_deals(request, response, 2, 900);
                RPC_RETURN_CODE(0);
              });
          CASE_EXPECT_EQ(0, update(test));
          const auto records = history(test);
          CASE_EXPECT_EQ(1U, records.size());
          if (records.size() == 1) {
            const auto& summary = records.front().product_metric_blob_data().product_standard_price_summary();
            CASE_EXPECT_EQ(method == cfg::EN_TRADE_PRICE_METHOD_LOCK ? 101 : 130,
                           summary.total_standard_price().standard_price());
          }
        },
        method);
  }
}

static void replace_order_node(atfw::testing::runtime& test) {
  // 旧节点已退出就绪列表，仍能发回切主前的请求结果。
  atfw::testing::mock_node draining;
  draining.set_id(kOrders)
      .set_name("orders")
      .set_type_id(cfg::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber)
      .set_type_name("tradesvr-order")
      .set_zone_id(1)
      .add_label("hpa_scaling_ready", "0");
  CASE_EXPECT_TRUE(test.discovery().add_node(draining) != nullptr);
  atfw::testing::mock_node replacement;
  replacement.set_id(kRemote)
      .set_name("replacement-orders")
      .set_type_id(cfg::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber)
      .set_type_name("tradesvr-order")
      .set_zone_id(1)
      .add_label("hpa_scaling_ready", "1");
  CASE_EXPECT_TRUE(test.discovery().add_node(replacement) != nullptr);
  configure_routing();
  auto owner =
      atfw::trade_api::get_server_node_of_sales_slot(kArea, atfw::trade_api::get_sales_slot_id(product(kSales), 0));
  CASE_EXPECT_TRUE(owner && owner->get_discovery_info().id() == kRemote);
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_price, missing_order_routes_delay_settlement_until_discovery_recovers) {
  with_market([](atfw::testing::runtime& test, global_price_manager&) {
    test.discovery().remove_node(kOrders);
    configure_routing();
    int reads = 0;
    auto query = rpc::trade_order::mock::get_product_stat_info(
        [&](rpc::context&, const statistics_request& request, statistics_response& response) -> rpc::result_code_type {
          ++reads;
          fill_deals(request, response, 2, 121);
          RPC_RETURN_CODE(0);
        });
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE, update(test));
    CASE_EXPECT_EQ(0, reads);
    CASE_EXPECT_EQ(0U,
                   test.db().calls("table_trade_product_price_pool", atfw::testing::mock_db::op_type::kl_add_index));
    replace_order_node(test);
    CASE_EXPECT_EQ(0, update(test));
    CASE_EXPECT_EQ(3, reads);
    CASE_EXPECT_EQ(1U, history(test).size());
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_price, order_handoff_during_collection_retries_with_the_new_owner) {
  with_market([](atfw::testing::runtime& test, global_price_manager&) {
    int writes = 0;
    auto storage = test.db().mock_table("table_trade_product_price_pool");
    storage.on(atfw::testing::mock_db::op_type::kl_add_index, [&](atfw::testing::db_table_context&) {
      ++writes;
      return false;
    });
    int reads = 0;
    rpc::unit_test::ss_mock_rule_options route;
    route.match_node_id = kOrders;
    auto query = rpc::trade_order::mock::get_product_stat_info(
        [&](rpc::context&, const statistics_request& request, statistics_response& response) -> rpc::result_code_type {
          fill_deals(request, response, 2, 81);
          if (++reads == 1) {
            replace_order_node(test);
          }
          RPC_RETURN_CODE(0);
        },
        route);
    route.match_node_id = kRemote;
    auto retry = rpc::trade_order::mock::get_product_stat_info(
        [&](rpc::context&, const statistics_request& request, statistics_response& response) -> rpc::result_code_type {
          ++reads;
          fill_deals(request, response, 2, 121);
          RPC_RETURN_CODE(0);
        },
        route);
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE, update(test));
    CASE_EXPECT_EQ(0, writes);
    // 价格服尚未 tick，重试已经能解析到当前订单分片。
    CASE_EXPECT_EQ(0, update(test));
    CASE_EXPECT_EQ(6, reads);
    CASE_EXPECT_EQ(1, writes);
    const auto records = history(test);
    CASE_EXPECT_EQ(1U, records.size());
    if (records.size() == 1) {
      const auto& info =
          records.front().product_metric_blob_data().product_standard_price_summary().total_standard_price();
      CASE_EXPECT_EQ(111, info.standard_price());
      CASE_EXPECT_EQ(726, info.total_price());
    }
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_price, failed_notification_replays_the_persisted_cycle_without_recollecting) {
  with_market([](atfw::testing::runtime& test, global_price_manager&) {
    int reads = 0;
    auto query = rpc::trade_order::mock::get_product_stat_info(
        [&](rpc::context&, const statistics_request& request, statistics_response& response) -> rpc::result_code_type {
          ++reads;
          fill_deals(request, response, 2, 121);
          RPC_RETURN_CODE(0);
        });
    atfw::testing::transport_rule_handle reject;
    auto storage = test.db().mock_table("table_trade_product_price_pool");
    storage.on(atfw::testing::mock_db::op_type::kl_add_index, [&](atfw::testing::db_table_context&) {
      atfw::testing::transport_send_behavior failure;
      failure.immediate_error = atfw::atapp::EN_ATAPP_ERR_SEND_FAILED;
      reject = test.transport().add_rule(kOrders, static_cast<int32_t>(atfw::component::message_type::kInServerMessage),
                                         failure);
      return false;
    });
    CASE_EXPECT_EQ(atfw::atapp::EN_ATAPP_ERR_SEND_FAILED, update(test));
    reject.reset();
    const auto saved = history(test);
    CASE_EXPECT_EQ(1U, saved.size());
    if (saved.empty()) {
      return;
    }
    const auto& summary = saved.front().product_metric_blob_data().product_standard_price_summary();
    int sends = 0;
    auto sync = rpc::trade_order::mock::product_standard_price_sync(
        [&](rpc::context&, const notification& message, google::protobuf::Empty&) -> rpc::result_code_type {
          ++sends;
          CASE_EXPECT_EQ(5, message.product_standard_price_list_size());
          for (const auto& entry : message.product_standard_price_list()) {
            CASE_EXPECT_EQ(summary.SerializeAsString(), entry.standard_price_info().SerializeAsString());
          }
          RPC_RETURN_CODE(0);
        });
    CASE_EXPECT_EQ(0, update(test, kAuction));
    const auto deadline = std::chrono::steady_clock::now() + seconds{5};
    while (sends == 0 && std::chrono::steady_clock::now() < deadline) {
      test.pump_once();
    }
    CASE_EXPECT_EQ(0, update(test));
    CASE_EXPECT_EQ(3, reads);
    CASE_EXPECT_EQ(1, sends);
    CASE_EXPECT_EQ(1U,
                   test.db().calls("table_trade_product_price_pool", atfw::testing::mock_db::op_type::kl_add_index));
    CASE_EXPECT_EQ(5U, test.transport().outbound_count_to(kOrders));
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_price, order_handoff_during_write_replays_only_to_the_new_owner) {
  with_market([](atfw::testing::runtime& test, global_price_manager& manager) {
    auto query = rpc::trade_order::mock::get_product_stat_info(
        [](rpc::context&, const statistics_request& request, statistics_response& response) -> rpc::result_code_type {
          fill_deals(request, response, 2, 121);
          RPC_RETURN_CODE(0);
        });
    int writes = 0;
    auto storage = test.db().mock_table("table_trade_product_price_pool");
    storage.on(atfw::testing::mock_db::op_type::kl_add_index, [&](atfw::testing::db_table_context&) {
      if (++writes == 1) {
        replace_order_node(test);
      }
      return false;
    });
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE, update(test));
    CASE_EXPECT_EQ(1U, history(test).size());
    // 旧节点只收到三次统计查询。重试向新节点补发一次，不重复查询或写库。
    CASE_EXPECT_EQ(3U, test.transport().outbound_count_to(kOrders));
    CASE_EXPECT_EQ(0U, test.transport().outbound_count_to(kRemote));
    manager.reload();
    CASE_EXPECT_EQ(0, update(test));
    CASE_EXPECT_EQ(1, writes);
    CASE_EXPECT_EQ(3U, test.transport().outbound_count_to(kOrders));
    CASE_EXPECT_EQ(1U, test.transport().outbound_count_to(kRemote));
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_price, stop_during_shared_pool_collection_releases_the_inflight_settlement) {
  with_market([](atfw::testing::runtime& test, global_price_manager& manager) {
    int reads = 0;
    auto query =
        rpc::trade_order::mock::get_product_stat_info([&](rpc::context& ctx, const statistics_request& request,
                                                          statistics_response& response) -> rpc::result_code_type {
          fill_deals(request, response, 2, 80);
          if (++reads == 1) {
            // 两个市场共用价格池，首个请求等待成交统计时不能启动第二次结算。
            const auto auction = product(kAuction);
            CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_BUSY,
                           RPC_AWAIT_CODE_RESULT(manager.update_standard_price(ctx, auction, 0)));
            manager.stop();
            CASE_EXPECT_FALSE(manager.is_stopped());
          }
          RPC_RETURN_CODE(0);
        });
    int sends = 0;
    auto sync = rpc::trade_order::mock::product_standard_price_sync(
        [&](rpc::context&, const notification& message, google::protobuf::Empty&) -> rpc::result_code_type {
          ++sends;
          CASE_EXPECT_EQ(5, message.product_standard_price_list_size());
          RPC_RETURN_CODE(0);
        });
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE, update(test));
    CASE_EXPECT_TRUE(manager.is_stopped());
    CASE_EXPECT_EQ(0U,
                   test.db().calls("table_trade_product_price_pool", atfw::testing::mock_db::op_type::kl_add_index));
    CASE_EXPECT_EQ(0, sends);

    manager.ready();
    CASE_EXPECT_EQ(0, update(test, kAuction));
    const auto deadline = std::chrono::steady_clock::now() + seconds{5};
    while (sends == 0 && std::chrono::steady_clock::now() < deadline) {
      test.pump_once();
    }
    CASE_EXPECT_EQ(1U, history(test).size());
    CASE_EXPECT_EQ(1, sends);
    CASE_EXPECT_EQ(6, reads);
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_price, ownership_change_during_collection_prevents_a_stale_write) {
  with_market([](atfw::testing::runtime& test, global_price_manager& manager) {
    int writes = 0;
    auto storage = test.db().mock_table("table_trade_product_price_pool");
    storage.on(atfw::testing::mock_db::op_type::kl_add_index, [&](atfw::testing::db_table_context&) {
      ++writes;
      return false;
    });
    int requests = 0;
    auto query = rpc::trade_order::mock::get_product_stat_info(
        [&](rpc::context&, const statistics_request& request, statistics_response& response) -> rpc::result_code_type {
          fill_deals(request, response, 2, 80);
          if (++requests == 1) {
            test.discovery().remove_node(logic_config::me()->get_local_server_id());
            atfw::testing::mock_node replacement;
            replacement.set_id(kRemote)
                .set_name("replacement-price")
                .set_type_id(cfg::logic_discovery_selector_cfg::kTradesvrPriceFieldNumber)
                .set_type_name("tradesvr-price")
                .set_zone_id(1)
                .add_label("hpa_scaling_ready", "1");
            CASE_EXPECT_TRUE(test.discovery().add_node(replacement) != nullptr);
            configure_routing();
          }
          RPC_RETURN_CODE(0);
        });
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE, update(test));
    CASE_EXPECT_EQ(3, requests);
    CASE_EXPECT_EQ(0, writes);
    manager.reload();
    manager.tick();
    manager.stop();
    CASE_EXPECT_TRUE(manager.is_stopped());
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_price, non_owner_forwards_only_to_price_service_and_limits_hops) {
  with_market(
      [](atfw::testing::runtime& test, global_price_manager& manager) {
        int forwarded = 0;
        auto redirect = rpc::trade_price::mock::update_standard_price(
            [&](rpc::context&, const atfw::trade::SSTradePriceUpdateStandardPriceReq& request,
                atfw::trade::SSTradePriceUpdateStandardPriceRsp& response) -> rpc::result_code_type {
              ++forwarded;
              CASE_EXPECT_EQ(kAuction, request.trade_product_key().trade_market_id());
              CASE_EXPECT_EQ(1, request.ttl());
              response.set_result_code(PROJECT_NAMESPACE_ID::err::EN_SYS_BUSY);
              RPC_RETURN_CODE(0);
            });
        manager.tick();
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_BUSY, update(test, kAuction));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_RETRY_TIMES_EXCEED, update(test, kSales, 2));
        CASE_EXPECT_EQ(1, forwarded);
        manager.stop();
        CASE_EXPECT_TRUE(manager.is_stopped());
      },
      cfg::EN_TRADE_PRICE_METHOD_AUTO, false);
}
}  // namespace
