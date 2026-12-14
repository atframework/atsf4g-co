// Copyright 2026 atframework

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/config/trade_index.config.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <gsl/select-gsl.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>

#include "atframework/testing/mock_discovery.h"
#include "atframework/testing/raw_transport.h"
#include "atframework/testing/runtime.h"
#include "atframework/testing/ss_action.h"
#include "config/logic_config.h"
#include "data/product_price_pool.h"
#include "frame/test_macros.h"
#include "logic/action/task_action_batch_fetch_product_distribution.h"
#include "logic/action/task_action_condition_index.h"
#include "logic/action/task_action_fetch_product_histogram_distribution.h"
#include "logic/action/task_action_fetch_product_price_permille.h"
#include "logic/action/task_action_heartbeat_product_distribution.h"
#include "logic/action/task_action_load_product_distribution.h"
#include "logic/action/task_action_product_histogram_replicated_pull_main.h"
#include "logic/action/task_action_query_standard_price.h"
#include "logic/action/task_action_sync_product_distribution_order_slot.h"
#include "logic/action/task_action_sync_product_distribution_replicate.h"
#include "logic/global_index_manager.h"
#include "rpc/rpc_context.h"
#include "rpc/trade_index/tradeindexservice.atfw.gen.h"
#include "trade/sharding.h"

class trade_index_action_test_access {
 public:
  static product_distribution::ptr_type install(global_index_manager& manager,
                                                const atfw::trade::DTradeMarketProductKey& key, bool primary) {
    auto& groups = manager.global_index_[key.area_code()];
    groups = std::make_unique<global_index_manager::group_map_type>();
    const auto group_id = atfw::trade_api::get_index_slot_group_id(key);
    auto& group = (*groups)[group_id];
    group = std::make_unique<global_index_manager::group_data_type>();
    group->area_code = key.area_code();
    group->group_id = group_id;
    group->initialized = true;
    group->slot_distribution_ready = true;
    auto& market = group->market_data[key.trade_market_id()];
    market = std::make_unique<global_index_manager::group_market_data_type>();
    const auto order_type = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
    auto product = atfw::util::memory::make_strong_rc<product_distribution>(order_type, key);
    market->product_data[order_type][key] = product;
    product->reload();
    if (primary) {
      group->current_main_slot_ids.insert(atfw::trade_api::get_index_main_slot(key));
    } else {
      group->current_replicate_slot_ids.insert(
          atfw::trade_api::get_index_slot_id_range_of_group(group_id, atfw::trade_api::EnIndexSlotType::kReplicate)
              .first);
    }
    product->on_index_slot_move_inout(group->current_main_slot_ids, !primary);

    atfw::trade::DTradeStandardPriceKey pool_key;
    pool_key.set_area_code(key.area_code());
    pool_key.set_price_pool_id(key.trade_market_id());
    pool_key.set_trade_product_id(key.trade_product_id());
    product_price_pool_access::bind(*product, atfw::util::memory::make_strong_rc<product_price_pool>(pool_key));
    return product;
  }

  static void clear(global_index_manager& manager, int32_t area) {
    manager.pending_sync_product_distribution_.clear();
    manager.pending_hearbeat_product_distribution_.clear();
    manager.global_index_.erase(area);
  }
};

