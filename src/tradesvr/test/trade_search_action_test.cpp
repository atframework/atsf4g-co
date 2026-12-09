// Copyright 2026 atframework

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>

#include "atframework/testing/mock_discovery.h"
#include "atframework/testing/raw_transport.h"
#include "atframework/testing/runtime.h"
#include "atframework/testing/ss_action.h"
#include "config/logic_config.h"
#include "frame/test_macros.h"
#include "logic/action/task_action_get_recommend_order_ticket.h"
#include "logic/action/task_action_query.h"
#include "logic/action/task_action_query_product.h"
#include "logic/logic_server_setup.h"
#include "rpc/trade_order/tradeorderservice.atfw.gen.h"
#include "rpc/trade_search/tradesearchservice.atfw.gen.h"
#include "rpc/unit_test/mock_engine_bridge.h"
#include "trade/sharding.h"

// clang-format off
#include "config/compiler/protobuf_prefix.h"
// clang-format on

#include "protocol/config/trade_search.config.pb.h"

// clang-format off
#include "config/compiler/protobuf_suffix.h"
// clang-format on

namespace {
constexpr uint64_t kClientNode = 0x110000A1;
constexpr uint64_t kSearchNode = 0x110000A2;
constexpr uint64_t kOrderNode = 0x110000A3;
constexpr uint64_t kPriceResponse = 11;
constexpr uint64_t kScoreResponse = 12;
constexpr uint64_t kBatchResponse = 13;
constexpr int32_t kArea = 1;
constexpr int32_t kMarket = 2;
constexpr int64_t kPriceTicket = 101;
constexpr int64_t kScoreTicket = 102;
constexpr int64_t kWidePrice = 10'000'000'000;
constexpr int64_t kWideCount = 4'294'967'301;
constexpr int64_t kMaximumCount = std::numeric_limits<int64_t>::max();

static bool add_node(atfw::testing::runtime& test, uint64_t id, const char* name, uint64_t type) {
  atfw::testing::mock_node node;
  node.set_id(id).set_name(name).set_type_id(type).set_type_name(name).add_label("hpa_scaling_ready", "1");
  return static_cast<bool>(test.discovery().add_node(node));
}

static atfw::testing::ss_action_invoke_options make_invoke_options(gsl::string_view rpc_name, uint64_t sequence) {
  atfw::testing::ss_action_invoke_options result{rpc_name};
  result.source.node_id = kClientNode;
  result.source.node_name = "search-action-client";
  result.source.source_task_id = sequence;
  result.source.sequence = sequence;
  return result;
}

template <class Response>
static bool read_response(atfw::testing::runtime& test, uint64_t sequence, Response& output) {
  for (size_t index = 0; index < test.transport().outbound_count(); ++index) {
    const auto* sent = test.transport().outbound_at(index);
    if (sent == nullptr || sent->target_node_id != kClientNode) {
      continue;
    }
    atfw::SSMsg message;
    if (!message.ParseFromArray(sent->payload.data(), static_cast<int>(sent->payload.size())) ||
        !message.head().has_rpc_response() || message.head().sequence() != sequence) {
      continue;
    }
    return message.head().error_code() == 0 && output.ParseFromString(message.body_bin());
  }
  return false;
}

static void load_search_config(atfw::atapp::app&, logic_config&, logic_config::server_instance_config_ptr& config) {
  auto settings = atfw::util::memory::make_strong_rc<atfw::trade::config::tradesvr_search_cfg>();
  settings->set_search_max_ttl(8);
  settings->set_search_max_count(kWideCount);
  settings->set_recommend_count_max_multiplier_permille(2000);
  config = atfw::util::memory::static_pointer_cast<google::protobuf::Message>(settings);
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_search, price_and_recommend_score_entry_points) {
  using atfw::shared::config::logic_discovery_selector_cfg;
  using atfw::trade::DTradeOrderTicketMeta;
  using atfw::trade::EN_TRADE_SEARCH_SORT_BY_PRICE;
  using atfw::trade::EN_TRADE_SEARCH_SORT_BY_RECOMMEND_SCORE;
  using atfw::trade::SSTradeOrderGetRecommendOrderTicketReq;
  using atfw::trade::SSTradeOrderGetRecommendOrderTicketRsp;
  using atfw::trade::SSTradeSearchGetRecommendOrderTicketReq;
  using atfw::trade::SSTradeSearchGetRecommendOrderTicketRsp;
  using atfw::trade::SSTradeSearchQueryReq;
  using atfw::trade::SSTradeSearchQueryRsp;

  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }

  if (!add_node(test, kClientNode, "search-action-client", options.type_id) ||
      !add_node(test, kSearchNode, "tradesvr-search", logic_discovery_selector_cfg::kTradesvrSearchFieldNumber) ||
      !add_node(test, kOrderNode, "tradesvr-order", logic_discovery_selector_cfg::kTradesvrOrderFieldNumber)) {
    CASE_EXPECT_TRUE(false);
    CASE_EXPECT_EQ(0, test.stop());
    return;
  }

  logic_config::me()->set_server_instance_config_loader(load_search_config);
  CASE_EXPECT_EQ(0, logic_config::me()->reload(*test.get_app()));
  CASE_EXPECT_EQ(0, logic_server_last_common_module()->reload());

  rpc::unit_test::ss_mock_rule_options search_node_options;
  search_node_options.match_node_id = kSearchNode;
  auto price_rule = rpc::trade_search::mock::query(
      [](rpc::context&, const SSTradeSearchQueryReq& request,
         SSTradeSearchQueryRsp& response) -> rpc::result_code_type {
        CASE_EXPECT_EQ(EN_TRADE_SEARCH_SORT_BY_PRICE, request.sort_by());
        CASE_EXPECT_TRUE(atfw::trade_api::is_main_search_view_index_slot(request.slot_id()));
        CASE_EXPECT_TRUE(request.no_next_seed());
        auto& order = *response.add_orders();
        order.set_trade_order_ticket_id(kPriceTicket);
        CASE_EXPECT_EQ(kWideCount, request.count());
        order.mutable_sales_order()->set_unit_price(kWidePrice);
        auto& above_limit = *response.add_orders();
        above_limit.set_trade_order_ticket_id(kPriceTicket + 1);
        above_limit.mutable_sales_order()->set_unit_price(kWidePrice + 1);
        response.set_query_has_more_data(true);
        RPC_RETURN_CODE(0);
      },
      search_node_options);
  auto score_rule = rpc::trade_search::mock::get_recommend_order_ticket(
      [](rpc::context&, const SSTradeSearchGetRecommendOrderTicketReq& request,
         SSTradeSearchGetRecommendOrderTicketRsp& response) -> rpc::result_code_type {
        CASE_EXPECT_TRUE(atfw::trade_api::is_main_recommend_order_ticket_slot(request.slot_id()));
        CASE_EXPECT_TRUE(request.no_next_seed());
        CASE_EXPECT_EQ(1, request.query().batch_recommend_score_rule_size());
        if (request.query().batch_recommend_score_rule_size() == 1) {
          const auto& rule = request.query().batch_recommend_score_rule(0);
          CASE_EXPECT_EQ(4, rule.rule().filter_rule().min_rarity());
          CASE_EXPECT_EQ(6, rule.rule().filter_rule().max_rarity());
          auto& batch = *response.mutable_result()->add_batch_recommend_score_result();
          batch.set_sequence(rule.sequence());
          auto& order = *batch.mutable_result()->add_order_ticket();
          order.set_trade_order_ticket_id(kScoreTicket);
          order.set_label_cache_rarity(4);
          order.set_recommend_score(9);
          order.mutable_sales_order()->set_unit_price(kWidePrice);
          batch.mutable_result()->set_has_more(true);
        }
        RPC_RETURN_CODE(0);
      },
      search_node_options);
  rpc::unit_test::ss_mock_rule_options order_node_options;
  order_node_options.match_node_id = kOrderNode;
  auto order_rule = rpc::trade_order::mock::get_recommend_order_ticket(
      [](rpc::context&, const SSTradeOrderGetRecommendOrderTicketReq& request,
         SSTradeOrderGetRecommendOrderTicketRsp& response) -> rpc::result_code_type {
        CASE_EXPECT_EQ(2, request.query().batch_recommend_score_rule_size());
        for (const auto& rule : request.query().batch_recommend_score_rule()) {
          auto& batch = *response.mutable_result()->add_batch_recommend_score_result();
          batch.set_sequence(rule.sequence());
          const auto rarity = rule.rule().filter_rule().min_rarity();
          CASE_EXPECT_EQ(rarity == 2 ? kMaximumCount : 2, rule.rule().count());
          auto& order = *batch.mutable_result()->add_order_ticket();
          order.set_trade_order_ticket_id(100 + rarity);
          order.set_label_cache_rarity(rarity);
          order.mutable_sales_order()->set_unit_price(55);
        }
        RPC_RETURN_CODE(0);
      },
      order_node_options);
  CASE_EXPECT_TRUE(price_rule && score_rule && order_rule);

