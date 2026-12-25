// Copyright 2026 atframework

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/config/com.struct.trade.config.pb.h>
#include <protocol/config/pb_header_v3.pb.h>
#include <protocol/config/trade_matchmaking.config.pb.h>
#include <protocol/pbdesc/svr.local.table.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <atframework/testing/mock_db.h>
#include <atframework/testing/mock_discovery.h>
#include <atframework/testing/mock_resource.h>
#include <atframework/testing/mock_ss.h>
#include <atframework/testing/raw_transport.h>
#include <atframework/testing/runtime.h>
#include <atframework/testing/ss_action.h>
#include <config/excel/config_manager.h>
#include <config/logic_config.h>
#include <frame/test_macros.h>
#include <gsl/select-gsl.h>
#include <logic/logic_server_setup.h>
#include <rpc/db/global_db_interface.atfw.gen.h>
#include <rpc/db/local_db_interface.atfw.gen.h>
#include <rpc/db/uuid.h>
#include <rpc/rpc_async_invoke.h>
#include <rpc/rpc_shared_message.h>
#include <rpc/trade_matchmaking/tradematchmakingservice.atfw.gen.h>
#include <rpc/trade_order/tradeorderservice.atfw.gen.h>
#include <rpc/transaction/dtcoordsvrservice.atfw.gen.h>
#include <time/time_utility.h>
#include <trade/sharding.h>
#include <utility/protobuf_mini_dumper.h>

#include <chrono>
#include <limits>
#include <set>
#include <string>
#include <unordered_map>

#include "logic/action/task_action_gm_do_on_off_recycle_product.h"
#include "logic/action/task_action_matchmaking_main_notify_replicated.h"
#include "logic/action/task_action_publish_fixed_purchase_order.h"
#include "logic/global_matchmaking_manager.h"

struct global_matchmaking_manager_test_accessor {
  static const auto& products() { return global_matchmaking_manager::me()->products_; }
  static const auto& timers() { return global_matchmaking_manager::me()->timers_; }
  static const auto& ready_products() { return global_matchmaking_manager::me()->ready_products_; }

  static void tick_for_timer(trade_matchmaking::time_point now) {
    global_matchmaking_manager::me()->preorder_tick_for_timer(now);
  }

  static void check_timers(trade_matchmaking::time_point now) {
    global_matchmaking_manager::me()->preorder_check_product_timer_lost(now, false);
  }

  static void remove_timer(const trade_matchmaking::product_key& key) {
    global_matchmaking_manager::me()->preorder_remove_product_timer(*products().at(key));
  }

  static void advance_timer(const trade_matchmaking::product_key& key, trade_matchmaking::time_point time) {
    global_matchmaking_manager::me()->preorder_insert_product_timer(products().at(key), time);
  }
};

namespace {
using atfw::util::time::time_utility;
using std::chrono::milliseconds;
using std::chrono::seconds;
constexpr milliseconds kTransactionTimeout{10500};
constexpr uint64_t kSender = 0x11000901;

template <class Action>
static void invoke(atfw::testing::runtime& test, gsl::string_view method,
                   const typename Action::rpc_request_type& request, typename Action::rpc_response_type& response) {
  atfw::testing::ss_action_invoke_options options{method};
  options.source.node_id = kSender;
  options.source.node_name = "trade-matchmaking-sender";
  options.source.source_task_id = 1;
  options.source.sequence = 1;
  auto first = test.transport().outbound_count();
  auto task = test.run_task("matchmaking_action", std::chrono::seconds{5},
                            [options, request](rpc::context& context) -> rpc::result_code_type {
                              return atfw::testing::invoke_ss_action<Action>(context, request, options);
                            });
  CASE_EXPECT_FALSE(task.empty());
  if (task.empty()) {
    return;
  }
  const auto result = test.wait(task, std::chrono::seconds{8});
  CASE_EXPECT_TRUE(result.task_exited);
  CASE_EXPECT_EQ(0, result.result_code);
  size_t replies = 0;
  for (size_t index = first; index < test.transport().outbound_count(); ++index) {
    const auto* sent = test.transport().outbound_at(index);
    if (sent == nullptr || sent->target_node_id != kSender) {
      continue;
    }
    atfw::SSMsg envelope;
    if (envelope.ParseFromArray(sent->payload.data(), static_cast<int>(sent->payload.size())) &&
        envelope.head().has_rpc_response() && envelope.head().sequence() == options.source.sequence) {
      CASE_EXPECT_EQ(0, envelope.head().error_code());
      CASE_EXPECT_TRUE(response.ParseFromString(envelope.body_bin()));
      ++replies;
    }
  }
  CASE_EXPECT_EQ(1U, replies);
}
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, rejects_invalid_recycle_product) {
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }
  atfw::testing::mock_node sender;
  sender.set_id(kSender).set_name("trade-matchmaking-sender").set_type_id(options.type_id);
  CASE_EXPECT_TRUE(test.discovery().add_node(sender) != nullptr);
  atfw::trade::SSMatchMakingDoOnOffRecycleProductReq request;
  request.set_on_off_switch(1);
  request.set_count(7);
  atfw::trade::SSMatchMakingDoOnOffRecycleProductRsp response;
  invoke<handle::trade_matchmaking::task_action_gm_do_on_off_recycle_product>(
      test, rpc::trade_matchmaking::packer::get_full_name_of_gm_do_on_off_recycle_product(), request, response);
  CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_PRODUCT, response.result_code());
  CASE_EXPECT_EQ(0, test.stop());
}

namespace coordinator = atfw::distributed_system;
namespace actions = handle::trade_matchmaking;
namespace methods = rpc::trade_matchmaking::packer;
namespace config_types = PROJECT_NAMESPACE_ID::config;
constexpr int32_t kArea = 1;
constexpr int32_t kMarket = 2;
constexpr int32_t kProduct = 301;
constexpr int32_t kCurrency = 101;
constexpr int32_t kItem = 100001;
constexpr int64_t kPurchase = 8001;
constexpr int64_t kSale = 9001;
constexpr int64_t kLargeQuantity = 2147483651LL;
constexpr int64_t kLargeAsk = 3000000000LL;
constexpr int64_t kLargeBid = 4000000000LL;
constexpr int64_t kLargePayment = 6442450953000000000LL;
constexpr int64_t kLargeBudget = 8589934604000000000LL;

static atfw::trade::DTradeMarketProductKey make_key() {
  atfw::trade::DTradeMarketProductKey key;
  key.set_area_code(kArea);
  key.set_trade_market_id(kMarket);
  key.set_trade_product_id(kProduct);
  return key;
}

static atfw::trade::DTradeOrderTicketMeta ticket(int64_t id, int64_t price, int64_t count, bool purchase,
                                                 bool fixed = false) {
  atfw::trade::DTradeOrderTicketMeta order;
  const auto now = time_utility::now();
  *order.mutable_trade_product_key() = make_key();
  order.set_trade_order_ticket_id(id);
  order.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
  protobuf_from_system_clock(*order.mutable_valid_begin_timestamp(), now - seconds{5});
  protobuf_from_system_clock(*order.mutable_valid_end_timestamp(), now + seconds{100});
  if (purchase) {
    order.set_slot_id(atfw::trade_api::get_purchase_slot_id(make_key(), 0));
    auto& buyer = *order.mutable_purchase_order();
    buyer.set_is_fixed(fixed);
    buyer.set_current_unit_price(price);
    buyer.set_left_item_count(count);
    buyer.set_origin_item_count(count);
    buyer.set_left_price(price * count);
    buyer.set_origin_price(price * count);
    buyer.mutable_user_key()->set_user_id(1001);
    buyer.mutable_user_key()->set_zone_id(1);
  } else {
    order.set_slot_id(atfw::trade_api::get_sales_slot_id(make_key(), 0));
    auto& seller = *order.mutable_sales_order();
    seller.set_unit_price(price);
    seller.set_unit_count(1);
    seller.set_left_item_count(count);
    seller.set_origin_item_count(count);
    seller.mutable_user_key()->set_user_id(1002);
    seller.mutable_user_key()->set_zone_id(1);
  }
  return order;
}

static void load_config(atfw::atapp::app&, logic_config&, logic_config::server_instance_config_ptr& output) {
  auto settings = atfw::util::memory::make_strong_rc<atfw::trade::config::tradesvr_matchmaking_cfg>();
  settings->set_quick_purchase_fetch_sales_order_count(10);
  settings->set_preorder_sales_order_fetch_count(100);
  settings->set_preorder_batch_product_count(5);
  settings->set_preorder_product_batch_task_count(10);
  settings->set_transaction_batch_task_count(10);
  settings->set_preorder_max_ttl(4);
  settings->set_max_matched_order_count(10);
  settings->set_global_task_count(5000);
  protobuf_from_chrono_duration(*settings->mutable_transaction_expired_time(), kTransactionTimeout);
  protobuf_from_chrono_duration(*settings->mutable_sales_order_timeout_pre(), seconds{2});
  protobuf_from_chrono_duration(*settings->mutable_quick_purchase_no_sales_wait(), seconds{2});
  output = atfw::util::memory::static_pointer_cast<google::protobuf::Message>(settings);
}

static void reload_market_discovery() {
  CASE_EXPECT_EQ(0, logic_server_last_common_module()->reload());
  auto& trade = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
  trade.clear_available_area_code();
  trade.add_available_area_code(kArea);
  trade.set_purchase_order_slot_count(1);
  trade.set_sales_order_slot_count(1);
}

