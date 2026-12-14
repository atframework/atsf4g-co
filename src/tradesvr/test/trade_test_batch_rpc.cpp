// Copyright 2026 atframework

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/pbdesc/com.const.pb.h>
#include <protocol/pbdesc/trade_order_service.pb.h>
#include <protocol/pbdesc/trade_search_service.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <atframework/testing/mock_discovery.h>
#include <atframework/testing/mock_ss.h>
#include <atframework/testing/runtime.h>
#include <config/extern_service_types.h>
#include <config/logic_config.h>
#include <frame/test_macros.h>
#include <logic/logic_server_setup.h>
#include <rpc/trade/order.h>
#include <rpc/trade/search.h>
#include <rpc/trade_order/tradeorderservice.atfw.gen.h>
#include <rpc/trade_search/tradesearchservice.atfw.gen.h>
#include <trade/sharding.h>
#include <trade/trade_algorithm.h>
#include <trade/trade_index_ulility.h>

#include <chrono>
#include <cstdint>
#include <limits>
#include <set>
#include <unordered_map>
#include <vector>

namespace {
using namespace atframework::trade;  // NOLINT(build/namespaces)
constexpr uint64_t kFirstServer = 0x350001;
constexpr uint64_t kSecondServer = 0x350002;

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_sdk, index_slot_ranges_cover_single_slots) {
  using atfw::trade_api::EnIndexSlotType;
  using atfw::trade_api::get_index_random_slot_of_group_id;
  using atfw::trade_api::get_index_slot_id_range_of_group;

  auto& config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
  const auto previous = config;
  const int32_t last_slot = atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE;
  const int32_t last_group = last_slot / 2;
  config.set_index_group_count(last_group);
  config.set_index_group_main_slot_count(1);

  const auto all_slots = get_index_slot_id_range_of_group(last_group, EnIndexSlotType::kAll);
  CASE_EXPECT_EQ(last_slot - 1, all_slots.first);
  CASE_EXPECT_EQ(last_slot + 1, all_slots.second);
  CASE_EXPECT_EQ(last_slot - 1, get_index_random_slot_of_group_id(last_group, EnIndexSlotType::kMain));
  CASE_EXPECT_EQ(last_slot, get_index_random_slot_of_group_id(last_group, EnIndexSlotType::kReplicate));

  config.set_index_group_count(last_slot);
  CASE_EXPECT_EQ(last_slot, get_index_random_slot_of_group_id(last_slot, EnIndexSlotType::kAll));
  const auto replicas = get_index_slot_id_range_of_group(last_slot, EnIndexSlotType::kReplicate);
  CASE_EXPECT_EQ(replicas.first, replicas.second);
  CASE_EXPECT_EQ(0, get_index_random_slot_of_group_id(last_slot, EnIndexSlotType::kReplicate));
  config.CopyFrom(previous);
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_sdk, recommend_score_order_distinguishes_the_invalid_score) {
  using key_type = atfw::trade_api::trade_order_ticket_recommend_score_index_key;
  constexpr auto price_mode = atfw::trade::EN_TRADE_PRICE_MODE_CURRENT;
  const key_type highest{std::numeric_limits<int32_t>::max(), 100, 1, 0, price_mode};
  const key_type lower{5, 100, 1, 0, price_mode};
  const key_type invalid{key_type::get_invalid_instance().recommend_score, 100, 1, 0, price_mode};

  CASE_EXPECT_TRUE(key_type::less(highest, lower));
  CASE_EXPECT_TRUE(key_type::less(lower, invalid));
  CASE_EXPECT_TRUE(key_type::less(highest, invalid));
  CASE_EXPECT_FALSE(key_type::less(invalid, highest));
  CASE_EXPECT_FALSE(key_type::equal(highest, invalid));
}