  auto task = test.run_task("search actions", std::chrono::seconds{3}, [](rpc::context& ctx) -> rpc::result_code_type {
    SSTradeSearchQueryReq search;
    search.set_area_code(kArea);
    search.set_order_type(DTradeOrderTicketMeta::kSalesOrder);
    search.set_count(kWideCount);
    auto& filter = *search.mutable_query();
    filter.set_trade_market_id(kMarket);
    filter.set_min_price(1);
    filter.set_max_price(kWidePrice);
    const int32_t replica_slot =
        atfw::trade_api::get_search_random_slot(filter, atfw::trade_api::EnSearchSlotType::kReplicate);
    CASE_EXPECT_GT(replica_slot, 0);
    search.set_slot_id(replica_slot);
    search.set_sort_by(EN_TRADE_SEARCH_SORT_BY_PRICE);
    search.set_no_next_seed(true);
    int result = RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
        ctx, search, make_invoke_options(rpc::trade_search::packer::get_full_name_of_query(), kPriceResponse)));
    CASE_EXPECT_EQ(0, result);

    search.set_sort_by(EN_TRADE_SEARCH_SORT_BY_RECOMMEND_SCORE);
    search.set_count(1);
    search.mutable_query()->set_min_rarity(4);
    search.mutable_query()->set_max_rarity(6);
    result = RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
        ctx, search, make_invoke_options(rpc::trade_search::packer::get_full_name_of_query(), kScoreResponse)));
    CASE_EXPECT_EQ(0, result);

    SSTradeSearchGetRecommendOrderTicketReq recommend;
    recommend.set_slot_id(atfw::trade_api::get_recommend_order_ticket_random_slot(
        kMarket, DTradeOrderTicketMeta::kSalesOrder, atfw::trade_api::EnSearchSlotType::kMain));
    recommend.set_no_next_seed(true);
    auto& query = *recommend.mutable_query();
    query.set_area_code(kArea);
    query.set_order_ticket_type(DTradeOrderTicketMeta::kSalesOrder);
    query.set_trade_market_id(kMarket);
    for (int32_t rarity : {2, 5}) {
      auto& batch = *query.add_batch_recommend_score_rule();
      batch.mutable_rule()->set_count(rarity == 2 ? kMaximumCount : 1);
      batch.mutable_rule()->mutable_filter_rule()->set_min_rarity(rarity);
      batch.mutable_rule()->mutable_filter_rule()->set_max_rarity(rarity);
      batch.mutable_private_data()->set_value(rarity == 2 ? "first" : "second");
    }
    RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(
        atfw::testing::invoke_ss_action<handle::trade_search::task_action_get_recommend_order_ticket>(
            ctx, recommend,
            make_invoke_options(rpc::trade_search::packer::get_full_name_of_get_recommend_order_ticket(),
                                kBatchResponse))));
  });
  CASE_EXPECT_FALSE(task.empty());
  const auto completion = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(completion.task_exited);
  CASE_EXPECT_EQ(0, completion.result_code);

  SSTradeSearchQueryRsp price;
  SSTradeSearchQueryRsp score;
  CASE_EXPECT_TRUE(read_response(test, kPriceResponse, price));
  CASE_EXPECT_TRUE(read_response(test, kScoreResponse, score));
  CASE_EXPECT_EQ(0, price.result_code());
  CASE_EXPECT_EQ(0, score.result_code());
  CASE_EXPECT_EQ(1, price.orders_size());
  CASE_EXPECT_EQ(1, score.orders_size());
  if (price.orders_size() == 1) {
    CASE_EXPECT_EQ(kPriceTicket, price.orders(0).trade_order_ticket_id());
    CASE_EXPECT_EQ(kWidePrice, price.orders(0).sales_order().unit_price());
    CASE_EXPECT_FALSE(price.query_has_more_data());
  }
  if (score.orders_size() == 1) {
    CASE_EXPECT_EQ(kScoreTicket, score.orders(0).trade_order_ticket_id());
    CASE_EXPECT_TRUE(score.query_has_more_data());
  }

  SSTradeSearchGetRecommendOrderTicketRsp batch;
  CASE_EXPECT_TRUE(read_response(test, kBatchResponse, batch));
  CASE_EXPECT_EQ(0, batch.result_code());
  CASE_EXPECT_EQ(2, batch.result().batch_recommend_score_result_size());
  for (int index = 0; index < batch.result().batch_recommend_score_result_size(); ++index) {
    const auto& page = batch.result().batch_recommend_score_result(index);
    CASE_EXPECT_EQ(0U, page.sequence());
    CASE_EXPECT_EQ(index == 0 ? "first" : "second", page.private_data().value());
    CASE_EXPECT_EQ(index == 0 ? 2 : 5, page.result().min_rarity());
    CASE_EXPECT_EQ(index == 0 ? 2 : 5, page.result().max_rarity());
    CASE_EXPECT_EQ(1, page.result().order_ticket_size());
    if (page.result().order_ticket_size() == 1) {
      CASE_EXPECT_EQ(index == 0 ? 102 : 105, page.result().order_ticket(0).trade_order_ticket_id());
    }
  }

  logic_config::me()->set_server_instance_config_loader(nullptr);
  CASE_EXPECT_EQ(0, test.stop());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_search, custom_product_caches_reuse_pages_and_separate_filters) {
  using atfw::shared::config::logic_discovery_selector_cfg;
  using atfw::trade::DTradeOrderTicketMeta;
  using atfw::trade::SSTradeSearchQueryProductByGroupReq;
  using atfw::trade::SSTradeSearchQueryProductByGroupRsp;
  constexpr uint64_t kFirstPage = 21;
  constexpr uint64_t kNextPage = 22;
  constexpr int32_t kIndexType = 42;
  constexpr int32_t kFirstProduct = 101;
  constexpr int32_t kSecondProduct = 102;
  constexpr int32_t kFirstDefaultProduct = 131;
  constexpr int32_t kSecondDefaultProduct = 132;
  constexpr int32_t kFirstDefaultRarity = 1;

  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }
  CASE_EXPECT_TRUE(add_node(test, kClientNode, "search-action-client", options.type_id));
  CASE_EXPECT_TRUE(
      add_node(test, kSearchNode, "tradesvr-search", logic_discovery_selector_cfg::kTradesvrSearchFieldNumber));
  logic_config::me()->set_server_instance_config_loader(load_search_config);
  CASE_EXPECT_EQ(0, logic_config::me()->reload(*test.get_app()));
  CASE_EXPECT_EQ(0, logic_server_last_common_module()->reload());

  rpc::unit_test::ss_mock_rule_options search_node_options;
  search_node_options.match_node_id = kSearchNode;
  auto product_rule = rpc::trade_search::mock::query_product(
      [](rpc::context&, const SSTradeSearchQueryProductByGroupReq& request,
         SSTradeSearchQueryProductByGroupRsp& response) -> rpc::result_code_type {
        for (const auto& group : request.group_query()) {
          auto& group_result = *response.add_group_result();
          group_result.set_group_id(group.group_id());
          CASE_EXPECT_EQ(4, group.query().custom_search_rule_size());
          for (const auto& rule : group.query().custom_search_rule()) {
            auto& result = *group_result.mutable_result()->add_custom_search_result();
            result.set_sequence(rule.sequence());
            const auto& filter = rule.filter_rule();
            const auto product_id_offset = (static_cast<int32_t>(rule.sequence()) - 1) * 10;
            for (int32_t product : {kFirstProduct, kSecondProduct}) {
              const auto product_id = product + product_id_offset;
              auto& info = *result.add_info();
              auto& key = *info.mutable_basic_info()->mutable_trade_product_key();
              key.set_area_code(kArea);
              key.set_trade_market_id(kMarket);
              key.set_trade_product_id(product_id);
              auto& bound = *info.mutable_extra_info();
              bound.set_has_order(true);
              bound.set_rarity(filter.has_product_rule() ? filter.product_rule().min_rarity()
                                                         : kFirstDefaultRarity + (product - kFirstProduct));
              bound.set_trade_product_id(product_id);
            }
          }
        }
        RPC_RETURN_CODE(0);
      },
      search_node_options);
  CASE_EXPECT_TRUE(static_cast<bool>(product_rule));

  auto task =
      test.run_task("custom product view", std::chrono::seconds{3}, [](rpc::context& ctx) -> rpc::result_code_type {
        const auto group_id = atfw::trade_api::get_index_group_id_range().first;
        SSTradeSearchQueryProductByGroupReq request;
        request.set_slot_id(atfw::trade_api::get_search_random_slot(group_id, kArea, kMarket,
                                                                    DTradeOrderTicketMeta::kSalesOrder,
                                                                    atfw::trade_api::EnSearchSlotType::kReplicate));
        CASE_EXPECT_GT(request.slot_id(), 0);
        auto& group = *request.add_group_query();
        group.set_group_id(group_id);
        auto& query = *group.mutable_query();
        query.set_area_code(kArea);
        query.set_trade_market_id(kMarket);
        query.set_order_type(DTradeOrderTicketMeta::kSalesOrder);
        for (int index = 0; index < 3; ++index) {
          auto& rule = *query.add_custom_search_rule();
          rule.set_count(2);
          auto& filter = *rule.mutable_filter_rule()->mutable_product_rule();
          filter.set_min_rarity(index == 1 ? 5 : 2);
          auto& custom_index = *filter.add_custom_index_type();
          custom_index.set_type_id(kIndexType);
          custom_index.add_type_value(index == 2 ? 200 : 100);
        }
        query.add_custom_search_rule()->set_count(2);

        const auto rpc_name = rpc::trade_search::packer::get_full_name_of_query_product();
        CASE_EXPECT_EQ(
            0, RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query_product>(
                   ctx, request, make_invoke_options(rpc_name, kFirstPage))));

        auto& bound = *query.mutable_custom_search_rule(0)->mutable_filter_rule()->mutable_bound();
        bound.set_has_order(true);
        bound.set_rarity(2);
        bound.set_trade_product_id(kFirstProduct);
        auto& default_bound = *query.mutable_custom_search_rule(3)->mutable_filter_rule()->mutable_bound();
        default_bound.set_has_order(true);
        default_bound.set_rarity(kFirstDefaultRarity);
        default_bound.set_trade_product_id(kFirstDefaultProduct);
        RPC_RETURN_CODE(
            RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query_product>(
                ctx, request, make_invoke_options(rpc_name, kNextPage))));
      });
  CASE_EXPECT_FALSE(task.empty());
  const auto completion = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(completion.task_exited);
  CASE_EXPECT_EQ(0, completion.result_code);
  CASE_EXPECT_EQ(1U, test.transport().outbound_count_to(kSearchNode));

  for (uint64_t sequence : {kFirstPage, kNextPage}) {
    SSTradeSearchQueryProductByGroupRsp response;
    CASE_EXPECT_TRUE(read_response(test, sequence, response));
    CASE_EXPECT_EQ(0, response.result_code());
    CASE_EXPECT_EQ(1, response.group_result_size());
    if (response.group_result_size() == 1) {
      const auto& result = response.group_result(0).result();
      const std::array<int32_t, 4> expected{
          sequence == kFirstPage ? kFirstProduct : kSecondProduct,
          111,
          121,
          sequence == kFirstPage ? kFirstDefaultProduct : kSecondDefaultProduct,
      };
      CASE_EXPECT_EQ(static_cast<int>(expected.size()), result.custom_search_result_size());
      for (int index = 0; index < result.custom_search_result_size(); ++index) {
        const auto& page = result.custom_search_result(index);
        CASE_EXPECT_EQ(sequence == kNextPage && (index == 0 || index == 3) ? 1 : 2, page.info_size());
        if (page.info_size() > 0 && static_cast<size_t>(index) < expected.size()) {
          CASE_EXPECT_EQ(expected[static_cast<size_t>(index)],
                         page.info(0).basic_info().trade_product_key().trade_product_id());
        }
      }
    }
  }

  logic_config::me()->set_server_instance_config_loader(nullptr);
  CASE_EXPECT_EQ(0, test.stop());
}
}  // namespace