template <class Run>
static void with_market(Run run, bool local_main = true, int64_t purchase_count_limit = 0) {
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss, atfw::testing::feature::db, atfw::testing::feature::resource};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }
  auto& manager = *global_matchmaking_manager::me();
  auto& resource = test.resource();
  auto cleanup = gsl::finally([&] {
    manager.stop();
    logic_config::me()->set_server_instance_config_loader(nullptr);
    resource.unbind();
    CASE_EXPECT_EQ(0, excel::config_manager::me()->reload());
    CASE_EXPECT_EQ(0, test.stop());
  });
  logic_config::me()->set_server_instance_config_loader(load_config);
  CASE_EXPECT_EQ(0, logic_config::me()->reload(*test.get_app()));
  auto add_node = [&](uint64_t id, gsl::string_view name, uint64_t type, gsl::string_view type_name) {
    atfw::testing::mock_node node;
    node.set_id(id).set_name(name).set_type_id(type).set_type_name(type_name).set_zone_id(1).add_label(
        "hpa_scaling_ready", "1");
    CASE_EXPECT_TRUE(test.discovery().add_node(node) != nullptr);
  };
  add_node(kSender, "trade-matchmaking-sender", options.type_id, "sender");
  using selector = config_types::logic_discovery_selector_cfg;
  add_node(0x11000902, "orders", selector::kTradesvrOrderFieldNumber, "tradesvr-order");
  add_node(0x1B0001, "coordinator", selector::kDtcoordFieldNumber, "dtcoordsvr");
  if (local_main) {
    add_node(logic_config::me()->get_local_server_id(), logic_config::me()->get_local_server_name(),
             selector::kTradesvrMatchmakingFieldNumber, "tradesvr-matchmaking");
  } else {
    add_node(0x11000903, "main", selector::kTradesvrMatchmakingFieldNumber, "tradesvr-matchmaking");
  }
  reload_market_discovery();
  resource.bind();
  auto set_table = [&](const char* file, const google::protobuf::Message& row) {
    org::xresloader::pb::xresloader_datablocks table;
    table.mutable_header()->set_hash_code("1");
    table.add_data_block(row.SerializeAsString());
    resource.set_file(file, table.SerializeAsString());
  };
  config_types::ExcelTradeMarket market;
  market.set_id(kMarket);
  market.set_market_type(config_types::EN_TRADE_MARKET_TYPE_HOMOGENEOUS);
  market.set_currency_type(kCurrency);
  market.add_ticket_type(config_types::EN_TRADE_TICKET_TYPE_FIXED);
  market.add_ticket_type(config_types::EN_TRADE_TICKET_TYPE_PURCHASE);
  set_table("trade_market.bytes", market);
  config_types::ExcelTradeCommodity commodity;
  commodity.set_market_id(kMarket);
  commodity.set_id(kProduct);
  commodity.set_item_id(kItem);
  commodity.set_is_on_shelf(true);
  commodity.set_order_valid_time(1);
  commodity.set_purchase_count_limit(purchase_count_limit);
  set_table("trade_commodity.bytes", commodity);
  config_types::ExcelTradeValidTime validity;
  validity.set_id(1);
  protobuf_from_chrono_duration(*validity.mutable_po_valid_time(), seconds{300});
  set_table("trade_valid_time.bytes", validity);
  resource.set_version("matchmaking-test");
  CASE_EXPECT_EQ(0, excel::config_manager::me()->reload());
  test.db().register_message_type<PROJECT_NAMESPACE_ID::table_uuid_allocator>();
  test.db().register_message_type<PROJECT_NAMESPACE_ID::table_trade_matchmaking_recycle>();
  CASE_EXPECT_EQ(0, manager.init());
  manager.ready();
  run(test);
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, reload_keeps_existing_products_and_timers) {
  with_market([](atfw::testing::runtime&) {
    using access = global_matchmaking_manager_test_accessor;
    auto& manager = *global_matchmaking_manager::me();
    const auto& products = access::products();
    const auto& ready = access::ready_products();
    const auto key = make_key();
    auto added = key;
    added.set_area_code(kArea + 1);
    CASE_EXPECT_EQ(1U, products.count(key));
    CASE_EXPECT_EQ(1U, ready.size());
    CASE_EXPECT_EQ(0U, access::timers().size());
    if (products.count(key) == 0 || ready.empty()) {
      return;
    }

    const auto* entry = &products.at(key);
    const auto product = *entry;
    const auto recycle = product->recycle;
    CASE_EXPECT_TRUE(recycle != nullptr);
    const auto due = product->timer_deadline - seconds{1};
    access::advance_timer(key, due);
    CASE_EXPECT_EQ(1U, ready.size());
    if (ready.empty()) {
      return;
    }
    const auto* timer = &ready.front();

    auto& trade = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
    trade.add_available_area_code(added.area_code());
    manager.reload();
    CASE_EXPECT_EQ(2U, products.size());
    CASE_EXPECT_EQ(1U, products.count(added));
    CASE_EXPECT_TRUE(products.count(key) != 0 && entry == &products.at(key));
    CASE_EXPECT_EQ(2U, ready.size());
    trade.mutable_available_area_code()->RemoveLast();
    manager.reload();
    CASE_EXPECT_EQ(1U, products.size());
    CASE_EXPECT_EQ(0U, products.count(added));
    CASE_EXPECT_EQ(1U, ready.size());
    CASE_EXPECT_EQ(0U, access::timers().size());
    CASE_EXPECT_EQ(1U, products.count(key));
    if (products.count(key) != 0 && !ready.empty()) {
      CASE_EXPECT_TRUE(entry == &products.at(key));
      CASE_EXPECT_TRUE(product == products.at(key));
      CASE_EXPECT_TRUE(recycle == product->recycle);
      CASE_EXPECT_TRUE(timer == &ready.front());
      CASE_EXPECT_TRUE(due == product->timer_deadline);
      CASE_EXPECT_TRUE(product == ready.front());
    }
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, earlier_timer_replaces_only_once_and_stop_releases_product) {
  with_market([](atfw::testing::runtime&) {
    using access = global_matchmaking_manager_test_accessor;
    auto& manager = *global_matchmaking_manager::me();
    const auto key = make_key();
    const auto product = access::products().at(key);
    const auto now = time_utility::now();
    access::remove_timer(key);
    access::advance_timer(key, now + std::chrono::hours{24 * 180});
    const auto original = product->timer;
    CASE_EXPECT_FALSE(original.expired());
    const auto due = now + seconds{2};
    access::advance_timer(key, due);
    CASE_EXPECT_TRUE(original.expired());
    const auto replacement = product->timer;
    CASE_EXPECT_FALSE(replacement.expired());
    access::advance_timer(key, due + seconds{1});
    manager.reload();
    CASE_EXPECT_TRUE(replacement.lock() == product->timer.lock());
    CASE_EXPECT_TRUE(product->timer_deadline == due);
    CASE_EXPECT_EQ(1U, access::timers().size());
    CASE_EXPECT_TRUE(access::ready_products().empty());

    manager.stop();
    CASE_EXPECT_TRUE(replacement.expired());
    CASE_EXPECT_EQ(0U, access::timers().size());
    CASE_EXPECT_TRUE(access::ready_products().empty());
    CASE_EXPECT_EQ(1, product.use_count());
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, expired_products_survive_batch_limit_and_reload) {
  with_market([](atfw::testing::runtime& test) {
    using access = global_matchmaking_manager_test_accessor;
    auto& manager = *global_matchmaking_manager::me();
    auto& trade = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
    for (int32_t area = kArea + 1; area <= kArea + 5; ++area) {
      trade.add_available_area_code(area);
    }
    manager.reload();
    const auto start = std::chrono::time_point_cast<seconds>(time_utility::now()) + seconds{1};
    const auto due = start + milliseconds{50};
    const auto dispatch = start + milliseconds{100};
    for (const auto& entry : access::products()) {
      access::remove_timer(entry.first);
      access::advance_timer(entry.first, due);
    }
    std::set<int32_t> fetched;
    auto fetch = rpc::trade_order::mock::fetch_sales_order(
        [&](rpc::context&, const atfw::trade::SSTradeOrderFetchSalesOrderReq& request,
            atfw::trade::SSTradeOrderFetchSalesOrderRsp&) -> rpc::result_code_type {
          CASE_EXPECT_TRUE(fetched.insert(request.product_key().area_code()).second);
          RPC_RETURN_CODE(0);
        });
    auto wait_for_reschedule = [&](size_t count) {
      const auto deadline = std::chrono::steady_clock::now() + seconds{5};
      while (access::timers().size() < count && std::chrono::steady_clock::now() < deadline) {
        test.pump_once();
      }
      CASE_EXPECT_EQ(count, access::timers().size());
      CASE_EXPECT_EQ(count, fetched.size());
    };
    access::tick_for_timer(dispatch - milliseconds{1});
    CASE_EXPECT_EQ(6U, access::timers().size());
    CASE_EXPECT_TRUE(access::ready_products().empty());
    access::tick_for_timer(dispatch);
    wait_for_reschedule(5);
    CASE_EXPECT_EQ(1U, access::ready_products().size());
    manager.reload();
    CASE_EXPECT_EQ(1U, access::ready_products().size());
    access::tick_for_timer(dispatch);
    wait_for_reschedule(6);
    CASE_EXPECT_TRUE(access::ready_products().empty());
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, busy_preorder_product_is_requeued_once_and_runs_after_release) {
  with_market([](atfw::testing::runtime& test) {
    using access = global_matchmaking_manager_test_accessor;
    const auto key = make_key();
    auto product = access::products().at(key);
    access::remove_timer(key);
    const auto due = std::chrono::time_point_cast<seconds>(time_utility::now()) + seconds{2};
    access::advance_timer(key, due);
    int fetches = 0;
    auto fetch = rpc::trade_order::mock::fetch_sales_order(
        [&](rpc::context&, const atfw::trade::SSTradeOrderFetchSalesOrderReq& request,
            atfw::trade::SSTradeOrderFetchSalesOrderRsp&) -> rpc::result_code_type {
          CASE_EXPECT_EQ(key.trade_product_id(), request.product_key().trade_product_id());
          ++fetches;
          RPC_RETURN_CODE(0);
        });
    product->owner_task_id = 123;
    access::tick_for_timer(due);
    const auto retry = product->timer_deadline;
    CASE_EXPECT_TRUE(retry > due);
    CASE_EXPECT_EQ(1U, access::timers().size());
    CASE_EXPECT_TRUE(access::ready_products().empty());
    CASE_EXPECT_EQ(123U, product->owner_task_id);
    CASE_EXPECT_EQ(0, fetches);

    product->owner_task_id = 0;
    access::tick_for_timer(retry);
    const auto deadline = std::chrono::steady_clock::now() + seconds{5};
    while (access::timers().size() == 0 && std::chrono::steady_clock::now() < deadline) {
      test.pump_once();
    }
    CASE_EXPECT_EQ(1, fetches);
    CASE_EXPECT_EQ(0U, product->owner_task_id);
    CASE_EXPECT_EQ(1U, access::timers().size());
    CASE_EXPECT_TRUE(access::ready_products().empty());
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, failed_preorder_start_during_stop_does_not_retain_product) {
  with_market([](atfw::testing::runtime&) {
    using access = global_matchmaking_manager_test_accessor;
    auto& manager = *global_matchmaking_manager::me();
    const auto product = access::products().at(make_key());
    auto failure = rpc::unit_test::mock_async_invoke([&](gsl::string_view name, trade_matchmaking::duration&) -> int {
      if (name != "trade.preorder") {
        return 0;
      }
      manager.stop();
      return PROJECT_NAMESPACE_ID::err::EN_SYS_SERVER_SHUTDOWN;
    });
    manager.tick();
    CASE_EXPECT_TRUE(manager.is_stopped());
    CASE_EXPECT_TRUE(access::products().empty());
    CASE_EXPECT_TRUE(access::ready_products().empty());
    CASE_EXPECT_EQ(0U, access::timers().size());
    CASE_EXPECT_EQ(1, product.use_count());
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, tick_releases_preorder_timer_after_discovery_rebuild) {
  with_market([](atfw::testing::runtime& test) {
    using access = global_matchmaking_manager_test_accessor;
    const auto product = access::products().at(make_key());
    const auto local = logic_config::me()->get_local_server_id();
    CASE_EXPECT_EQ(local, product->main_node_id);
    CASE_EXPECT_TRUE(product->recycle != nullptr);
    CASE_EXPECT_EQ(1U, access::ready_products().size());

    test.discovery().remove_node(local);
    constexpr uint64_t replacement = 0x11000903;
    atfw::testing::mock_node node;
    node.set_id(replacement)
        .set_name("replacement")
        .set_type_id(config_types::logic_discovery_selector_cfg::kTradesvrMatchmakingFieldNumber)
        .set_type_name("tradesvr-matchmaking")
        .set_zone_id(1)
        .add_label("hpa_scaling_ready", "1");
    CASE_EXPECT_TRUE(test.discovery().add_node(node) != nullptr);
    reload_market_discovery();
    const auto offset = time_utility::get_global_now_offset();
    auto restore = gsl::finally([offset] { time_utility::set_global_now_offset(offset); });
    time_utility::set_global_now_offset(offset + seconds{2});
    global_matchmaking_manager::me()->tick();
    CASE_EXPECT_EQ(replacement, product->main_node_id);
    CASE_EXPECT_TRUE(product->recycle == nullptr);
    CASE_EXPECT_TRUE(access::ready_products().empty());
    CASE_EXPECT_EQ(0U, access::timers().size());
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, reload_detaches_timer_when_main_node_is_lost) {
  with_market([](atfw::testing::runtime& test) {
    using access = global_matchmaking_manager_test_accessor;
    const auto key = make_key();
    const auto& products = access::products();
    CASE_EXPECT_EQ(1U, products.count(key));
    if (products.count(key) == 0) {
      return;
    }
    const auto product = products.at(key);
    const auto local_id = logic_config::me()->get_local_server_id();
    CASE_EXPECT_EQ(local_id, product->main_node_id);
    test.discovery().remove_node(local_id);
    reload_market_discovery();
    global_matchmaking_manager::me()->reload();
    CASE_EXPECT_EQ(0U, product->main_node_id);
    CASE_EXPECT_TRUE(product->recycle == nullptr);
    CASE_EXPECT_TRUE(access::ready_products().empty());
    CASE_EXPECT_EQ(0U, access::timers().size());

    atfw::testing::mock_node node;
    node.set_id(local_id)
        .set_name(logic_config::me()->get_local_server_name())
        .set_type_id(config_types::logic_discovery_selector_cfg::kTradesvrMatchmakingFieldNumber)
        .set_type_name("tradesvr-matchmaking")
        .set_zone_id(1)
        .add_label("hpa_scaling_ready", "1");
    CASE_EXPECT_TRUE(test.discovery().add_node(node) != nullptr);
    reload_market_discovery();
    global_matchmaking_manager::me()->reload();
    CASE_EXPECT_EQ(1U, products.count(key));
    CASE_EXPECT_EQ(local_id, product->main_node_id);
    CASE_EXPECT_TRUE(product->recycle != nullptr);
    CASE_EXPECT_EQ(1U, access::ready_products().size());
    CASE_EXPECT_EQ(0U, access::timers().size());
  });
}

static atfw::trade::SSMatchMakingPublishFixedPurchaseOrderRsp publish(atfw::testing::runtime& test,
                                                                      const atfw::trade::DTradeOrderTicketMeta& buyer) {
  atfw::trade::SSMatchMakingPublishFixedPurchaseOrderReq request;
  *request.mutable_order() = buyer;
  request.mutable_order()->set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_UNPROCESSED);
  request.set_is_fixed(buyer.purchase_order().is_fixed());
  atfw::trade::SSMatchMakingPublishFixedPurchaseOrderRsp response;
  invoke<actions::task_action_publish_fixed_purchase_order>(
      test, methods::get_full_name_of_publish_fixed_purchase_order(), request, response);
  return response;
}
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, purchase_limit_rejects_excess_before_fetch_and_accepts_the_exact_limit) {
  with_market(
      [](atfw::testing::runtime& test) {
        int fetched = 0;
        auto fetch = rpc::trade_order::mock::fetch_sales_order(
            [&](rpc::context&, const atfw::trade::SSTradeOrderFetchSalesOrderReq&,
                atfw::trade::SSTradeOrderFetchSalesOrderRsp&) -> rpc::result_code_type {
              ++fetched;
              RPC_RETURN_CODE(0);
            });
        const auto sent = test.transport().outbound_count();
        auto excess = publish(test, ticket(kPurchase, 100, 4, true, true));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MATCHMAKINT_INTERAL_ERROR, excess.result_code());
        CASE_EXPECT_FALSE(excess.has_matchmaking_info());
        CASE_EXPECT_EQ(0, fetched);
        CASE_EXPECT_EQ(sent + 1, test.transport().outbound_count());

        auto allowed = publish(test, ticket(kPurchase + 1, 100, 3, true));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MATCHMAKINT_QUICK_NOT_MATCHED, allowed.result_code());
        CASE_EXPECT_EQ(1, fetched);
        CASE_EXPECT_EQ(3, allowed.matchmaking_info().origin_count());
      },
      true, 3);
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, invalid_fixed_purchase_neither_fetches_nor_cancels_the_ticket) {
  with_market([](atfw::testing::runtime& test) {
    auto check = [&](const atfw::trade::DTradeOrderTicketMeta& buyer) {
      atfw::trade::SSMatchMakingPublishFixedPurchaseOrderReq request;
      *request.mutable_order() = buyer;
      request.set_is_fixed(true);
      atfw::trade::SSMatchMakingPublishFixedPurchaseOrderRsp response;
      const auto sent = test.transport().outbound_count();
      invoke<actions::task_action_publish_fixed_purchase_order>(
          test, methods::get_full_name_of_publish_fixed_purchase_order(), request, response);
      CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MATCHMAKINT_INTERAL_ERROR, response.result_code());
      CASE_EXPECT_FALSE(response.has_matchmaking_info());
      // 只允许向调用方回包，不能查卖单、发起事务或撤销原订单。
      CASE_EXPECT_EQ(sent + 1, test.transport().outbound_count());
    };
    check(ticket(kPurchase, 100, 1, true, false));
    check(ticket(kSale, 100, 1, false));
    auto buyer = ticket(kPurchase, 100, 1, true, true);
    buyer.mutable_purchase_order()->set_left_price(0);
    check(buyer);
    buyer.mutable_purchase_order()->set_left_price(100);
    protobuf_from_system_clock(*buyer.mutable_valid_end_timestamp(), time_utility::now() - seconds{1});
    check(buyer);
    buyer = ticket(kPurchase, 100, 1, true, true);
    buyer.mutable_trade_product_key()->set_trade_product_id(kProduct + 1);
    check(buyer);
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, no_sales_cancels_only_fixed_and_throttles_same_budget) {
  with_market([](atfw::testing::runtime& test) {
    int fetched = 0;
    int cancelled = 0;
    auto fetch = rpc::trade_order::mock::fetch_sales_order(
        [&](rpc::context& ctx, const atfw::trade::SSTradeOrderFetchSalesOrderReq& request,
            atfw::trade::SSTradeOrderFetchSalesOrderRsp&) -> rpc::result_code_type {
          ++fetched;
          CASE_EXPECT_EQ(1, request.slot_ids_size());
          CASE_EXPECT_EQ(300, request.price_id_bound_info().bound_max().price());
          // 等待卖单期间收到重复发布，不能取消正在撮合的原订单。
          global_matchmaking_manager::publish_request duplicate;
          *duplicate.mutable_order() = ticket(kPurchase, 100, 3, true, true);
          duplicate.set_is_fixed(true);
          global_matchmaking_manager::publish_response response;
          const auto result = RPC_AWAIT_CODE_RESULT(
              global_matchmaking_manager::me()->matchmaking_for_publish_purchase_order(ctx, duplicate, response));
          CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PURCHASE_SYSTEM_BUSY, result);
          CASE_EXPECT_EQ(0, cancelled);
          RPC_RETURN_CODE(0);
        });
    auto cancel =
        rpc::trade_order::mock::cancel_order([&](rpc::context&, const atfw::trade::SSTradeOrderCancelOrderReq& request,
                                                 atfw::trade::SSTradeOrderCancelOrderRsp&) -> rpc::result_code_type {
          ++cancelled;
          CASE_EXPECT_EQ(kPurchase, request.ticket_key().trade_order_ticket_id());
          CASE_EXPECT_EQ(kArea, request.ticket_key().area_code());
          CASE_EXPECT_EQ(atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder, request.ticket_key().order_type());
          RPC_RETURN_CODE(0);
        });
    auto response = publish(test, ticket(kPurchase, 100, 3, true, true));
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MATCHMAKINT_QUICK_NOT_MATCHED, response.result_code());
    CASE_EXPECT_EQ(300, response.matchmaking_info().origin_price());
    CASE_EXPECT_EQ(3, response.matchmaking_info().origin_count());
    CASE_EXPECT_EQ(0, response.matchmaking_info().confirmation_count());
    auto ordinary = publish(test, ticket(kPurchase + 1, 100, 3, true));
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MATCHMAKINT_QUICK_NOT_MATCHED, ordinary.result_code());
    // 单价更高但总预算更低，仍由上次查询覆盖。
    auto cheaper = publish(test, ticket(kPurchase + 2, 125, 2, true));
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MATCHMAKINT_QUICK_NOT_MATCHED, cheaper.result_code());
    CASE_EXPECT_EQ(250, cheaper.matchmaking_info().origin_price());
    CASE_EXPECT_EQ(1, fetched);
    CASE_EXPECT_EQ(1, cancelled);
    using access = global_matchmaking_manager_test_accessor;
    const auto& cache = access::products().at(make_key())->no_sales_until;
    CASE_EXPECT_EQ(1U, cache.count(300));
    if (cache.count(300) != 0) {
      access::check_timers(cache.at(300));
      CASE_EXPECT_TRUE(cache.empty());
    }
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, no_sales_does_not_cover_higher_budgets_or_incomplete_pages) {
  with_market([](atfw::testing::runtime& test) {
    int fetched = 0;
    auto fetch = rpc::trade_order::mock::fetch_sales_order(
        [&](rpc::context&, const atfw::trade::SSTradeOrderFetchSalesOrderReq& request,
            atfw::trade::SSTradeOrderFetchSalesOrderRsp& response) -> rpc::result_code_type {
          ++fetched;
          const auto& bounds = request.price_id_bound_info();
          CASE_EXPECT_EQ(1, bounds.count());
          CASE_EXPECT_EQ(fetched == 1 ? 100 : 200, bounds.bound_max().price());
          if (fetched == 2) {
            // 本页唯一的卖单落在临期保护窗口内，后续页仍可能有可成交的卖单。
            auto* sale = response.add_orders();
            *sale = ticket(kSale, 150, 1, false);
            protobuf_from_system_clock(*sale->mutable_valid_end_timestamp(), time_utility::now() + seconds{1});
            response.set_has_more_data(true);
          }
          RPC_RETURN_CODE(0);
        });
    const auto& cache = global_matchmaking_manager_test_accessor::products().at(make_key())->no_sales_until;
    const auto first = publish(test, ticket(kPurchase, 100, 1, true));
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MATCHMAKINT_QUICK_NOT_MATCHED, first.result_code());
    CASE_EXPECT_EQ(1U, cache.count(100));
    const auto incomplete = publish(test, ticket(kPurchase + 1, 200, 1, true));
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MATCHMAKINT_QUICK_NOT_MATCHED, incomplete.result_code());
    CASE_EXPECT_EQ(2, fetched);
    CASE_EXPECT_EQ(0U, cache.count(200));
    const auto complete = publish(test, ticket(kPurchase + 2, 200, 1, true));
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MATCHMAKINT_QUICK_NOT_MATCHED, complete.result_code());
    CASE_EXPECT_EQ(3, fetched);
    CASE_EXPECT_EQ(1U, cache.size());
    CASE_EXPECT_EQ(1U, cache.count(200));
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, incomplete_empty_sales_query_visits_other_nodes_and_retries_immediately) {
  with_market([](atfw::testing::runtime& test) {
    atfw::testing::mock_node extra;
    extra.set_id(0x11000904)
        .set_name("other-orders")
        .set_type_id(config_types::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber)
        .set_type_name("tradesvr-order")
        .set_zone_id(1)
        .add_label("hpa_scaling_ready", "1");
    CASE_EXPECT_TRUE(test.discovery().add_node(extra) != nullptr);
    reload_market_discovery();
    logic_config::me()->mutable_logic_cfg()->mutable_trade()->set_sales_order_slot_count(32);
    int fetched = 0;
    auto fetch = rpc::trade_order::mock::fetch_sales_order(
        [&](rpc::context&, const atfw::trade::SSTradeOrderFetchSalesOrderReq& request,
            atfw::trade::SSTradeOrderFetchSalesOrderRsp& response) -> rpc::result_code_type {
          CASE_EXPECT_GT(request.slot_ids_size(), 0);
          ++fetched;
          if (fetched == 1 || fetched == 4) {
            response.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY);
          } else if (fetched == 3 && !request.slot_ids().empty()) {
            auto* sale = response.add_orders();
            *sale = ticket(kSale, 80, 1, false);
            sale->set_slot_id(request.slot_ids(0));
          }
          RPC_RETURN_CODE(0);
        });
    const auto& cache = global_matchmaking_manager_test_accessor::products().at(make_key())->no_sales_until;
    const auto partial = publish(test, ticket(kPurchase, 100, 1, true));
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY, partial.result_code());
    CASE_EXPECT_EQ(2, fetched);
    CASE_EXPECT_TRUE(cache.empty());
    // The ready shard returns a sale, but another buyer gets the lock first.
    int locks = 0;
    auto lost_lock = rpc::trade_order::mock::fetch_try_lock(
        [&](rpc::context&, const atfw::trade::SSTradeOrderFetchLockOrderReq&,
            atfw::trade::SSTradeOrderFetchLockOrderRsp&) -> rpc::result_code_type {
          ++locks;
          RPC_RETURN_CODE(0);
        });
    const auto lost = publish(test, ticket(kPurchase + 1, 100, 1, true));
    CASE_EXPECT_EQ(1, locks);
    CASE_EXPECT_EQ(4, fetched);
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY, lost.result_code());
    CASE_EXPECT_EQ(0, lost.matchmaking_info().confirmation_count());
    CASE_EXPECT_TRUE(cache.empty());

    const auto complete = publish(test, ticket(kPurchase + 2, 100, 1, true));
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MATCHMAKINT_QUICK_NOT_MATCHED, complete.result_code());
    CASE_EXPECT_EQ(6, fetched);
    CASE_EXPECT_EQ(1U, cache.count(100));
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, no_sales_keeps_only_distinct_budget_and_expiry_ranges) {
  with_market([](atfw::testing::runtime&) {
    auto& product = *global_matchmaking_manager_test_accessor::products().at(make_key());
    const auto& cache = product.no_sales_until;
    const auto now = time_utility::now();
    product.record_no_sales(300, now, now + seconds{2});
    product.record_no_sales(100, now, now + seconds{5});
    product.record_no_sales(200, now, now + seconds{4});
    product.record_no_sales(150, now, now + seconds{3});
    CASE_EXPECT_EQ(3U, cache.size());
    CASE_EXPECT_EQ(0U, cache.count(150));
    CASE_EXPECT_TRUE(product.is_no_sales_cached(150, now + seconds{3}));
    CASE_EXPECT_FALSE(product.is_no_sales_cached(150, now + seconds{4}));
    CASE_EXPECT_TRUE(product.is_no_sales_cached(100, now + seconds{4}));

    // 新记录覆盖 100 和 200，仍需保留预算上限更高的 300。
    product.record_no_sales(250, now, now + seconds{5});
    CASE_EXPECT_EQ(2U, cache.size());
    CASE_EXPECT_EQ(1U, cache.count(250));
    CASE_EXPECT_EQ(1U, cache.count(300));
    product.record_no_sales(250, now, now + seconds{6});
    product.record_no_sales(250, now, now + seconds{3});
    CASE_EXPECT_TRUE(product.is_no_sales_cached(250, now + seconds{5}));
    CASE_EXPECT_FALSE(product.is_no_sales_cached(251, now + seconds{2}));
    product.clear_expired_no_sales(now + seconds{2});
    CASE_EXPECT_EQ(1U, cache.size());
    CASE_EXPECT_EQ(1U, cache.count(250));
    product.record_no_sales(400, now + seconds{6}, now + seconds{6});
    CASE_EXPECT_TRUE(cache.empty());
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, no_sales_caches_largest_budget_of_pending_batch) {
  with_market([](atfw::testing::runtime& test) {
    int fetched = 0;
    auto fetch = rpc::trade_order::mock::fetch_sales_order(
        [&](rpc::context&, const atfw::trade::SSTradeOrderFetchSalesOrderReq& request,
            atfw::trade::SSTradeOrderFetchSalesOrderRsp&) -> rpc::result_code_type {
          ++fetched;
          const auto& bounds = request.price_id_bound_info();
          CASE_EXPECT_EQ(fetched == 1 ? 100 : 300, bounds.bound_max().price());
          CASE_EXPECT_EQ(fetched == 1 ? 1 : 3, bounds.count());
          RPC_RETURN_CODE(0);
        });
    auto start = [&test](int64_t id, int64_t price, int64_t count) {
      return test.run_task("purchase", seconds{5}, [id, price, count](rpc::context& ctx) -> rpc::result_code_type {
        global_matchmaking_manager::publish_request request;
        *request.mutable_order() = ticket(id, price, count, true);
        global_matchmaking_manager::publish_response response;
        const auto result = RPC_AWAIT_CODE_RESULT(
            global_matchmaking_manager::me()->matchmaking_for_publish_purchase_order(ctx, request, response));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MATCHMAKINT_QUICK_NOT_MATCHED, result);
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MATCHMAKINT_QUICK_NOT_MATCHED, response.result_code());
        RPC_RETURN_CODE(0);
      });
    };
    // 首个请求等待订单服回包时，后两个请求进入同一批次。
    const auto first = start(kPurchase, 100, 1);
    const auto second = start(kPurchase + 1, 200, 1);
    const auto third = start(kPurchase + 2, 150, 2);
    for (const auto* task : {&first, &second, &third}) {
      const auto result = test.wait(*task, seconds{8});
      CASE_EXPECT_TRUE(result.task_exited);
      CASE_EXPECT_EQ(0, result.result_code);
    }
    CASE_EXPECT_EQ(2, fetched);
    const auto& cache = global_matchmaking_manager_test_accessor::products().at(make_key())->no_sales_until;
    CASE_EXPECT_EQ(1U, cache.size());
    CASE_EXPECT_EQ(1U, cache.count(300));
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, subsecond_order_validity_and_sales_cutoff) {
  const auto start = std::chrono::system_clock::time_point{seconds{100}} + milliseconds{300};
  const auto end = start + seconds{2};
  auto sale = ticket(kSale, 80, 1, false);
  auto buyer = ticket(kPurchase, 100, 1, true);
  for (auto* order : {&sale, &buyer}) {
    protobuf_from_system_clock(*order->mutable_valid_begin_timestamp(), start);
    protobuf_from_system_clock(*order->mutable_valid_end_timestamp(), end);
    CASE_EXPECT_FALSE(trade_matchmaking::is_trading(*order, start - milliseconds{1}));
    CASE_EXPECT_TRUE(trade_matchmaking::is_trading(*order, start));
    CASE_EXPECT_TRUE(trade_matchmaking::is_trading(*order, end - milliseconds{1}));
    CASE_EXPECT_FALSE(trade_matchmaking::is_trading(*order, end));
  }
  constexpr milliseconds cutoff{250};
  CASE_EXPECT_TRUE(trade_matchmaking::is_trading(sale, end - cutoff - milliseconds{1}, cutoff));
  CASE_EXPECT_FALSE(trade_matchmaking::is_trading(sale, end - cutoff, cutoff));
  CASE_EXPECT_TRUE(trade_matchmaking::is_trading(buyer, end - cutoff, cutoff));
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, full_budget_and_partial_purchase_use_total_cost) {
  auto cheap = ticket(kSale, 70, 2, false);
  auto expensive = ticket(kSale + 1, 160, 1, false);
  auto buyer = ticket(kPurchase, 100, 3, true, true);
  trade_matchmaking::orders sales{&expensive, &cheap};
  trade_matchmaking::sort_orders_by_price_time(sales);
  auto matched = trade_matchmaking::matchmaking_orders(sales, {&buyer}, true, 2);
  CASE_EXPECT_EQ(1U, matched.size());
  if (matched.size() != 1) {
    return;
  }
  CASE_EXPECT_EQ(2U, matched.front().pairs.size());
  if (matched.front().pairs.size() == 2) {
    CASE_EXPECT_EQ(140, matched.front().pairs[0].price());
    CASE_EXPECT_EQ(160, matched.front().pairs[1].price());
  }
  expensive.mutable_sales_order()->set_unit_price(161);
  matched = trade_matchmaking::matchmaking_orders(sales, {&buyer}, true, 2);
  CASE_EXPECT_EQ(1U, matched.size());
  if (matched.size() == 1) {
    CASE_EXPECT_EQ(1U, matched.front().pairs.size());
    if (!matched.front().pairs.empty()) {
      CASE_EXPECT_EQ(2, matched.front().pairs.front().count);
      CASE_EXPECT_EQ(140, matched.front().pairs.front().price());
    }
  }
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, quick_purchase_retries_from_partially_consumed_sale) {
  auto cheap = ticket(kSale, 70, 3, false);
  auto expensive = ticket(kSale + 1, 161, 1, false);
  auto first = ticket(kPurchase, 70, 1, true, true);
  auto second = ticket(kPurchase + 1, 100, 3, true, true);
  auto third = ticket(kPurchase + 2, 161, 1, true, true);
  const auto matched = trade_matchmaking::matchmaking_orders({&cheap, &expensive}, {&first, &second, &third}, true, 2);
  CASE_EXPECT_EQ(3U, matched.size());
  if (matched.size() != 3) {
    return;
  }
  for (const auto& match : matched) {
    CASE_EXPECT_EQ(1U, match.pairs.size());
    if (match.pairs.size() != 1) {
      return;
    }
  }
  CASE_EXPECT_TRUE(matched[0].pairs.front().sales == &cheap);
  CASE_EXPECT_EQ(1, matched[0].pairs.front().count);
  CASE_EXPECT_TRUE(matched[1].pairs.front().sales == &cheap);
  CASE_EXPECT_EQ(2, matched[1].pairs.front().count);
  CASE_EXPECT_TRUE(matched[2].pairs.front().sales == &expensive);
  CASE_EXPECT_EQ(1, matched[2].pairs.front().count);
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, preorder_retains_unfilled_buyers_and_discards_unaffordable_bids) {
  auto first = ticket(kSale, 100, 3, false);
  auto second = ticket(kSale + 1, 100, 3, false);
  auto low = ticket(kPurchase, 99, 3, true);
  auto one = ticket(kPurchase + 1, 100, 1, true);
  auto two = ticket(kPurchase + 2, 100, 2, true);
  const auto matched = trade_matchmaking::matchmaking_orders({&first, &second}, {&low, &one, &two}, false, 1);
  CASE_EXPECT_EQ(2U, matched.size());
  std::set<int64_t> filled;
  for (const auto& match : matched) {
    CASE_EXPECT_EQ(1U, match.pairs.size());
    for (const auto& pair : match.pairs) {
      CASE_EXPECT_TRUE(filled.insert(pair.purchase->trade_order_ticket_id()).second);
      CASE_EXPECT_EQ(pair.purchase->purchase_order().left_item_count(), pair.count);
    }
  }
  CASE_EXPECT_EQ(1U, filled.count(kPurchase + 1));
  CASE_EXPECT_EQ(1U, filled.count(kPurchase + 2));
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, preorder_uses_remaining_budget_after_a_cheaper_fill) {
  auto cheap = ticket(kSale, 70, 2, false);
  auto expensive = ticket(kSale + 1, 160, 1, false);
  auto buyer = ticket(kPurchase, 100, 3, true);
  auto fixed = ticket(kPurchase + 1, 200, 3, true, true);
  auto matched = trade_matchmaking::matchmaking_orders({&cheap, &expensive}, {&fixed, &buyer}, false, 1);
  CASE_EXPECT_EQ(2U, matched.size());
  int64_t price = 0;
  int64_t count = 0;
  for (const auto& match : matched) {
    CASE_EXPECT_EQ(1U, match.pairs.size());
    for (const auto& pair : match.pairs) {
      CASE_EXPECT_TRUE(pair.purchase == &buyer);
      price += pair.price();
      count += pair.count;
    }
  }
  CASE_EXPECT_EQ(300, price);
  CASE_EXPECT_EQ(3, count);
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, maximum_payment_does_not_wrap_on_an_unaffordable_fill) {
  constexpr int64_t maximum = std::numeric_limits<int64_t>::max();
  auto buyer = ticket(kPurchase, maximum / 2, 2, true);
  buyer.mutable_purchase_order()->set_left_price(maximum);
  buyer.mutable_purchase_order()->set_origin_price(maximum);
  auto sale = ticket(kSale, (maximum / 2) + 1, 2, false);
  for (const bool quick : {true, false}) {
    CASE_EXPECT_TRUE(trade_matchmaking::matchmaking_orders({&sale}, {&buyer}, quick, 1).empty());
  }
  const trade_matchmaking::order_pair overflow{&sale, nullptr, 2};
  CASE_EXPECT_EQ(0, overflow.price());
  auto single = ticket(kSale, maximum, 1, false);
  const trade_matchmaking::order_pair exact{&single, nullptr, 1};
  CASE_EXPECT_EQ(maximum, exact.price());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, recycle_schedule_respects_boundaries_and_cancellation) {
  trade_matchmaking::gm_recycle_product product(make_key());
  trade_matchmaking::gm_recycle_product::request_type request;
  *request.mutable_trade_product_key() = make_key();
  request.set_recycle_date(100);
  request.set_on_off_switch(1);
  request.set_count(5);
  request.set_max_price(80);
  CASE_EXPECT_EQ(0, product.process_gm_cmd(request, 90));
  CASE_EXPECT_TRUE(product.get_running(99) == nullptr);
  CASE_EXPECT_EQ(100, product.next_running_time(99));
  auto* active = product.get_running(100);
  CASE_EXPECT_TRUE(active != nullptr);
  if (active != nullptr) {
    CASE_EXPECT_EQ(5, active->left_count());
  }
  request.set_recycle_date(120);
  request.set_max_price(-1);
  CASE_EXPECT_TRUE(product.process_gm_cmd(request, 100) < 0);
  CASE_EXPECT_EQ(0, product.next_running_time(100));
  request.set_max_price(80);
  request.set_on_off_switch(0);
  CASE_EXPECT_EQ(0, product.process_gm_cmd(request, 100));
  CASE_EXPECT_EQ(120, product.next_running_time(100));
  request.set_on_off_switch(1);
  CASE_EXPECT_EQ(0, product.process_gm_cmd(request, 100));
  CASE_EXPECT_EQ(0, product.next_running_time(100));
  request.set_on_off_switch(0);
  request.set_recycle_date(130);
  CASE_EXPECT_EQ(0, product.process_gm_cmd(request, 100));
  CASE_EXPECT_TRUE(product.get_running(129) == active);
  CASE_EXPECT_TRUE(product.get_running(130) == nullptr);
  // 补录历史指令不能在撤销当前关闭指令后重新生效。
  request.set_recycle_date(110);
  request.set_on_off_switch(1);
  CASE_EXPECT_EQ(0, product.process_gm_cmd(request, 130));
  request.set_recycle_date(130);
  CASE_EXPECT_EQ(0, product.process_gm_cmd(request, 130));
  CASE_EXPECT_TRUE(product.get_running(130) == nullptr);
  request.set_recycle_date(140);
  request.set_on_off_switch(1);
  request.set_min_price(kLargeAsk);
  request.set_max_price(std::numeric_limits<int64_t>::max());
  request.set_count(std::numeric_limits<int64_t>::max());
  CASE_EXPECT_EQ(0, product.process_gm_cmd(request, 130));
  const auto* large = product.get_running(140);
  CASE_EXPECT_TRUE(large != nullptr);
  if (large != nullptr) {
    CASE_EXPECT_EQ(kLargeAsk, large->min_price());
    CASE_EXPECT_EQ(std::numeric_limits<int64_t>::max(), large->max_price());
    CASE_EXPECT_EQ(std::numeric_limits<int64_t>::max(), large->left_count());
  }
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, recycle_schedule_keeps_int64_seconds_across_reload) {
  with_market([](atfw::testing::runtime& test) {
    auto task = test.run_task("int64_recycle_schedule", seconds{2}, [](rpc::context& ctx) -> rpc::result_code_type {
      constexpr int64_t start = 4294967296LL;
      trade_matchmaking::gm_recycle_product writer(make_key());
      trade_matchmaking::gm_recycle_product::request_type request;
      *request.mutable_trade_product_key() = make_key();
      request.set_on_off_switch(1);
      request.set_count(5);
      request.set_recycle_date(start);
      auto result = RPC_AWAIT_CODE_RESULT(writer.db_load(ctx));
      CASE_EXPECT_EQ(0, result);
      CASE_EXPECT_EQ(0, writer.process_gm_cmd(request, start - 1));
      request.set_on_off_switch(0);
      request.set_recycle_date(start + 1);
      CASE_EXPECT_EQ(0, writer.process_gm_cmd(request, start - 1));
      result = RPC_AWAIT_CODE_RESULT(writer.db_save(ctx));
      CASE_EXPECT_EQ(0, result);

      trade_matchmaking::gm_recycle_product reader(make_key());
      result = RPC_AWAIT_CODE_RESULT(reader.db_load(ctx));
      CASE_EXPECT_EQ(0, result);
      CASE_EXPECT_EQ(start, reader.next_running_time(start - 1));
      const auto* active = reader.get_running(start);
      CASE_EXPECT_TRUE(active != nullptr);
      if (active != nullptr) {
        CASE_EXPECT_EQ(start, active->recycle_date());
        CASE_EXPECT_EQ(5, active->left_count());
      }
      CASE_EXPECT_EQ(start + 1, reader.next_running_time(start));
      CASE_EXPECT_TRUE(reader.get_running(start + 1) == nullptr);
      RPC_RETURN_CODE(result);
    });
    CASE_EXPECT_FALSE(task.empty());
    if (!task.empty()) {
      const auto result = test.wait(task, seconds{4});
      CASE_EXPECT_TRUE(result.task_exited);
      CASE_EXPECT_EQ(0, result.result_code);
    }
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, recycle_conflict_refreshes_schedule_in_place) {
  with_market([](atfw::testing::runtime& test) {
    auto task = test.run_task("refresh_recycle_schedule", seconds{2}, [](rpc::context& ctx) -> rpc::result_code_type {
      trade_matchmaking::gm_recycle_product product(make_key());
      trade_matchmaking::gm_recycle_product writer(make_key());
      trade_matchmaking::gm_recycle_product::request_type request;
      *request.mutable_trade_product_key() = make_key();
      request.set_on_off_switch(1);
      request.set_count(5);
      request.set_recycle_date(100);
      auto result = RPC_AWAIT_CODE_RESULT(product.db_load(ctx));
      CASE_EXPECT_EQ(0, result);
      CASE_EXPECT_EQ(0, product.process_gm_cmd(request, 100));
      request.set_recycle_date(120);
      request.set_on_off_switch(0);
      CASE_EXPECT_EQ(0, product.process_gm_cmd(request, 100));
      result = RPC_AWAIT_CODE_RESULT(product.db_save(ctx));
      CASE_EXPECT_EQ(0, result);
      const auto* active = product.get_running(100);
      CASE_EXPECT_TRUE(active != nullptr);

      // 另一个写入方取消 120 秒的关闭指令，更新当前额度，并新增 140 秒的关闭指令。
      result = RPC_AWAIT_CODE_RESULT(writer.db_load(ctx));
      CASE_EXPECT_EQ(0, result);
      request.set_on_off_switch(1);
      CASE_EXPECT_EQ(0, writer.process_gm_cmd(request, 100));
      request.set_recycle_date(100);
      request.set_count(kLargeQuantity);
      CASE_EXPECT_EQ(0, writer.process_gm_cmd(request, 100));
      request.set_recycle_date(140);
      request.set_on_off_switch(0);
      CASE_EXPECT_EQ(0, writer.process_gm_cmd(request, 100));
      result = RPC_AWAIT_CODE_RESULT(writer.db_save(ctx));
      CASE_EXPECT_EQ(0, result);

      result = RPC_AWAIT_CODE_RESULT(product.db_save(ctx));
      CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_DB_OLD_VERSION, result);
      CASE_EXPECT_TRUE(product.get_running(100) == nullptr);
      CASE_EXPECT_EQ(0, product.next_running_time(100));
      CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_DB_OLD_VERSION, product.process_gm_cmd(request, 100));
      result = RPC_AWAIT_CODE_RESULT(product.db_save(ctx));
      CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_DB_OLD_VERSION, result);
      result = RPC_AWAIT_CODE_RESULT(product.db_load(ctx));
      CASE_EXPECT_EQ(0, result);
      const auto* updated = product.get_running(100);
      CASE_EXPECT_TRUE(updated != nullptr && updated == active);
      if (updated != nullptr) {
        CASE_EXPECT_EQ(kLargeQuantity, updated->left_count());
      }
      CASE_EXPECT_EQ(140, product.next_running_time(100));
      CASE_EXPECT_TRUE(product.get_running(140) == nullptr);
      RPC_RETURN_CODE(result);
    });
    CASE_EXPECT_FALSE(task.empty());
    if (!task.empty()) {
      const auto result = test.wait(task, seconds{4});
      CASE_EXPECT_TRUE(result.task_exited);
      CASE_EXPECT_EQ(0, result.result_code);
    }
  });
}

enum class trade_scenario {
  quick,
  stop_during_transaction,
  large,
  split,
  rejected,
  create_timeout,
  missing_sale,
  changed_preorder,
  changed,
  sales_cutoff,
  main_preorder,
  replica,
  purchase_lock_failed,
  recycle,
  recycle_price_range,
  recycle_payment_limit,
  recycle_rejected,
  recycle_create_timeout,
  recovered_commit,
  recovered_rejection,
};

static void run_replica_request(atfw::testing::runtime& test, const int& sales_fetches, int32_t expected_result) {
  atfw::trade::SSMatchMakingNotifyProductReplicatedProcessReq request;
  *request.mutable_trade_product_key() = make_key();
  request.set_main_node_id(0x11000903);
  request.set_ttl(4);
  request.mutable_sales_order_bound()->set_price(75);
  request.mutable_sales_order_bound()->set_trade_order_ticket_id(7001);
  request.mutable_purchase_order_bound()->set_price(110);
  request.mutable_purchase_order_bound()->set_trade_order_ticket_id(7002);
  atfw::trade::SSMatchMakingNotifyProductReplicatedProcessRsp response;
  invoke<actions::task_action_matchmaking_main_notify_replicated>(
      test, methods::get_full_name_of_matchmaking_main_notify_replicated(), request, response);
  CASE_EXPECT_EQ(0, response.result_code());
  CASE_EXPECT_EQ(0, sales_fetches);
  request.set_ttl(1);
  invoke<actions::task_action_matchmaking_main_notify_replicated>(
      test, methods::get_full_name_of_matchmaking_main_notify_replicated(), request, response);
  CASE_EXPECT_EQ(expected_result, response.result_code());
}

static void run_main_preorder(atfw::testing::runtime& test) {
  global_matchmaking_manager::me()->tick();
  const auto deadline = std::chrono::steady_clock::now() + seconds{5};
  while (global_matchmaking_manager_test_accessor::timers().size() == 0 &&
         std::chrono::steady_clock::now() < deadline) {
    test.pump_once();
  }
  CASE_EXPECT_EQ(1U, global_matchmaking_manager_test_accessor::timers().size());
}

static void run_recycle_request(atfw::testing::runtime& test, int64_t quota, int64_t expected_left,
                                const std::set<int64_t>& released) {
  atfw::trade::SSMatchMakingDoOnOffRecycleProductReq request;
  *request.mutable_trade_product_key() = make_key();
  request.set_on_off_switch(1);
  request.set_min_price(kLargeAsk - 1);
  request.set_max_price(kLargeAsk);
  request.set_count(quota);
  atfw::trade::SSMatchMakingDoOnOffRecycleProductRsp response;
  invoke<actions::task_action_gm_do_on_off_recycle_product>(
      test, methods::get_full_name_of_gm_do_on_off_recycle_product(), request, response);
  CASE_EXPECT_EQ(0, response.result_code());
  global_matchmaking_manager::me()->tick();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
  // 解锁回包后还要撮合未回收的卖单，直到任务退出并重新注册定时器。
  while ((released.empty() || global_matchmaking_manager_test_accessor::timers().size() == 0) &&
         std::chrono::steady_clock::now() < deadline) {
    test.pump_once();
  }
  CASE_EXPECT_EQ(1U, global_matchmaking_manager_test_accessor::timers().size());
  auto task = test.run_task(
      "read_recycle", std::chrono::seconds{2}, [expected_left](rpc::context& ctx) -> rpc::result_code_type {
        auto record = rpc::make_shared_message<PROJECT_NAMESPACE_ID::table_trade_matchmaking_recycle>(ctx);
        uint64_t version = 0;
        auto result = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_matchmaking_recycle::get_all(
            ctx, logic_config::me()->get_deployment_environment_name(), kArea, kMarket, kProduct, *record, version));
        CASE_EXPECT_EQ(1, record->product_recycle().recycle_time_info_size());
        for (const auto& entry : record->product_recycle().recycle_time_info()) {
          CASE_EXPECT_EQ(expected_left, entry.second.left_count());
          CASE_EXPECT_EQ(kLargeAsk - 1, entry.second.min_price());
          CASE_EXPECT_EQ(kLargeAsk, entry.second.max_price());
        }
        RPC_RETURN_CODE(result);
      });
  CASE_EXPECT_FALSE(task.empty());
  if (!task.empty()) {
    auto result = test.wait(task, std::chrono::seconds{4});
    CASE_EXPECT_TRUE(result.task_exited);
    CASE_EXPECT_EQ(0, result.result_code);
  }
}

static void check_quick_purchase(const atfw::trade::SSMatchMakingPublishFixedPurchaseOrderRsp& response,
                                 trade_scenario scenario, int64_t quantity, int64_t budget, int64_t payment) {
  const auto& info = response.matchmaking_info();
  CASE_EXPECT_EQ(quantity, info.origin_count());
  CASE_EXPECT_EQ(budget, info.origin_price());
  if (scenario == trade_scenario::quick || scenario == trade_scenario::stop_during_transaction ||
      scenario == trade_scenario::recovered_commit || scenario == trade_scenario::split ||
      scenario == trade_scenario::large) {
    CASE_EXPECT_EQ(0, response.result_code());
    CASE_EXPECT_EQ(quantity, info.confirmation_count());
    CASE_EXPECT_EQ(scenario == trade_scenario::split ? 200 : payment, info.confirmation_price());
  } else {
    const auto expected = scenario == trade_scenario::sales_cutoff
                              ? PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MATCHMAKINT_QUICK_NOT_MATCHED
                              : PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MATCHMAKINT_INTERAL_ERROR;
    CASE_EXPECT_EQ(expected, response.result_code());
    CASE_EXPECT_EQ(0, info.confirmation_count());
    CASE_EXPECT_EQ(0, info.confirmation_price());
  }
}

template <class Response>
static void check_fetch_slots(int slot_count, bool incomplete, Response& response) {
  CASE_EXPECT_EQ(incomplete ? 2 : 1, slot_count);
  if (incomplete) {
    response.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY);
  }
}

enum class unavailable_slot { none, sales, purchase };

static void append_order_detail(atfw::trade::SSTradeOrderGetOrderRsp& response,
                                const atfw::trade::trade_order_ticket_key& key,
                                const atfw::trade::DTradeOrderTicketMeta& order, trade_scenario scenario) {
  if (order.has_sales_order() && scenario == trade_scenario::missing_sale) {
    *response.add_not_found_ticket_key() = key;
    return;
  }
  auto& detail = *response.add_order_detail();
  *detail.mutable_meta() = order;
  auto& item = *detail.mutable_item_data()->mutable_item_basic();
  if (order.has_purchase_order()) {
    *detail.mutable_publisher() = order.purchase_order().user_key();
    item.set_type_id(kCurrency);
    item.set_count(order.purchase_order().origin_price());
    if (scenario == trade_scenario::changed_preorder) {
      auto* purchase = detail.mutable_meta()->mutable_purchase_order();
      purchase->set_left_item_count(1);
      purchase->set_left_price(100);
    }
  } else {
    *detail.mutable_publisher() = order.sales_order().user_key();
    item.set_type_id(kItem);
    item.set_count(order.sales_order().origin_item_count());
    if (scenario == trade_scenario::changed) {
      detail.mutable_meta()->mutable_sales_order()->set_left_item_count(1);
    }
  }
}

static void run_trade_in_market(atfw::testing::runtime& test, trade_scenario scenario,
                                unavailable_slot unavailable = unavailable_slot::none) {
  const bool purchase_lock_failed = scenario == trade_scenario::purchase_lock_failed;
  const bool replica = scenario == trade_scenario::replica || purchase_lock_failed;
  const bool main_preorder = scenario == trade_scenario::main_preorder || scenario == trade_scenario::changed_preorder;
  const bool preorder = replica || main_preorder;
  const bool capped = scenario == trade_scenario::recycle_payment_limit;
  const bool price_range = scenario == trade_scenario::recycle_price_range;
  const bool recycle = scenario == trade_scenario::recycle || scenario == trade_scenario::recycle_rejected ||
                       scenario == trade_scenario::recycle_create_timeout || capped || price_range;
  const bool create_timeout =
      scenario == trade_scenario::create_timeout || scenario == trade_scenario::recycle_create_timeout;
  const bool reject_decision = scenario == trade_scenario::rejected || scenario == trade_scenario::recycle_rejected ||
                               scenario == trade_scenario::recovered_rejection;
  const bool query_decision =
      scenario == trade_scenario::recovered_commit || scenario == trade_scenario::recovered_rejection;
  const bool split = scenario == trade_scenario::split;
  const bool large = scenario == trade_scenario::large || recycle;
  const int64_t quantity = large ? kLargeQuantity : 2;
  const int64_t ask = large ? kLargeAsk : 80;
  const int64_t budget = large ? kLargeBudget : 200;
  int64_t quota = capped ? 2 * kLargeQuantity : quantity;
  int64_t sale_count = split ? 1 : quota + 1;
  if (price_range) {
    // 成交后还剩一个回收名额，验证超出最高价的卖单不会被锁定。
    quota = quantity + 1;
    sale_count = quantity;
  }
  // 单价 30 亿时，3,074,457,345 件是单笔金额不超过 INT64_MAX 的最大数量。
  const int64_t fill_count = capped ? 3074457345LL : quantity;
  const int64_t payment = large ? kLargePayment : 160;
  auto sale = ticket(kSale, ask, sale_count, false);
  if (scenario == trade_scenario::sales_cutoff) {
    protobuf_from_system_clock(*sale.mutable_valid_end_timestamp(), time_utility::now() + seconds{4});
  }
  const auto second_sale = ticket(kSale + 1, 120, 1, false);
  const auto buyer = ticket(kPurchase, large ? kLargeBid : 100, quantity, true, !preorder);
  const int participant_count = (recycle ? 1 : 2) + (split ? 1 : 0);
  auto find_ticket = [&](int64_t id) -> const atfw::trade::DTradeOrderTicketMeta& {
    if (id == kPurchase) {
      return buyer;
    }
    return id == kSale ? sale : second_sale;
  };
  int cancelled = 0;
  int sales_fetches = 0;
  int purchase_fetches = 0;
  int detail_fetches = 0;
  int transactions = 0;
  int queries = 0;
  int64_t trace = 0;
  std::string uuid;
  std::set<int64_t> locked, released, prepared, committed, rejected, confirmations;
  std::unordered_map<int64_t, atfw::trade::trade_order_fetch_lock_data> lock_owners;
  const auto started = time_utility::now();
  auto fetch_sales = rpc::trade_order::mock::fetch_sales_order(
      [&](rpc::context&, const atfw::trade::SSTradeOrderFetchSalesOrderReq& request,
          atfw::trade::SSTradeOrderFetchSalesOrderRsp& response) -> rpc::result_code_type {
        ++sales_fetches;
        check_fetch_slots(request.slot_ids_size(), unavailable == unavailable_slot::sales, response);
        CASE_EXPECT_EQ(kProduct, request.product_key().trade_product_id());
        CASE_EXPECT_EQ(logic_config::me()->get_local_server_id(), request.check_fetch_lock().lock_by_server_id());
        if (replica) {
          CASE_EXPECT_EQ(75, request.price_id_bound_info().bound_min().price());
          CASE_EXPECT_EQ(7001, request.price_id_bound_info().bound_min().trade_order_ticket_id());
        } else if (!recycle && !main_preorder) {
          CASE_EXPECT_EQ(budget, request.price_id_bound_info().bound_max().price());
        }
        if (price_range) {
          *response.add_orders() = ticket(kSale + 2, kLargeAsk - 2, 1, false);
        }
        *response.add_orders() = sale;
        if (price_range) {
          *response.add_orders() = ticket(kSale + 3, kLargeAsk + 1, 1, false);
        }
        if (main_preorder) {
          for (int64_t index = 1; index < request.price_id_bound_info().count(); ++index) {
            *response.add_orders() = ticket(kSale + index, 120, 1, false);
          }
          response.set_has_more_data(true);
        }
        if (split || replica) {
          *response.add_orders() = second_sale;
        }
        RPC_RETURN_CODE(0);
      });
  auto fetch_purchase = rpc::trade_order::mock::fetch_purchase_order(
      [&](rpc::context&, const atfw::trade::SSTradeOrderFetchPurchaseOrderReq& request,
          atfw::trade::SSTradeOrderFetchPurchaseOrderRsp& response) -> rpc::result_code_type {
        ++purchase_fetches;
        check_fetch_slots(request.slot_ids_size(), unavailable == unavailable_slot::purchase, response);
        CASE_EXPECT_EQ(static_cast<uint32_t>(trade_matchmaking::lock_type::preorder_purchase),
                       request.check_fetch_lock().lock_type());
        if (price_range) {
          CASE_EXPECT_EQ(1U, released.count(kSale));
          CASE_EXPECT_TRUE(locked == released);
        } else {
          CASE_EXPECT_TRUE(locked.empty());
        }
        CASE_EXPECT_EQ(1, request.price_id_bound_infos_size());
        if (request.price_id_bound_infos_size() == 1) {
          const auto& bounds = request.price_id_bound_infos(0);
          if (price_range) {
            CASE_EXPECT_EQ(kLargeAsk - 2, bounds.bound_min().price());
            RPC_RETURN_CODE(0);
          }
          CASE_EXPECT_EQ(80, bounds.bound_min().price());
          CASE_EXPECT_EQ(replica ? 110 : 0, bounds.bound_max().price());
          CASE_EXPECT_EQ(replica ? 7002 : 0, bounds.bound_max().trade_order_ticket_id());
          if (main_preorder) {
            for (int64_t index = bounds.count() - 1; index > 0; --index) {
              *response.add_orders() = ticket(kPurchase + index, 105, 3, true, true);
            }
          }
        }
        response.set_has_more_data(main_preorder);
        *response.add_orders() = buyer;
        if (replica) {
          *response.add_orders() = ticket(kPurchase + 1, 105, 3, true, true);
        }
        RPC_RETURN_CODE(0);
      });
  auto lock = rpc::trade_order::mock::fetch_try_lock(
      [&](rpc::context&, const atfw::trade::SSTradeOrderFetchLockOrderReq& request,
          atfw::trade::SSTradeOrderFetchLockOrderRsp& response) -> rpc::result_code_type {
        const auto& owner = request.fetch_lock_data();
        CASE_EXPECT_EQ(logic_config::me()->get_local_server_id(), owner.lock_by_server_id());
        CASE_EXPECT_FALSE(owner.lock_by_server_name().empty());
        const auto lock_deadline = protobuf_to_system_clock(owner.lock_timeout());
        CASE_EXPECT_TRUE(lock_deadline > time_utility::now());
        CASE_EXPECT_TRUE(lock_deadline >= started + kTransactionTimeout);
        for (const auto& product : request.try_lock()) {
          const bool purchase = product.order_type() == atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder;
          CASE_EXPECT_EQ(purchase, product.reverse_order());
          if (purchase && purchase_lock_failed) {
            CASE_EXPECT_EQ(1U, locked.count(kSale));
            CASE_EXPECT_TRUE(released.empty());
            RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT);
          }
          auto& result = *response.add_locked();
          *result.mutable_product_key() = product.product_key();
          result.set_order_type(product.order_type());
          for (const auto& unit : product.lock_unit()) {
            const auto& order = find_ticket(unit.bound_min().trade_order_ticket_id());
            CASE_EXPECT_EQ(purchase, order.has_purchase_order());
            CASE_EXPECT_EQ(purchase ? 100 : order.sales_order().unit_price(), unit.bound_min().price());
            CASE_EXPECT_EQ(order.trade_order_ticket_id(), unit.bound_min().trade_order_ticket_id());
            CASE_EXPECT_EQ(order.trade_order_ticket_id() + 1, unit.bound_max().trade_order_ticket_id());
            CASE_EXPECT_TRUE(locked.insert(order.trade_order_ticket_id()).second);
            lock_owners.emplace(order.trade_order_ticket_id(), owner);
            auto& item = *result.add_lock_unit();
            *item.mutable_price_id_bound_info() = unit;
            *item.add_order_tickets() = order;
          }
        }
        RPC_RETURN_CODE(0);
      });
  auto unlock = rpc::trade_order::mock::fetch_unlock(
      [&](rpc::context&, const atfw::trade::SSTradeOrderFetchUnlockOrderReq& request,
          atfw::trade::SSTradeOrderFetchUnlockOrderRsp& response) -> rpc::result_code_type {
        CASE_EXPECT_EQ(logic_config::me()->get_local_server_id(), request.check_lock_data().lock_by_server_id());
        for (const auto& product : request.unlock()) {
          auto& result = *response.add_unlocked();
          *result.mutable_product_key() = product.product_key();
          for (auto id : product.trade_order_ticket_id()) {
            CASE_EXPECT_TRUE(released.insert(id).second);
            const auto& acquired = lock_owners.at(id);
            const auto& expected = request.check_lock_data();
            CASE_EXPECT_EQ(acquired.lock_type(), expected.lock_type());
            CASE_EXPECT_TRUE(expected.has_lock_timeout());
            CASE_EXPECT_EQ(acquired.lock_timeout().seconds(), expected.lock_timeout().seconds());
            CASE_EXPECT_EQ(acquired.lock_timeout().nanos(), expected.lock_timeout().nanos());
            result.add_trade_order_ticket_id(id);
          }
        }
        RPC_RETURN_CODE(0);
      });
  auto details =
      rpc::trade_order::mock::get_order([&](rpc::context&, const atfw::trade::SSTradeOrderGetOrderReq& request,
                                            atfw::trade::SSTradeOrderGetOrderRsp& response) -> rpc::result_code_type {
        ++detail_fetches;
        CASE_EXPECT_EQ(participant_count, request.ticket_key_size());
        for (const auto& key : request.ticket_key()) {
          const bool purchase = key.order_type() == atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder;
          const auto& order = find_ticket(key.trade_order_ticket_id());
          CASE_EXPECT_EQ(purchase, order.has_purchase_order());
          CASE_EXPECT_EQ(order.trade_order_ticket_id(), key.trade_order_ticket_id());
          CASE_EXPECT_EQ(order.slot_id(), key.slot_id());
          append_order_detail(response, key, order, scenario);
        }
        RPC_RETURN_CODE(0);
      });
  auto create =
      rpc::transaction::mock::create([&](rpc::context&, const coordinator::SSDistributeTransactionCreateReq& request,
                                         coordinator::SSDistributeTransactionCreateRsp&) -> rpc::result_code_type {
        ++transactions;
        uuid = request.storage().metadata().transaction_uuid();
        CASE_EXPECT_FALSE(uuid.empty());
        CASE_EXPECT_FALSE(request.storage().configure().force_commit());
        CASE_EXPECT_FALSE(request.storage().metadata().memory_only());
        CASE_EXPECT_EQ(participant_count, request.storage().participators_size());
        if (create_timeout) {
          RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT);
        }
        if (scenario == trade_scenario::stop_during_transaction) {
          global_matchmaking_manager::me()->stop();
          CASE_EXPECT_FALSE(global_matchmaking_manager::me()->is_stopped());
        }
        RPC_RETURN_CODE(0);
      });
  auto prepare = rpc::trade_order::mock::transaction_prepare(
      [&](rpc::context&, const atfw::trade::SSTradeOrderTransactionPrepareReq& request,
          atfw::trade::SSTradeOrderTransactionPrepareRsp&) -> rpc::result_code_type {
        const auto& storage = request.transaction_request().storage();
        CASE_EXPECT_EQ(uuid, storage.metadata().transaction_uuid());
        CASE_EXPECT_TRUE(prepared.insert(request.ticket_key().trade_order_ticket_id()).second);
        atfw::trade::trade_order_transaction_data data;
        CASE_EXPECT_TRUE(storage.participator_data().UnpackTo(&data));
        CASE_EXPECT_EQ(logic_config::me()->get_local_server_id(), data.lock_by_server_id());
        CASE_EXPECT_TRUE(protobuf_to_system_clock(data.lock_timeout()) >= started + kTransactionTimeout);
        const auto id = request.ticket_key().trade_order_ticket_id();
        CASE_EXPECT_EQ(split && id == kPurchase ? 2 : 1, data.event_data_size());
        for (int index = 0; index < data.event_data_size(); ++index) {
          const auto& confirmation = data.event_data(index).confirmation();
          const auto confirmed = protobuf_to_system_clock(confirmation.confirm_timepoint());
          CASE_EXPECT_TRUE(confirmed >= started);
          CASE_EXPECT_TRUE(protobuf_to_system_clock(data.event_data(index).create_timepoint()) == confirmed);
          CASE_EXPECT_TRUE(protobuf_to_system_clock(data.lock_timeout()) == confirmed + kTransactionTimeout);
          CASE_EXPECT_EQ(atfw::trade::EN_TRADE_CONFIRMATION_TYPE_MATCHMAKING, confirmation.confirmation_type());
          CASE_EXPECT_TRUE(confirmation.confirmation_key() > 0);
          CASE_EXPECT_TRUE(confirmations.insert(confirmation.confirmation_key()).second);
          if (trace == 0) {
            trace = confirmation.trace_confirmation_key();
          }
          CASE_EXPECT_TRUE(trace > 0);
          CASE_EXPECT_EQ(trace, confirmation.trace_confirmation_key());
          CASE_EXPECT_EQ(kItem, confirmation.sales_item_data().item_basic().type_id());
          CASE_EXPECT_EQ(split ? 1 : fill_count, confirmation.sales_item_data().item_basic().count());
          CASE_EXPECT_EQ(kCurrency, confirmation.purchase_item_data().item_basic().type_id());
          const auto split_price = id == kSale + 1 || index == 1 ? 120 : 80;
          const int64_t price = split ? split_price : payment;
          CASE_EXPECT_EQ(capped ? 9223372035000000000LL : price,
                         confirmation.purchase_item_data().item_basic().count());
          CASE_EXPECT_EQ(1002U, confirmation.sales_server_profile().user_key().user_id());
          CASE_EXPECT_EQ(recycle ? 0U : 1001U, confirmation.purchase_server_profile().user_key().user_id());
        }
        RPC_RETURN_CODE(0);
      });
  const auto terminal_status = reject_decision ? coordinator::EN_DISTRIBUTED_TRANSACTION_STATUS_REJECTED
                                               : coordinator::EN_DISTRIBUTED_TRANSACTION_STATUS_COMMITED;
  auto decision = rpc::transaction::mock::commit(
      [&](rpc::context&, const coordinator::SSDistributeTransactionCommitReq& request,
          coordinator::SSDistributeTransactionCommitRsp& response) -> rpc::result_code_type {
        if (query_decision) {
          RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT);
        }
        *response.mutable_metadata() = request.metadata();
        response.mutable_metadata()->set_status(terminal_status);
        RPC_RETURN_CODE(0);
      });
  auto query = rpc::transaction::mock::query(
      [&](rpc::context&, const coordinator::SSDistributeTransactionQueryReq& request,
          coordinator::SSDistributeTransactionQueryRsp& response) -> rpc::result_code_type {
        ++queries;
        CASE_EXPECT_EQ(uuid, request.metadata().transaction_uuid());
        auto* metadata = response.mutable_storage()->mutable_metadata();
        *metadata = request.metadata();
        metadata->set_status(terminal_status);
        RPC_RETURN_CODE(0);
      });
  auto commit = rpc::trade_order::mock::transaction_commit(
      [&](rpc::context&, const atfw::trade::SSTradeOrderTransactionCommitReq& request,
          atfw::trade::SSTradeOrderTransactionCommitRsp&) -> rpc::result_code_type {
        CASE_EXPECT_EQ(uuid, request.transaction_request().transaction_uuid());
        CASE_EXPECT_TRUE(committed.insert(request.ticket_key().trade_order_ticket_id()).second);
        RPC_RETURN_CODE(0);
      });
  auto reject = rpc::trade_order::mock::transaction_reject(
      [&](rpc::context&, const atfw::trade::SSTradeOrderTransactionRejectReq& request,
          atfw::trade::SSTradeOrderTransactionRejectRsp&) -> rpc::result_code_type {
        CASE_EXPECT_EQ(uuid, request.transaction_request().transaction_uuid());
        CASE_EXPECT_TRUE(rejected.insert(request.ticket_key().trade_order_ticket_id()).second);
        RPC_RETURN_CODE(0);
      });
  auto cancel =
      rpc::trade_order::mock::cancel_order([&](rpc::context&, const atfw::trade::SSTradeOrderCancelOrderReq& request,
                                               atfw::trade::SSTradeOrderCancelOrderRsp&) -> rpc::result_code_type {
        ++cancelled;
        if (scenario == trade_scenario::recovered_rejection) {
          CASE_EXPECT_EQ(1, queries);
          CASE_EXPECT_TRUE(prepared == rejected);
        }
        CASE_EXPECT_EQ(kPurchase, request.ticket_key().trade_order_ticket_id());
        RPC_RETURN_CODE(0);
      });

  if (replica) {
    run_replica_request(test, sales_fetches, purchase_lock_failed ? PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT : 0);
  } else if (main_preorder) {
    run_main_preorder(test);
  } else if (recycle) {
    run_recycle_request(test, quota, reject_decision || create_timeout ? quota : quota - fill_count, released);
  } else {
    check_quick_purchase(publish(test, buyer), scenario, quantity, budget, payment);
  }
  CASE_EXPECT_EQ(1, sales_fetches);
  CASE_EXPECT_EQ(preorder || price_range ? 1 : 0, purchase_fetches);
  CASE_EXPECT_EQ(1U, locked.count(kSale));
  CASE_EXPECT_TRUE(locked == released);
  if (purchase_lock_failed) {
    CASE_EXPECT_EQ(1U, locked.size());
    CASE_EXPECT_EQ(0, detail_fetches);
    CASE_EXPECT_EQ(0, transactions);
    CASE_EXPECT_EQ(0, cancelled);
    CASE_EXPECT_TRUE(prepared.empty() && committed.empty() && rejected.empty());
    return;
  }
  CASE_EXPECT_EQ(1, detail_fetches);
  CASE_EXPECT_EQ(preorder || split ? 2U : 1U, locked.size());
  const bool skipped = scenario == trade_scenario::changed || scenario == trade_scenario::missing_sale ||
                       scenario == trade_scenario::sales_cutoff || scenario == trade_scenario::changed_preorder;
  CASE_EXPECT_EQ(skipped ? 0 : 1, transactions);
  CASE_EXPECT_EQ(query_decision ? 1 : 0, queries);
  CASE_EXPECT_EQ(!recycle && !preorder && (reject_decision || create_timeout || skipped) ? 1 : 0, cancelled);
  if (skipped || create_timeout) {
    CASE_EXPECT_TRUE(prepared.empty() && committed.empty() && rejected.empty());
  } else {
    CASE_EXPECT_EQ(1U, prepared.count(kSale));
    CASE_EXPECT_EQ(recycle ? 0U : 1U, prepared.count(kPurchase));
    CASE_EXPECT_EQ(static_cast<size_t>(participant_count), prepared.size());
    if (split) {
      CASE_EXPECT_EQ(1U, prepared.count(kSale + 1));
      CASE_EXPECT_EQ(4U, confirmations.size());
    }
    if (reject_decision) {
      CASE_EXPECT_TRUE(prepared == rejected && committed.empty());
    } else {
      CASE_EXPECT_TRUE(prepared == committed && rejected.empty());
    }
  }
}