namespace {
namespace actions = handle::trade_index;
namespace packer = rpc::trade_index::packer;

constexpr uint64_t kSender = 0x11000901;
constexpr int32_t kArea = 1;
constexpr int32_t kMarket = 2;
constexpr int32_t kProduct = 301;
constexpr int32_t kMaxTtl = 3;
constexpr int64_t kStandardPrice = 260;
constexpr auto kCycleDuration = std::chrono::hours{1};
constexpr auto kOrderType = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
constexpr auto kCurrent = product_distribution::cycle_mode::kCurrent;

static void load_index_config(atfw::atapp::app&, logic_config&, logic_config::server_instance_config_ptr& config) {
  auto settings = atfw::util::memory::make_strong_rc<atfw::trade::config::tradesvr_index_cfg>();
  settings->set_fetch_index_max_ttl(kMaxTtl);
  config = atfw::util::memory::static_pointer_cast<google::protobuf::Message>(settings);
}

static bool start_runtime(atfw::testing::runtime& test) {
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  if (test.start(options) != 0) {
    return false;
  }
  logic_config::me()->set_server_instance_config_loader(load_index_config);
  atfw::testing::mock_node sender;
  sender.set_id(kSender).set_name("trade-index-action-sender").set_type_id(options.type_id);
  return test.discovery().add_node(sender) && logic_config::me()->reload(*test.get_app()) == 0;
}

template <class Action>
static bool invoke(atfw::testing::runtime& test, gsl::string_view method,
                   const typename Action::rpc_request_type& request, uint64_t sequence) {
  atfw::testing::ss_action_invoke_options options{method};
  options.source.node_id = kSender;
  options.source.node_name = "trade-index-action-sender";
  options.source.source_task_id = sequence;
  options.source.sequence = sequence;
  auto task = test.run_task("trade_index_action", std::chrono::seconds{2},
                            [options, request](rpc::context& context) -> rpc::result_code_type {
                              return atfw::testing::invoke_ss_action<Action>(context, request, options);
                            });
  if (task.empty()) {
    return false;
  }
  const auto result = test.wait(task, std::chrono::seconds{4});
  return result.task_exited && result.result_code == 0;
}

template <class Message, class Match>
static size_t read_messages(atfw::testing::runtime& test, Message& output, Match match) {
  size_t count = 0;
  for (size_t index = 0; index < test.transport().outbound_count(); ++index) {
    const auto* sent = test.transport().outbound_at(index);
    if (sent == nullptr || sent->target_node_id != kSender) {
      continue;
    }
    atfw::SSMsg envelope;
    if (envelope.ParseFromArray(sent->payload.data(), static_cast<int>(sent->payload.size())) &&
        match(envelope.head()) && output.ParseFromString(envelope.body_bin())) {
      ++count;
    }
  }
  return count;
}

template <class Action>
static typename Action::rpc_response_type request(atfw::testing::runtime& test, gsl::string_view method,
                                                  const typename Action::rpc_request_type& body, uint64_t sequence) {
  CASE_EXPECT_TRUE(invoke<Action>(test, method, body, sequence));
  typename Action::rpc_response_type response;
  CASE_EXPECT_EQ(1U, read_messages(test, response, [sequence](const atfw::SSMsgHead& head) {
                   return head.has_rpc_response() && head.sequence() == sequence && head.error_code() == 0;
                 }));
  return response;
}

static atfw::trade::DTradeMarketProductKey make_product_key() {
  atfw::trade::DTradeMarketProductKey key;
  key.set_area_code(kArea);
  key.set_trade_market_id(kMarket);
  key.set_trade_product_id(kProduct);
  return key;
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, lookup_actions_return_manager_payload_and_errors) {
  atfw::testing::runtime test;
  const bool started = start_runtime(test);
  CASE_EXPECT_TRUE(started);
  auto cleanup = gsl::finally([&test] {
    logic_config::me()->set_server_instance_config_loader(nullptr);
    if (test.is_running()) {
      CASE_EXPECT_EQ(0, test.stop());
    }
  });
  if (!started) {
    return;
  }

  const auto key = make_product_key();
  const auto slot = atfw::trade_api::get_index_main_slot(key);
  atfw::trade::SSTradeConditionIndexReq condition;
  condition.set_slot_id(slot);
  condition.set_ttl(kMaxTtl);
  condition.mutable_query()->set_area_code(kArea);
  condition.mutable_query()->set_trade_market_id(kMarket);
  const auto condition_result =
      request<actions::task_action_condition_index>(test, packer::get_full_name_of_condition_index(), condition, 1);
  CASE_EXPECT_EQ(0, condition_result.result_code());
  CASE_EXPECT_EQ(kArea, condition_result.search_result().area_code());
  CASE_EXPECT_EQ(slot, condition_result.slot_id());
  CASE_EXPECT_EQ(kMaxTtl, condition_result.ttl());

  atfw::trade::SSTradeIndexQueryStandardPriceReq query;
  query.set_slot_id(slot);
  query.set_ttl(kMaxTtl);
  query.mutable_query()->set_area_code(kArea);
  query.mutable_query()->set_trade_market_id(kMarket);
  auto* rule = query.mutable_query()->add_batch_query_standard_price_rule();
  rule->set_order_type(kOrderType);
  rule->set_count(1);
  rule->set_callback_sequence(6);
  const auto query_result = request<actions::task_action_query_standard_price>(
      test, packer::get_full_name_of_query_standard_price(), query, 2);
  CASE_EXPECT_EQ(0, query_result.result_code());
  CASE_EXPECT_EQ(kMarket, query_result.result().trade_market_id());
  CASE_EXPECT_EQ(1, query_result.result().query_standard_price_result_size());
  if (query_result.result().query_standard_price_result_size() == 1) {
    CASE_EXPECT_EQ(6, query_result.result().query_standard_price_result(0).callback_sequence());
  }

  const auto busy = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SYSTEM_BUSY;
  atfw::trade::SSTradeIndexGetReq histogram;
  *histogram.mutable_trade_product_key() = key;
  histogram.set_ttl(kMaxTtl + 1);
  CASE_EXPECT_EQ(busy, request<actions::task_action_fetch_product_histogram_distribution>(
                           test, packer::get_full_name_of_fetch_product_histogram_distribution(), histogram, 3)
                           .result_code());

  atfw::trade::SSTradeProductHistogramPullReq pull_histogram;
  *pull_histogram.mutable_trade_product_key() = key;
  pull_histogram.set_ttl(kMaxTtl + 1);
  CASE_EXPECT_EQ(busy, request<actions::task_action_product_histogram_replicated_pull_main>(
                           test, packer::get_full_name_of_product_histogram_replicated_pull_main(), pull_histogram, 4)
                           .result_code());

  atfw::trade::SSTradeGetProductPermilleReq permille;
  *permille.mutable_trade_product_key() = key;
  permille.set_ttl(kMaxTtl + 1);
  CASE_EXPECT_EQ(busy, request<actions::task_action_fetch_product_price_permille>(
                           test, packer::get_full_name_of_fetch_product_price_permille(), permille, 5)
                           .result_code());

  atfw::trade::SSTradeBatchGetBasicIndexReq batch;
  *batch.add_trade_product_key() = key;
  batch.set_slot_id(slot);
  batch.set_ttl(kMaxTtl + 1);
  const auto batch_result = request<actions::task_action_batch_fetch_product_distribution>(
      test, packer::get_full_name_of_batch_fetch_product_distribution(), batch, 6);
  CASE_EXPECT_EQ(busy, batch_result.result_code());
  CASE_EXPECT_EQ(slot, batch_result.slot_id());
  CASE_EXPECT_EQ(batch.ttl(), batch_result.ttl());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, order_sync_load_and_heartbeat_repair_the_replica) {
  atfw::testing::runtime test;
  const bool started = start_runtime(test);
  CASE_EXPECT_TRUE(started);
  auto& manager = *global_index_manager::me();
  auto cleanup = gsl::finally([&test, &manager] {
    trade_index_action_test_access::clear(manager, kArea);
    logic_config::me()->set_server_instance_config_loader(nullptr);
    if (test.is_running()) {
      CASE_EXPECT_EQ(0, test.stop());
    }
  });
  if (!started) {
    return;
  }
  CASE_EXPECT_EQ(0, manager.init());
  const auto key = make_product_key();
  auto primary = trade_index_action_test_access::install(manager, key, true);
  const auto cycle = std::chrono::system_clock::to_time_t(rpc::context::create_without_task().logical_now());
  atfw::trade::trade_product_standard_price_info price;
  price.mutable_timestamp()->set_seconds(cycle);
  price.set_standard_price(kStandardPrice);
  CASE_EXPECT_TRUE(primary->get_price_pool()->merge(price));

  atfw::trade::SSTradeProductDistributionOrderSlotChangeSync order_sync;
  CASE_EXPECT_TRUE(invoke<actions::task_action_sync_product_distribution_order_slot>(
      test, packer::get_full_name_of_sync_product_distribution_order_slot(), order_sync, 1));
  CASE_EXPECT_EQ(0, primary->get_cycle_id(kCurrent));
  CASE_EXPECT_EQ(0U, test.transport().outbound_count());
  for (size_t index = 0; index < atfw::trade_api::get_sales_slot_count(key); ++index) {
    auto* detail = order_sync.add_product_order_slot();
    detail->set_order_type(kOrderType);
    *detail->mutable_product_key() = key;
    detail->set_order_slot_id(atfw::trade_api::get_sales_slot_id(key, index));
    detail->set_order_slot_data_version(1);
    detail->set_cycle_id(cycle);
    detail->mutable_cycle_begin_time()->set_seconds(cycle);
    detail->mutable_cycle_end_time()->set_seconds(
        cycle + std::chrono::duration_cast<std::chrono::seconds>(kCycleDuration).count());
    if (index == 0) {
      detail->mutable_order_deal_statistics()->set_deal_count(7);
    }
  }
  CASE_EXPECT_TRUE(invoke<actions::task_action_sync_product_distribution_order_slot>(
      test, packer::get_full_name_of_sync_product_distribution_order_slot(), order_sync, 2));
  CASE_EXPECT_EQ(0U, test.transport().outbound_count());
  CASE_EXPECT_EQ(cycle, primary->get_cycle_id(kCurrent));

  atfw::trade::SSTradeProductDistributionLoadReq load;
  auto* requested = load.add_product_index_key();
  requested->set_order_type(kOrderType);
  *requested->mutable_product_key() = key;
  requested->set_cycle_id(cycle);
  requested->set_need_summary(true);
  auto* missing = load.add_product_index_key();
  *missing = *requested;
  missing->set_cycle_id(cycle - 1);
  const auto load_result = request<actions::task_action_load_product_distribution>(
      test, packer::get_full_name_of_load_product_distribution(), load, 3);
  CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY, load_result.result_code());
  CASE_EXPECT_EQ(1, load_result.product_summary_size());
  if (load_result.product_summary_size() != 1) {
    return;
  }
  const auto& full_summary = load_result.product_summary(0);
  CASE_EXPECT_TRUE(full_summary.summary_ready());
  CASE_EXPECT_EQ(7, full_summary.summary_deal_stat().deal_count());