static bool add_node(atfw::testing::runtime& test, uint64_t id, const char* name, uint32_t type,
                     const char* type_name) {
  atfw::testing::mock_node node;
  node.set_id(id).set_name(name).set_type_id(type).set_type_name(type_name).add_label("hpa_scaling_ready", "1");
  auto remote = test.discovery().add_node(node);
  CASE_EXPECT_TRUE(!!remote);
  return !!remote;
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_sdk, custom_index_view_key_identity) {
  atfw::trade::DTradeOrderTicketSearchRule rule;
  rule.set_trade_market_id(9);
  auto* custom_index = rule.add_custom_index_type();
  custom_index->set_type_id(42);
  custom_index->add_type_value(200);
  custom_index->add_type_value(100);

  auto reordered_rule = rule;
  reordered_rule.mutable_custom_index_type(0)->mutable_type_value()->SwapElements(0, 1);
  atfw::trade_api::product_label_view_key left{rule};
  atfw::trade_api::product_label_view_key right{reordered_rule};
  CASE_EXPECT_TRUE(atfw::trade_api::product_label_view_key::equal(left, right));
  CASE_EXPECT_EQ(left.hash_code(), right.hash_code());

  auto different_rule = rule;
  different_rule.mutable_custom_index_type(0)->set_type_value(0, 300);
  atfw::trade_api::product_label_view_key different{different_rule};
  CASE_EXPECT_FALSE(atfw::trade_api::product_label_view_key::equal(left, different));
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_sdk, search_view_hash_keeps_full_price_range) {
  constexpr int64_t kUpperPriceBits = 4'294'967'296;
  DTradeOrderTicketSearchRule rule;
  rule.set_trade_market_id(9);
  rule.set_min_price(10);
  rule.set_max_price(kUpperPriceBits + 20);
  const atfw::trade_api::product_label_view_key base{rule};

  auto higher_minimum = rule;
  higher_minimum.set_min_price(rule.min_price() + kUpperPriceBits);
  const atfw::trade_api::product_label_view_key min_key{higher_minimum};
  CASE_EXPECT_NE(base.hash_code(), min_key.hash_code());
  CASE_EXPECT_NE(base.hash_code_ignore_bound_value(), min_key.hash_code_ignore_bound_value());

  auto higher_maximum = rule;
  higher_maximum.set_max_price(rule.max_price() + kUpperPriceBits);
  const atfw::trade_api::product_label_view_key max_key{higher_maximum};
  CASE_EXPECT_NE(base.hash_code(), max_key.hash_code());
  CASE_EXPECT_NE(base.hash_code_ignore_bound_value(), max_key.hash_code_ignore_bound_value());

  rule.mutable_bound_exclude()->set_price(kUpperPriceBits + 10);
  const atfw::trade_api::product_label_view_key next_page{rule};
  CASE_EXPECT_NE(base.hash_code(), next_page.hash_code());
  CASE_EXPECT_EQ(base.hash_code_ignore_bound_value(), next_page.hash_code_ignore_bound_value());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_sdk, search_view_bound_exclude_distinguishes_price_mode_and_rarity) {
  DTradeOrderTicketSearchRule rule;
  rule.set_trade_market_id(9);
  rule.set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT);
  auto* bound = rule.mutable_bound_exclude();
  bound->set_recommend_score(50);
  bound->set_price(150);
  bound->set_trade_order_ticket_id(1001);
  bound->set_rarity(3);
  bound->set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_CURRENT);
  const atfw::trade_api::product_label_view_key base{rule};

  auto fixed_bound_rule = rule;
  fixed_bound_rule.mutable_bound_exclude()->set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_FIXED);
  const atfw::trade_api::product_label_view_key fixed_bound{fixed_bound_rule};
  CASE_EXPECT_FALSE(atfw::trade_api::product_label_view_key::equal(base, fixed_bound));
  CASE_EXPECT_NE(base.hash_code(), fixed_bound.hash_code());
  CASE_EXPECT_TRUE(atfw::trade_api::product_label_view_key::equal(base, fixed_bound, true, true));
  CASE_EXPECT_EQ(base.hash_code_ignore_bound_value(), fixed_bound.hash_code_ignore_bound_value());

  auto rarity_bound_rule = rule;
  rarity_bound_rule.mutable_bound_exclude()->set_rarity(4);
  const atfw::trade_api::product_label_view_key rarity_bound{rarity_bound_rule};
  CASE_EXPECT_FALSE(atfw::trade_api::product_label_view_key::equal(base, rarity_bound));
  CASE_EXPECT_NE(base.hash_code(), rarity_bound.hash_code());
  CASE_EXPECT_TRUE(atfw::trade_api::product_label_view_key::equal(base, rarity_bound, true, true));
  CASE_EXPECT_EQ(base.hash_code_ignore_bound_value(), rarity_bound.hash_code_ignore_bound_value());

  using recommend_key_t = atfw::trade_api::trade_order_ticket_recommend_score_index_key;
  const recommend_key_t current_key{50, 150, 1001, 3, atfw::trade::EN_TRADE_PRICE_MODE_CURRENT};
  const recommend_key_t fixed_key{50, 150, 1001, 3, atfw::trade::EN_TRADE_PRICE_MODE_FIXED};
  CASE_EXPECT_FALSE(current_key == fixed_key);
  CASE_EXPECT_NE(recommend_key_t::hash_type()(current_key), recommend_key_t::hash_type()(fixed_key));
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_sdk, custom_index_assignment_replaces_all_types_and_preserves_int64_values) {
  atfw::trade::DTradeOrderTicketDetail detail;
  detail.add_custom_index_type()->set_type_id(99);
  const int64_t large_value = int64_t{1} << 40;
  std::unordered_map<int32_t, std::vector<int64_t>> indexes{{42, {large_value, -3}}, {7, {900}}};
  atfw::trade_api::normalize(indexes);
  atfw::trade_api::assign_custom_index(indexes, *detail.mutable_custom_index_type());
  CASE_EXPECT_EQ(2, detail.custom_index_type_size());
  if (detail.custom_index_type_size() == 2) {
    const auto& first = detail.custom_index_type(0);
    const auto& second = detail.custom_index_type(1);
    CASE_EXPECT_EQ(7, first.type_id());
    CASE_EXPECT_EQ(1, first.type_value_size());
    if (first.type_value_size() == 1) CASE_EXPECT_EQ(900, first.type_value(0));
    CASE_EXPECT_EQ(42, second.type_id());
    CASE_EXPECT_EQ(2, second.type_value_size());
    if (second.type_value_size() == 2) {
      CASE_EXPECT_EQ(-3, second.type_value(0));
      CASE_EXPECT_EQ(large_value, second.type_value(1));
    }
  }
  atfw::trade_api::assign_custom_index({}, *detail.mutable_custom_index_type());
  CASE_EXPECT_TRUE(detail.custom_index_type().empty());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_sdk, custom_index_view_key_match) {
  atfw::trade::DTradeOrderTicketSearchRule rule;
  rule.set_major_index_type(11);
  auto* custom_index = rule.add_custom_index_type();
  custom_index->set_type_id(42);
  custom_index->add_type_value(101);
  custom_index->add_type_value(202);
  auto* required_custom_index = rule.add_custom_index_type();
  required_custom_index->set_type_id(7);
  required_custom_index->add_type_value(900);

  atfw::trade_api::product_label_view_key view_key{rule};
  atfw::trade::DTradeProductSearchRule product_rule;
  product_rule.set_major_index_type(11);
  product_rule.mutable_custom_index_type()->CopyFrom(rule.custom_index_type());
  atfw::trade_api::product_label_view_key product_view_key{9, product_rule};
  atfw::trade::DTradeOrderTicketLabel label;
  label.set_major_index_type(11);
  std::unordered_map<int32_t, std::vector<int64_t>> custom_indexes{{42, {202, 303}}, {7, {900}}};
  CASE_EXPECT_TRUE(view_key.match(label, custom_indexes));
  CASE_EXPECT_TRUE(product_view_key.match(label, custom_indexes));

  custom_indexes[42] = {303};
  CASE_EXPECT_FALSE(view_key.match(label, custom_indexes));
  custom_indexes[42] = {202};
  custom_indexes[7] = {901};
  CASE_EXPECT_FALSE(view_key.match(label, custom_indexes));
  CASE_EXPECT_FALSE(product_view_key.match(label, custom_indexes));
  custom_indexes.clear();
  CASE_EXPECT_FALSE(view_key.match(label, custom_indexes));

  atfw::trade::DTradeOrderTicketSearchRule no_custom_rule;
  no_custom_rule.set_major_index_type(11);
  atfw::trade_api::product_label_view_key no_custom_view_key{no_custom_rule};
  CASE_EXPECT_TRUE(no_custom_view_key.match(label, custom_indexes));

  custom_indexes[42] = {202};
  custom_indexes[7] = {900};
  label.set_major_index_type(12);
  CASE_EXPECT_FALSE(view_key.match(label, custom_indexes));
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_sdk, rarity_view_key_rules) {
  atfw::trade::DTradeOrderTicketSearchRule unbounded_rule;
  unbounded_rule.set_trade_market_id(9);
  unbounded_rule.set_min_rarity(3);
  atfw::trade_api::product_label_view_key unbounded{unbounded_rule};
  CASE_EXPECT_EQ(3, unbounded.get_search_rule().min_rarity());
  CASE_EXPECT_EQ(0, unbounded.get_search_rule().max_rarity());

  atfw::trade::DTradeOrderTicketLabel label;
  label.set_rarity(2);
  CASE_EXPECT_FALSE(unbounded.match(label));
  label.set_rarity(3);
  CASE_EXPECT_TRUE(unbounded.match(label));
  label.set_rarity(6);
  CASE_EXPECT_TRUE(unbounded.match(label));
  auto different_rarity_label = label;
  different_rarity_label.set_rarity(7);
  CASE_EXPECT_FALSE(atfw::trade_api::product_label_view_key::equal(label, different_rarity_label));

  auto bounded_rule = unbounded_rule;
  bounded_rule.set_max_rarity(5);
  atfw::trade_api::product_label_view_key bounded{bounded_rule};
  CASE_EXPECT_FALSE(bounded.match(label));
  CASE_EXPECT_TRUE(unbounded.check_subview(bounded, true));
  CASE_EXPECT_FALSE(bounded.check_subview(unbounded, true));

  auto invalid_range_rule = bounded_rule;
  invalid_range_rule.set_min_rarity(5);
  invalid_range_rule.set_max_rarity(3);
  atfw::trade_api::product_label_view_key normalized{invalid_range_rule};
  CASE_EXPECT_EQ(5, normalized.get_search_rule().max_rarity());
  CASE_EXPECT_FALSE(atfw::trade_api::product_label_view_key::equal(unbounded, bounded));

  atfw::trade::DTradeProductSearchRule product_rule;
  product_rule.set_min_rarity(2);
  product_rule.set_max_rarity(4);
  atfw::trade_api::product_label_view_key product_view_key{9, product_rule};
  CASE_EXPECT_EQ(2, product_view_key.get_search_rule().min_rarity());
  CASE_EXPECT_EQ(4, product_view_key.get_search_rule().max_rarity());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_sdk, batch_lock_and_unlock_by_server) {
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }
  constexpr auto kOrderType = PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber;
  if (!add_node(test, kFirstServer, "order-1", kOrderType, "tradesvr-order") ||
      !add_node(test, kSecondServer, "order-2", kOrderType, "tradesvr-order")) {
    CASE_EXPECT_EQ(0, test.stop());
    return;
  }
  auto lock_rule =
      rpc::trade_order::mock::fetch_try_lock([](rpc::context&, const SSTradeOrderFetchLockOrderReq& request,
                                                SSTradeOrderFetchLockOrderRsp& response) -> rpc::result_code_type {
        for (const auto& product : request.try_lock()) {
          *response.add_locked()->mutable_product_key() = product.product_key();
        }
        RPC_RETURN_CODE(0);
      });
  atfw::testing::ss_rule_options error_options;
  error_options.match_node_id = kSecondServer;
  auto error_rule = test.ss().mock_error(rpc::trade_order::packer::get_full_name_of_fetch_unlock(),
                                         atfw::shared::EN_ERR_NOT_IMPLEMENTED, error_options);
  auto unlock_rule =
      rpc::trade_order::mock::fetch_unlock([](rpc::context&, const SSTradeOrderFetchUnlockOrderReq& request,
                                              SSTradeOrderFetchUnlockOrderRsp& response) -> rpc::result_code_type {
        for (const auto& product : request.unlock()) {
          *response.add_unlocked()->mutable_trade_order_ticket_id() = product.trade_order_ticket_id();
        }
        RPC_RETURN_CODE(0);
      });
  CASE_EXPECT_TRUE(lock_rule && error_rule && unlock_rule);
  auto task = test.run_task("batch locks", std::chrono::seconds{3}, [](rpc::context& ctx) -> rpc::result_code_type {
    SSTradeOrderFetchLockOrderReq first, second;
    first.add_try_lock()->mutable_product_key()->set_trade_product_id(101);
    second.add_try_lock()->mutable_product_key()->set_trade_product_id(202);
    std::unordered_map<uint64_t, SSTradeOrderFetchLockOrderReq*> requests{
        {kFirstServer, &first},
        {kSecondServer, &second},
    };
    SSTradeOrderFetchLockOrderRsp supplied;
    std::unordered_map<uint64_t, SSTradeOrderFetchLockOrderRsp*> responses{{kSecondServer, &supplied}};
    int result = RPC_AWAIT_CODE_RESULT(batch_try_fetch_lock(ctx, requests, responses));
    CASE_EXPECT_EQ(0, result);
    CASE_EXPECT_TRUE(responses[kSecondServer] == &supplied);
    for (auto server : {kFirstServer, kSecondServer}) {
      auto* response = responses[server];
      CASE_EXPECT_TRUE(response != nullptr);
      if (response != nullptr) {
        SSTradeOrderFetchLockOrderRsp expected;
        expected.add_locked()->mutable_product_key()->set_trade_product_id(server == kFirstServer ? 101 : 202);
        CASE_EXPECT_EQ(expected.SerializeAsString(), response->SerializeAsString());
      }
    }

    SSTradeOrderFetchUnlockOrderReq unlock;
    unlock.add_unlock()->add_trade_order_ticket_id(303);
    std::unordered_map<uint64_t, SSTradeOrderFetchUnlockOrderReq*> unlock_requests{
        {kFirstServer, &unlock},
        {kSecondServer, &unlock},
    };
    std::unordered_map<uint64_t, SSTradeOrderFetchUnlockOrderRsp*> unlocked{{kFirstServer, nullptr}};
    result = RPC_AWAIT_CODE_RESULT(batch_fetch_unlock(ctx, unlock_requests, unlocked));
    CASE_EXPECT_EQ(atfw::shared::EN_ERR_NOT_IMPLEMENTED, result);
    auto* success = unlocked[kFirstServer];
    CASE_EXPECT_TRUE(success != nullptr);
    if (success != nullptr) {
      SSTradeOrderFetchUnlockOrderRsp expected;
      expected.add_unlocked()->add_trade_order_ticket_id(303);
      CASE_EXPECT_EQ(expected.SerializeAsString(), success->SerializeAsString());
    }
    RPC_RETURN_CODE(0);
  });
  CASE_EXPECT_FALSE(task.empty());
  auto result = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(result.task_exited);
  CASE_EXPECT_EQ(0, result.result_code);
  CASE_EXPECT_EQ(0, test.stop());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_sdk, get_orders_across_areas) {
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }
  if (!add_node(test, kFirstServer, "search",
                PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrSearchFieldNumber,
                "tradesvr-search")) {
    CASE_EXPECT_EQ(0, test.stop());
    return;
  }
  logic_server_last_common_module()->reload();
  atfw::testing::ss_rule_options once;
  once.times = 1;
  auto error_rule = test.ss().mock_error(rpc::trade_search::packer::get_full_name_of_get_order(),
                                         atfw::shared::EN_ERR_NOT_IMPLEMENTED, once);
  auto rule = rpc::trade_search::mock::get_order([](rpc::context&, const SSTradeSearchGetOrderReq& request,
                                                    SSTradeSearchGetOrderRsp& response) -> rpc::result_code_type {
    for (const auto& key : request.ticket_key()) {
      if (key.trade_order_ticket_id() % 2 == 0) {
        *response.add_not_found_ticket_key() = key;
      } else {
        response.add_order_detail()->mutable_meta()->set_trade_order_ticket_id(key.trade_order_ticket_id());
      }
    }
    RPC_RETURN_CODE(0);
  });
  CASE_EXPECT_TRUE(error_rule && rule);
  auto task = test.run_task("get orders", std::chrono::seconds{3}, [](rpc::context& ctx) -> rpc::result_code_type {
    std::vector<trade_order_ticket_key> keys;
    for (int area = 1; area <= 3; ++area) {
      for (int id = 1; id <= 2; ++id) {
        keys.emplace_back();
        keys.back().set_area_code(area);
        keys.back().set_order_type(DTradeOrderTicketMeta::kSalesOrder);
        keys.back().set_trade_order_ticket_id((10 * area) + id);
      }
    }
    SSTradeSearchGetOrderRsp response;
    int result = RPC_AWAIT_CODE_RESULT(get_orders(ctx, keys, response));
    CASE_EXPECT_EQ(atfw::shared::EN_ERR_NOT_IMPLEMENTED, result);
    CASE_EXPECT_EQ(2, response.order_detail_size());
    CASE_EXPECT_EQ(2, response.not_found_ticket_key_size());

    result = RPC_AWAIT_CODE_RESULT(get_orders(ctx, keys, response));
    CASE_EXPECT_EQ(0, result);
    std::set<int64_t> found, missing;
    for (const auto& order : response.order_detail()) {
      found.insert(order.meta().trade_order_ticket_id());
    }
    for (const auto& key : response.not_found_ticket_key()) {
      missing.insert(key.trade_order_ticket_id());
    }
    CASE_EXPECT_EQ(3, response.order_detail_size());
    CASE_EXPECT_EQ(3, response.not_found_ticket_key_size());
    CASE_EXPECT_TRUE((found == std::set<int64_t>{11, 21, 31}));
    CASE_EXPECT_TRUE((missing == std::set<int64_t>{12, 22, 32}));
    RPC_RETURN_CODE(0);
  });
  CASE_EXPECT_FALSE(task.empty());
  auto result = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(result.task_exited);
  CASE_EXPECT_EQ(0, result.result_code);
  CASE_EXPECT_EQ(0, test.stop());
}
// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_sdk, recommend_product_routes_custom_search_without_hot_sale) {
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }
  if (!add_node(test, kFirstServer, "search",
                PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrSearchFieldNumber,
                "tradesvr-search")) {
    CASE_EXPECT_EQ(0, test.stop());
    return;
  }
  logic_server_last_common_module()->reload();
  auto rule = rpc::trade_search::mock::get_recommend_product(
      [](rpc::context&, const SSTradeSearchGetRecommendProductReq& request,
         SSTradeSearchGetRecommendProductRsp& response) -> rpc::result_code_type {
        CASE_EXPECT_FALSE(request.query().has_hot_sale_rule());
        CASE_EXPECT_EQ(DTradeOrderTicketMeta::kSalesOrder, request.query().order_type());
        CASE_EXPECT_EQ(2, request.query().custom_search_rule_size());
        for (const auto& search_rule : request.query().custom_search_rule()) {
          auto* page = response.mutable_result()->add_custom_search_result();
          page->set_sequence(search_rule.sequence());
          page->add_info()->mutable_basic_info()->set_lowest_price(search_rule.count() * 10);
        }
        RPC_RETURN_CODE(0);
      });
  CASE_EXPECT_TRUE(!!rule);
  auto task =
      test.run_task("custom product search", std::chrono::seconds{3}, [](rpc::context& ctx) -> rpc::result_code_type {
        DTradeRecommendProductRule query;
        query.set_area_code(1);
        query.set_trade_market_id(2);
        auto* first = query.add_custom_search_rule();
        first->set_sequence(51);
        first->set_count(3);
        auto* second = query.add_custom_search_rule();
        second->set_sequence(17);
        second->set_count(5);

        DTradeRecommendProductResult response;
        const auto result = RPC_AWAIT_CODE_RESULT(get_recommend_product(ctx, query, response));
        CASE_EXPECT_EQ(0, result);
        CASE_EXPECT_EQ(2, response.custom_search_result_size());
        if (response.custom_search_result_size() == 2) {
          CASE_EXPECT_EQ(51U, response.custom_search_result(0).sequence());
          CASE_EXPECT_EQ(17U, response.custom_search_result(1).sequence());
          CASE_EXPECT_EQ(1, response.custom_search_result(1).info_size());
          if (response.custom_search_result(1).info_size() == 1) {
            CASE_EXPECT_EQ(50, response.custom_search_result(1).info(0).basic_info().lowest_price());
          }
        }
        RPC_RETURN_CODE(result);
      });
  CASE_EXPECT_FALSE(task.empty());
  auto result = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(result.task_exited);
  CASE_EXPECT_EQ(0, result.result_code);
  CASE_EXPECT_EQ(0, test.stop());
}
}  // namespace