static void run_trade(trade_scenario scenario) {
  with_market([scenario](atfw::testing::runtime& test) { run_trade_in_market(test, scenario); },
              scenario != trade_scenario::replica && scenario != trade_scenario::purchase_lock_failed);
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, quick_purchase_commits_ready_sales_from_incomplete_page) {
  with_market([](atfw::testing::runtime& test) {
    logic_config::me()->mutable_logic_cfg()->mutable_trade()->set_sales_order_slot_count(2);
    run_trade_in_market(test, trade_scenario::quick, unavailable_slot::sales);
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, quick_purchase_commits_both_tickets) { run_trade(trade_scenario::quick); }
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, stop_drains_transaction_and_releases_locks) {
  with_market([](atfw::testing::runtime& test) {
    run_trade_in_market(test, trade_scenario::stop_during_transaction);
    CASE_EXPECT_TRUE(global_matchmaking_manager::me()->is_stopped());
    CASE_EXPECT_TRUE(global_matchmaking_manager_test_accessor::ready_products().empty());
    CASE_EXPECT_EQ(0U, global_matchmaking_manager_test_accessor::timers().size());
  });
}
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, quick_purchase_keeps_int64_price_quantity_and_payment) {
  run_trade(trade_scenario::large);
}
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, quick_purchase_commits_two_sellers_in_one_transaction) {
  run_trade(trade_scenario::split);
}
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, coordinator_rejects_prepared_orders) { run_trade(trade_scenario::rejected); }
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, changed_detail_unlocks_before_settlement) { run_trade(trade_scenario::changed); }

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, changed_preorder_balance_releases_both_locks_without_cancelling) {
  run_trade(trade_scenario::changed_preorder);
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, missing_sale_after_lock_releases_lock_and_cancels_fixed_purchase) {
  run_trade(trade_scenario::missing_sale);
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, quick_purchase_rechecks_sales_cutoff_after_id_allocation) {
  with_market([](atfw::testing::runtime& test) {
    const auto offset = time_utility::get_global_now_offset();
    rpc::db::uuid::reset_global_unique_id_pools_for_test();
    auto restore = gsl::finally([offset] {
      time_utility::set_global_now_offset(offset);
      rpc::db::uuid::reset_global_unique_id_pools_for_test();
    });
    uint64_t allocations = 0;
    auto allocator = rpc::db::uuid_allocator::mock::inc_field_auto_inc_id(
        [&](rpc::context&, const PROJECT_NAMESPACE_ID::table_uuid_allocator& request, uint64_t& value,
            rpc::unit_test::db_mock_meta&) -> rpc::result_code_type {
          CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_GLOBAL_UUID_MAT_TRADE_ORDER, request.major_type());
          // 卖单还剩 1 秒，已进入禁止撮合的最后 2 秒，拉单锁仍有效。
          time_utility::set_global_now_offset(offset + seconds{3});
          value = ++allocations;
          RPC_RETURN_CODE(0);
        });
    CASE_EXPECT_TRUE(!!allocator);
    run_trade_in_market(test, trade_scenario::sales_cutoff);
    CASE_EXPECT_EQ(1, allocations);
  });
}
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, replica_respects_bounds_and_skips_fixed_buyers) { run_trade(trade_scenario::replica); }

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, preorder_releases_sales_when_purchase_lock_times_out) {
  run_trade(trade_scenario::purchase_lock_failed);
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, replica_serializes_same_product_batches_and_releases_after_timeout) {
  with_market(
      [](atfw::testing::runtime& test) {
        atfw::trade::SSMatchMakingNotifyProductReplicatedProcessReq request;
        *request.mutable_trade_product_key() = make_key();
        request.set_main_node_id(0x11000903);
        request.set_ttl(1);
        int fetches = 0;
        auto fetch = rpc::trade_order::mock::fetch_sales_order(
            [&](rpc::context& ctx, const atfw::trade::SSTradeOrderFetchSalesOrderReq&,
                atfw::trade::SSTradeOrderFetchSalesOrderRsp&) -> rpc::result_code_type {
              if (++fetches == 1) {
                // 第一批等待订单服回包时，同一商品的第二批不能再发起拉单。
                const auto concurrent = RPC_AWAIT_CODE_RESULT(
                    global_matchmaking_manager::me()->matchmaking_main_notify_replicated(ctx, request));
                CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PURCHASE_SYSTEM_BUSY, concurrent);
                RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT);
              }
              RPC_RETURN_CODE(0);
            });
        const auto invoke_batch = [&] {
          atfw::trade::SSMatchMakingNotifyProductReplicatedProcessRsp response;
          invoke<actions::task_action_matchmaking_main_notify_replicated>(
              test, methods::get_full_name_of_matchmaking_main_notify_replicated(), request, response);
          return response.result_code();
        };
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT, invoke_batch());
        CASE_EXPECT_EQ(1, fetches);
        CASE_EXPECT_EQ(0, invoke_batch());
        CASE_EXPECT_EQ(2, fetches);
      },
      false);
}