  atfw::trade::SSTradeProductDistributionHeartbeatSync heartbeat;
  auto* version = heartbeat.add_product_hearteat();
  *version->mutable_product_index_key() = *requested;
  version->set_summary_version(full_summary.summary_version());
  version->set_price_pool_cycle_id(cycle);
  const auto heartbeat_method = packer::get_full_name_of_heartbeat_product_distribution();
  const auto sync_method = packer::get_full_name_of_sync_product_distribution_replicate();
  auto match_sync = [sync_method](const atfw::SSMsgHead& head) {
    return head.has_rpc_stream() && head.rpc_stream().rpc_name() == sync_method;
  };
  auto sent_count = test.transport().outbound_count();
  CASE_EXPECT_TRUE(invoke<actions::task_action_heartbeat_product_distribution>(test, heartbeat_method, heartbeat, 4));
  CASE_EXPECT_EQ(sent_count, test.transport().outbound_count());

  version->set_summary_version(full_summary.summary_version() - 1);
  CASE_EXPECT_TRUE(invoke<actions::task_action_heartbeat_product_distribution>(test, heartbeat_method, heartbeat, 5));
  atfw::trade::SSTradeProductDistributionReplicateChangeSync full_sync;
  CASE_EXPECT_EQ(1U, read_messages(test, full_sync, match_sync));
  CASE_EXPECT_EQ(1, full_sync.product_summary_size());
  if (full_sync.product_summary_size() != 1) {
    return;
  }
  CASE_EXPECT_FALSE(full_sync.product_summary(0).has_price_pool());
  CASE_EXPECT_EQ(7, full_sync.product_summary(0).summary_deal_stat().deal_count());

  version->set_summary_version(full_summary.summary_version());
  version->set_price_pool_cycle_id(0);
  CASE_EXPECT_TRUE(invoke<actions::task_action_heartbeat_product_distribution>(test, heartbeat_method, heartbeat, 6));
  atfw::trade::SSTradeProductDistributionReplicateChangeSync price_sync;
  CASE_EXPECT_EQ(2U, read_messages(test, price_sync, match_sync));
  CASE_EXPECT_EQ(sent_count + 2, test.transport().outbound_count());
  CASE_EXPECT_EQ(1, price_sync.product_summary_size());
  if (price_sync.product_summary_size() != 1) {
    return;
  }
  CASE_EXPECT_EQ(0, price_sync.product_summary(0).summary_version());
  CASE_EXPECT_TRUE(price_sync.product_summary(0).has_price_pool());

  version->set_price_pool_cycle_id(cycle);
  CASE_EXPECT_TRUE(invoke<actions::task_action_heartbeat_product_distribution>(test, heartbeat_method, heartbeat, 7));
  CASE_EXPECT_EQ(sent_count + 2, test.transport().outbound_count());

  auto replica = trade_index_action_test_access::install(manager, key, false);
  CASE_EXPECT_TRUE(invoke<actions::task_action_sync_product_distribution_replicate>(test, sync_method, full_sync, 8));
  CASE_EXPECT_TRUE(invoke<actions::task_action_sync_product_distribution_replicate>(test, sync_method, price_sync, 9));
  auto* stale = full_sync.mutable_product_summary(0);
  stale->set_summary_version(stale->summary_version() - 1);
  stale->set_summary_ready(false);
  stale->mutable_summary_deal_stat()->set_deal_count(11);
  CASE_EXPECT_TRUE(invoke<actions::task_action_sync_product_distribution_replicate>(test, sync_method, full_sync, 10));
  const auto* deal = replica->get_summary_deal_stat(kCurrent);
  const auto* pool = replica->get_price_pool_standard_price_info(kCurrent);
  CASE_EXPECT_NE(nullptr, deal);
  CASE_EXPECT_NE(nullptr, pool);
  if (deal != nullptr && pool != nullptr) {
    CASE_EXPECT_EQ(7, deal->deal_count());
    CASE_EXPECT_EQ(kStandardPrice, pool->standard_price());
  }