static void check_forward_to_next_replica(bool wrap_around, bool incomplete = false) {
  with_market([wrap_around, incomplete](atfw::testing::runtime& test) {
    const auto local = logic_config::me()->get_local_server_id();
    auto add_replica = [&](uint64_t id, gsl::string_view name, int32_t pod) {
      atfw::testing::mock_node replica;
      replica.set_id(id)
          .set_name(name)
          .set_type_id(config_types::logic_discovery_selector_cfg::kTradesvrMatchmakingFieldNumber)
          .set_type_name("tradesvr-matchmaking")
          .set_zone_id(1)
          .add_label("hpa_scaling_ready", "1");
      auto node = test.discovery().add_node(replica);
      CASE_EXPECT_TRUE(node != nullptr);
      if (!node) {
        return;
      }
      auto info = node->get_discovery_info();
      info.mutable_runtime()->set_stateful_pod_index(pod);
      node->copy_from(info, node->get_version(), node->get_context_addr());
    };
    add_replica(local - 1, "matchmaking-replica", 1);
    if (!wrap_around) {
      // 本机为 Pod 0，按 ID 应转发给 Pod 2，按 Pod 序号则会误选 Pod 1。
      add_replica(local + 1, "matchmaking-replica-next", 2);
    }
    reload_market_discovery();
    global_matchmaking_manager::me()->reload();
    const auto main = global_matchmaking_manager_test_accessor::products().at(make_key())->main_node_id;
    CASE_EXPECT_EQ(local, main);
    if (local != main) {
      return;
    }
    const auto next = wrap_around ? local - 1 : local + 1;
    test.ss()
        .expect(methods::get_full_name_of_matchmaking_main_notify_replicated())
        .to_node(next)
        .times(incomplete ? 0 : 1);
    int notifications = 0;
    auto notify = rpc::trade_matchmaking::mock::matchmaking_main_notify_replicated(
        [&](rpc::context&, const atfw::trade::SSMatchMakingNotifyProductReplicatedProcessReq& request,
            atfw::trade::SSMatchMakingNotifyProductReplicatedProcessRsp&) -> rpc::result_code_type {
          ++notifications;
          CASE_EXPECT_EQ(local, request.main_node_id());
          CASE_EXPECT_EQ(1U, request.ttl());
          CASE_EXPECT_EQ(120, request.sales_order_bound().price());
          CASE_EXPECT_EQ(kSale + 100, request.sales_order_bound().trade_order_ticket_id());
          CASE_EXPECT_EQ(100, request.purchase_order_bound().price());
          CASE_EXPECT_EQ(kPurchase, request.purchase_order_bound().trade_order_ticket_id());
          RPC_RETURN_CODE(0);
        });
    if (incomplete) {
      logic_config::me()->mutable_logic_cfg()->mutable_trade()->set_purchase_order_slot_count(2);
    }
    run_trade_in_market(test, trade_scenario::main_preorder,
                        incomplete ? unavailable_slot::purchase : unavailable_slot::none);
    CASE_EXPECT_EQ(incomplete ? 0 : 1, notifications);
  });
}
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, preorder_commits_ready_buyers_without_forwarding_an_incomplete_cursor) {
  check_forward_to_next_replica(false, true);
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, main_forwards_next_page_to_lower_id_replica) { check_forward_to_next_replica(true); }
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, main_forwards_by_node_id_regardless_of_pod_order) { check_forward_to_next_replica(false); }
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, recycle_leaves_out_of_range_offers_for_preorder) {
  run_trade(trade_scenario::recycle_price_range);
}
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, main_recycles_only_remaining_quota) { run_trade(trade_scenario::recycle); }
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, recycle_keeps_unpaid_quantity_when_total_exceeds_int64) {
  run_trade(trade_scenario::recycle_payment_limit);
}
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, rejected_recycle_restores_quota) { run_trade(trade_scenario::recycle_rejected); }
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, create_timeout_restores_recycle_quota_before_prepare) {
  run_trade(trade_scenario::recycle_create_timeout);
}
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, create_timeout_cancels_fixed_purchase_before_prepare) {
  run_trade(trade_scenario::create_timeout);
}
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, commit_timeout_resolves_before_cancellation) {
  run_trade(trade_scenario::recovered_commit);
}
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_matchmaking, commit_timeout_waits_for_confirmed_rejection_before_cancelling) {
  run_trade(trade_scenario::recovered_rejection);
}
}  // namespace