  stale->set_summary_version(full_summary.summary_version() + 1);
  stale->set_summary_ready(true);
  stale->clear_summary_deal_stat();
  CASE_EXPECT_TRUE(invoke<actions::task_action_sync_product_distribution_replicate>(test, sync_method, full_sync, 11));
  deal = replica->get_summary_deal_stat(kCurrent);
  CASE_EXPECT_NE(nullptr, deal);
  if (deal != nullptr) {
    CASE_EXPECT_EQ(0, deal->deal_count());
  }
  CASE_EXPECT_EQ(sent_count + 2, test.transport().outbound_count());

  atfw::trade::SSTradeGetProductPermilleReq permille;
  const auto replica_slots = atfw::trade_api::get_index_slot_id_range_of_group(
      atfw::trade_api::get_index_slot_group_id(key), atfw::trade_api::EnIndexSlotType::kReplicate);
  permille.set_slot_id(replica_slots.first);
  *permille.mutable_trade_product_key() = key;
  const auto empty_distribution = request<actions::task_action_fetch_product_price_permille>(
      test, packer::get_full_name_of_fetch_product_price_permille(), permille, 12);
  CASE_EXPECT_EQ(0, empty_distribution.result_code());
  CASE_EXPECT_TRUE(empty_distribution.has_info());
  CASE_EXPECT_EQ(key.trade_product_id(), empty_distribution.info().trade_product_key().trade_product_id());
  CASE_EXPECT_EQ(0, empty_distribution.info().permille_size());
}
}  // namespace
