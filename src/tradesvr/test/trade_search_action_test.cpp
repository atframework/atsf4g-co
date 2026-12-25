// Copyright 2026 atframework

#include <gsl/select-gsl.h>
#include <time/time_utility.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <unordered_set>
#include <utility>

#include "atframework/testing/mock_discovery.h"
#include "atframework/testing/mock_ss.h"
#include "atframework/testing/raw_transport.h"
#include "atframework/testing/runtime.h"
#include "atframework/testing/ss_action.h"
#include "config/logic_config.h"
#include "frame/test_macros.h"
#include "logic/action/task_action_batch_get_sales_basic.h"
#include "logic/action/task_action_get_order.h"
#include "logic/action/task_action_get_recommend_order_ticket.h"
#include "logic/action/task_action_get_recommend_product.h"
#include "logic/action/task_action_query.h"
#include "logic/action/task_action_query_aggregation_standard_price.h"
#include "logic/action/task_action_query_product.h"
#include "logic/action/task_action_query_standard_price_by_group.h"
#include "logic/global_search_cache_manager.h"
#include "logic/logic_server_setup.h"
#include "rpc/rpc_context.h"
#include "rpc/trade_index/tradeindexservice.atfw.gen.h"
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

#if defined(PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS) && PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS
struct global_search_cache_manager_test_accessor {
  static void merge_recommendation_shard(const atfw::trade::DTradeRecommendOrderTicketResult& result,
                                         const global_search_cache_manager::recommend_order_ticket_view_group& group) {
    global_search_cache_manager::me()->internal_unpack_recommend_rules(result, group);
  }

  static auto hot_sale_page(global_search_cache_manager& manager, int32_t group, int32_t area, int32_t market) {
    return manager.mutable_query_product_cache_hot_sale(group, area, market,
                                                        atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
                                                        atfw::trade_api::product_index_hot_sale_key::min());
  }

  static auto standard_price_page(global_search_cache_manager& manager, int32_t group, int32_t area, int32_t market) {
    return manager.mutable_query_standard_price_cache(group, area, market,
                                                      atfw::trade::DTradeOrderTicketMeta::kSalesOrder,
                                                      atfw::trade::EN_TRADE_STANDARD_PRICE_SORT_ASCENDING);
  }

  static void leave_uninitialized_price_group(global_search_cache_manager& manager, int32_t group) {
    // 模拟 group_id 已插入、分组对象尚未创建成功。
    manager.standard_price_query_group_cache_[group].reset();
  }

  static void drop_page_timers(global_search_cache_manager& manager) {
    manager.product_query_expire_list_.clear();
    manager.standard_price_query_expire_list_.clear();
  }

  static void check_leaks(global_search_cache_manager& manager) {
    rpc::context ctx{rpc::context::create_without_task()};
    manager.leak_checking_global_index(ctx);
  }

  static bool is_search_view_bound_empty(const global_search_cache_manager& manager) {
    return manager.view_key_bound_.empty();
  }

  static bool has_bound_exclude_in_search_view_group(const global_search_cache_manager& manager) {
    for (const auto& group : manager.view_key_bound_) {
      if (group.first.view_key.has_bound_exclude()) {
        return true;
      }
    }
    return false;
  }

  static global_search_cache_manager::stats_group& mutable_search_stats(global_search_cache_manager& manager) {
    return manager.stats_search_;
  }

  static void reset_search_stats(global_search_cache_manager& manager) {
    global_search_cache_manager::init_stats_group(manager.stats_search_);
  }

  static size_t update_search_stats(global_search_cache_manager& manager) {
    return global_search_cache_manager::update_stats_group(manager.stats_search_, "search view");
  }
};
#endif

namespace {
constexpr uint64_t kClientNode = 0x110000A1;
constexpr uint64_t kSearchNode = 0x110000A2;
constexpr uint64_t kOrderNode = 0x110000A3;
constexpr uint64_t kIndexNode = 0x110000A4;
constexpr uint64_t kSecondOrderNode = 0x110000A5;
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

static void configure_search_runtime(atfw::testing::runtime& test,
                                     decltype(&load_search_config) load = load_search_config) {
  logic_config::me()->set_server_instance_config_loader(load);
  CASE_EXPECT_EQ(0, logic_config::me()->reload(*test.get_app()));
  CASE_EXPECT_EQ(0, logic_server_last_common_module()->reload());
}

static void load_search_page_config(atfw::atapp::app& app, logic_config& logic,
                                    logic_config::server_instance_config_ptr& config) {
  load_search_config(app, logic, config);
  auto& settings = static_cast<atfw::trade::config::tradesvr_search_cfg&>(*config);
  settings.mutable_market_product_view_leak_timeout()->set_seconds(600);
}

static void load_single_node_search_groups(atfw::atapp::app& app, logic_config& logic,
                                           logic_config::server_instance_config_ptr& config) {
  load_search_config(app, logic, config);
  auto& settings = static_cast<atfw::trade::config::tradesvr_search_cfg&>(*config);
  settings.set_search_query_order_max_nodes(1);
  settings.set_order_ticket_max_internal_groups(2);
}

static void load_search_batch_limits(atfw::atapp::app& app, logic_config& logic,
                                     logic_config::server_instance_config_ptr& config) {
  load_search_config(app, logic, config);
  auto& settings = static_cast<atfw::trade::config::tradesvr_search_cfg&>(*config);
  settings.set_order_max_count(2);
  settings.set_product_max_count(3);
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

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_search, concurrent_product_queries_share_pages_and_merge_each_custom_cursor) {
  using atfw::trade::SSTradeSearchGetRecommendProductReq;
  using atfw::trade::SSTradeSearchGetRecommendProductRsp;
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }
  CASE_EXPECT_TRUE(add_node(test, kSearchNode, "tradesvr-search",
                            atfw::shared::config::logic_discovery_selector_cfg::kTradesvrSearchFieldNumber));
  configure_search_runtime(test);
  auto& config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
  const auto previous_count = config.index_group_count();
  config.set_index_group_count(2);
  auto restore = gsl::finally([&] {
    config.set_index_group_count(previous_count);
    logic_config::me()->set_server_instance_config_loader(nullptr);
  });

  rpc::unit_test::ss_mock_rule_options upstream;
  upstream.match_node_id = kSearchNode;
  upstream.delay_generations = 4;
  auto mock = rpc::trade_search::mock::query_product(
      [](rpc::context&, const atfw::trade::SSTradeSearchQueryProductByGroupReq& request,
         atfw::trade::SSTradeSearchQueryProductByGroupRsp& response) -> rpc::result_code_type {
        CASE_EXPECT_EQ(2, request.group_query_size());
        for (const auto& group : request.group_query()) {
          auto& result = *response.add_group_result();
          result.set_group_id(group.group_id());
          CASE_EXPECT_EQ(2, group.query().custom_search_rule_size());
          for (const auto& rule : group.query().custom_search_rule()) {
            auto& page = *result.mutable_result()->add_custom_search_result();
            page.set_sequence(rule.sequence());
            const bool single = rule.filter_rule().product_rule().custom_index_type_size() == 1;
            // 两组分别持有稀有度 1、3 和 2、4。单个自定义索引降序，组合条件升序。
            for (int offset : {0, 2}) {
              auto& info = *page.add_info()->mutable_extra_info();
              const auto rarity = group.group_id() + (single ? 2 - offset : offset);
              info.set_has_order(true);
              info.set_rarity(rarity);
              info.set_trade_product_id(100 + rarity);
            }
          }
        }
        RPC_RETURN_CODE(0);
      },
      upstream);
  CASE_EXPECT_TRUE(static_cast<bool>(mock));

  SSTradeSearchGetRecommendProductReq request;
  auto& query = *request.mutable_query();
  query.set_area_code(kArea);
  query.set_trade_market_id(kMarket + 17);
  query.set_order_type(atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
  request.set_slot_id(atfw::trade_api::get_search_random_slot(1, kArea, query.trade_market_id(), query.order_type(),
                                                              atfw::trade_api::EnSearchSlotType::kReplicate));
  for (int fields : {1, 2}) {
    auto& rule = *query.add_custom_search_rule();
    rule.set_count(2);
    for (int type = 1; type <= fields; ++type) {
      auto* condition = rule.mutable_filter_rule()->mutable_product_rule()->add_custom_index_type();
      condition->set_type_id(type);
      condition->add_type_value(7);
    }
  }

  auto start = [&](SSTradeSearchGetRecommendProductRsp& response) {
    return test.run_task("custom product page", std::chrono::seconds{3}, [request, &response](rpc::context& ctx) {
      return global_search_cache_manager::me()->recommend_product(ctx, request, response);
    });
  };
  SSTradeSearchGetRecommendProductRsp first, concurrent, next;
  const auto initial = start(first);
  for (auto& rule : *query.mutable_custom_search_rule()) {
    rule.set_sequence(42);
    rule.mutable_private_data()->set_value("second");
  }
  const auto overlapping = start(concurrent);
  const auto check = [&](const SSTradeSearchGetRecommendProductRsp& response, int offset, uint64_t sequence) {
    CASE_EXPECT_EQ(0, response.result_code());
    const auto& pages = response.result().custom_search_result();
    CASE_EXPECT_EQ(2, pages.size());
    for (int index = 0; index < pages.size(); ++index) {
      const auto& page = pages.Get(index);
      CASE_EXPECT_EQ(sequence, page.sequence());
      CASE_EXPECT_EQ(sequence == 0 ? "" : "second", page.private_data().value());
      CASE_EXPECT_EQ(offset == 0, page.more_info());
      CASE_EXPECT_EQ(2, page.info_size());
      for (int item = 0; item < page.info_size(); ++item) {
        CASE_EXPECT_EQ(index == 0 ? 4 - offset - item : 1 + offset + item, page.info(item).extra_info().rarity());
      }
    }
  };
  CASE_EXPECT_EQ(0, test.wait(initial, std::chrono::seconds{5}).result_code);
  CASE_EXPECT_EQ(0, test.wait(overlapping, std::chrono::seconds{5}).result_code);
  check(first, 0, 0);
  check(concurrent, 0, 42);
  for (int index = 0; index < 2 && index < first.result().custom_search_result_size(); ++index) {
    const auto& page = first.result().custom_search_result(index);
    if (page.info_size() == 2) {
      *query.mutable_custom_search_rule(index)->mutable_filter_rule()->mutable_bound() = page.info(1).extra_info();
    }
  }
  const auto following = start(next);
  CASE_EXPECT_EQ(0, test.wait(following, std::chrono::seconds{5}).result_code);
  check(next, 2, 42);
  CASE_EXPECT_EQ(1U, test.transport().outbound_count_to(kSearchNode));
  CASE_EXPECT_EQ(0, test.stop());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_search, hot_sale_cache_refetches_short_and_expired_pages) {
  using atfw::shared::config::logic_discovery_selector_cfg;
  using atfw::trade::DTradeOrderTicketMeta;
  using atfw::trade::SSTradeConditionIndexReq;
  using atfw::trade::SSTradeConditionIndexRsp;
  using atfw::trade::SSTradeSearchQueryProductByGroupReq;
  using atfw::trade::SSTradeSearchQueryProductByGroupRsp;
  using clock = atfw::util::time::time_utility;
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }
  CASE_EXPECT_TRUE(add_node(test, kClientNode, "search-action-client", options.type_id));
  CASE_EXPECT_TRUE(
      add_node(test, kIndexNode, "tradesvr-index", logic_discovery_selector_cfg::kTradesvrIndexFieldNumber));
  configure_search_runtime(test);
  auto& trade_config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
  const auto previous_timeout = trade_config.market_product_recommend_timeout();
  const auto previous_group_count = trade_config.index_group_count();
  trade_config.set_index_group_count(2);
  CASE_EXPECT_EQ(0, global_search_cache_manager::me()->reload());
  trade_config.mutable_market_product_recommend_timeout()->set_seconds(10);
  const auto original_offset = clock::get_global_now_offset();
  auto restore_config = gsl::finally([&] {
    clock::set_global_now_offset(original_offset);
    *trade_config.mutable_market_product_recommend_timeout() = previous_timeout;
    trade_config.set_index_group_count(previous_group_count);
    logic_config::me()->set_server_instance_config_loader(nullptr);
  });

  bool rankings_changed = false;
  size_t index_calls = 0;
  rpc::unit_test::ss_mock_rule_options index_options;
  index_options.match_node_id = kIndexNode;
  auto index_rule = rpc::trade_index::mock::condition_index(
      [&](rpc::context&, const SSTradeConditionIndexReq& request,
          SSTradeConditionIndexRsp& response) -> rpc::result_code_type {
        ++index_calls;
        response.set_slot_id(request.slot_id());
        auto& page = *response.mutable_search_result()->mutable_hot_sale_result();
        const auto& query = request.query();
        const auto& rank = query.hot_sale_rule();
        const int32_t first_product = rankings_changed ? 206 : 201;
        const int32_t last_product = rankings_changed ? 206 : 205;
        for (int32_t product = first_product; product <= last_product; ++product) {
          if (rank.has_filter_rule() && rank.filter_rule().has_bound() &&
              product <= rank.filter_rule().bound().trade_product_id()) {
            continue;
          }
          if (page.info_size() >= rank.count()) {
            page.set_more_info(true);
            break;
          }
          auto& info = *page.add_info();
          auto& key = *info.mutable_basic_info()->mutable_trade_product_key();
          key.set_area_code(query.area_code());
          key.set_trade_market_id(query.trade_market_id());
          key.set_trade_product_id(product);
          auto& bound = *info.mutable_extra_info();
          bound.set_has_order(true);
          bound.set_sale_count(100);
          bound.set_lowest_price(70);
          bound.set_trade_product_id(product);
        }
        RPC_RETURN_CODE(0);
      },
      index_options);
  CASE_EXPECT_TRUE(static_cast<bool>(index_rule));

  auto task = test.run_task("hot sale cache", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
    const auto group_id = atfw::trade_api::get_index_group_id_range().first;
    SSTradeSearchQueryProductByGroupReq request;
    request.set_slot_id(atfw::trade_api::get_search_random_slot(
        group_id, kArea, kMarket, DTradeOrderTicketMeta::kSalesOrder, atfw::trade_api::EnSearchSlotType::kMain));
    auto& group = *request.add_group_query();
    group.set_group_id(group_id);
    auto& query = *group.mutable_query();
    query.set_area_code(kArea);
    query.set_trade_market_id(kMarket);
    query.set_order_type(DTradeOrderTicketMeta::kSalesOrder);
    auto& rank = *query.mutable_hot_sale_rule();
    uint64_t sequence = 60;
    const auto check = [&](int64_t count, std::initializer_list<int32_t> expected_products, bool more_info,
                           size_t expected_calls) -> rpc::result_code_type {
      rank.set_count(count);
      const auto status =
          RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query_product>(
              ctx, request,
              make_invoke_options(rpc::trade_search::packer::get_full_name_of_query_product(), ++sequence)));
      if (status < 0) {
        RPC_RETURN_CODE(status);
      }
      SSTradeSearchQueryProductByGroupRsp response;
      CASE_EXPECT_TRUE(read_response(test, sequence, response));
      CASE_EXPECT_EQ(0, response.result_code());
      CASE_EXPECT_EQ(1, response.group_result_size());
      if (response.group_result_size() == 1) {
        CASE_EXPECT_EQ(group_id, response.group_result(0).group_id());
        CASE_EXPECT_TRUE(response.group_result(0).result().has_hot_sale_result());
        const auto& page = response.group_result(0).result().hot_sale_result();
        CASE_EXPECT_EQ(more_info, page.more_info());
        CASE_EXPECT_EQ(expected_products.size(), static_cast<size_t>(page.info_size()));
        if (expected_products.size() == static_cast<size_t>(page.info_size())) {
          int index = 0;
          for (auto product : expected_products) {
            CASE_EXPECT_EQ(product, page.info(index++).basic_info().trade_product_key().trade_product_id());
          }
        }
      }
      CASE_EXPECT_EQ(expected_calls, index_calls);
      RPC_RETURN_CODE(0);
    };

    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check(1, {201}, true, 1)));
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check(2, {201, 202}, true, 2)));
    // Reuse the wider page for a cursor after the first of two equally ranked products.
    auto& bound = *rank.mutable_filter_rule()->mutable_bound();
    bound.set_has_order(true);
    bound.set_sale_count(100);
    bound.set_lowest_price(70);
    bound.set_trade_product_id(201);
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check(1, {202}, true, 2)));
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check(2, {202, 203}, true, 3)));
    const auto next_page_bound = bound;
    rank.clear_filter_rule();
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check(4, {201, 202, 203, 204}, true, 4)));

    // The nearest cached page is too short, so this cursor needs a new request.
    *rank.mutable_filter_rule()->mutable_bound() = next_page_bound;
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check(3, {202, 203, 204}, true, 5)));
    rank.clear_filter_rule();

    rankings_changed = true;
    clock::set_global_now_offset(original_offset + std::chrono::seconds{11});
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check(1, {206}, false, 6)));
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check(3, {206}, false, 6)));
    // 主槽需要显式返回空末页，供副本区分查无数据和分组失败。
    rank.mutable_filter_rule()->mutable_product_rule()->set_min_rarity(1);
    auto& end = *rank.mutable_filter_rule()->mutable_bound();
    end = next_page_bound;
    end.set_trade_product_id(206);
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check(1, {}, false, 7)));
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check(3, {}, false, 7)));
    rank.clear_filter_rule();
    CASE_EXPECT_EQ(0, global_search_cache_manager::me()->reload());
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check(3, {206}, false, 7)));
    // 分组缩减后，原来的第一组末页不再覆盖全部商品。
    trade_config.set_index_group_count(1);
    rankings_changed = false;
    CASE_EXPECT_EQ(0, global_search_cache_manager::me()->reload());
    CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check(3, {201, 202, 203}, true, 8)));
    RPC_RETURN_CODE(0);
  });
  const auto completion = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(completion.task_exited);
  CASE_EXPECT_EQ(0, completion.result_code);
  CASE_EXPECT_EQ(0, test.stop());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_search, product_query_propagates_index_errors_and_retries_failed_pages) {
  using atfw::shared::config::logic_discovery_selector_cfg;
  using atfw::trade::DTradeOrderTicketMeta;
  constexpr int32_t kUnavailable = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE;
  constexpr int32_t kTimeout = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
  constexpr int32_t kInvalidBody = PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
  constexpr int32_t kBusy = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SYSTEM_BUSY;
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }
  CASE_EXPECT_TRUE(add_node(test, kClientNode, "search-action-client", options.type_id));
  configure_search_runtime(test);
  auto restore = gsl::finally([] { logic_config::me()->set_server_instance_config_loader(nullptr); });
  const auto index_rpc = rpc::trade_index::packer::get_full_name_of_condition_index();
  atfw::testing::ss_rule_options once;
  once.times = 1;
  auto timeout = test.ss().mock_error(index_rpc, kTimeout, once);
  once.malformed_body = true;
  auto malformed = test.ss().mock_untyped(
      index_rpc, [](rpc::context&, const atfw::SSMsg&, atfw::SSMsg&) -> rpc::result_code_type { RPC_RETURN_CODE(0); },
      once);
  size_t replies = 0;
  auto index_rule = rpc::trade_index::mock::condition_index(
      [&](rpc::context&, const atfw::trade::SSTradeConditionIndexReq& request,
          atfw::trade::SSTradeConditionIndexRsp& response) -> rpc::result_code_type {
        response.set_slot_id(request.slot_id());
        auto& page = *response.mutable_search_result()->mutable_hot_sale_result();
        if (++replies == 1) {
          response.set_result_code(kBusy);
        } else {
          auto& info = *page.add_info();
          auto& key = *info.mutable_basic_info()->mutable_trade_product_key();
          key.set_area_code(request.query().area_code());
          key.set_trade_market_id(request.query().trade_market_id());
          key.set_trade_product_id(301);
          info.mutable_extra_info()->set_trade_product_id(301);
        }
        RPC_RETURN_CODE(0);
      });
  CASE_EXPECT_TRUE(timeout && malformed && index_rule);

  auto task =
      test.run_task("product index errors", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        const auto group_id = atfw::trade_api::get_index_group_id_range().first;
        atfw::trade::SSTradeSearchQueryProductByGroupReq request;
        request.set_slot_id(atfw::trade_api::get_search_random_slot(
            group_id, kArea, kMarket, DTradeOrderTicketMeta::kSalesOrder, atfw::trade_api::EnSearchSlotType::kMain));
        auto& group = *request.add_group_query();
        group.set_group_id(group_id);
        auto& query = *group.mutable_query();
        query.set_area_code(kArea);
        query.set_trade_market_id(kMarket);
        query.set_order_type(DTradeOrderTicketMeta::kSalesOrder);
        query.mutable_hot_sale_rule()->set_count(1);
        uint64_t sequence = 80;
        for (int32_t expected : {kUnavailable, kTimeout, kInvalidBody, kBusy, 0, 0}) {
          if (expected == kTimeout) {
            CASE_EXPECT_TRUE(
                add_node(test, kIndexNode, "tradesvr-index", logic_discovery_selector_cfg::kTradesvrIndexFieldNumber));
            CASE_EXPECT_EQ(0, logic_server_last_common_module()->reload());
          }
          const auto status =
              RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query_product>(
                  ctx, request,
                  make_invoke_options(rpc::trade_search::packer::get_full_name_of_query_product(), ++sequence)));
          if (status < 0) {
            RPC_RETURN_CODE(status);
          }
          atfw::trade::SSTradeSearchQueryProductByGroupRsp response;
          CASE_EXPECT_TRUE(read_response(test, sequence, response));
          CASE_EXPECT_EQ(expected, response.result_code());
          CASE_EXPECT_EQ(1, response.group_result_size());
          if (response.group_result_size() == 1) {
            const auto& page = response.group_result(0).result().hot_sale_result();
            CASE_EXPECT_EQ(expected == 0 ? 1 : 0, page.info_size());
            if (page.info_size() == 1) {
              CASE_EXPECT_EQ(301, page.info(0).basic_info().trade_product_key().trade_product_id());
            }
          }
        }
        RPC_RETURN_CODE(0);
      });
  const auto completion = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(completion.task_exited);
  CASE_EXPECT_EQ(0, completion.result_code);
  CASE_EXPECT_EQ(2U, replies);
  CASE_EXPECT_EQ(0, test.stop());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_search, hot_sale_retries_failed_group_even_when_another_group_fills_the_page) {
  using atfw::shared::config::logic_discovery_selector_cfg;
  using atfw::trade::DTradeOrderTicketMeta;
  constexpr int32_t kBusy = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SYSTEM_BUSY;
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }
  CASE_EXPECT_TRUE(add_node(test, kClientNode, "search-action-client", options.type_id));
  CASE_EXPECT_TRUE(
      add_node(test, kIndexNode, "tradesvr-index", logic_discovery_selector_cfg::kTradesvrIndexFieldNumber));
  configure_search_runtime(test);
  auto& config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
  const auto previous_count = config.index_group_count();
  config.set_index_group_count(2);
  auto restore = gsl::finally([&] {
    config.set_index_group_count(previous_count);
    logic_config::me()->set_server_instance_config_loader(nullptr);
  });

  const auto groups = atfw::trade_api::get_index_group_id_range();
  int first_calls = 0;
  int second_calls = 0;
  auto index_rule = rpc::trade_index::mock::condition_index(
      [&](rpc::context&, const atfw::trade::SSTradeConditionIndexReq& request,
          atfw::trade::SSTradeConditionIndexRsp& response) -> rpc::result_code_type {
        const auto group = atfw::trade_api::get_index_slot_group_id(request.slot_id());
        response.set_slot_id(request.slot_id());
        if (group == groups.first) {
          ++first_calls;
        } else if (++second_calls == 1) {
          response.set_result_code(kBusy);
          RPC_RETURN_CODE(0);
        }
        auto& info = *response.mutable_search_result()->mutable_hot_sale_result()->add_info();
        auto& key = *info.mutable_basic_info()->mutable_trade_product_key();
        key.set_area_code(kArea);
        key.set_trade_market_id(kMarket);
        key.set_trade_product_id(100 + group);
        info.mutable_extra_info()->set_trade_product_id(100 + group);
        RPC_RETURN_CODE(0);
      });
  CASE_EXPECT_TRUE(static_cast<bool>(index_rule));
  auto task = test.run_task(
      "hot sale group recovery", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        atfw::trade::SSTradeSearchQueryProductByGroupReq request;
        request.set_slot_id(atfw::trade_api::get_search_random_slot(groups.first, kArea, kMarket,
                                                                    DTradeOrderTicketMeta::kSalesOrder,
                                                                    atfw::trade_api::EnSearchSlotType::kMain));
        for (auto id : {groups.first, groups.second}) {
          auto& group = *request.add_group_query();
          group.set_group_id(id);
          auto& query = *group.mutable_query();
          query.set_area_code(kArea);
          query.set_trade_market_id(kMarket);
          query.set_order_type(DTradeOrderTicketMeta::kSalesOrder);
          query.mutable_hot_sale_rule()->set_count(1);
        }
        uint64_t sequence = 90;
        for (int32_t expected : {kBusy, 0, 0}) {
          const auto status =
              RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query_product>(
                  ctx, request,
                  make_invoke_options(rpc::trade_search::packer::get_full_name_of_query_product(), ++sequence)));
          if (status < 0) {
            RPC_RETURN_CODE(status);
          }
          atfw::trade::SSTradeSearchQueryProductByGroupRsp response;
          CASE_EXPECT_TRUE(read_response(test, sequence, response));
          CASE_EXPECT_EQ(expected, response.result_code());
          CASE_EXPECT_EQ(2, response.group_result_size());
          for (const auto& group : response.group_result()) {
            const bool failed = expected == kBusy && group.group_id() == groups.second;
            CASE_EXPECT_EQ(!failed, group.result().has_hot_sale_result());
            const auto& page = group.result().hot_sale_result();
            CASE_EXPECT_EQ(failed ? 0 : 1, page.info_size());
            if (page.info_size() == 1) {
              CASE_EXPECT_EQ(100 + group.group_id(), page.info(0).basic_info().trade_product_key().trade_product_id());
            }
          }
        }
        RPC_RETURN_CODE(0);
      });
  const auto completion = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(completion.task_exited);
  CASE_EXPECT_EQ(0, completion.result_code);
  CASE_EXPECT_EQ(1, first_calls);
  CASE_EXPECT_EQ(2, second_calls);
  CASE_EXPECT_EQ(0, test.stop());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization, misc-use-anonymous-namespace)
CASE_TEST(trade_search, hot_sale_expands_the_leading_group_regardless_of_group_order) {
  using atfw::shared::config::logic_discovery_selector_cfg;
  using atfw::trade::DTradeOrderTicketMeta;
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }
  CASE_EXPECT_TRUE(
      add_node(test, kIndexNode, "tradesvr-index", logic_discovery_selector_cfg::kTradesvrIndexFieldNumber));
  configure_search_runtime(test);
  auto& config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
  const auto previous_count = config.index_group_count();
  config.set_index_group_count(2);
  auto restore = gsl::finally([&] {
    config.set_index_group_count(previous_count);
    logic_config::me()->set_server_instance_config_loader(nullptr);
    CASE_EXPECT_EQ(0, test.stop());
  });

  const auto groups = atfw::trade_api::get_index_group_id_range();
  auto index_rule = rpc::trade_index::mock::condition_index(
      [&](rpc::context&, const atfw::trade::SSTradeConditionIndexReq& request,
          atfw::trade::SSTradeConditionIndexRsp& response) -> rpc::result_code_type {
        const auto group = atfw::trade_api::get_index_slot_group_id(request.slot_id());
        const auto market = request.query().trade_market_id();
        const bool leading = group == (market == kMarket ? groups.first : groups.second);
        response.set_slot_id(request.slot_id());
        auto& page = *response.mutable_search_result()->mutable_hot_sale_result();
        for (int32_t i = 0; i < 2; ++i) {
          if (i >= request.query().hot_sale_rule().count()) {
            page.set_more_info(true);
            break;
          }
          auto& info = *page.add_info();
          auto& key = *info.mutable_basic_info()->mutable_trade_product_key();
          key.set_area_code(kArea);
          key.set_trade_market_id(market);
          key.set_trade_product_id((group * 100) + i);
          auto& rank = *info.mutable_extra_info();
          rank.set_trade_product_id(key.trade_product_id());
          rank.set_has_order(true);
          rank.set_lowest_price(70);
          rank.set_sale_count((leading ? 100 : 10) - i);
        }
        RPC_RETURN_CODE(0);
      });
  CASE_EXPECT_TRUE(static_cast<bool>(index_rule));
  auto task =
      test.run_task("expand hot sale", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        // 两个市场的领先分组相反。另一组销量 10 的商品不能挤掉领先组尚未缓存的 99。
        for (const auto market : {kMarket, kMarket + 1}) {
          for (int count : {1, 2}) {
            atfw::trade::SSTradeSearchQueryProductByGroupReq request;
            request.set_slot_id(atfw::trade_api::get_search_random_slot(groups.first, kArea, market,
                                                                        DTradeOrderTicketMeta::kSalesOrder,
                                                                        atfw::trade_api::EnSearchSlotType::kMain));
            for (auto id : {groups.first, groups.second}) {
              auto& group = *request.add_group_query();
              group.set_group_id(id);
              auto& query = *group.mutable_query();
              query.set_area_code(kArea);
              query.set_trade_market_id(market);
              query.set_order_type(DTradeOrderTicketMeta::kSalesOrder);
              query.mutable_hot_sale_rule()->set_count(count);
            }
            atfw::trade::SSTradeSearchQueryProductByGroupRsp response;
            const auto result =
                RPC_AWAIT_CODE_RESULT(global_search_cache_manager::me()->query_product(ctx, request, response));
            CASE_EXPECT_EQ(0, result);
            CASE_EXPECT_EQ(2, response.group_result_size());
            int leading_groups = 0;
            for (const auto& group : response.group_result()) {
              if (group.group_id() == (market == kMarket ? groups.first : groups.second)) {
                ++leading_groups;
                const auto& page = group.result().hot_sale_result();
                CASE_EXPECT_EQ(count, page.info_size());
                CASE_EXPECT_EQ(count == 1, page.more_info());
                if (page.info_size() == count) {
                  CASE_EXPECT_EQ(101 - count, page.info(count - 1).extra_info().sale_count());
                }
              }
            }
            CASE_EXPECT_EQ(1, leading_groups);
          }
        }
        RPC_RETURN_CODE(0);
      });
  const auto completion = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(completion.task_exited);
  CASE_EXPECT_EQ(0, completion.result_code);
}

static void run_hot_sale_recommendation_cache_case(int32_t group_count, int32_t expected_count) {
  using atfw::shared::config::logic_discovery_selector_cfg;
  using atfw::trade::SSTradeSearchGetRecommendProductReq;
  using atfw::trade::SSTradeSearchGetRecommendProductRsp;
  using atfw::trade::SSTradeSearchQueryProductByGroupReq;
  using atfw::trade::SSTradeSearchQueryProductByGroupRsp;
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
  configure_search_runtime(
      test, [](atfw::atapp::app& app, logic_config& logic, logic_config::server_instance_config_ptr& config) {
        load_search_config(app, logic, config);
        auto& settings = static_cast<atfw::trade::config::tradesvr_search_cfg&>(*config);
        settings.set_recommend_product_max_prefetch_count_per_group(1);
        settings.set_recommend_product_max_count(2);
      });
  auto& trade_config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
  const auto previous_group_count = trade_config.index_group_count();
  trade_config.set_index_group_count(group_count);
  auto restore_config = gsl::finally([&] {
    trade_config.set_index_group_count(previous_group_count);
    logic_config::me()->set_server_instance_config_loader(nullptr);
  });

  rpc::unit_test::ss_mock_rule_options search_options;
  search_options.match_node_id = kSearchNode;
  auto search_rule = rpc::trade_search::mock::query_product(
      [group_count, expected_count](rpc::context&, const SSTradeSearchQueryProductByGroupReq& request,
                                    SSTradeSearchQueryProductByGroupRsp& response) -> rpc::result_code_type {
        CASE_EXPECT_EQ(group_count, request.group_query_size());
        response.set_slot_id(request.slot_id());
        for (const auto& group : request.group_query()) {
          CASE_EXPECT_EQ(1, group.query().hot_sale_rule().count());
          auto& output = *response.add_group_result();
          output.set_group_id(group.group_id());
          auto& page = *output.mutable_result()->mutable_hot_sale_result();
          // 超过服务上限时，各组都已返回末页，more_info 应由合并截断产生。
          page.set_more_info(group_count == expected_count);
          const auto product_id = 100 + group.group_id();
          auto& info = *page.add_info();
          auto& key = *info.mutable_basic_info()->mutable_trade_product_key();
          key.set_area_code(group.query().area_code());
          key.set_trade_market_id(group.query().trade_market_id());
          key.set_trade_product_id(product_id);
          auto& bound = *info.mutable_extra_info();
          bound.set_has_order(true);
          bound.set_sale_count(100);
          bound.set_trade_product_id(product_id);
        }
        RPC_RETURN_CODE(0);
      },
      search_options);
  CASE_EXPECT_TRUE(static_cast<bool>(search_rule));

  auto task = test.run_task(
      "capped hot sale prefetch", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        SSTradeSearchGetRecommendProductReq request;
        auto& query = *request.mutable_query();
        query.set_area_code(kArea);
        query.set_trade_market_id(kMarket);
        query.set_order_type(atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
        const auto first_group = atfw::trade_api::get_index_group_id_range().first;
        request.set_slot_id(atfw::trade_api::get_search_random_slot(first_group, kArea, kMarket, query.order_type(),
                                                                    atfw::trade_api::EnSearchSlotType::kReplicate));
        for (uint64_t sequence : {71U, 72U, 73U}) {
          if (sequence == 73) {
            test.discovery().remove_node(kSearchNode);
            CASE_EXPECT_EQ(0, logic_server_last_common_module()->reload());
            trade_config.set_index_group_count(group_count);
          }
          // 热销允许跨组补齐数据，合并后可以超过请求量。
          query.mutable_hot_sale_rule()->set_count(sequence == 73 || (group_count == 1 && sequence == 71) ? 1 : 4);
          const auto status = RPC_AWAIT_CODE_RESULT(
              atfw::testing::invoke_ss_action<handle::trade_search::task_action_get_recommend_product>(
                  ctx, request,
                  make_invoke_options(rpc::trade_search::packer::get_full_name_of_get_recommend_product(), sequence)));
          if (status < 0) {
            RPC_RETURN_CODE(status);
          }
          SSTradeSearchGetRecommendProductRsp response;
          CASE_EXPECT_TRUE(read_response(test, sequence, response));
          CASE_EXPECT_EQ(0, response.result_code());
          const auto& page = response.result().hot_sale_result();
          CASE_EXPECT_EQ(expected_count, page.info_size());
          CASE_EXPECT_TRUE(page.more_info());
          if (page.info_size() == expected_count) {
            for (int index = 0; index < expected_count; ++index) {
              CASE_EXPECT_EQ(100 + first_group + index,
                             page.info(index).basic_info().trade_product_key().trade_product_id());
            }
          }
        }
        query.set_trade_market_id(kMarket + 1);
        CASE_EXPECT_EQ(
            0, RPC_AWAIT_CODE_RESULT(
                   atfw::testing::invoke_ss_action<handle::trade_search::task_action_get_recommend_product>(
                       ctx, request,
                       make_invoke_options(rpc::trade_search::packer::get_full_name_of_get_recommend_product(), 74))));
        SSTradeSearchGetRecommendProductRsp missing;
        CASE_EXPECT_TRUE(read_response(test, 74, missing));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE, missing.result_code());
        CASE_EXPECT_TRUE(missing.result().hot_sale_result().info().empty());
        RPC_RETURN_CODE(0);
      });
  const auto completion = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(completion.task_exited);
  CASE_EXPECT_EQ(0, completion.result_code);
  CASE_EXPECT_EQ(1U, test.transport().outbound_count_to(kSearchNode));
  CASE_EXPECT_EQ(0, test.stop());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_search, hot_sale_recommendation_reuses_capped_prefetch) {
  run_hot_sale_recommendation_cache_case(2, 2);
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_search, hot_sale_recommendation_caps_merged_groups_at_service_limit) {
  run_hot_sale_recommendation_cache_case(3, 2);
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_search, single_group_hot_sale_recommendation_reuses_partial_page) {
  run_hot_sale_recommendation_cache_case(1, 1);
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_search, standard_price_propagates_downstream_errors) {
  using atfw::shared::config::logic_discovery_selector_cfg;
  using atfw::trade::DTradeBatchQueryStandardPriceResult;
  using atfw::trade::DTradeBatchQueryStandardPriceRule;
  using atfw::trade::DTradeOrderTicketMeta;
  using atfw::trade::SSTradeIndexQueryStandardPriceReq;
  using atfw::trade::SSTradeIndexQueryStandardPriceRsp;
  using atfw::trade::SSTradeQueryAggregationStandardPriceReq;
  using atfw::trade::SSTradeQueryAggregationStandardPriceRsp;
  using atfw::trade::SSTradeQueryStandardPriceByGroupReq;
  using atfw::trade::SSTradeQueryStandardPriceByGroupRsp;
  constexpr int32_t kDownstreamError = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SEARCH_SYSTEM_BUSY;
  constexpr int32_t kUnavailable = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE;
  constexpr int32_t kTimeout = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
  constexpr int32_t kInvalidBody = PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
  constexpr int32_t kEmptyMarket = kMarket + 2;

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
  configure_search_runtime(test);
  auto& trade_config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
  const auto previous_trade_config = trade_config;
  trade_config.set_index_group_count(1);
  auto restore_config = gsl::finally([&trade_config, previous_trade_config] {
    trade_config.CopyFrom(previous_trade_config);
    logic_config::me()->set_server_instance_config_loader(nullptr);
  });

  size_t index_rpc_count = 0;
  size_t search_rpc_count = 0;
  const auto add_price_result = [](const auto& query, auto& result, bool empty = false) {
    for (const auto& rule : query.batch_query_standard_price_rule()) {
      auto& page = *result.add_query_standard_price_result();
      page.set_callback_sequence(rule.callback_sequence());
      page.set_order_type(rule.order_type());
      page.set_sort_by(rule.sort_by());
      if (!empty && query.trade_market_id() != kEmptyMarket) {
        auto& info = *page.add_basic_info();
        info.mutable_trade_product_key()->set_area_code(query.area_code());
        info.mutable_trade_product_key()->set_trade_market_id(query.trade_market_id());
        info.mutable_trade_product_key()->set_trade_product_id(31);
        info.set_standard_price(214);
      }
    }
  };
  const auto index_rpc = rpc::trade_index::packer::get_full_name_of_query_standard_price();
  atfw::testing::ss_rule_options once;
  once.times = 1;
  auto error_rule = test.ss().mock_error(index_rpc, kTimeout, once);
  once.malformed_body = true;
  auto malformed_rule = test.ss().mock_untyped(
      index_rpc, [](rpc::context&, const atfw::SSMsg&, atfw::SSMsg&) -> rpc::result_code_type { RPC_RETURN_CODE(0); },
      once);
  rpc::unit_test::ss_mock_rule_options index_node_options;
  index_node_options.match_node_id = kIndexNode;
  auto index_rule = rpc::trade_index::mock::query_standard_price(
      [&](rpc::context&, const SSTradeIndexQueryStandardPriceReq& request,
          SSTradeIndexQueryStandardPriceRsp& response) -> rpc::result_code_type {
        if (++index_rpc_count == 1) {
          // 空回包缺少索引分组和结果，不能与合法的空页混淆。
          RPC_RETURN_CODE(0);
        }
        response.set_slot_id(request.slot_id());
        if (index_rpc_count == 2) {
          response.set_result_code(kDownstreamError);
          // 失败的查询可能已创建结果页，不能让这个空页阻止下次重试。
          add_price_result(request.query(), *response.mutable_result(), true);
        } else {
          add_price_result(request.query(), *response.mutable_result());
        }
        RPC_RETURN_CODE(0);
      },
      index_node_options);
  rpc::unit_test::ss_mock_rule_options search_node_options;
  search_node_options.match_node_id = kSearchNode;
  auto search_rule = rpc::trade_search::mock::query_standard_price_by_group(
      [&](rpc::context&, const SSTradeQueryStandardPriceByGroupReq& request,
          SSTradeQueryStandardPriceByGroupRsp& response) -> rpc::result_code_type {
        if (++search_rpc_count == 1) {
          response.set_result_code(kDownstreamError);
        } else {
          for (const auto& group : request.group_query()) {
            auto& result = *response.add_group_result();
            result.set_group_id(group.group_id());
            add_price_result(group.query(), *result.mutable_result());
          }
        }
        RPC_RETURN_CODE(0);
      },
      search_node_options);
  CASE_EXPECT_TRUE(error_rule && malformed_rule && index_rule && search_rule);

  auto task = test.run_task(
      "standard price error propagation", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        auto fill_query = [](DTradeBatchQueryStandardPriceRule& query) {
          query.set_area_code(kArea);
          query.set_trade_market_id(kMarket);
          auto& rule = *query.add_batch_query_standard_price_rule();
          rule.set_order_type(DTradeOrderTicketMeta::kSalesOrder);
          rule.set_count(1);
          rule.set_callback_sequence(7);
        };

        const int32_t group_id = atfw::trade_api::get_index_group_id_range().first;
        SSTradeQueryStandardPriceByGroupReq main_request;
        main_request.set_slot_id(atfw::trade_api::get_search_random_slot(
            group_id, kArea, kMarket, DTradeOrderTicketMeta::kSalesOrder, atfw::trade_api::EnSearchSlotType::kMain));
        auto& group = *main_request.add_group_query();
        group.set_group_id(group_id);
        fill_query(*group.mutable_query());
        const auto check_price = [](const DTradeBatchQueryStandardPriceResult& result, int expected_count) {
          CASE_EXPECT_EQ(1, result.query_standard_price_result_size());
          if (result.query_standard_price_result_size() == 1) {
            const auto& page = result.query_standard_price_result(0);
            CASE_EXPECT_EQ(7, page.callback_sequence());
            CASE_EXPECT_EQ(expected_count, page.basic_info_size());
            if (page.basic_info_size() == 1) {
              CASE_EXPECT_EQ(214, page.basic_info(0).standard_price());
            }
          }
        };
        uint64_t sequence = 50;
        const auto main_rpc = rpc::trade_search::packer::get_full_name_of_query_standard_price_by_group();
        for (int32_t expected : {kUnavailable, kTimeout, kInvalidBody, kInvalidBody, kDownstreamError, 0, 0, 0, 0}) {
          if (sequence == 51) {
            CASE_EXPECT_TRUE(
                add_node(test, kIndexNode, "tradesvr-index", logic_discovery_selector_cfg::kTradesvrIndexFieldNumber));
            CASE_EXPECT_EQ(0, logic_server_last_common_module()->reload());
          } else if (sequence == 57) {
            group.mutable_query()->set_trade_market_id(kEmptyMarket);
          }
          const auto status = RPC_AWAIT_CODE_RESULT(
              atfw::testing::invoke_ss_action<handle::trade_search::task_action_query_standard_price_by_group>(
                  ctx, main_request, make_invoke_options(main_rpc, ++sequence)));
          if (status < 0) {
            RPC_RETURN_CODE(status);
          }
          SSTradeQueryStandardPriceByGroupRsp response;
          CASE_EXPECT_TRUE(read_response(test, sequence, response));
          CASE_EXPECT_EQ(expected, response.result_code());
          CASE_EXPECT_EQ(1, response.group_result_size());
          if (response.group_result_size() == 1) {
            const auto& result = response.group_result(0).result();
            if (expected == 0) {
              check_price(result, group.query().trade_market_id() == kEmptyMarket ? 0 : 1);
            } else {
              CASE_EXPECT_TRUE(result.query_standard_price_result().empty());
            }
          }
        }

        SSTradeQueryAggregationStandardPriceReq aggregate_request;
        fill_query(*aggregate_request.mutable_query());
        aggregate_request.mutable_query()->set_trade_market_id(kMarket + 1);
        test.discovery().remove_node(kSearchNode);
        CASE_EXPECT_EQ(0, logic_server_last_common_module()->reload());
        const auto aggregate_rpc = rpc::trade_search::packer::get_full_name_of_query_aggregation_standard_price();
        for (int32_t expected : {kUnavailable, kDownstreamError, 0, 0}) {
          if (expected == kDownstreamError) {
            CASE_EXPECT_TRUE(add_node(test, kSearchNode, "tradesvr-search",
                                      logic_discovery_selector_cfg::kTradesvrSearchFieldNumber));
            CASE_EXPECT_EQ(0, logic_server_last_common_module()->reload());
          } else if (sequence == 62) {
            test.discovery().remove_node(kSearchNode);
            CASE_EXPECT_EQ(0, logic_server_last_common_module()->reload());
          }
          const auto status = RPC_AWAIT_CODE_RESULT(
              atfw::testing::invoke_ss_action<handle::trade_search::task_action_query_aggregation_standard_price>(
                  ctx, aggregate_request, make_invoke_options(aggregate_rpc, ++sequence)));
          if (status < 0) {
            RPC_RETURN_CODE(status);
          }
          SSTradeQueryAggregationStandardPriceRsp response;
          CASE_EXPECT_TRUE(read_response(test, sequence, response));
          CASE_EXPECT_EQ(expected, response.result_code());
          if (expected == 0) {
            check_price(response.result(), 1);
          } else {
            CASE_EXPECT_TRUE(response.result().query_standard_price_result().empty());
          }
        }
        RPC_RETURN_CODE(0);
      });
  CASE_EXPECT_FALSE(task.empty());
  const auto completion = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(completion.task_exited);
  CASE_EXPECT_EQ(0, completion.result_code);
  CASE_EXPECT_EQ(6U, test.ss().calls(index_rpc));
  CASE_EXPECT_EQ(4U, index_rpc_count);
  CASE_EXPECT_EQ(2U, search_rpc_count);
  CASE_EXPECT_EQ(0, test.stop());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization, misc-use-anonymous-namespace)
CASE_TEST(trade_search, standard_price_cache_preserves_sort_order_and_fetch_count) {
  using atfw::shared::config::logic_discovery_selector_cfg;
  using atfw::trade::DTradeBatchQueryStandardPriceResult;
  using atfw::trade::DTradeBatchQueryStandardPriceRule;
  using atfw::trade::DTradeOrderTicketMeta;
  using atfw::trade::EN_TRADE_STANDARD_PRICE_SORT_ASCENDING;
  using atfw::trade::EN_TRADE_STANDARD_PRICE_SORT_DESCENDING;
  using atfw::trade::SSTradeIndexQueryStandardPriceReq;
  using atfw::trade::SSTradeIndexQueryStandardPriceRsp;
  using atfw::trade::SSTradeQueryAggregationStandardPriceReq;
  using atfw::trade::SSTradeQueryAggregationStandardPriceRsp;
  using atfw::trade::SSTradeQueryStandardPriceByGroupReq;
  using atfw::trade::SSTradeQueryStandardPriceByGroupRsp;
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
  CASE_EXPECT_TRUE(
      add_node(test, kIndexNode, "tradesvr-index", logic_discovery_selector_cfg::kTradesvrIndexFieldNumber));
  configure_search_runtime(test);
  auto& trade_config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
  const auto previous_trade_config = trade_config;
  trade_config.set_index_group_count(2);
  auto restore_config = gsl::finally([&trade_config, previous_trade_config] {
    trade_config.CopyFrom(previous_trade_config);
    logic_config::me()->set_server_instance_config_loader(nullptr);
  });

  const auto add_prices = [](const DTradeBatchQueryStandardPriceRule& query, int32_t group,
                             DTradeBatchQueryStandardPriceResult& result) {
    for (const auto& rule : query.batch_query_standard_price_rule()) {
      auto& page = *result.add_query_standard_price_result();
      page.set_callback_sequence(rule.callback_sequence());
      page.set_order_type(rule.order_type());
      page.set_sort_by(rule.sort_by());
      for (int32_t index = 0; index < 2 && index < rule.count(); ++index) {
        const int32_t id = group + 2 * (rule.sort_by() == EN_TRADE_STANDARD_PRICE_SORT_ASCENDING ? index : 1 - index);
        auto& info = *page.add_basic_info();
        info.mutable_trade_product_key()->set_area_code(query.area_code());
        info.mutable_trade_product_key()->set_trade_market_id(query.trade_market_id());
        info.mutable_trade_product_key()->set_trade_product_id(id);
        info.set_standard_price(id * 100);
      }
      page.set_has_more(rule.count() < 2);
    }
  };
  size_t index_calls = 0;
  size_t search_calls = 0;
  rpc::unit_test::ss_mock_rule_options index_node_options;
  index_node_options.match_node_id = kIndexNode;
  index_node_options.delay_generations = 3;
  auto index_rule = rpc::trade_index::mock::query_standard_price(
      [&](rpc::context&, const SSTradeIndexQueryStandardPriceReq& request,
          SSTradeIndexQueryStandardPriceRsp& response) -> rpc::result_code_type {
        ++index_calls;
        response.set_slot_id(request.slot_id());
        const int32_t group = atfw::trade_api::get_index_slot_group_id(request.slot_id());
        add_prices(request.query(), group, *response.mutable_result());
        RPC_RETURN_CODE(0);
      },
      index_node_options);
  rpc::unit_test::ss_mock_rule_options search_node_options;
  search_node_options.match_node_id = kSearchNode;
  auto search_rule = rpc::trade_search::mock::query_standard_price_by_group(
      [&](rpc::context&, const SSTradeQueryStandardPriceByGroupReq& request,
          SSTradeQueryStandardPriceByGroupRsp& response) -> rpc::result_code_type {
        ++search_calls;
        CASE_EXPECT_EQ(2, request.group_query_size());
        for (const auto& group : request.group_query()) {
          CASE_EXPECT_EQ(2, group.query().batch_query_standard_price_rule_size());
          for (const auto& rule : group.query().batch_query_standard_price_rule()) {
            CASE_EXPECT_EQ(2, rule.count());
          }
          auto& page = *response.add_group_result();
          page.set_group_id(group.group_id());
          add_prices(group.query(), group.group_id(), *page.mutable_result());
        }
        RPC_RETURN_CODE(0);
      },
      search_node_options);
  CASE_EXPECT_TRUE(index_rule && search_rule);

  auto task = test.run_task(
      "standard price cache keys", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        const auto check_prices = [](const DTradeBatchQueryStandardPriceResult& result, int count, int first_id,
                                     int last_id, int step, bool has_more) {
          CASE_EXPECT_EQ(2, result.query_standard_price_result_size());
          const auto& pages = result.query_standard_price_result();
          for (int64_t sequence : {1, 2}) {
            auto page = std::find_if(pages.begin(), pages.end(), [sequence](const auto& candidate) {
              return candidate.callback_sequence() == sequence;
            });
            CASE_EXPECT_TRUE(page != pages.end());
            if (page != pages.end()) {
              const bool ascending = sequence == 1;
              CASE_EXPECT_EQ(
                  ascending ? EN_TRADE_STANDARD_PRICE_SORT_ASCENDING : EN_TRADE_STANDARD_PRICE_SORT_DESCENDING,
                  page->sort_by());
              CASE_EXPECT_EQ(count, page->basic_info_size());
              CASE_EXPECT_EQ(has_more, page->has_more());
              for (int index = 0; index < page->basic_info_size(); ++index) {
                const auto id = ascending ? first_id + step * index : last_id - step * index;
                CASE_EXPECT_EQ(id * 100, page->basic_info(index).standard_price());
              }
            }
          }
        };
        uint64_t sequence = 70;
        SSTradeQueryAggregationStandardPriceReq request;
        auto& query = *request.mutable_query();
        query.set_area_code(kArea);
        query.set_trade_market_id(kMarket);
        for (auto sort : {EN_TRADE_STANDARD_PRICE_SORT_ASCENDING, EN_TRADE_STANDARD_PRICE_SORT_DESCENDING}) {
          auto& rule = *query.add_batch_query_standard_price_rule();
          rule.set_order_type(DTradeOrderTicketMeta::kSalesOrder);
          rule.set_sort_by(sort);
          rule.set_callback_sequence(query.batch_query_standard_price_rule_size());
        }
        const auto check_aggregate = [&](int count) -> rpc::result_code_type {
          for (auto& rule : *query.mutable_batch_query_standard_price_rule()) {
            rule.set_count(count);
          }
          auto status = RPC_AWAIT_CODE_RESULT(
              atfw::testing::invoke_ss_action<handle::trade_search::task_action_query_aggregation_standard_price>(
                  ctx, request,
                  make_invoke_options(rpc::trade_search::packer::get_full_name_of_query_aggregation_standard_price(),
                                      ++sequence)));
          if (status < 0) {
            RPC_RETURN_CODE(status);
          }
          SSTradeQueryAggregationStandardPriceRsp response;
          CASE_EXPECT_TRUE(read_response(test, sequence, response));
          CASE_EXPECT_EQ(0, response.result_code());
          check_prices(response.result(), count, 1, 4, 1, count < 4);
          RPC_RETURN_CODE(0);
        };
        for (bool with_filter : {false, true}) {
          if (with_filter) {
            for (auto& rule : *query.mutable_batch_query_standard_price_rule()) {
              rule.mutable_product_rule()->set_max_price(-1);
            }
          }
          for (int count : {1, 2, 1, 3}) {
            if (with_filter && count == 2) {
              const auto status = RPC_AWAIT_CODE_RESULT(check_aggregate(3));
              if (status < 0) {
                RPC_RETURN_CODE(status);
              }
            }
            for (auto& rule : *query.mutable_batch_query_standard_price_rule()) {
              rule.set_count(count);
            }
            SSTradeQueryStandardPriceByGroupReq main_request;
            main_request.set_slot_id(atfw::trade_api::get_search_random_slot(
                1, kArea, kMarket, DTradeOrderTicketMeta::kSalesOrder, atfw::trade_api::EnSearchSlotType::kMain));
            for (int32_t group_id : {1, 2}) {
              auto& group = *main_request.add_group_query();
              group.set_group_id(group_id);
              *group.mutable_query() = query;
            }
            auto status = RPC_AWAIT_CODE_RESULT(
                atfw::testing::invoke_ss_action<handle::trade_search::task_action_query_standard_price_by_group>(
                    ctx, main_request,
                    make_invoke_options(rpc::trade_search::packer::get_full_name_of_query_standard_price_by_group(),
                                        ++sequence)));
            if (status < 0) {
              RPC_RETURN_CODE(status);
            }
            SSTradeQueryStandardPriceByGroupRsp response;
            CASE_EXPECT_TRUE(read_response(test, sequence, response));
            CASE_EXPECT_EQ(0, response.result_code());
            CASE_EXPECT_EQ(2, response.group_result_size());
            for (const auto& group : response.group_result()) {
              check_prices(group.result(), std::min(count, 2), group.group_id(), group.group_id() + 2, 2, count == 1);
            }
          }

          for (int count : {3, 4}) {
            const auto status = RPC_AWAIT_CODE_RESULT(check_aggregate(count));
            if (status < 0) {
              RPC_RETURN_CODE(status);
            }
          }
        }
        RPC_RETURN_CODE(0);
      });
  const auto completion = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(completion.task_exited);
  CASE_EXPECT_EQ(0, completion.result_code);
  CASE_EXPECT_EQ(6U, index_calls);
  CASE_EXPECT_EQ(1U, search_calls);

  // 同一批升降序缓存共用一个加载任务，等待者沿用自己的序号和条数。
  auto start = [&](int count, SSTradeQueryStandardPriceByGroupRsp& response) {
    SSTradeQueryStandardPriceByGroupReq batch;
    batch.set_slot_id(atfw::trade_api::get_search_random_slot(
        1, kArea, kMarket + 11, DTradeOrderTicketMeta::kSalesOrder, atfw::trade_api::EnSearchSlotType::kMain));
    auto& group = *batch.add_group_query();
    group.set_group_id(1);
    auto& query = *group.mutable_query();
    query.set_area_code(kArea);
    query.set_trade_market_id(kMarket + 11);
    for (auto sort : {EN_TRADE_STANDARD_PRICE_SORT_ASCENDING, EN_TRADE_STANDARD_PRICE_SORT_DESCENDING}) {
      auto& rule = *query.add_batch_query_standard_price_rule();
      rule.set_order_type(DTradeOrderTicketMeta::kSalesOrder);
      rule.set_count(count);
      rule.set_sort_by(sort);
      rule.set_callback_sequence((10 * count) + query.batch_query_standard_price_rule_size());
    }
    return test.run_task("shared standard price query", std::chrono::seconds{3}, [batch, &response](rpc::context& ctx) {
      return global_search_cache_manager::me()->query_standard_price_by_group(ctx, batch, response);
    });
  };
  SSTradeQueryStandardPriceByGroupRsp full, short_page;
  const auto first = start(2, full);
  const auto second = start(1, short_page);
  CASE_EXPECT_EQ(0, test.wait(first, std::chrono::seconds{5}).result_code);
  CASE_EXPECT_EQ(0, test.wait(second, std::chrono::seconds{5}).result_code);
  CASE_EXPECT_EQ(7U, index_calls);
  for (const auto* response : {&full, &short_page}) {
    const int count = response == &full ? 2 : 1;
    CASE_EXPECT_EQ(1, response->group_result_size());
    for (const auto& group : response->group_result()) {
      CASE_EXPECT_EQ(2, group.result().query_standard_price_result_size());
      for (const auto& page : group.result().query_standard_price_result()) {
        const bool ascending = page.sort_by() == EN_TRADE_STANDARD_PRICE_SORT_ASCENDING;
        CASE_EXPECT_EQ((10 * count) + (ascending ? 1 : 2), page.callback_sequence());
        CASE_EXPECT_EQ(count, page.basic_info_size());
        CASE_EXPECT_EQ(count == 1, page.has_more());
        if (!page.basic_info().empty()) {
          CASE_EXPECT_EQ(ascending ? 100 : 300, page.basic_info(0).standard_price());
        }
      }
    }
  }
  CASE_EXPECT_EQ(0, test.stop());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization, misc-use-anonymous-namespace)
CASE_TEST(trade_search, standard_price_refresh_replaces_previous_snapshot_and_respects_expiration) {
  using atfw::shared::config::logic_discovery_selector_cfg;
  using atfw::trade::DTradeOrderTicketMeta;
  using atfw::trade::SSTradeIndexQueryStandardPriceReq;
  using atfw::trade::SSTradeIndexQueryStandardPriceRsp;
  using atfw::trade::SSTradeQueryStandardPriceByGroupReq;
  using atfw::trade::SSTradeQueryStandardPriceByGroupRsp;
  using clock = atfw::util::time::time_utility;
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }
  CASE_EXPECT_TRUE(add_node(test, kClientNode, "search-action-client", options.type_id));
  CASE_EXPECT_TRUE(
      add_node(test, kIndexNode, "tradesvr-index", logic_discovery_selector_cfg::kTradesvrIndexFieldNumber));
  configure_search_runtime(test, load_search_page_config);
  auto& trade_config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
  const auto previous_trade_config = trade_config;
  trade_config.set_index_group_count(2);
  CASE_EXPECT_EQ(0, global_search_cache_manager::me()->reload());
  trade_config.mutable_market_product_recommend_timeout()->set_seconds(10);
  const auto original_offset = clock::get_global_now_offset();
  auto restore_config = gsl::finally([&trade_config, previous_trade_config, original_offset] {
    clock::set_global_now_offset(original_offset);
    trade_config.CopyFrom(previous_trade_config);
    logic_config::me()->set_server_instance_config_loader(nullptr);
  });

  const std::initializer_list<int32_t> snapshots[] = {{301, 302, 303}, {302, 303, 304, 305}, {}, {306}, {306, 307}};
  size_t index_calls = 0;
  rpc::unit_test::ss_mock_rule_options index_options;
  index_options.match_node_id = kIndexNode;
  auto index_rule = rpc::trade_index::mock::query_standard_price(
      [&](rpc::context&, const SSTradeIndexQueryStandardPriceReq& request,
          SSTradeIndexQueryStandardPriceRsp& response) -> rpc::result_code_type {
        const size_t snapshot = index_calls++;
        CASE_EXPECT_LT(snapshot, sizeof(snapshots) / sizeof(snapshots[0]));
        if (snapshot >= sizeof(snapshots) / sizeof(snapshots[0])) {
          RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM);
        }
        response.set_slot_id(request.slot_id());
        auto& pages = *response.mutable_result()->mutable_query_standard_price_result();
        for (const auto& rule : request.query().batch_query_standard_price_rule()) {
          auto& page = *pages.Add();
          page.set_callback_sequence(rule.callback_sequence());
          page.set_order_type(rule.order_type());
          page.set_sort_by(rule.sort_by());
          for (auto id : snapshots[snapshot]) {
            if (page.basic_info_size() >= rule.count()) {
              page.set_has_more(true);
              break;
            }
            auto& info = *page.add_basic_info();
            auto& key = *info.mutable_trade_product_key();
            key.set_area_code(request.query().area_code());
            key.set_trade_market_id(request.query().trade_market_id());
            key.set_trade_product_id(id);
            info.set_standard_price(id * 100);
          }
        }
        // 两个规则共用一棵 B 树，先处理较宽的结果，再处理较短的前缀。
        std::sort(pages.begin(), pages.end(),
                  [](const auto& left, const auto& right) { return left.basic_info_size() > right.basic_info_size(); });
        RPC_RETURN_CODE(0);
      },
      index_options);
  CASE_EXPECT_TRUE(static_cast<bool>(index_rule));

  auto task = test.run_task(
      "standard price cache refresh", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        struct expected_page {
          int64_t count;
          std::initializer_list<int32_t> products;
          bool has_more;
        };
        const int32_t group_id = atfw::trade_api::get_index_group_id_range().first;
        SSTradeQueryStandardPriceByGroupReq request;
        request.set_slot_id(atfw::trade_api::get_search_random_slot(
            group_id, kArea, kMarket, DTradeOrderTicketMeta::kSalesOrder, atfw::trade_api::EnSearchSlotType::kMain));
        auto& group = *request.add_group_query();
        group.set_group_id(group_id);
        auto& query = *group.mutable_query();
        query.set_area_code(kArea);
        query.set_trade_market_id(kMarket);
        uint64_t sequence = 100;
        const auto check = [&](std::initializer_list<expected_page> expected,
                               size_t expected_calls) -> rpc::result_code_type {
          query.clear_batch_query_standard_price_rule();
          for (const auto& page : expected) {
            auto& rule = *query.add_batch_query_standard_price_rule();
            rule.set_order_type(DTradeOrderTicketMeta::kSalesOrder);
            rule.set_count(page.count);
            rule.set_callback_sequence(query.batch_query_standard_price_rule_size());
          }
          const auto status = RPC_AWAIT_CODE_RESULT(
              atfw::testing::invoke_ss_action<handle::trade_search::task_action_query_standard_price_by_group>(
                  ctx, request,
                  make_invoke_options(rpc::trade_search::packer::get_full_name_of_query_standard_price_by_group(),
                                      ++sequence)));
          if (status < 0) {
            RPC_RETURN_CODE(status);
          }
          SSTradeQueryStandardPriceByGroupRsp response;
          CASE_EXPECT_TRUE(read_response(test, sequence, response));
          CASE_EXPECT_EQ(0, response.result_code());
          CASE_EXPECT_EQ(1, response.group_result_size());
          if (response.group_result_size() == 1) {
            const auto& pages = response.group_result(0).result().query_standard_price_result();
            CASE_EXPECT_EQ(expected.size(), static_cast<size_t>(pages.size()));
            int64_t callback = 0;
            for (const auto& expectation : expected) {
              ++callback;
              auto page = std::find_if(pages.begin(), pages.end(), [callback](const auto& candidate) {
                return candidate.callback_sequence() == callback;
              });
              CASE_EXPECT_TRUE(page != pages.end());
              if (page != pages.end()) {
                CASE_EXPECT_EQ(expectation.has_more, page->has_more());
                CASE_EXPECT_EQ(expectation.products.size(), static_cast<size_t>(page->basic_info_size()));
                auto product = expectation.products.begin();
                for (const auto& info : page->basic_info()) {
                  if (product == expectation.products.end()) {
                    break;
                  }
                  CASE_EXPECT_EQ(*product, info.trade_product_key().trade_product_id());
                  ++product;
                }
              }
            }
          }
          CASE_EXPECT_EQ(expected_calls, index_calls);
          RPC_RETURN_CODE(0);
        };

        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check({{1, {301}, true}}, 1)));
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check({{2, {302, 303}, true}, {3, {302, 303, 304}, true}}, 2)));
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check({{3, {302, 303, 304}, true}}, 2)));
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check({{4, {}, false}}, 3)));
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check({{5, {}, false}}, 3)));

        clock::set_global_now_offset(original_offset + std::chrono::seconds{11});
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check({{5, {306}, false}}, 4)));
        global_search_cache_manager::me()->tick();
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check({{5, {306}, false}}, 4)));
        trade_config.set_index_group_count(1);
        CASE_EXPECT_EQ(0, global_search_cache_manager::me()->reload());
        global_search_cache_manager::me()->tick();
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check({{5, {306, 307}, false}}, 5)));
        RPC_RETURN_CODE(0);
      });
  const auto completion = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(completion.task_exited);
  CASE_EXPECT_EQ(0, completion.result_code);
  CASE_EXPECT_EQ(0, test.stop());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_search, empty_market_clears_more_data_for_each_recommendation_rule) {
  using kind = global_search_cache_manager::recommend_order_ticket_kind;
  using cache = global_search_cache_manager::recommend_order_ticket_view_cache;
  atfw::trade::DTradeRecommendOrderTicketResult empty;
  empty.set_area_code(kArea);
  empty.set_trade_market_id(kMarket);
  empty.set_order_ticket_type(atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
  empty.add_batch_recommend_score_result()->set_sequence(42);
  atfw::trade::DTradeRecommendOrderTicketResult populated = empty;
  for (auto* page : {
           populated.mutable_publish_new_result(),
           populated.mutable_best_selling_amount_result(),
           populated.mutable_best_selling_price_increase_result(),
           populated.mutable_batch_recommend_score_result(0)->mutable_result(),
       }) {
    page->set_has_more(true);
    auto& order = *page->add_order_ticket();
    order.set_trade_order_ticket_id(kScoreTicket);
    order.mutable_sales_order()->set_unit_price(85);
  }

  for (bool empty_first : {true, false}) {
    global_search_cache_manager::recommend_order_ticket_view_group group{1};
    auto& batch = group.batch[42].caches;
    auto& recent = group.caches[static_cast<size_t>(kind::kPublishNew)];
    auto& amount = group.caches[static_cast<size_t>(kind::kBestSellingAmount)];
    auto& increase = group.caches[static_cast<size_t>(kind::kBestSellingPriceIncrease)];
    for (auto* entry : {&recent, &amount, &increase, &batch}) {
      *entry = atfw::util::memory::make_strong_rc<cache>();
    }
    global_search_cache_manager_test_accessor::merge_recommendation_shard(empty_first ? empty : populated, group);
    for (const auto& entry : {recent, amount, increase, batch}) {
      CASE_EXPECT_TRUE(entry->loaded);
      CASE_EXPECT_EQ(!empty_first, entry->more_data);
    }
    global_search_cache_manager_test_accessor::merge_recommendation_shard(empty_first ? populated : empty, group);
    for (const auto& entry : {recent, amount, increase, batch}) {
      CASE_EXPECT_TRUE(entry->loaded && entry->response);
      // 空市场清除翻页标记，后续有数据的回包可以重新置位。
      CASE_EXPECT_EQ(empty_first, entry->more_data);
    }
  }
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_search, leak_check_releases_expired_pages_after_lost_timers_and_keeps_live_pages) {
  using clock = atfw::util::time::time_utility;
  using access = global_search_cache_manager_test_accessor;
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }
  configure_search_runtime(test);
  auto& manager = *global_search_cache_manager::me();
  auto& config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
  const auto previous = config;
  const auto offset = clock::get_global_now_offset();
  auto cleanup = gsl::finally([&] {
    clock::set_global_now_offset(offset);
    config = previous;
    logic_config::me()->set_server_instance_config_loader(nullptr);
    CASE_EXPECT_EQ(0, test.stop());
  });
  config.set_index_group_count(2);
  config.mutable_market_product_recommend_timeout()->set_seconds(10);
  CASE_EXPECT_EQ(0, manager.reload());
  const auto group = atfw::trade_api::get_index_group_id_range().first;
  const decltype(access::hot_sale_page(manager, group, kArea, kMarket))::weak_type old_sales =
      access::hot_sale_page(manager, group, kArea, kMarket);
  const decltype(access::standard_price_page(manager, group, kArea, kMarket))::weak_type old_price =
      access::standard_price_page(manager, group, kArea, kMarket);
  CASE_EXPECT_TRUE(!old_sales.expired() && !old_price.expired());
  access::leave_uninitialized_price_group(manager, group + 1);
  access::drop_page_timers(manager);
  access::check_leaks(manager);
  CASE_EXPECT_TRUE(!old_sales.expired() && !old_price.expired());

  clock::set_global_now_offset(offset + std::chrono::seconds{6});
  auto live_sales = access::hot_sale_page(manager, group + 1, kArea, kMarket);
  auto live_price = access::standard_price_page(manager, group + 1, kArea, kMarket);
  CASE_EXPECT_TRUE(live_sales && live_price);
  access::drop_page_timers(manager);
  clock::set_global_now_offset(offset + std::chrono::seconds{11});
  access::check_leaks(manager);
  CASE_EXPECT_TRUE(old_sales.expired() && old_price.expired());
  CASE_EXPECT_TRUE(live_sales == access::hot_sale_page(manager, group + 1, kArea, kMarket));
  CASE_EXPECT_TRUE(live_price == access::standard_price_page(manager, group + 1, kArea, kMarket));
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_search, expired_page_timers_preserve_replacements_while_readers_hold_old_pages) {
  using clock = atfw::util::time::time_utility;
  using access = global_search_cache_manager_test_accessor;
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }
  configure_search_runtime(test, load_search_page_config);
  auto& manager = *global_search_cache_manager::me();
  auto& config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
  const auto previous = config;
  const auto offset = clock::get_global_now_offset();
  auto cleanup = gsl::finally([&] {
    clock::set_global_now_offset(offset);
    config = previous;
    logic_config::me()->set_server_instance_config_loader(nullptr);
    CASE_EXPECT_EQ(0, test.stop());
  });
  config.set_index_group_count(1);
  config.mutable_market_product_recommend_timeout()->set_seconds(10);
  CASE_EXPECT_EQ(0, manager.reload());
  const auto group = atfw::trade_api::get_index_group_id_range().first;
  auto sales = [&] { return access::hot_sale_page(manager, group, kArea, kMarket); };
  auto prices = [&] { return access::standard_price_page(manager, group, kArea, kMarket); };
  const auto old_sales = sales();
  const auto old_price = prices();
  CASE_EXPECT_TRUE(old_sales && old_price);

  // 读者仍持有旧页，旧定时器能锁定对象，但不能按相同键删掉新页。
  clock::set_global_now_offset(offset + std::chrono::seconds{11});
  const decltype(sales())::weak_type new_sales = sales();
  const decltype(prices())::weak_type new_price = prices();
  CASE_EXPECT_TRUE(old_sales != new_sales.lock() && old_price != new_price.lock());
  manager.tick();
  CASE_EXPECT_TRUE(new_sales.lock() == sales());
  CASE_EXPECT_TRUE(new_price.lock() == prices());

  clock::set_global_now_offset(offset + std::chrono::seconds{22});
  manager.tick();
  CASE_EXPECT_TRUE(new_sales.expired() && new_price.expired());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_search, statistics_hour_bucket_and_total_hit_rate) {
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }

  size_t sum_hit_rate = 0;
  auto task =
      test.run_task("statistics buckets", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        auto& manager = *global_search_cache_manager::me();
        global_search_cache_manager_test_accessor::reset_search_stats(manager);

        auto& stats = global_search_cache_manager_test_accessor::mutable_search_stats(manager);
        const time_t logical_seconds = std::chrono::system_clock::to_time_t(ctx.logical_now());
        stats.hour.timepoint = logical_seconds / atfw::util::time::time_utility::HOUR_SECONDS;
        stats.day.timepoint = logical_seconds / atfw::util::time::time_utility::DAY_SECONDS;
        stats.hour.add_cache_count = 7;
        stats.hour.cache_hit_count.store(5, std::memory_order_release);
        stats.hour.cache_miss_count.store(3, std::memory_order_release);
        stats.day.cache_miss_count.store(1, std::memory_order_release);
        stats.sum.cache_hit_count.store(3, std::memory_order_release);
        stats.sum.cache_miss_count.store(5, std::memory_order_release);

        sum_hit_rate = global_search_cache_manager_test_accessor::update_search_stats(manager);
        RPC_RETURN_CODE(0);
      });
  CASE_EXPECT_FALSE(task.empty());
  const auto completion = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(completion.task_exited);
  CASE_EXPECT_EQ(0, completion.result_code);

  auto& stats = global_search_cache_manager_test_accessor::mutable_search_stats(*global_search_cache_manager::me());
  CASE_EXPECT_EQ(7, stats.hour.add_cache_count);
  CASE_EXPECT_EQ(5U, stats.hour.cache_hit_count.load(std::memory_order_acquire));
  CASE_EXPECT_EQ(3U, stats.hour.cache_miss_count.load(std::memory_order_acquire));
  CASE_EXPECT_EQ(375U, sum_hit_rate);

  CASE_EXPECT_EQ(0, test.stop());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_search, fixed_price_search_cache_reuse_leak_check_and_expiry) {
  using atfw::shared::config::logic_discovery_selector_cfg;
  using atfw::trade::DTradeOrderTicketMeta;
  using atfw::trade::EN_TRADE_PRICE_MODE_CURRENT;
  using atfw::trade::EN_TRADE_PRICE_MODE_FIXED;
  using atfw::trade::EN_TRADE_SEARCH_SORT_BY_PRICE;
  using atfw::trade::SSTradeOrderSearchReq;
  using atfw::trade::SSTradeOrderSearchRsp;
  using atfw::trade::SSTradeSearchQueryReq;
  using atfw::trade::SSTradeSearchQueryRsp;
  using clock = atfw::util::time::time_utility;
  constexpr int32_t kFixedPriceMarket = 21;
  constexpr int32_t kBoundPageStartMarket = 22;
  constexpr uint64_t kFixedPageOneSequence = 31;
  constexpr uint64_t kFixedPageTwoSequence = 32;
  constexpr uint64_t kFixedAfterExpirySequence = 33;
  constexpr uint64_t kCurrentModeSequence = 34;
  constexpr uint64_t kBoundPageStartSequence = 35;
  constexpr uint64_t kNormalizedBoundsSequence = 36;

  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }

  CASE_EXPECT_TRUE(add_node(test, kClientNode, "search-action-client", options.type_id));
  CASE_EXPECT_TRUE(
      add_node(test, kOrderNode, "tradesvr-order", logic_discovery_selector_cfg::kTradesvrOrderFieldNumber));

  logic_config::me()->set_server_instance_config_loader(load_search_config);
  CASE_EXPECT_EQ(0, logic_config::me()->reload(*test.get_app()));
  CASE_EXPECT_EQ(0, logic_server_last_common_module()->reload());

  auto& trade_config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
  const auto previous_trade_config = trade_config;
  trade_config.mutable_search_cache_timeout()->set_seconds(10);
  const auto original_clock_offset = clock::get_global_now_offset();
  auto restore_environment = gsl::finally([&trade_config, previous_trade_config, original_clock_offset] {
    clock::set_global_now_offset(original_clock_offset);
    trade_config.CopyFrom(previous_trade_config);
    logic_config::me()->set_server_instance_config_loader(nullptr);
  });

  size_t order_search_rpc_count = 0;
  rpc::unit_test::ss_mock_rule_options order_node_options;
  order_node_options.match_node_id = kOrderNode;
  auto order_search_rule = rpc::trade_order::mock::search(
      [&order_search_rpc_count](rpc::context&, const SSTradeOrderSearchReq& request,
                                SSTradeOrderSearchRsp& response) -> rpc::result_code_type {
        ++order_search_rpc_count;
        CASE_EXPECT_EQ(DTradeOrderTicketMeta::kAuctionOrder, request.order_type());
        auto add_auction_order = [&response](int64_t ticket_id, int64_t current_price, int64_t fixed_price) {
          auto& order = *response.add_orders();
          order.set_trade_order_ticket_id(ticket_id);
          auto* auction = order.mutable_auction_order()->mutable_auction_order_meta();
          auction->set_auction_trade_order_ticket_id(ticket_id);
          auction->set_origin_price(current_price);
          auction->set_current_price(current_price);
          auction->set_fixed_price(fixed_price);
        };

        if (request.query().price_mode() == EN_TRADE_PRICE_MODE_FIXED) {
          if (!request.query().has_bound_exclude() && request.query().min_price() == 0 &&
              request.query().max_price() < 0) {
            add_auction_order(199, 40, 50);
            response.set_query_has_more_data(true);
            RPC_RETURN_CODE(0);
          }
          if (request.query().bound_exclude().trade_order_ticket_id() == 200) {
            add_auction_order(201, 120, 150);
            add_auction_order(202, 110, 200);
            response.set_query_has_more_data(false);
            RPC_RETURN_CODE(0);
          }
          if (request.query().min_price() == 150 && request.query().max_price() == 150) {
            add_auction_order(201, 120, 150);
            RPC_RETURN_CODE(0);
          }
          add_auction_order(202, 110, 200);
          response.set_query_has_more_data(false);
          RPC_RETURN_CODE(0);
        }

        // EN_TRADE_PRICE_MODE_CURRENT：当前价顺序与一口价相反，验证两个 price_mode 缓存完全隔离。
        add_auction_order(202, 110, 200);
        add_auction_order(201, 120, 150);
        response.set_query_has_more_data(false);
        RPC_RETURN_CODE(0);
      },
      order_node_options);
  CASE_EXPECT_TRUE(static_cast<bool>(order_search_rule));

  size_t rpc_count_after_first_page = 0;
  size_t rpc_count_after_cached_second_page = 0;
  size_t rpc_count_after_expiry_second_page = 0;
  auto task = test.run_task(
      "fixed price search cache", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        SSTradeSearchQueryReq request;
        request.set_area_code(kArea);
        request.set_order_type(DTradeOrderTicketMeta::kAuctionOrder);
        request.set_count(1);
        request.set_sort_by(EN_TRADE_SEARCH_SORT_BY_PRICE);
        request.set_no_next_seed(true);
        auto& filter = *request.mutable_query();
        filter.set_trade_market_id(kFixedPriceMarket);
        filter.set_price_mode(EN_TRADE_PRICE_MODE_FIXED);
        filter.set_min_price(100);
        filter.set_max_price(250);
        filter.mutable_bound_exclude()->set_price(100);
        filter.mutable_bound_exclude()->set_trade_order_ticket_id(200);
        const int32_t main_slot =
            atfw::trade_api::get_search_random_slot(filter, atfw::trade_api::EnSearchSlotType::kMain);
        CASE_EXPECT_GT(main_slot, 0);
        request.set_slot_id(main_slot);

        const auto rpc_name = rpc::trade_search::packer::get_full_name_of_query();
        CASE_EXPECT_EQ(0,
                       RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                           ctx, request, make_invoke_options(rpc_name, kFixedPageOneSequence))));
        rpc_count_after_first_page = order_search_rpc_count;

        // 首次 tick 触发 leak_checking_global_index，活跃的一口价 view_key_bound_ 不应被误删。
        global_search_cache_manager::me()->tick();

        request.mutable_query()->mutable_bound_exclude()->set_price(150);
        request.mutable_query()->mutable_bound_exclude()->set_trade_order_ticket_id(201);
        CASE_EXPECT_EQ(0,
                       RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                           ctx, request, make_invoke_options(rpc_name, kFixedPageTwoSequence))));
        rpc_count_after_cached_second_page = order_search_rpc_count;

        // 同一过滤条件切换为 CURRENT 模式，不能命中 FIXED 缓存。
        auto current_request = request;
        current_request.mutable_query()->set_price_mode(EN_TRADE_PRICE_MODE_CURRENT);
        current_request.mutable_query()->set_min_price(0);
        current_request.mutable_query()->set_max_price(-1);
        current_request.mutable_query()->clear_bound_exclude();
        CASE_EXPECT_EQ(0,
                       RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                           ctx, current_request, make_invoke_options(rpc_name, kCurrentModeSequence))));

        // has_bound_exclude 且订单 ID 为 0 仍属于第一页，一级分组键也不能保留这个分页字段。
        auto bound_page_start_request = current_request;
        auto& bound_page_start_filter = *bound_page_start_request.mutable_query();
        bound_page_start_filter.set_trade_market_id(kBoundPageStartMarket);
        bound_page_start_filter.mutable_bound_exclude()->set_price(100);
        bound_page_start_filter.mutable_bound_exclude()->set_trade_order_ticket_id(0);
        bound_page_start_request.set_slot_id(
            atfw::trade_api::get_search_random_slot(bound_page_start_filter, atfw::trade_api::EnSearchSlotType::kMain));
        CASE_EXPECT_EQ(0,
                       RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                           ctx, bound_page_start_request, make_invoke_options(rpc_name, kBoundPageStartSequence))));

        // 推进逻辑时钟超过 search_cache_timeout 后 tick 应正确清理过期一口价缓存并触发重拉。
        clock::set_global_now_offset(clock::get_global_now_offset() + std::chrono::seconds{15});
        global_search_cache_manager::me()->tick();
        CASE_EXPECT_EQ(0,
                       RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                           ctx, request, make_invoke_options(rpc_name, kFixedAfterExpirySequence))));
        rpc_count_after_expiry_second_page = order_search_rpc_count;

        filter.clear_bound_exclude();
        filter.set_min_price(150);
        filter.set_max_price(140);
        for (auto sequence : {kNormalizedBoundsSequence, kNormalizedBoundsSequence + 1}) {
          CASE_EXPECT_EQ(0,
                         RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                             ctx, request, make_invoke_options(rpc_name, sequence))));
          SSTradeSearchQueryRsp normalized;
          CASE_EXPECT_TRUE(read_response(test, sequence, normalized));
          CASE_EXPECT_EQ(0, normalized.result_code());
          CASE_EXPECT_EQ(1, normalized.orders_size());
          CASE_EXPECT_FALSE(normalized.query_has_more_data());
          if (normalized.orders_size() == 1) {
            CASE_EXPECT_EQ(201, normalized.orders(0).trade_order_ticket_id());
            CASE_EXPECT_EQ(150, normalized.orders(0).auction_order().auction_order_meta().fixed_price());
          }
        }
        RPC_RETURN_CODE(0);
      });
  CASE_EXPECT_FALSE(task.empty());
  const auto completion = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(completion.task_exited);
  CASE_EXPECT_EQ(0, completion.result_code);

  CASE_EXPECT_EQ(2U, rpc_count_after_first_page);
  CASE_EXPECT_EQ(rpc_count_after_first_page, rpc_count_after_cached_second_page);
  CASE_EXPECT_GT(rpc_count_after_expiry_second_page, rpc_count_after_cached_second_page + 1U);

  SSTradeSearchQueryRsp page_one;
  SSTradeSearchQueryRsp page_two;
  SSTradeSearchQueryRsp page_after_expiry;
  SSTradeSearchQueryRsp current_page;
  CASE_EXPECT_TRUE(read_response(test, kFixedPageOneSequence, page_one));
  CASE_EXPECT_TRUE(read_response(test, kFixedPageTwoSequence, page_two));
  CASE_EXPECT_TRUE(read_response(test, kFixedAfterExpirySequence, page_after_expiry));
  CASE_EXPECT_TRUE(read_response(test, kCurrentModeSequence, current_page));

  SSTradeSearchQueryRsp bound_page_start;
  CASE_EXPECT_TRUE(read_response(test, kBoundPageStartSequence, bound_page_start));
  CASE_EXPECT_EQ(1, bound_page_start.orders_size());
  CASE_EXPECT_FALSE(global_search_cache_manager_test_accessor::has_bound_exclude_in_search_view_group(
      *global_search_cache_manager::me()));

  CASE_EXPECT_EQ(1, page_one.orders_size());
  if (page_one.orders_size() == 1) {
    CASE_EXPECT_EQ(201, page_one.orders(0).trade_order_ticket_id());
    CASE_EXPECT_TRUE(page_one.query_has_more_data());
  }
  CASE_EXPECT_EQ(1, page_two.orders_size());
  if (page_two.orders_size() == 1) {
    CASE_EXPECT_EQ(202, page_two.orders(0).trade_order_ticket_id());
    CASE_EXPECT_FALSE(page_two.query_has_more_data());
  }
  CASE_EXPECT_EQ(1, page_after_expiry.orders_size());
  if (page_after_expiry.orders_size() == 1) {
    CASE_EXPECT_EQ(202, page_after_expiry.orders(0).trade_order_ticket_id());
    CASE_EXPECT_FALSE(page_after_expiry.query_has_more_data());
  }
  CASE_EXPECT_EQ(1, current_page.orders_size());
  if (current_page.orders_size() == 1) {
    CASE_EXPECT_EQ(202, current_page.orders(0).trade_order_ticket_id());
    CASE_EXPECT_TRUE(current_page.query_has_more_data());
  }

#if defined(PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS) && PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS
  // 所有价格缓存过期后，外层视图分组也必须释放，不能只清空 sort_bound_data。
  clock::set_global_now_offset(clock::get_global_now_offset() + std::chrono::seconds{15});
  global_search_cache_manager::me()->tick();
  CASE_EXPECT_TRUE(
      global_search_cache_manager_test_accessor::is_search_view_bound_empty(*global_search_cache_manager::me()));
#endif

  CASE_EXPECT_EQ(0, test.stop());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_search, recommend_score_buyout_order_pagination_and_fixed_filter) {
  using atfw::shared::config::logic_discovery_selector_cfg;
  using atfw::trade::DTradeOrderTicketMeta;
  using atfw::trade::EN_TRADE_PRICE_MODE_CURRENT;
  using atfw::trade::EN_TRADE_PRICE_MODE_FIXED;
  using atfw::trade::EN_TRADE_SEARCH_SORT_BY_RECOMMEND_SCORE;
  using atfw::trade::SSTradeOrderGetRecommendOrderTicketReq;
  using atfw::trade::SSTradeOrderGetRecommendOrderTicketRsp;
  using atfw::trade::SSTradeSearchQueryReq;
  using atfw::trade::SSTradeSearchQueryRsp;
  constexpr int32_t kFixedRecommendMarket = 31;
  constexpr int32_t kCurrentRecommendMarket = 32;
  constexpr int32_t kFixedFilterMarket = 33;
  constexpr uint64_t kFixedScorePageOne = 41;
  constexpr uint64_t kFixedScorePageTwo = 42;
  constexpr uint64_t kCurrentScorePageOne = 43;
  constexpr uint64_t kCurrentScorePageTwo = 44;
  constexpr uint64_t kFixedFilterPageOne = 45;
  constexpr uint64_t kFixedFilterPageTwo = 46;
  constexpr uint64_t kCurrentScorePageThree = 47;
  constexpr uint64_t kCurrentScorePageFour = 48;
  constexpr uint64_t kCurrentPriceCursor = 49;
  constexpr uint64_t kStalePriceCursor = 50;
  constexpr uint64_t kMissingOrderCursor = 51;
  constexpr uint64_t kCurrentPriceRange = 52;
  constexpr uint64_t kSameMarketCurrent = 53;

  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }

  CASE_EXPECT_TRUE(add_node(test, kClientNode, "search-action-client", options.type_id));
  CASE_EXPECT_TRUE(
      add_node(test, kOrderNode, "tradesvr-order", logic_discovery_selector_cfg::kTradesvrOrderFieldNumber));

  logic_config::me()->set_server_instance_config_loader(load_search_config);
  CASE_EXPECT_EQ(0, logic_config::me()->reload(*test.get_app()));
  CASE_EXPECT_EQ(0, logic_server_last_common_module()->reload());

  auto& trade_config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
  const auto previous_trade_config = trade_config;
  trade_config.mutable_order_ticket_recommend_timeout()->set_seconds(10);
  auto restore_environment = gsl::finally([&trade_config, previous_trade_config] {
    trade_config.CopyFrom(previous_trade_config);
    logic_config::me()->set_server_instance_config_loader(nullptr);
  });

  size_t current_market_rpc_count = 0;
  size_t fixed_filter_market_rpc_count = 0;
  rpc::unit_test::ss_mock_rule_options order_node_options;
  order_node_options.match_node_id = kOrderNode;
  auto order_recommend_rule = rpc::trade_order::mock::get_recommend_order_ticket(
      [&current_market_rpc_count, &fixed_filter_market_rpc_count](
          rpc::context&, const SSTradeOrderGetRecommendOrderTicketReq& request,
          SSTradeOrderGetRecommendOrderTicketRsp& response) -> rpc::result_code_type {
        auto add_auction_recommend_order = [](atfw::trade::DTradeRecommendOrderTicketBasicResult& target,
                                              int64_t ticket_id, int64_t recommend_score, int32_t rarity,
                                              int64_t current_price, int64_t fixed_price,
                                              atfw::trade::EnTradePriceMode recommend_price_mode) {
          auto& order = *target.add_order_ticket();
          order.set_trade_order_ticket_id(ticket_id);
          order.set_recommend_score(recommend_score);
          order.set_label_cache_rarity(rarity);
          order.set_recommend_price_mode(recommend_price_mode);
          auto* auction = order.mutable_auction_order()->mutable_auction_order_meta();
          auction->set_auction_trade_order_ticket_id(ticket_id);
          auction->set_origin_price(current_price);
          auction->set_current_price(current_price);
          auction->set_fixed_price(fixed_price);
        };

        for (const auto& batch_rule : request.query().batch_recommend_score_rule()) {
          auto& batch_result = *response.mutable_result()->add_batch_recommend_score_result();
          batch_result.set_sequence(batch_rule.sequence());
          auto& page = *batch_result.mutable_result();
          const auto& filter = batch_rule.rule().filter_rule();

          if (request.query().trade_market_id() == kFixedRecommendMarket) {
            if (filter.price_mode() == EN_TRADE_PRICE_MODE_CURRENT) {
              add_auction_recommend_order(page, 302, 100, 5, 110, 200, EN_TRADE_PRICE_MODE_CURRENT);
              add_auction_recommend_order(page, 301, 100, 5, 120, 150, EN_TRADE_PRICE_MODE_CURRENT);
              page.set_has_more(false);
            } else if (!filter.has_bound_exclude()) {
              add_auction_recommend_order(page, 301, 100, 5, 120, 150, EN_TRADE_PRICE_MODE_FIXED);
              add_auction_recommend_order(page, 302, 100, 5, 110, 200, EN_TRADE_PRICE_MODE_FIXED);
              page.set_has_more(false);
            } else {
              add_auction_recommend_order(page, 302, 100, 5, 110, 200, EN_TRADE_PRICE_MODE_FIXED);
              page.set_has_more(false);
            }
          } else if (request.query().trade_market_id() == kCurrentRecommendMarket) {
            ++current_market_rpc_count;
            if (!filter.has_bound_exclude()) {
              page.set_has_more(true);
            } else if (filter.bound_exclude().trade_order_ticket_id() == 400) {
              add_auction_recommend_order(page, 401, 100, 5, 90, 150, EN_TRADE_PRICE_MODE_CURRENT);
              add_auction_recommend_order(page, 402, 100, 5, 110, 200, EN_TRADE_PRICE_MODE_CURRENT);
              add_auction_recommend_order(page, 406, 100, 5, 110, 300, EN_TRADE_PRICE_MODE_CURRENT);
              add_auction_recommend_order(page, 403, 100, 5, 115, 250, EN_TRADE_PRICE_MODE_CURRENT);
              add_auction_recommend_order(page, 404, 100, 5, 250, 0, EN_TRADE_PRICE_MODE_CURRENT);
              page.set_has_more(true);
            } else {
              add_auction_recommend_order(page, 402, 100, 5, 110, 200, EN_TRADE_PRICE_MODE_CURRENT);
              page.set_has_more(false);
            }
          } else if (request.query().trade_market_id() == kFixedFilterMarket) {
            ++fixed_filter_market_rpc_count;
            if (!filter.has_bound_exclude()) {
              page.set_has_more(true);
            } else if (filter.bound_exclude().trade_order_ticket_id() == 500) {
              add_auction_recommend_order(page, 501, 100, 5, 120, 150, EN_TRADE_PRICE_MODE_FIXED);
              // 混入一条无一口价拍卖单，测试搜索服本地 check_order_ticket_match 必须过滤 fixed_price <= 0。
              add_auction_recommend_order(page, 502, 100, 5, 180, 0, EN_TRADE_PRICE_MODE_CURRENT);
              page.set_has_more(true);
            } else {
              add_auction_recommend_order(page, 503, 100, 5, 160, 220, EN_TRADE_PRICE_MODE_FIXED);
              page.set_has_more(false);
            }
          }
        }
        RPC_RETURN_CODE(0);
      },
      order_node_options);
  CASE_EXPECT_TRUE(static_cast<bool>(order_recommend_rule));

  size_t current_market_rpc_after_page_one = 0;
  size_t current_market_rpc_after_page_two = 0;
  size_t fixed_filter_rpc_after_page_one = 0;
  size_t fixed_filter_rpc_after_page_two = 0;
  auto task =
      test.run_task("recommend score buyout", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        const auto rpc_name = rpc::trade_search::packer::get_full_name_of_query();
        auto make_recommend_query = [](int32_t market_id, atfw::trade::EnTradePriceMode price_mode) {
          SSTradeSearchQueryReq request;
          request.set_area_code(kArea);
          request.set_order_type(DTradeOrderTicketMeta::kAuctionOrder);
          request.set_count(1);
          request.set_sort_by(EN_TRADE_SEARCH_SORT_BY_RECOMMEND_SCORE);
          request.set_no_next_seed(true);
          auto& filter = *request.mutable_query();
          filter.set_trade_market_id(market_id);
          filter.set_price_mode(price_mode);
          filter.set_max_price(-1);
          request.set_slot_id(
              atfw::trade_api::get_search_random_slot(filter, atfw::trade_api::EnSearchSlotType::kMain));
          return request;
        };

        // 场景 A：一口价模式下，推荐分缓存按 recommend_price_mode (一口价) 排序且翻页不漏单。
        auto fixed_request = make_recommend_query(kFixedRecommendMarket, EN_TRADE_PRICE_MODE_FIXED);
        CASE_EXPECT_EQ(0,
                       RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                           ctx, fixed_request, make_invoke_options(rpc_name, kFixedScorePageOne))));
        auto* fixed_bound = fixed_request.mutable_query()->mutable_bound_exclude();
        fixed_bound->set_recommend_score(100);
        fixed_bound->set_rarity(5);
        fixed_bound->set_price(150);
        fixed_bound->set_price_mode(EN_TRADE_PRICE_MODE_FIXED);
        fixed_bound->set_trade_order_ticket_id(301);
        CASE_EXPECT_EQ(0,
                       RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                           ctx, fixed_request, make_invoke_options(rpc_name, kFixedScorePageTwo))));

        // 同市场切换为当前价，302 应排在 301 前，不能复用一口价缓存。
        auto same_market = make_recommend_query(kFixedRecommendMarket, EN_TRADE_PRICE_MODE_CURRENT);
        CASE_EXPECT_EQ(0,
                       RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                           ctx, same_market, make_invoke_options(rpc_name, kSameMarketCurrent))));

        // 场景 B：按当前价筛选和翻页。406 的一口价 300 超出区间，当前价 110 仍命中。
        auto current_request = make_recommend_query(kCurrentRecommendMarket, EN_TRADE_PRICE_MODE_CURRENT);
        current_request.mutable_query()->set_min_price(90);
        current_request.mutable_query()->set_max_price(250);
        auto* current_bound = current_request.mutable_query()->mutable_bound_exclude();
        current_bound->set_recommend_score(100);
        current_bound->set_rarity(5);
        current_bound->set_price(80);
        current_bound->set_price_mode(EN_TRADE_PRICE_MODE_CURRENT);
        current_bound->set_trade_order_ticket_id(400);
        CASE_EXPECT_EQ(0,
                       RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                           ctx, current_request, make_invoke_options(rpc_name, kCurrentScorePageOne))));
        current_market_rpc_after_page_one = current_market_rpc_count;

        current_bound->set_price(90);
        current_bound->set_trade_order_ticket_id(401);
        CASE_EXPECT_EQ(0,
                       RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                           ctx, current_request, make_invoke_options(rpc_name, kCurrentScorePageTwo))));
        current_market_rpc_after_page_two = current_market_rpc_count;

        // 402 和 406 的当前价都是 110，按订单号继续。
        current_bound->set_trade_order_ticket_id(402);
        current_bound->set_price(110);
        CASE_EXPECT_EQ(0,
                       RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                           ctx, current_request, make_invoke_options(rpc_name, kCurrentScorePageThree))));
        current_bound->set_trade_order_ticket_id(406);
        CASE_EXPECT_EQ(0,
                       RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                           ctx, current_request, make_invoke_options(rpc_name, kCurrentScorePageFour))));

        // 没有一口价的 404 仍在当前价索引里。
        current_bound->set_price(115);
        current_bound->set_trade_order_ticket_id(403);
        CASE_EXPECT_EQ(0,
                       RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                           ctx, current_request, make_invoke_options(rpc_name, kCurrentPriceRange))));

        // 重复使用 402 的当前价游标，仍从同价的下一张拍品开始。
        current_bound->set_trade_order_ticket_id(402);
        current_bound->set_price(110);
        CASE_EXPECT_EQ(0,
                       RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                           ctx, current_request, make_invoke_options(rpc_name, kCurrentPriceCursor))));

        // 当前价已变或缓存没有该订单时，保留原游标的插入位置。
        current_bound->set_price(109);
        CASE_EXPECT_EQ(0,
                       RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                           ctx, current_request, make_invoke_options(rpc_name, kStalePriceCursor))));
        current_bound->set_trade_order_ticket_id(405);
        CASE_EXPECT_EQ(0,
                       RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                           ctx, current_request, make_invoke_options(rpc_name, kMissingOrderCursor))));

        // 场景 C：FIXED 模式下，缓存中若存在 fixed_price == 0 的拍卖单，不能通过 check_order_ticket_match。
        auto filter_request = make_recommend_query(kFixedFilterMarket, EN_TRADE_PRICE_MODE_FIXED);
        auto* filter_bound = filter_request.mutable_query()->mutable_bound_exclude();
        filter_bound->set_recommend_score(100);
        filter_bound->set_rarity(5);
        filter_bound->set_price(100);
        filter_bound->set_price_mode(EN_TRADE_PRICE_MODE_FIXED);
        filter_bound->set_trade_order_ticket_id(500);
        CASE_EXPECT_EQ(0,
                       RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                           ctx, filter_request, make_invoke_options(rpc_name, kFixedFilterPageOne))));
        fixed_filter_rpc_after_page_one = fixed_filter_market_rpc_count;

        filter_bound->set_price(150);
        filter_bound->set_trade_order_ticket_id(501);
        CASE_EXPECT_EQ(0,
                       RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                           ctx, filter_request, make_invoke_options(rpc_name, kFixedFilterPageTwo))));
        fixed_filter_rpc_after_page_two = fixed_filter_market_rpc_count;
        RPC_RETURN_CODE(0);
      });
  CASE_EXPECT_FALSE(task.empty());
  const auto completion = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(completion.task_exited);
  CASE_EXPECT_EQ(0, completion.result_code);

  SSTradeSearchQueryRsp fixed_page_one;
  SSTradeSearchQueryRsp fixed_page_two;
  CASE_EXPECT_TRUE(read_response(test, kFixedScorePageOne, fixed_page_one));
  CASE_EXPECT_TRUE(read_response(test, kFixedScorePageTwo, fixed_page_two));
  CASE_EXPECT_EQ(1, fixed_page_one.orders_size());
  if (fixed_page_one.orders_size() == 1) {
    CASE_EXPECT_EQ(301, fixed_page_one.orders(0).trade_order_ticket_id());
    CASE_EXPECT_EQ(EN_TRADE_PRICE_MODE_FIXED, fixed_page_one.orders(0).recommend_price_mode());
    CASE_EXPECT_TRUE(fixed_page_one.query_has_more_data());
  }
  CASE_EXPECT_EQ(1, fixed_page_two.orders_size());
  if (fixed_page_two.orders_size() == 1) {
    CASE_EXPECT_EQ(302, fixed_page_two.orders(0).trade_order_ticket_id());
    CASE_EXPECT_FALSE(fixed_page_two.query_has_more_data());
  }

  SSTradeSearchQueryRsp same_market;
  CASE_EXPECT_TRUE(read_response(test, kSameMarketCurrent, same_market));
  CASE_EXPECT_EQ(1, same_market.orders_size());
  for (const auto& order : same_market.orders()) {
    CASE_EXPECT_EQ(302, order.trade_order_ticket_id());
    CASE_EXPECT_EQ(EN_TRADE_PRICE_MODE_CURRENT, order.recommend_price_mode());
  }

  // 场景 B：第 2 页命中第 1 页的 bound 缓存，不应再向订单服发请求。
  CASE_EXPECT_EQ(current_market_rpc_after_page_one, current_market_rpc_after_page_two);
  SSTradeSearchQueryRsp current_page_one;
  SSTradeSearchQueryRsp current_page_two;
  CASE_EXPECT_TRUE(read_response(test, kCurrentScorePageOne, current_page_one));
  CASE_EXPECT_TRUE(read_response(test, kCurrentScorePageTwo, current_page_two));
  CASE_EXPECT_EQ(1, current_page_one.orders_size());
  if (current_page_one.orders_size() == 1) {
    CASE_EXPECT_EQ(401, current_page_one.orders(0).trade_order_ticket_id());
  }
  CASE_EXPECT_EQ(1, current_page_two.orders_size());
  if (current_page_two.orders_size() == 1) {
    CASE_EXPECT_EQ(402, current_page_two.orders(0).trade_order_ticket_id());
  }

  SSTradeSearchQueryRsp current_page_three;
  SSTradeSearchQueryRsp current_page_four;
  CASE_EXPECT_TRUE(read_response(test, kCurrentScorePageThree, current_page_three));
  CASE_EXPECT_TRUE(read_response(test, kCurrentScorePageFour, current_page_four));
  CASE_EXPECT_EQ(1, current_page_three.orders_size());
  if (current_page_three.orders_size() == 1) {
    CASE_EXPECT_EQ(406, current_page_three.orders(0).trade_order_ticket_id());
    CASE_EXPECT_EQ(EN_TRADE_PRICE_MODE_CURRENT, current_page_three.orders(0).recommend_price_mode());
  }
  CASE_EXPECT_EQ(1, current_page_four.orders_size());
  if (current_page_four.orders_size() == 1) {
    CASE_EXPECT_EQ(403, current_page_four.orders(0).trade_order_ticket_id());
    CASE_EXPECT_EQ(EN_TRADE_PRICE_MODE_CURRENT, current_page_four.orders(0).recommend_price_mode());
  }
  SSTradeSearchQueryRsp current_range;
  CASE_EXPECT_TRUE(read_response(test, kCurrentPriceRange, current_range));
  CASE_EXPECT_EQ(1, current_range.orders_size());
  if (current_range.orders_size() == 1) {
    CASE_EXPECT_EQ(404, current_range.orders(0).trade_order_ticket_id());
  }
  for (auto sequence : {kCurrentPriceCursor, kStalePriceCursor, kMissingOrderCursor}) {
    SSTradeSearchQueryRsp fallback;
    CASE_EXPECT_TRUE(read_response(test, sequence, fallback));
    CASE_EXPECT_EQ(1, fallback.orders_size());
    if (fallback.orders_size() == 1) {
      CASE_EXPECT_EQ(sequence == kCurrentPriceCursor ? 406 : 402, fallback.orders(0).trade_order_ticket_id());
    }
  }
  CASE_EXPECT_EQ(current_market_rpc_after_page_two, current_market_rpc_count);

  // 场景 C：502 无一口价被过滤后有效存量不足，第 2 页重新拉取并返回 503。
  CASE_EXPECT_GT(fixed_filter_rpc_after_page_two, fixed_filter_rpc_after_page_one);
  SSTradeSearchQueryRsp filter_page_one;
  SSTradeSearchQueryRsp filter_page_two;
  CASE_EXPECT_TRUE(read_response(test, kFixedFilterPageOne, filter_page_one));
  CASE_EXPECT_TRUE(read_response(test, kFixedFilterPageTwo, filter_page_two));
  CASE_EXPECT_EQ(1, filter_page_one.orders_size());
  if (filter_page_one.orders_size() == 1) {
    CASE_EXPECT_EQ(501, filter_page_one.orders(0).trade_order_ticket_id());
  }
  CASE_EXPECT_EQ(1, filter_page_two.orders_size());
  if (filter_page_two.orders_size() == 1) {
    CASE_EXPECT_EQ(503, filter_page_two.orders(0).trade_order_ticket_id());
  }

  CASE_EXPECT_EQ(0, test.stop());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_search, mixed_recommendation_mode_is_rejected_before_routing) {
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }
  CASE_EXPECT_TRUE(add_node(test, kClientNode, "search-action-client", options.type_id));

  auto task =
      test.run_task("mixed recommendation", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        atfw::trade::SSTradeSearchQueryReq query;
        query.set_area_code(kArea);
        query.set_order_type(atfw::trade::DTradeOrderTicketMeta::kAuctionOrder);
        query.set_count(1);
        query.set_sort_by(atfw::trade::EN_TRADE_SEARCH_SORT_BY_RECOMMEND_SCORE);
        query.mutable_query()->set_trade_market_id(31);
        query.mutable_query()->set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_MIXED);
        CASE_EXPECT_EQ(0,
                       RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                           ctx, query, make_invoke_options(rpc::trade_search::packer::get_full_name_of_query(), 54))));

        atfw::trade::SSTradeSearchGetRecommendOrderTicketReq request;
        auto& rules = *request.mutable_query();
        rules.set_area_code(kArea);
        rules.set_order_ticket_type(query.order_type());
        rules.set_trade_market_id(31);
        rules.mutable_publish_new_rule()->set_count(1);
        auto* batch = rules.add_batch_recommend_score_rule()->mutable_rule();
        batch->set_count(1);
        auto* filter = batch->mutable_filter_rule();
        auto method = rpc::trade_search::packer::get_full_name_of_get_recommend_order_ticket();
        for (int i : {0, 1}) {
          filter->Clear();
          if (i == 0) {
            filter->set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_MIXED);
          } else {
            filter->mutable_bound_exclude()->set_price_mode(atfw::trade::EN_TRADE_PRICE_MODE_MIXED);
          }
          CASE_EXPECT_EQ(
              0, RPC_AWAIT_CODE_RESULT(
                     atfw::testing::invoke_ss_action<handle::trade_search::task_action_get_recommend_order_ticket>(
                         ctx, request, make_invoke_options(method, 55 + i))));
        }
        RPC_RETURN_CODE(0);
      });
  CASE_EXPECT_FALSE(task.empty());
  const auto completion = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(completion.task_exited);
  CASE_EXPECT_EQ(0, completion.result_code);
  atfw::trade::SSTradeSearchQueryRsp single;
  CASE_EXPECT_TRUE(read_response(test, 54, single));
  CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM, single.result_code());
  CASE_EXPECT_TRUE(single.orders().empty());
  for (int sequence : {55, 56}) {
    atfw::trade::SSTradeSearchGetRecommendOrderTicketRsp batch;
    CASE_EXPECT_TRUE(read_response(test, sequence, batch));
    CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM, batch.result_code());
    CASE_EXPECT_TRUE(batch.result().batch_recommend_score_result().empty());
  }
  CASE_EXPECT_EQ(0, test.stop());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_search, filtered_recommendations_isolate_markets_when_rules_omit_market_id) {
  using atfw::shared::config::logic_discovery_selector_cfg;
  using clock = atfw::util::time::time_utility;
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }
  CASE_EXPECT_TRUE(add_node(test, kClientNode, "search-action-client", options.type_id));
  CASE_EXPECT_TRUE(
      add_node(test, kOrderNode, "tradesvr-order", logic_discovery_selector_cfg::kTradesvrOrderFieldNumber));
  configure_search_runtime(test);
  auto& config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
  const auto previous = config;
  const auto offset = clock::get_global_now_offset();
  auto cleanup = gsl::finally([&] {
    clock::set_global_now_offset(offset);
    config = previous;
    logic_config::me()->set_server_instance_config_loader(nullptr);
    CASE_EXPECT_EQ(0, test.stop());
  });
  config.mutable_order_ticket_recommend_timeout()->set_seconds(10);
  int fetches = 0;
  auto orders = rpc::trade_order::mock::get_recommend_order_ticket(
      [&](rpc::context& ctx, const atfw::trade::SSTradeOrderGetRecommendOrderTicketReq& request,
          atfw::trade::SSTradeOrderGetRecommendOrderTicketRsp& response) -> rpc::result_code_type {
        ++fetches;
        const auto& query = request.query();
        auto& result = *response.mutable_result();
        result.set_area_code(query.area_code());
        result.set_trade_market_id(query.trade_market_id());
        result.set_order_ticket_type(query.order_ticket_type());
        auto fill = [&](atfw::trade::DTradeRecommendOrderTicketBasicResult& page) {
          auto& order = *page.add_order_ticket();
          order.set_trade_order_ticket_id(1000 + query.trade_market_id());
          order.set_recommend_score(10);
          order.mutable_trade_product_key()->set_area_code(query.area_code());
          order.mutable_trade_product_key()->set_trade_market_id(query.trade_market_id());
          order.mutable_trade_product_key()->set_trade_product_id(301);
          order.mutable_sales_order()->set_unit_price(85);
          order.mutable_valid_end_timestamp()->set_seconds(std::chrono::system_clock::to_time_t(ctx.logical_now()) +
                                                           600);
        };
        fill(*result.mutable_publish_new_result());
        fill(*result.mutable_best_selling_amount_result());
        fill(*result.mutable_best_selling_price_increase_result());
        for (const auto& rule : query.batch_recommend_score_rule()) {
          auto& batch = *result.add_batch_recommend_score_result();
          batch.set_sequence(rule.sequence());
          fill(*batch.mutable_result());
        }
        RPC_RETURN_CODE(0);
      });
  auto task =
      test.run_task("recommendation markets", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        const auto method = rpc::trade_search::packer::get_full_name_of_get_recommend_order_ticket();
        uint64_t sequence = 940;
        auto check = [&](int32_t market, bool explicit_filter_market, int expected_fetches) -> rpc::result_code_type {
          atfw::trade::SSTradeSearchGetRecommendOrderTicketReq request;
          auto& query = *request.mutable_query();
          query.set_area_code(kArea);
          query.set_trade_market_id(market);
          query.set_order_ticket_type(atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
          request.set_slot_id(atfw::trade_api::get_recommend_order_ticket_random_slot(
              market, query.order_ticket_type(), atfw::trade_api::EnSearchSlotType::kMain));
          auto& batch = *query.add_batch_recommend_score_rule();
          batch.set_sequence(42);
          for (auto* rule : {
                   query.mutable_publish_new_rule(),
                   query.mutable_best_selling_amount_rule(),
                   query.mutable_best_selling_price_increase_rule(),
                   batch.mutable_rule(),
               }) {
            rule->set_count(1);
            rule->mutable_filter_rule()->set_max_price(-1);
            if (explicit_filter_market) {
              rule->mutable_filter_rule()->set_trade_market_id(market);
            }
          }
          const auto status = RPC_AWAIT_CODE_RESULT(
              atfw::testing::invoke_ss_action<handle::trade_search::task_action_get_recommend_order_ticket>(
                  ctx, request, make_invoke_options(method, ++sequence)));
          if (status < 0) {
            RPC_RETURN_CODE(status);
          }
          atfw::trade::SSTradeSearchGetRecommendOrderTicketRsp response;
          CASE_EXPECT_TRUE(read_response(test, sequence, response));
          CASE_EXPECT_EQ(0, response.result_code());
          CASE_EXPECT_EQ(expected_fetches, fetches);
          const auto& result = response.result();
          auto verify = [&](const atfw::trade::DTradeRecommendOrderTicketBasicResult& page) {
            CASE_EXPECT_EQ(1, page.order_ticket_size());
            for (const auto& order : page.order_ticket()) {
              CASE_EXPECT_EQ(1000 + market, order.trade_order_ticket_id());
              CASE_EXPECT_EQ(market, order.trade_product_key().trade_market_id());
            }
          };
          verify(result.publish_new_result());
          verify(result.best_selling_amount_result());
          verify(result.best_selling_price_increase_result());
          CASE_EXPECT_EQ(1, result.batch_recommend_score_result_size());
          for (const auto& entry : result.batch_recommend_score_result()) {
            CASE_EXPECT_EQ(42U, entry.sequence());
            verify(entry.result());
          }
          RPC_RETURN_CODE(0);
        };
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check(kMarket, false, 1)));
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check(kMarket + 1, false, 2)));
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check(kMarket, true, 2)));
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check(kMarket + 1, true, 2)));
        clock::set_global_now_offset(offset + std::chrono::seconds{11});
        global_search_cache_manager::me()->tick();
        CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(check(kMarket, false, 3)));
        RPC_RETURN_CODE(0);
      });
  const auto done = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(done.task_exited);
  CASE_EXPECT_EQ(0, done.result_code);
}
}  // namespace

// NOLINTNEXTLINE(bugprone-throwing-static-initialization, misc-use-anonymous-namespace)
CASE_TEST(trade_search, recommendation_cache_expands_short_pages_and_preserves_each_sort_order) {
  using atfw::shared::config::logic_discovery_selector_cfg;
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }
  CASE_EXPECT_TRUE(add_node(test, kClientNode, "search-action-client", options.type_id));
  CASE_EXPECT_TRUE(
      add_node(test, kOrderNode, "tradesvr-order", logic_discovery_selector_cfg::kTradesvrOrderFieldNumber));
  configure_search_runtime(test);
  auto restore = gsl::finally([] { logic_config::me()->set_server_instance_config_loader(nullptr); });
  int fetches = 0;
  auto order_rule = rpc::trade_order::mock::get_recommend_order_ticket(
      [&](rpc::context& ctx, const atfw::trade::SSTradeOrderGetRecommendOrderTicketReq& request,
          atfw::trade::SSTradeOrderGetRecommendOrderTicketRsp& response) -> rpc::result_code_type {
        const int fetch_count = ++fetches == 1 ? 2 : 4;
        CASE_EXPECT_EQ(fetch_count, request.query().publish_new_rule().count());
        CASE_EXPECT_EQ(1, request.query().batch_recommend_score_rule_size());
        if (fetches == 2) {
          // 首次补拉收到空回包，旧页仍可用，扩大页长时需要重新请求。
          RPC_RETURN_CODE(0);
        }
        const auto now = std::chrono::system_clock::to_time_t(ctx.logical_now());
        auto fill = [&](atfw::trade::DTradeRecommendOrderTicketBasicResult& page, bool newest_first) {
          for (int i = 0; i < fetch_count && i < 3; ++i) {
            const int id = newest_first ? 301 + i : 303 - i;
            auto& order = *page.add_order_ticket();
            order.set_trade_order_ticket_id(id);
            order.set_recommend_score(id);
            order.mutable_ticket_publish_timestamp()->set_seconds(now - ((id - 300) * 60LL));
            order.mutable_valid_end_timestamp()->set_seconds(now + 600);
            order.mutable_sales_order()->set_unit_price(85);
          }
          page.set_has_more(fetch_count < 3);
        };
        fill(*response.mutable_result()->mutable_publish_new_result(), true);
        for (const auto& rule : request.query().batch_recommend_score_rule()) {
          CASE_EXPECT_EQ(fetch_count, rule.rule().count());
          auto& batch = *response.mutable_result()->add_batch_recommend_score_result();
          batch.set_sequence(rule.sequence());
          fill(*batch.mutable_result(), false);
        }
        RPC_RETURN_CODE(0);
      });
  CASE_EXPECT_TRUE(static_cast<bool>(order_rule));
  auto task =
      test.run_task("publish new cache", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        atfw::trade::SSTradeSearchGetRecommendOrderTicketReq request;
        auto& query = *request.mutable_query();
        query.set_area_code(kArea);
        query.set_trade_market_id(kMarket);
        query.set_order_ticket_type(atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
        request.set_slot_id(atfw::trade_api::get_recommend_order_ticket_random_slot(
            kMarket, query.order_ticket_type(), atfw::trade_api::EnSearchSlotType::kMain));
        const auto rpc_name = rpc::trade_search::packer::get_full_name_of_get_recommend_order_ticket();
        uint64_t sequence = 920;
        auto& batch = *query.add_batch_recommend_score_rule();
        batch.set_sequence(42);
        batch.mutable_rule()->mutable_filter_rule()->set_max_price(-1);
        // 返回量配置为请求数的两倍。先扩大短页，再缩小页长，最后扩大已知的末页。
        constexpr int32_t kInvalidBody = PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
        const std::pair<int, int32_t> requests[] = {{1, 0}, {1, 0}, {2, kInvalidBody}, {1, 0}, {2, 0}, {1, 0}, {3, 0}};
        for (const auto& step : requests) {
          const int count = step.first;
          query.mutable_publish_new_rule()->set_count(count);
          batch.mutable_rule()->set_count(count);
          const auto status = RPC_AWAIT_CODE_RESULT(
              atfw::testing::invoke_ss_action<handle::trade_search::task_action_get_recommend_order_ticket>(
                  ctx, request, make_invoke_options(rpc_name, ++sequence)));
          if (status < 0) {
            RPC_RETURN_CODE(status);
          }
          atfw::trade::SSTradeSearchGetRecommendOrderTicketRsp response;
          CASE_EXPECT_TRUE(read_response(test, sequence, response));
          CASE_EXPECT_EQ(step.second, response.result_code());
          const auto& page = response.result().publish_new_result();
          if (step.second < 0) {
            CASE_EXPECT_TRUE(page.order_ticket().empty());
            continue;
          }
          CASE_EXPECT_EQ(count == 1 ? 2 : 3, page.order_ticket_size());
          CASE_EXPECT_EQ(count == 1, page.has_more());
          for (int index = 0; index < page.order_ticket_size(); ++index) {
            CASE_EXPECT_EQ(301 + index, page.order_ticket(index).trade_order_ticket_id());
          }
          CASE_EXPECT_EQ(1, response.result().batch_recommend_score_result_size());
          if (response.result().batch_recommend_score_result_size() == 1) {
            const auto& scored = response.result().batch_recommend_score_result(0);
            CASE_EXPECT_EQ(42U, scored.sequence());
            CASE_EXPECT_EQ(count == 1 ? 2 : 3, scored.result().order_ticket_size());
            CASE_EXPECT_EQ(count == 1, scored.result().has_more());
            for (int index = 0; index < scored.result().order_ticket_size(); ++index) {
              CASE_EXPECT_EQ(303 - index, scored.result().order_ticket(index).trade_order_ticket_id());
            }
          }
        }
        RPC_RETURN_CODE(0);
      });
  const auto completion = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(completion.task_exited);
  CASE_EXPECT_EQ(0, completion.result_code);
  CASE_EXPECT_EQ(3U, test.transport().outbound_count_to(kOrderNode));
  CASE_EXPECT_EQ(0, test.stop());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization, misc-use-anonymous-namespace)
CASE_TEST(trade_search, recommendation_retries_failed_order_and_main_slot_responses) {
  using atfw::shared::config::logic_discovery_selector_cfg;
  using atfw::trade::DTradeOrderTicketMeta;
  using atfw::trade::SSTradeOrderGetRecommendOrderTicketReq;
  using atfw::trade::SSTradeOrderGetRecommendOrderTicketRsp;
  using atfw::trade::SSTradeSearchGetRecommendOrderTicketReq;
  using atfw::trade::SSTradeSearchGetRecommendOrderTicketRsp;
  constexpr int32_t kTimeout = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
  constexpr int32_t kInvalidBody = PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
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
  CASE_EXPECT_TRUE(
      add_node(test, kOrderNode, "tradesvr-order", logic_discovery_selector_cfg::kTradesvrOrderFieldNumber));
  configure_search_runtime(test);
  auto restore_config = gsl::finally([] { logic_config::me()->set_server_instance_config_loader(nullptr); });

  const auto reply = [](auto& response) {
    auto& detail = *response.mutable_result()->mutable_publish_new_result()->add_order_ticket();
    detail.set_trade_order_ticket_id(kPriceTicket);
    detail.mutable_sales_order()->set_unit_price(85);
  };
  const auto order_rpc = rpc::trade_order::packer::get_full_name_of_get_recommend_order_ticket();
  atfw::testing::ss_rule_options once;
  once.times = 1;
  auto error_rule = test.ss().mock_error(order_rpc, kTimeout, once);
  once.malformed_body = true;
  auto malformed_rule = test.ss().mock_untyped(
      order_rpc, [](rpc::context&, const atfw::SSMsg&, atfw::SSMsg&) -> rpc::result_code_type { RPC_RETURN_CODE(0); },
      once);
  rpc::unit_test::ss_mock_rule_options node_options;
  node_options.match_node_id = kOrderNode;
  auto order_rule = rpc::trade_order::mock::get_recommend_order_ticket(
      [&](rpc::context&, const SSTradeOrderGetRecommendOrderTicketReq&,
          SSTradeOrderGetRecommendOrderTicketRsp& response) -> rpc::result_code_type {
        reply(response);
        RPC_RETURN_CODE(0);
      },
      node_options);
  size_t replica_calls = 0;
  node_options.match_node_id = kSearchNode;
  auto search_rule = rpc::trade_search::mock::get_recommend_order_ticket(
      [&](rpc::context&, const SSTradeSearchGetRecommendOrderTicketReq& request,
          SSTradeSearchGetRecommendOrderTicketRsp& response) -> rpc::result_code_type {
        if (++replica_calls == 1) {
          response.set_result_code(kTimeout);
          response.mutable_result()->set_trade_market_id(request.query().trade_market_id());
          response.mutable_result()->mutable_publish_new_result();
        } else if (replica_calls == 2) {
          response.set_slot_id(request.slot_id());
        } else {
          reply(response);
        }
        RPC_RETURN_CODE(0);
      },
      node_options);
  CASE_EXPECT_TRUE(error_rule && malformed_rule && order_rule && search_rule);

  auto task =
      test.run_task("recommendation errors", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        SSTradeSearchGetRecommendOrderTicketReq request;
        request.set_no_next_seed(true);
        auto& query = *request.mutable_query();
        query.set_area_code(kArea);
        query.set_order_ticket_type(DTradeOrderTicketMeta::kSalesOrder);
        query.mutable_publish_new_rule()->set_count(1);
        const auto rpc_name = rpc::trade_search::packer::get_full_name_of_get_recommend_order_ticket();
        uint64_t sequence = 900;
        int32_t market_id = kMarket;
        for (auto slot_type :
             {atfw::trade_api::EnSearchSlotType::kMain, atfw::trade_api::EnSearchSlotType::kReplicate}) {
          query.set_trade_market_id(market_id++);
          request.set_slot_id(atfw::trade_api::get_recommend_order_ticket_random_slot(
              query.trade_market_id(), query.order_ticket_type(), slot_type));
          for (int32_t expected : {kTimeout, kInvalidBody, 0, 0}) {
            const auto status = RPC_AWAIT_CODE_RESULT(
                atfw::testing::invoke_ss_action<handle::trade_search::task_action_get_recommend_order_ticket>(
                    ctx, request, make_invoke_options(rpc_name, ++sequence)));
            if (status < 0) {
              RPC_RETURN_CODE(status);
            }
            SSTradeSearchGetRecommendOrderTicketRsp response;
            CASE_EXPECT_TRUE(read_response(test, sequence, response));
            CASE_EXPECT_EQ(expected, response.result_code());
            const auto& result = response.result().publish_new_result();
            CASE_EXPECT_EQ(expected == 0 ? 1 : 0, result.order_ticket_size());
            CASE_EXPECT_FALSE(result.has_more());
            if (result.order_ticket_size() == 1) {
              CASE_EXPECT_EQ(kPriceTicket, result.order_ticket(0).trade_order_ticket_id());
            }
          }
        }
        RPC_RETURN_CODE(0);
      });
  const auto completion = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(completion.task_exited);
  CASE_EXPECT_EQ(0, completion.result_code);
  CASE_EXPECT_EQ(3U, test.ss().calls(order_rpc));
  CASE_EXPECT_EQ(3U, replica_calls);
  CASE_EXPECT_EQ(0, test.stop());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization, misc-use-anonymous-namespace)
CASE_TEST(trade_search, recommend_score_returns_partial_results_and_retries_failed_shard) {
  using atfw::shared::config::logic_discovery_selector_cfg;
  using atfw::trade::SSTradeOrderGetRecommendOrderTicketReq;
  using atfw::trade::SSTradeOrderGetRecommendOrderTicketRsp;
  using atfw::trade::SSTradeSearchQueryReq;
  using atfw::trade::SSTradeSearchQueryRsp;
  constexpr int32_t kTimeout = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }
  CASE_EXPECT_TRUE(add_node(test, kClientNode, "search-action-client", options.type_id));
  CASE_EXPECT_TRUE(
      add_node(test, kOrderNode, "tradesvr-order-1", logic_discovery_selector_cfg::kTradesvrOrderFieldNumber));
  CASE_EXPECT_TRUE(
      add_node(test, kSecondOrderNode, "tradesvr-order-2", logic_discovery_selector_cfg::kTradesvrOrderFieldNumber));
  configure_search_runtime(test);
  auto restore_config = gsl::finally([] { logic_config::me()->set_server_instance_config_loader(nullptr); });

  const auto add_order = [](const SSTradeOrderGetRecommendOrderTicketReq& request,
                            SSTradeOrderGetRecommendOrderTicketRsp& response, int64_t id, int64_t score) {
    CASE_EXPECT_EQ(1, request.query().batch_recommend_score_rule_size());
    if (request.query().batch_recommend_score_rule_size() == 1) {
      auto& batch = *response.mutable_result()->add_batch_recommend_score_result();
      batch.set_sequence(request.query().batch_recommend_score_rule(0).sequence());
      auto& order = *batch.mutable_result()->add_order_ticket();
      order.set_trade_order_ticket_id(id);
      order.set_recommend_score(score);
      order.mutable_sales_order()->set_unit_price(85);
    }
  };
  size_t first_calls = 0;
  size_t second_calls = 0;
  rpc::unit_test::ss_mock_rule_options node_options;
  node_options.match_node_id = kOrderNode;
  auto first = rpc::trade_order::mock::get_recommend_order_ticket(
      [&](rpc::context&, const SSTradeOrderGetRecommendOrderTicketReq& request,
          SSTradeOrderGetRecommendOrderTicketRsp& response) -> rpc::result_code_type {
        add_order(request, response, ++first_calls == 1 ? 901 : 902, 100);
        RPC_RETURN_CODE(0);
      },
      node_options);
  node_options.match_node_id = kSecondOrderNode;
  auto second = rpc::trade_order::mock::get_recommend_order_ticket(
      [&](rpc::context&, const SSTradeOrderGetRecommendOrderTicketReq& request,
          SSTradeOrderGetRecommendOrderTicketRsp& response) -> rpc::result_code_type {
        if (++second_calls == 1) {
          RPC_RETURN_CODE(kTimeout);
        }
        add_order(request, response, 903, 90);
        RPC_RETURN_CODE(0);
      },
      node_options);
  CASE_EXPECT_TRUE(first && second);

  auto task = test.run_task(
      "partial recommend score", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        SSTradeSearchQueryReq request;
        request.set_area_code(kArea);
        request.set_order_type(atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
        request.set_sort_by(atfw::trade::EN_TRADE_SEARCH_SORT_BY_RECOMMEND_SCORE);
        request.set_no_next_seed(true);
        request.set_count(2);
        request.mutable_query()->set_trade_market_id(kMarket);
        request.mutable_query()->set_max_price(-1);
        request.set_slot_id(
            atfw::trade_api::get_search_random_slot(request.query(), atfw::trade_api::EnSearchSlotType::kMain));
        uint64_t sequence = 920;
        for (int32_t expected : {kTimeout, 0, 0}) {
          const auto status =
              RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                  ctx, request, make_invoke_options(rpc::trade_search::packer::get_full_name_of_query(), ++sequence)));
          if (status < 0) {
            RPC_RETURN_CODE(status);
          }
          SSTradeSearchQueryRsp response;
          CASE_EXPECT_TRUE(read_response(test, sequence, response));
          CASE_EXPECT_EQ(expected, response.result_code());
          if (expected == kTimeout) {
            CASE_EXPECT_EQ(1, response.orders_size());
            if (response.orders_size() == 1) {
              CASE_EXPECT_EQ(901, response.orders(0).trade_order_ticket_id());
            }
          } else {
            CASE_EXPECT_EQ(2, response.orders_size());
            if (response.orders_size() == 2) {
              CASE_EXPECT_EQ(902, response.orders(0).trade_order_ticket_id());
              CASE_EXPECT_EQ(903, response.orders(1).trade_order_ticket_id());
            }
          }
        }
        RPC_RETURN_CODE(0);
      });
  const auto completion = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(completion.task_exited);
  CASE_EXPECT_EQ(0, completion.result_code);
  CASE_EXPECT_EQ(2U, first_calls);
  CASE_EXPECT_EQ(2U, second_calls);
  CASE_EXPECT_EQ(0, test.stop());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization, misc-use-anonymous-namespace)
CASE_TEST(trade_search, order_queries_report_unavailable_without_order_nodes) {
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }
  CASE_EXPECT_TRUE(add_node(test, kClientNode, "search-action-client", options.type_id));
  configure_search_runtime(test);
  auto restore = gsl::finally([] { logic_config::me()->set_server_instance_config_loader(nullptr); });
  auto task = test.run_task("no order nodes", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
    constexpr auto auctions = atfw::trade::DTradeOrderTicketMeta::kAuctionOrder;
    constexpr int32_t unavailable = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE;
    atfw::trade::SSTradeSearchQueryReq request;
    request.set_area_code(kArea);
    request.set_order_type(auctions);
    request.set_count(1);
    request.mutable_query()->set_trade_market_id(kMarket);
    request.mutable_query()->set_max_price(-1);
    request.set_slot_id(
        atfw::trade_api::get_search_random_slot(request.query(), atfw::trade_api::EnSearchSlotType::kMain));
    uint64_t sequence = 100;
    for (auto sort :
         {atfw::trade::EN_TRADE_SEARCH_SORT_BY_PRICE, atfw::trade::EN_TRADE_SEARCH_SORT_BY_RECOMMEND_SCORE}) {
      request.set_sort_by(sort);
      CASE_EXPECT_EQ(
          0, RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                 ctx, request, make_invoke_options(rpc::trade_search::packer::get_full_name_of_query(), ++sequence))));
      atfw::trade::SSTradeSearchQueryRsp response;
      CASE_EXPECT_TRUE(read_response(test, sequence, response));
      CASE_EXPECT_EQ(unavailable, response.result_code());
      CASE_EXPECT_TRUE(response.orders().empty());
      CASE_EXPECT_FALSE(response.query_has_more_data());
    }
    atfw::trade::SSTradeSearchGetRecommendOrderTicketReq recommend;
    recommend.set_slot_id(atfw::trade_api::get_recommend_order_ticket_random_slot(
        kMarket, auctions, atfw::trade_api::EnSearchSlotType::kMain));
    auto& query = *recommend.mutable_query();
    query.set_area_code(kArea);
    query.set_order_ticket_type(auctions);
    query.set_trade_market_id(kMarket);
    query.mutable_publish_new_rule()->set_count(1);
    CASE_EXPECT_EQ(0,
                   RPC_AWAIT_CODE_RESULT(
                       atfw::testing::invoke_ss_action<handle::trade_search::task_action_get_recommend_order_ticket>(
                           ctx, recommend,
                           make_invoke_options(rpc::trade_search::packer::get_full_name_of_get_recommend_order_ticket(),
                                               ++sequence))));
    atfw::trade::SSTradeSearchGetRecommendOrderTicketRsp response;
    CASE_EXPECT_TRUE(read_response(test, sequence, response));
    CASE_EXPECT_EQ(unavailable, response.result_code());
    CASE_EXPECT_TRUE(response.result().publish_new_result().order_ticket().empty());

    // 路由恢复后，同一条件应重新访问订单服，不能复用不可用时的空页。
    CASE_EXPECT_TRUE(add_node(test, kOrderNode, "tradesvr-order",
                              atfw::shared::config::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber));
    CASE_EXPECT_EQ(0, logic_server_last_common_module()->reload());
    CASE_EXPECT_EQ(0, global_search_cache_manager::me()->reload());
    auto search =
        rpc::trade_order::mock::search([](rpc::context&, const atfw::trade::SSTradeOrderSearchReq&,
                                          atfw::trade::SSTradeOrderSearchRsp& reply) -> rpc::result_code_type {
          auto* order = reply.add_orders();
          order->set_trade_order_ticket_id(kPriceTicket);
          order->mutable_auction_order()->mutable_auction_order_meta()->set_current_price(90);
          RPC_RETURN_CODE(0);
        });
    auto newest = rpc::trade_order::mock::get_recommend_order_ticket(
        [](rpc::context&, const atfw::trade::SSTradeOrderGetRecommendOrderTicketReq&,
           atfw::trade::SSTradeOrderGetRecommendOrderTicketRsp& reply) -> rpc::result_code_type {
          auto* order = reply.mutable_result()->mutable_publish_new_result()->add_order_ticket();
          order->set_trade_order_ticket_id(kScoreTicket);
          order->mutable_auction_order()->mutable_auction_order_meta()->set_current_price(95);
          RPC_RETURN_CODE(0);
        });
    request.set_sort_by(atfw::trade::EN_TRADE_SEARCH_SORT_BY_PRICE);
    CASE_EXPECT_EQ(
        0, RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
               ctx, request, make_invoke_options(rpc::trade_search::packer::get_full_name_of_query(), ++sequence))));
    atfw::trade::SSTradeSearchQueryRsp page;
    CASE_EXPECT_TRUE(read_response(test, sequence, page));
    CASE_EXPECT_EQ(0, page.result_code());
    CASE_EXPECT_EQ(1, page.orders_size());
    if (page.orders_size() == 1) {
      CASE_EXPECT_EQ(kPriceTicket, page.orders(0).trade_order_ticket_id());
    }
    CASE_EXPECT_EQ(0,
                   RPC_AWAIT_CODE_RESULT(
                       atfw::testing::invoke_ss_action<handle::trade_search::task_action_get_recommend_order_ticket>(
                           ctx, recommend,
                           make_invoke_options(rpc::trade_search::packer::get_full_name_of_get_recommend_order_ticket(),
                                               ++sequence))));
    CASE_EXPECT_TRUE(read_response(test, sequence, response));
    CASE_EXPECT_EQ(0, response.result_code());
    const auto& tickets = response.result().publish_new_result().order_ticket();
    CASE_EXPECT_EQ(1, tickets.size());
    if (tickets.size() == 1) {
      CASE_EXPECT_EQ(kScoreTicket, tickets.Get(0).trade_order_ticket_id());
    }
    RPC_RETURN_CODE(0);
  });
  const auto completion = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(completion.task_exited);
  CASE_EXPECT_EQ(0, completion.result_code);
  CASE_EXPECT_EQ(0, test.stop());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization, misc-use-anonymous-namespace)
CASE_TEST(trade_search, price_page_refreshes_on_cache_timeout_not_ticket_expiry) {
  using atfw::shared::config::logic_discovery_selector_cfg;
  using clock = atfw::util::time::time_utility;
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }
  CASE_EXPECT_TRUE(add_node(test, kClientNode, "search-action-client", options.type_id));
  CASE_EXPECT_TRUE(
      add_node(test, kOrderNode, "tradesvr-order", logic_discovery_selector_cfg::kTradesvrOrderFieldNumber));
  configure_search_runtime(test);
  auto& timeout = *logic_config::me()->mutable_logic_cfg()->mutable_trade()->mutable_search_cache_timeout();
  const auto previous_timeout = timeout;
  timeout.set_seconds(30);
  const auto offset = clock::get_global_now_offset();
  auto restore = gsl::finally([&] {
    clock::set_global_now_offset(offset);
    timeout = previous_timeout;
    logic_config::me()->set_server_instance_config_loader(nullptr);
  });
  const auto start = std::chrono::system_clock::to_time_t(clock::now());
  auto search =
      rpc::trade_order::mock::search([&](rpc::context& ctx, const atfw::trade::SSTradeOrderSearchReq&,
                                         atfw::trade::SSTradeOrderSearchRsp& response) -> rpc::result_code_type {
        const auto elapsed = std::chrono::system_clock::to_time_t(ctx.logical_now()) - start;
        auto& order = *response.add_orders();
        if (elapsed < 10) {
          order.set_trade_order_ticket_id(501);
          order.mutable_valid_end_timestamp()->set_seconds(start + 10);
        } else {
          order.set_trade_order_ticket_id(502);
          order.mutable_valid_end_timestamp()->set_seconds(start + 120);
        }
        order.mutable_sales_order()->set_unit_price(90);
        RPC_RETURN_CODE(0);
      });
  CASE_EXPECT_TRUE(static_cast<bool>(search));
  auto task =
      test.run_task("price page expiry", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        atfw::trade::SSTradeSearchQueryReq request;
        request.set_area_code(kArea);
        request.set_order_type(atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
        request.set_count(1);
        request.set_sort_by(atfw::trade::EN_TRADE_SEARCH_SORT_BY_PRICE);
        request.mutable_query()->set_trade_market_id(kMarket);
        request.mutable_query()->set_max_price(-1);
        request.set_slot_id(
            atfw::trade_api::get_search_random_slot(request.query(), atfw::trade_api::EnSearchSlotType::kMain));
        uint64_t sequence = 110;
        // 订单在第 10 秒到期，价格页仍复用整页快照，直到 30 秒的缓存有效期结束。
        const std::pair<int64_t, int64_t> pages[] = {{0, 501}, {5, 501}, {10, 501}, {15, 501}, {31, 502}};
        for (const auto& page : pages) {
          clock::set_global_now_offset(offset + std::chrono::seconds{page.first});
          CASE_EXPECT_EQ(
              0,
              RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                  ctx, request, make_invoke_options(rpc::trade_search::packer::get_full_name_of_query(), ++sequence))));
          atfw::trade::SSTradeSearchQueryRsp response;
          CASE_EXPECT_TRUE(read_response(test, sequence, response));
          CASE_EXPECT_EQ(0, response.result_code());
          CASE_EXPECT_EQ(1, response.orders_size());
          if (response.orders_size() == 1) {
            CASE_EXPECT_EQ(page.second, response.orders(0).trade_order_ticket_id());
          }
          CASE_EXPECT_FALSE(response.query_has_more_data());

          if (page.first == 15) {
            // 游标已到整页快照末尾，后上架的同价订单要等快照过期后才能查到。
            auto next = request;
            auto& bound = *next.mutable_query()->mutable_bound_exclude();
            bound.set_price(90);
            bound.set_trade_order_ticket_id(page.second);
            const auto invoke = make_invoke_options(rpc::trade_search::packer::get_full_name_of_query(), ++sequence);
            CASE_EXPECT_EQ(
                0, RPC_AWAIT_CODE_RESULT(
                       atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(ctx, next, invoke)));
            atfw::trade::SSTradeSearchQueryRsp tail;
            CASE_EXPECT_TRUE(read_response(test, sequence, tail));
            CASE_EXPECT_EQ(0, tail.result_code());
            CASE_EXPECT_EQ(0, tail.orders_size());
            CASE_EXPECT_FALSE(tail.query_has_more_data());
            CASE_EXPECT_EQ(1U, test.transport().outbound_count_to(kOrderNode));
          }
        }
        RPC_RETURN_CODE(0);
      });
  const auto completion = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(completion.task_exited);
  CASE_EXPECT_EQ(0, completion.result_code);
  CASE_EXPECT_EQ(2U, test.transport().outbound_count_to(kOrderNode));
  CASE_EXPECT_EQ(0, test.stop());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization, misc-use-anonymous-namespace)
CASE_TEST(trade_search, failed_price_search_does_not_cache_an_empty_page) {
  using atfw::shared::config::logic_discovery_selector_cfg;
  using atfw::trade::DTradeOrderTicketMeta;
  using atfw::trade::EN_TRADE_SEARCH_SORT_BY_PRICE;
  using atfw::trade::SSTradeOrderSearchReq;
  using atfw::trade::SSTradeOrderSearchRsp;
  using atfw::trade::SSTradeSearchQueryReq;
  using atfw::trade::SSTradeSearchQueryRsp;
  constexpr int32_t kDownstreamError = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE;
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
  CASE_EXPECT_TRUE(
      add_node(test, kOrderNode, "tradesvr-order", logic_discovery_selector_cfg::kTradesvrOrderFieldNumber));
  configure_search_runtime(test);
  auto restore_config = gsl::finally([] { logic_config::me()->set_server_instance_config_loader(nullptr); });

  size_t main_calls = 0;
  size_t replica_calls = 0;
  const auto reply = [](size_t& calls, auto& response) {
    if (++calls == 1) {
      response.set_result_code(kDownstreamError);
    } else {
      auto& order = *response.add_orders();
      order.set_trade_order_ticket_id(kPriceTicket);
      order.mutable_sales_order()->set_unit_price(85);
    }
  };
  rpc::unit_test::ss_mock_rule_options order_options;
  order_options.match_node_id = kOrderNode;
  auto order_rule = rpc::trade_order::mock::search(
      [&](rpc::context&, const SSTradeOrderSearchReq&, SSTradeOrderSearchRsp& response) -> rpc::result_code_type {
        reply(main_calls, response);
        RPC_RETURN_CODE(0);
      },
      order_options);
  rpc::unit_test::ss_mock_rule_options search_options;
  search_options.match_node_id = kSearchNode;
  auto search_rule = rpc::trade_search::mock::query(
      [&](rpc::context&, const SSTradeSearchQueryReq&, SSTradeSearchQueryRsp& response) -> rpc::result_code_type {
        reply(replica_calls, response);
        RPC_RETURN_CODE(0);
      },
      search_options);
  CASE_EXPECT_TRUE(static_cast<bool>(order_rule));
  CASE_EXPECT_TRUE(static_cast<bool>(search_rule));

  auto task =
      test.run_task("retry price search", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        SSTradeSearchQueryReq request;
        request.set_area_code(kArea);
        request.set_order_type(DTradeOrderTicketMeta::kSalesOrder);
        request.set_count(1);
        request.set_sort_by(EN_TRADE_SEARCH_SORT_BY_PRICE);
        request.set_no_next_seed(true);
        request.mutable_query()->set_max_price(-1);
        uint64_t sequence = 160;
        int32_t market_id = 161;
        for (auto slot_type :
             {atfw::trade_api::EnSearchSlotType::kMain, atfw::trade_api::EnSearchSlotType::kReplicate}) {
          request.mutable_query()->set_trade_market_id(market_id++);
          request.set_slot_id(atfw::trade_api::get_search_random_slot(request.query(), slot_type));
          for (int32_t expected_code : {kDownstreamError, 0, 0}) {
            const auto status =
                RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                    ctx, request,
                    make_invoke_options(rpc::trade_search::packer::get_full_name_of_query(), ++sequence)));
            if (status < 0) {
              RPC_RETURN_CODE(status);
            }
            SSTradeSearchQueryRsp response;
            CASE_EXPECT_TRUE(read_response(test, sequence, response));
            CASE_EXPECT_EQ(expected_code, response.result_code());
            CASE_EXPECT_FALSE(response.query_has_more_data());
            CASE_EXPECT_EQ(expected_code == 0 ? 1 : 0, response.orders_size());
            if (response.orders_size() == 1) {
              CASE_EXPECT_EQ(kPriceTicket, response.orders(0).trade_order_ticket_id());
            }
          }
        }
        RPC_RETURN_CODE(0);
      });
  const auto completion = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(completion.task_exited);
  CASE_EXPECT_EQ(0, completion.result_code);
  CASE_EXPECT_EQ(2U, main_calls);
  CASE_EXPECT_EQ(2U, replica_calls);
  CASE_EXPECT_EQ(0, test.stop());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization, misc-use-anonymous-namespace)
CASE_TEST(trade_search, replica_reuses_prefetch_capped_by_page_limit) {
  using atfw::shared::config::logic_discovery_selector_cfg;
  using atfw::trade::SSTradeSearchQueryReq;
  using atfw::trade::SSTradeSearchQueryRsp;
  constexpr int64_t kMaxCount = 2;
  constexpr int64_t kPrefetchCount = 4;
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
  CASE_EXPECT_TRUE(
      add_node(test, kOrderNode, "tradesvr-order", logic_discovery_selector_cfg::kTradesvrOrderFieldNumber));
  configure_search_runtime(
      test, [](atfw::atapp::app& app, logic_config& logic, logic_config::server_instance_config_ptr& config) {
        load_search_config(app, logic, config);
        auto& settings = static_cast<atfw::trade::config::tradesvr_search_cfg&>(*config);
        settings.set_search_max_count(kMaxCount);
        settings.set_search_prefetch_count(kPrefetchCount);
      });
  auto restore_config = gsl::finally([] { logic_config::me()->set_server_instance_config_loader(nullptr); });

  size_t calls = 0;
  rpc::unit_test::ss_mock_rule_options search_options;
  search_options.match_node_id = kSearchNode;
  auto search_rule = rpc::trade_search::mock::query(
      [&](rpc::context&, const SSTradeSearchQueryReq& request,
          SSTradeSearchQueryRsp& response) -> rpc::result_code_type {
        ++calls;
        const auto count = std::min(request.count(), int64_t{kMaxCount});
        for (int64_t index = 0; index < count; ++index) {
          auto& order = *response.add_orders();
          order.set_trade_order_ticket_id(kPriceTicket + index);
          order.mutable_sales_order()->set_unit_price(85 + index);
        }
        response.set_query_has_more_data(true);
        RPC_RETURN_CODE(0);
      },
      search_options);
  CASE_EXPECT_TRUE(static_cast<bool>(search_rule));

  auto task =
      test.run_task("replica price prefetch", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        SSTradeSearchQueryReq request;
        request.set_area_code(kArea);
        request.set_order_type(atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
        request.set_sort_by(atfw::trade::EN_TRADE_SEARCH_SORT_BY_PRICE);
        request.set_no_next_seed(true);
        request.mutable_query()->set_trade_market_id(kMarket);
        request.mutable_query()->set_max_price(-1);
        request.set_slot_id(
            atfw::trade_api::get_search_random_slot(request.query(), atfw::trade_api::EnSearchSlotType::kReplicate));
        uint64_t sequence = 166;
        for (int64_t count : {int64_t{1}, kMaxCount}) {
          request.set_count(count);
          const auto status =
              RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                  ctx, request, make_invoke_options(rpc::trade_search::packer::get_full_name_of_query(), ++sequence)));
          if (status < 0) {
            RPC_RETURN_CODE(status);
          }
          SSTradeSearchQueryRsp response;
          CASE_EXPECT_TRUE(read_response(test, sequence, response));
          CASE_EXPECT_EQ(0, response.result_code());
          CASE_EXPECT_TRUE(response.query_has_more_data());
          CASE_EXPECT_EQ(count, response.orders_size());
          for (int index = 0; index < response.orders_size(); ++index) {
            CASE_EXPECT_EQ(kPriceTicket + index, response.orders(index).trade_order_ticket_id());
          }
        }
        RPC_RETURN_CODE(0);
      });
  const auto completion = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(completion.task_exited);
  CASE_EXPECT_EQ(0, completion.result_code);
  CASE_EXPECT_EQ(1U, calls);
  CASE_EXPECT_EQ(0, test.stop());
}

namespace {
static void run_price_search_group_case(bool single_node_groups) {
  using atfw::shared::config::logic_discovery_selector_cfg;
  using atfw::trade::DTradeOrderTicketMeta;
  using atfw::trade::EN_TRADE_SEARCH_SORT_BY_PRICE;
  using atfw::trade::SSTradeOrderSearchReq;
  using atfw::trade::SSTradeOrderSearchRsp;
  using atfw::trade::SSTradeSearchQueryReq;
  using atfw::trade::SSTradeSearchQueryRsp;
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }
  CASE_EXPECT_TRUE(add_node(test, kClientNode, "search-action-client", options.type_id));
  CASE_EXPECT_TRUE(
      add_node(test, kOrderNode, "tradesvr-order-1", logic_discovery_selector_cfg::kTradesvrOrderFieldNumber));
  CASE_EXPECT_TRUE(
      add_node(test, kSecondOrderNode, "tradesvr-order-2", logic_discovery_selector_cfg::kTradesvrOrderFieldNumber));
  if (single_node_groups) {
    CASE_EXPECT_TRUE(
        add_node(test, 0x110000A6, "tradesvr-order-3", logic_discovery_selector_cfg::kTradesvrOrderFieldNumber));
  }
  configure_search_runtime(test, single_node_groups ? load_single_node_search_groups : load_search_config);
  auto restore_config = gsl::finally([] { logic_config::me()->set_server_instance_config_loader(nullptr); });

  size_t first_calls = 0;
  size_t second_calls = 0;
  const auto add_sale = [](SSTradeOrderSearchRsp& response, int64_t id, int64_t price) {
    auto& order = *response.add_orders();
    order.set_trade_order_ticket_id(id);
    order.mutable_sales_order()->set_unit_price(price);
  };
  rpc::unit_test::ss_mock_rule_options order_options;
  order_options.match_node_id = kOrderNode;
  auto first = rpc::trade_order::mock::search(
      [&](rpc::context&, const SSTradeOrderSearchReq&, SSTradeOrderSearchRsp& response) -> rpc::result_code_type {
        ++first_calls;
        add_sale(response, 601, 120);
        RPC_RETURN_CODE(0);
      },
      order_options);
  order_options.match_node_id = kSecondOrderNode;
  auto second = rpc::trade_order::mock::search(
      [&](rpc::context&, const SSTradeOrderSearchReq&, SSTradeOrderSearchRsp& response) -> rpc::result_code_type {
        ++second_calls;
        if (!single_node_groups && second_calls == 1) {
          response.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
        } else {
          add_sale(response, 602, 95);
          add_sale(response, 603, 95);
          if (single_node_groups) {
            add_sale(response, 604, 100);
          }
        }
        RPC_RETURN_CODE(0);
      },
      order_options);
  CASE_EXPECT_TRUE(static_cast<bool>(first));
  CASE_EXPECT_TRUE(static_cast<bool>(second));

  auto task =
      test.run_task("price search groups", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        SSTradeSearchQueryReq request;
        request.set_area_code(kArea);
        request.set_order_type(DTradeOrderTicketMeta::kSalesOrder);
        request.set_count(2);
        request.set_sort_by(EN_TRADE_SEARCH_SORT_BY_PRICE);
        request.mutable_query()->set_trade_market_id(175);
        request.mutable_query()->set_max_price(-1);
        request.set_slot_id(
            atfw::trade_api::get_search_random_slot(request.query(), atfw::trade_api::EnSearchSlotType::kMain));
        for (uint64_t sequence : {175U, 176U}) {
          const bool first_query = sequence == 175;
          const bool expect_one_order = single_node_groups ? !first_query : first_query;
          if (single_node_groups && !first_query) {
            request.set_random_seed(3);
            request.set_no_next_seed(true);
          }
          const auto status =
              RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                  ctx, request, make_invoke_options(rpc::trade_search::packer::get_full_name_of_query(), sequence)));
          if (status < 0) {
            RPC_RETURN_CODE(status);
          }
          SSTradeSearchQueryRsp response;
          CASE_EXPECT_TRUE(read_response(test, sequence, response));
          CASE_EXPECT_EQ(
              !single_node_groups && first_query ? PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE : 0,
              response.result_code());
          CASE_EXPECT_EQ(!expect_one_order, response.query_has_more_data());
          CASE_EXPECT_EQ(expect_one_order ? 1 : 2, response.orders_size());
          if (expect_one_order && response.orders_size() == 1) {
            CASE_EXPECT_EQ(601, response.orders(0).trade_order_ticket_id());
          } else if (!expect_one_order && response.orders_size() == 2) {
            CASE_EXPECT_EQ(602, response.orders(0).trade_order_ticket_id());
            CASE_EXPECT_EQ(603, response.orders(1).trade_order_ticket_id());
          }
        }
        if (single_node_groups) {
          request.set_random_seed(std::numeric_limits<uint64_t>::max());
          request.set_no_next_seed(false);
          constexpr uint64_t kWrapSequence = 178;
          CASE_EXPECT_EQ(0,
                         RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                             ctx, request,
                             make_invoke_options(rpc::trade_search::packer::get_full_name_of_query(), kWrapSequence))));
          SSTradeSearchQueryRsp wrapped;
          CASE_EXPECT_TRUE(read_response(test, kWrapSequence, wrapped));
          CASE_EXPECT_EQ(0, wrapped.result_code());
          CASE_EXPECT_TRUE(wrapped.query_has_more_data());
          CASE_EXPECT_EQ(2, wrapped.orders_size());
          if (wrapped.orders_size() == 2) {
            CASE_EXPECT_EQ(602, wrapped.orders(0).trade_order_ticket_id());
            CASE_EXPECT_EQ(603, wrapped.orders(1).trade_order_ticket_id());
          }

          request.set_random_seed(1);
          request.set_no_next_seed(true);
          auto& query = *request.mutable_query();
          query.set_min_price(95);
          query.mutable_bound_exclude()->set_price(90);
          query.mutable_bound_exclude()->set_trade_order_ticket_id(999);
          constexpr uint64_t kCursorSequence = 177;
          CASE_EXPECT_EQ(
              0, RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_query>(
                     ctx, request,
                     make_invoke_options(rpc::trade_search::packer::get_full_name_of_query(), kCursorSequence))));
          SSTradeSearchQueryRsp response;
          CASE_EXPECT_TRUE(read_response(test, kCursorSequence, response));
          CASE_EXPECT_EQ(0, response.result_code());
          CASE_EXPECT_TRUE(response.query_has_more_data());
          CASE_EXPECT_EQ(2, response.orders_size());
          if (response.orders_size() == 2) {
            CASE_EXPECT_EQ(602, response.orders(0).trade_order_ticket_id());
            CASE_EXPECT_EQ(603, response.orders(1).trade_order_ticket_id());
          }
        }
        RPC_RETURN_CODE(0);
      });
  const auto completion = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(completion.task_exited);
  CASE_EXPECT_EQ(0, completion.result_code);
  CASE_EXPECT_EQ(single_node_groups ? 1U : 2U, first_calls);
  CASE_EXPECT_EQ(single_node_groups ? 1U : 2U, second_calls);
  CASE_EXPECT_EQ(0, test.stop());
}
}  // namespace

// NOLINTNEXTLINE(bugprone-throwing-static-initialization, misc-use-anonymous-namespace)
CASE_TEST(trade_search, price_search_merges_queried_groups_and_wraps_seed) { run_price_search_group_case(true); }

// NOLINTNEXTLINE(bugprone-throwing-static-initialization, misc-use-anonymous-namespace)
CASE_TEST(trade_search, price_search_returns_partial_results_and_retries_failed_shard) {
  run_price_search_group_case(false);
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization, misc-use-anonymous-namespace)
CASE_TEST(trade_search, equal_recommendation_group_keys_hash_identically) {
  using group_key = global_search_cache_manager::area_market_order_type_order_key;
  group_key first{kArea, kMarket, atfw::trade::DTradeOrderTicketMeta::kAuctionOrder, 2};
  auto second = first;
  constexpr size_t kPaddingStart = offsetof(group_key, order_ticket_type) + sizeof(first.order_ticket_type);
  constexpr size_t kPaddingEnd = offsetof(group_key, group_id);
  auto* first_bytes = reinterpret_cast<unsigned char*>(&first);
  auto* second_bytes = reinterpret_cast<unsigned char*>(&second);
  std::fill(first_bytes + kPaddingStart, first_bytes + kPaddingEnd, static_cast<unsigned char>(0));
  std::fill(second_bytes + kPaddingStart, second_bytes + kPaddingEnd, static_cast<unsigned char>(0xA5));
  CASE_EXPECT_TRUE(global_search_cache_manager::area_market_order_type_key_equal()(first, second));
  CASE_EXPECT_EQ(global_search_cache_manager::area_market_order_type_key_hash()(first),
                 global_search_cache_manager::area_market_order_type_key_hash()(second));
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization, misc-use-anonymous-namespace)
CASE_TEST(trade_search, missing_order_is_fetched_again_after_cache_expiration) {
  using atfw::shared::config::logic_discovery_selector_cfg;
  using atfw::trade::DTradeOrderTicketMeta;
  using atfw::trade::SSTradeSearchGetOrderReq;
  using atfw::trade::SSTradeSearchGetOrderRsp;
  using clock = atfw::util::time::time_utility;
  constexpr int64_t kVersionZeroTicket = 704;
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
  configure_search_runtime(test);

  auto& trade_config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
  const auto previous_trade_config = trade_config;
  trade_config.mutable_order_ticket_cache_timeout()->set_seconds(10);
  const auto original_offset = clock::get_global_now_offset();
  auto restore_config = gsl::finally([&trade_config, previous_trade_config, original_offset] {
    clock::set_global_now_offset(original_offset);
    trade_config.CopyFrom(previous_trade_config);
    logic_config::me()->set_server_instance_config_loader(nullptr);
  });

  size_t detail_calls = 0;
  bool source_unavailable = false;
  rpc::unit_test::ss_mock_rule_options search_options;
  search_options.match_node_id = kSearchNode;
  auto order_rule = rpc::trade_search::mock::get_order(
      [&](rpc::context& ctx, const SSTradeSearchGetOrderReq& request,
          SSTradeSearchGetOrderRsp& response) -> rpc::result_code_type {
        CASE_EXPECT_EQ(1, request.ticket_key_size());
        if (request.ticket_key_size() != 1) {
          RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM);
        }
        ++detail_calls;
        if (source_unavailable) {
          RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT);
        }
        if (detail_calls == 1) {
          response.add_not_found_ticket_key()->CopyFrom(request.ticket_key(0));
        } else {
          auto& detail = *response.add_order_detail();
          const bool version_zero = request.ticket_key(0).trade_order_ticket_id() == kVersionZeroTicket;
          detail.set_data_version(version_zero ? 0 : 7);
          auto& meta = *detail.mutable_meta();
          meta.set_trade_order_ticket_id(request.ticket_key(0).trade_order_ticket_id());
          meta.set_slot_id(request.ticket_key(0).slot_id());
          meta.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
          auto& product = *meta.mutable_trade_product_key();
          product.set_area_code(kArea);
          product.set_trade_market_id(kMarket);
          product.set_trade_product_id(19);
          meta.mutable_sales_order()->set_unit_price(85);
          meta.mutable_valid_end_timestamp()->set_seconds(
              std::chrono::system_clock::to_time_t(ctx.logical_now() + std::chrono::seconds{version_zero ? 3 : 60}));
        }
        RPC_RETURN_CODE(0);
      },
      search_options);
  CASE_EXPECT_TRUE(static_cast<bool>(order_rule));

  auto task =
      test.run_task("expire missing order", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        SSTradeSearchGetOrderReq request;
        auto& ticket = *request.add_ticket_key();
        ticket.set_area_code(kArea);
        ticket.set_order_type(DTradeOrderTicketMeta::kSalesOrder);
        ticket.set_trade_order_ticket_id(701);
        ticket.set_slot_id(4);
        request.set_slot_id(
            atfw::trade_api::get_search_random_slot(ticket, atfw::trade_api::EnSearchSlotType::kReplicate));
        for (uint64_t sequence : {181U, 182U, 183U, 184U, 185U}) {
          if (sequence == 183) {
            clock::set_global_now_offset(original_offset + std::chrono::seconds{11});
          } else if (sequence == 184) {
            ticket.set_trade_order_ticket_id(kVersionZeroTicket);
            request.set_slot_id(
                atfw::trade_api::get_search_random_slot(ticket, atfw::trade_api::EnSearchSlotType::kReplicate));
          }
          const auto status =
              RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_get_order>(
                  ctx, request,
                  make_invoke_options(rpc::trade_search::packer::get_full_name_of_get_order(), sequence)));
          if (status < 0) {
            RPC_RETURN_CODE(status);
          }
          SSTradeSearchGetOrderRsp response;
          CASE_EXPECT_TRUE(read_response(test, sequence, response));
          CASE_EXPECT_EQ(0, response.result_code());
          const bool found = sequence >= 183;
          CASE_EXPECT_EQ(found ? 0 : 1, response.not_found_ticket_key_size());
          CASE_EXPECT_EQ(found ? 1 : 0, response.order_detail_size());
          if (response.order_detail_size() == 1) {
            CASE_EXPECT_EQ(ticket.trade_order_ticket_id(), response.order_detail(0).meta().trade_order_ticket_id());
            CASE_EXPECT_EQ(85, response.order_detail(0).meta().sales_order().unit_price());
            CASE_EXPECT_EQ(ticket.trade_order_ticket_id() == kVersionZeroTicket ? 0 : 7,
                           response.order_detail(0).data_version());
          }
        }
        CASE_EXPECT_EQ(3U, detail_calls);

        // 订单先到期。回源失败时缓存仍可随错误返回，直到统一的 10 秒缓存期限。
        source_unavailable = true;
        const auto cached_at = clock::get_global_now_offset();
        for (int elapsed : {5, 11}) {
          clock::set_global_now_offset(cached_at + std::chrono::seconds{elapsed});
          SSTradeSearchGetOrderRsp response;
          CASE_EXPECT_EQ(0,
                         RPC_AWAIT_CODE_RESULT(global_search_cache_manager::me()->get_orders(ctx, request, response)));
          CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT, response.result_code());
          CASE_EXPECT_TRUE(response.not_found_ticket_key().empty());
          CASE_EXPECT_EQ(elapsed < 10 ? 1 : 0, response.order_detail_size());
          if (response.order_detail_size() == 1) {
            CASE_EXPECT_EQ(kVersionZeroTicket, response.order_detail(0).meta().trade_order_ticket_id());
            CASE_EXPECT_EQ(85, response.order_detail(0).meta().sales_order().unit_price());
          }
        }
        RPC_RETURN_CODE(0);
      });
  const auto completion = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(completion.task_exited);
  CASE_EXPECT_EQ(0, completion.result_code);
  CASE_EXPECT_EQ(5U, detail_calls);
  CASE_EXPECT_EQ(0, test.stop());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization, misc-use-anonymous-namespace)
CASE_TEST(trade_search, get_order_propagates_rpc_failure_and_keeps_ticket_types_separate) {
  using atfw::shared::config::logic_discovery_selector_cfg;
  using atfw::trade::DTradeOrderTicketMeta;
  using atfw::trade::SSTradeOrderGetOrderReq;
  using atfw::trade::SSTradeOrderGetOrderRsp;
  using atfw::trade::SSTradeSearchGetOrderReq;
  using atfw::trade::SSTradeSearchGetOrderRsp;
  constexpr int64_t kTicketId = 702;
  constexpr int32_t kOrderSlot = 4;
  constexpr int32_t kTimeout = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
  constexpr int32_t kInvalidBody = PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
  constexpr int32_t kNotFound = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_NOT_FOUND;
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }
  CASE_EXPECT_TRUE(add_node(test, kClientNode, "search-action-client", options.type_id));
  CASE_EXPECT_TRUE(
      add_node(test, kOrderNode, "tradesvr-order", logic_discovery_selector_cfg::kTradesvrOrderFieldNumber));
  configure_search_runtime(test, load_search_batch_limits);
  auto restore_config = gsl::finally([] { logic_config::me()->set_server_instance_config_loader(nullptr); });

  auto order_rpc = rpc::trade_order::packer::get_full_name_of_get_order();
  atfw::testing::ss_rule_options once;
  once.times = 1;
  auto error_rule = test.ss().mock_error(order_rpc, kTimeout, once);
  once.malformed_body = true;
  auto malformed_rule = test.ss().mock_untyped(
      order_rpc, [](rpc::context&, const atfw::SSMsg&, atfw::SSMsg&) -> rpc::result_code_type { RPC_RETURN_CODE(0); },
      once);
  // Order can send partial details in an error reply. The typed mock only serializes replies on success.
  auto order_rule = test.ss().mock_untyped(
      order_rpc, [](rpc::context& ctx, const atfw::SSMsg& message, atfw::SSMsg& reply) -> rpc::result_code_type {
        SSTradeOrderGetOrderReq request;
        SSTradeOrderGetOrderRsp response;
        if (!rpc::trade_order::packer::unpack_get_order(message.body_bin(), request)) {
          RPC_RETURN_CODE(kInvalidBody);
        }
        for (const auto& key : request.ticket_key()) {
          if (key.order_type() != DTradeOrderTicketMeta::kSalesOrder) {
            response.add_not_found_ticket_key()->CopyFrom(key);
            response.set_result_code(kNotFound);
            continue;
          }
          auto& detail = *response.add_order_detail();
          auto& meta = *detail.mutable_meta();
          meta.set_trade_order_ticket_id(key.trade_order_ticket_id());
          meta.set_slot_id(key.slot_id());
          meta.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
          auto& product = *meta.mutable_trade_product_key();
          product.set_area_code(key.area_code());
          product.set_trade_market_id(kMarket);
          product.set_trade_product_id(19);
          meta.mutable_sales_order()->set_unit_price(85);
          meta.mutable_valid_end_timestamp()->set_seconds(
              std::chrono::system_clock::to_time_t(ctx.logical_now() + std::chrono::minutes{1}));
        }
        if (!rpc::trade_order::packer::pack_get_order(*reply.mutable_body_bin(), response)) {
          RPC_RETURN_CODE(kInvalidBody);
        }
        RPC_RETURN_CODE(response.result_code());
      });
  CASE_EXPECT_TRUE(error_rule && malformed_rule && order_rule);

  auto task =
      test.run_task("order detail lookup", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        SSTradeSearchGetOrderReq request;
        auto& ticket = *request.add_ticket_key();
        ticket.set_area_code(kArea);
        ticket.set_slot_id(kOrderSlot);
        ticket.set_order_type(DTradeOrderTicketMeta::kSalesOrder);
        ticket.set_trade_order_ticket_id(kTicketId);
        request.set_slot_id(atfw::trade_api::get_search_random_slot(ticket, atfw::trade_api::EnSearchSlotType::kMain));
        uint64_t sequence = 190;
        for (int32_t expected : {kTimeout, kInvalidBody, kNotFound, 0}) {
          if (expected == kNotFound) {
            auto& wrong_type = *request.add_ticket_key();
            wrong_type.CopyFrom(ticket);
            wrong_type.set_order_type(DTradeOrderTicketMeta::kPurchaseOrder);
          } else if (expected == 0) {
            request.mutable_ticket_key()->RemoveLast();
          }
          const auto status =
              RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_get_order>(
                  ctx, request,
                  make_invoke_options(rpc::trade_search::packer::get_full_name_of_get_order(), ++sequence)));
          if (status < 0) {
            RPC_RETURN_CODE(status);
          }
          SSTradeSearchGetOrderRsp response;
          CASE_EXPECT_TRUE(read_response(test, sequence, response));
          CASE_EXPECT_EQ(expected, response.result_code());
          CASE_EXPECT_EQ(expected == kNotFound ? 1 : 0, response.not_found_ticket_key_size());
          if (response.not_found_ticket_key_size() == 1) {
            CASE_EXPECT_EQ(DTradeOrderTicketMeta::kPurchaseOrder, response.not_found_ticket_key(0).order_type());
          }
          CASE_EXPECT_EQ(expected == kNotFound || expected == 0 ? 1 : 0, response.order_detail_size());
          if (response.order_detail_size() == 1) {
            CASE_EXPECT_EQ(kTicketId, response.order_detail(0).meta().trade_order_ticket_id());
            CASE_EXPECT_EQ(85, response.order_detail(0).meta().sales_order().unit_price());
            CASE_EXPECT_EQ(0, response.order_detail(0).data_version());
          }
        }

        auto& extra = *request.add_ticket_key();
        extra.CopyFrom(ticket);
        extra.set_trade_order_ticket_id(kTicketId + 1);
        request.add_ticket_key()->CopyFrom(extra);
        const auto status =
            RPC_AWAIT_CODE_RESULT(atfw::testing::invoke_ss_action<handle::trade_search::task_action_get_order>(
                ctx, request,
                make_invoke_options(rpc::trade_search::packer::get_full_name_of_get_order(), ++sequence)));
        if (status < 0) {
          RPC_RETURN_CODE(status);
        }
        SSTradeSearchGetOrderRsp rejected;
        CASE_EXPECT_TRUE(read_response(test, sequence, rejected));
        CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM, rejected.result_code());
        CASE_EXPECT_TRUE(rejected.order_detail().empty());
        CASE_EXPECT_TRUE(rejected.not_found_ticket_key().empty());
        RPC_RETURN_CODE(0);
      });
  const auto completion = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(completion.task_exited);
  CASE_EXPECT_EQ(0, completion.result_code);
  CASE_EXPECT_EQ(3U, test.ss().calls(order_rpc));

  // The cached version must survive out-of-order replies and expire on the original deadline.
  CASE_EXPECT_TRUE(
      add_node(test, kSearchNode, "tradesvr-search", logic_discovery_selector_cfg::kTradesvrSearchFieldNumber));
  CASE_EXPECT_EQ(0, logic_server_last_common_module()->reload());
  auto* timeout = logic_config::me()->mutable_logic_cfg()->mutable_trade()->mutable_order_ticket_cache_timeout();
  const auto previous = *timeout;
  test.ss().expect(rpc::trade_search::packer::get_full_name_of_get_order()).to_node(kSearchNode).times(2);
  timeout->set_seconds(10);
  for (uint32_t delay : {0U, 4U}) {
    rpc::unit_test::ss_mock_rule_options replica;
    replica.match_node_id = kSearchNode;
    replica.delay_generations = delay;
    auto newer = rpc::trade_search::mock::get_order(
        [](rpc::context& ctx, const SSTradeSearchGetOrderReq& request,
           SSTradeSearchGetOrderRsp& response) -> rpc::result_code_type {
          auto* detail = response.add_order_detail();
          detail->set_data_version(1);
          auto* meta = detail->mutable_meta();
          meta->set_trade_order_ticket_id(request.ticket_key(0).trade_order_ticket_id());
          meta->set_slot_id(request.ticket_key(0).slot_id());
          meta->set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
          meta->mutable_trade_product_key()->set_area_code(kArea);
          meta->mutable_trade_product_key()->set_trade_market_id(kMarket);
          meta->mutable_trade_product_key()->set_trade_product_id(19);
          meta->mutable_sales_order()->set_unit_price(95);
          protobuf_from_system_clock(*meta->mutable_valid_end_timestamp(), ctx.logical_now() + std::chrono::minutes{1});
          RPC_RETURN_CODE(0);
        },
        replica);
    SSTradeSearchGetOrderReq request;
    auto* key = request.add_ticket_key();
    key->set_area_code(kArea);
    key->set_slot_id(kOrderSlot);
    key->set_order_type(DTradeOrderTicketMeta::kSalesOrder);
    key->set_trade_order_ticket_id(kTicketId + 10 + delay);
    auto start = [&](atfw::trade_api::EnSearchSlotType slot, SSTradeSearchGetOrderRsp& response) {
      request.set_slot_id(atfw::trade_api::get_search_random_slot(*key, slot));
      return test.run_task("overlapping_order_read", std::chrono::seconds{3}, [request, &response](rpc::context& ctx) {
        return global_search_cache_manager::me()->get_orders(ctx, request, response);
      });
    };
    SSTradeSearchGetOrderRsp from_replica, from_primary, cached;
    const auto first = start(atfw::trade_api::EnSearchSlotType::kReplicate, from_replica);
    const auto second = start(atfw::trade_api::EnSearchSlotType::kMain, from_primary);
    for (const auto* read : {&first, &second}) {
      const auto done = test.wait(*read, std::chrono::seconds{5});
      CASE_EXPECT_TRUE(done.task_exited);
      CASE_EXPECT_EQ(0, done.result_code);
    }
    const auto verify = start(atfw::trade_api::EnSearchSlotType::kMain, cached);
    const auto done = test.wait(verify, std::chrono::seconds{5});
    CASE_EXPECT_TRUE(done.task_exited);
    CASE_EXPECT_EQ(0, done.result_code);
    CASE_EXPECT_EQ(1, from_primary.order_detail_size());
    CASE_EXPECT_EQ(1, cached.order_detail_size());
    CASE_EXPECT_TRUE(cached.not_found_ticket_key().empty());
    if (cached.order_detail_size() == 1) {
      CASE_EXPECT_EQ(1, cached.order_detail(0).data_version());
      CASE_EXPECT_EQ(95, cached.order_detail(0).meta().sales_order().unit_price());
    }
    using clock = atfw::util::time::time_utility;
    const auto offset = clock::get_global_now_offset();
    auto restore_clock = gsl::finally([offset] { clock::set_global_now_offset(offset); });
    clock::set_global_now_offset(offset + std::chrono::seconds{11});
    SSTradeSearchGetOrderRsp refreshed;
    const auto expired = start(atfw::trade_api::EnSearchSlotType::kMain, refreshed);
    const auto complete = test.wait(expired, std::chrono::seconds{5});
    CASE_EXPECT_TRUE(complete.task_exited);
    CASE_EXPECT_EQ(0, complete.result_code);
    CASE_EXPECT_EQ(1, refreshed.order_detail_size());
    if (refreshed.order_detail_size() == 1) {
      CASE_EXPECT_EQ(0, refreshed.order_detail(0).data_version());
      CASE_EXPECT_EQ(85, refreshed.order_detail(0).meta().sales_order().unit_price());
    }
  }
  CASE_EXPECT_EQ(7U, test.ss().calls(order_rpc));
  *timeout = previous;
  CASE_EXPECT_EQ(0, test.stop());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization, misc-use-anonymous-namespace)
CASE_TEST(trade_search, product_basics_cache_separates_order_types_and_retries_missing_products) {
  using atfw::shared::config::logic_discovery_selector_cfg;
  using atfw::trade::DTradeOrderTicketMeta;
  using atfw::trade::SSTradeBatchGetBasicIndexReq;
  using atfw::trade::SSTradeBatchGetBasicIndexRsp;
  using atfw::trade::SSTradeSearchBatchGetSalesBasicIndexReq;
  using atfw::trade::SSTradeSearchBatchGetSalesBasicIndexRsp;
  constexpr int32_t kOmittedProduct = 32;
  constexpr int32_t kAvailableProduct = 33;
  constexpr int32_t kDelayedProduct = 36;
  constexpr int32_t kTimeout = PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT;
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }
  CASE_EXPECT_TRUE(add_node(test, kClientNode, "search-action-client", options.type_id));
  CASE_EXPECT_TRUE(
      add_node(test, kIndexNode, "tradesvr-index", logic_discovery_selector_cfg::kTradesvrIndexFieldNumber));
  configure_search_runtime(test, load_search_batch_limits);
  auto& trade_config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
  const auto previous_trade_config = trade_config;
  trade_config.set_index_group_count(1);
  trade_config.set_index_group_main_slot_count(atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE - 1);
  auto restore_config = gsl::finally([&trade_config, previous_trade_config] {
    trade_config.CopyFrom(previous_trade_config);
    logic_config::me()->set_server_instance_config_loader(nullptr);
  });

  size_t index_calls = 0;
  size_t missing_product_queries = 0;
  size_t delayed_product_queries = 0;
  rpc::unit_test::ss_mock_rule_options index_options;
  index_options.match_node_id = kIndexNode;
  auto index_rule = rpc::trade_index::mock::batch_fetch_product_distribution(
      [&](rpc::context&, const SSTradeBatchGetBasicIndexReq& request,
          SSTradeBatchGetBasicIndexRsp& response) -> rpc::result_code_type {
        ++index_calls;
        response.set_order_type(request.order_type());
        response.set_slot_id(request.slot_id());
        for (const auto& key : request.trade_product_key()) {
          if (key.trade_product_id() == kDelayedProduct && ++delayed_product_queries == 1) {
            CASE_EXPECT_EQ(1, request.trade_product_key_size());
            RPC_RETURN_CODE(kTimeout);
          }
          if (key.trade_product_id() == kOmittedProduct && ++missing_product_queries == 1) {
            CASE_EXPECT_EQ(2, request.trade_product_key_size());
            continue;
          }
          auto& info = *response.add_info();
          *info.mutable_trade_product_key() = key;
          info.set_lowest_price(request.order_type() == DTradeOrderTicketMeta::kSalesOrder ? 300 : 190);
          info.set_standard_price(214);
        }
        RPC_RETURN_CODE(0);
      },
      index_options);
  CASE_EXPECT_TRUE(static_cast<bool>(index_rule));

  auto task = test.run_task(
      "product cache order types", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
        SSTradeSearchBatchGetSalesBasicIndexReq request;
        auto& product = *request.add_trade_product_key();
        product.set_area_code(kArea);
        product.set_trade_market_id(kMarket);
        product.set_trade_product_id(31);
        uint64_t sequence = 170;
        const std::pair<int32_t, int64_t> queries[] = {
            {0, 300},
            {DTradeOrderTicketMeta::kPurchaseOrder, 190},
            {DTradeOrderTicketMeta::kSalesOrder, 300},
        };
        for (const auto& query : queries) {
          request.set_order_type(query.first);
          const auto status = RPC_AWAIT_CODE_RESULT(
              atfw::testing::invoke_ss_action<handle::trade_search::task_action_batch_get_sales_basic>(
                  ctx, request,
                  make_invoke_options(rpc::trade_search::packer::get_full_name_of_batch_get_sales_basic(),
                                      ++sequence)));
          if (status < 0) {
            RPC_RETURN_CODE(status);
          }
          SSTradeSearchBatchGetSalesBasicIndexRsp response;
          CASE_EXPECT_TRUE(read_response(test, sequence, response));
          CASE_EXPECT_EQ(0, response.result_code());
          CASE_EXPECT_EQ(query.first, response.order_type());
          CASE_EXPECT_EQ(1, response.sales_product_basic_info_size());
          if (response.sales_product_basic_info_size() == 1) {
            CASE_EXPECT_EQ(query.second, response.sales_product_basic_info(0).lowest_price());
          }
        }
        product.set_trade_product_id(kOmittedProduct);
        auto& companion = *request.add_trade_product_key();
        companion.CopyFrom(product);
        companion.set_trade_product_id(kAvailableProduct);
        for (int expected_products : {1, 2, 2}) {
          const auto status = RPC_AWAIT_CODE_RESULT(
              atfw::testing::invoke_ss_action<handle::trade_search::task_action_batch_get_sales_basic>(
                  ctx, request,
                  make_invoke_options(rpc::trade_search::packer::get_full_name_of_batch_get_sales_basic(),
                                      ++sequence)));
          if (status < 0) {
            RPC_RETURN_CODE(status);
          }
          SSTradeSearchBatchGetSalesBasicIndexRsp response;
          CASE_EXPECT_TRUE(read_response(test, sequence, response));
          CASE_EXPECT_EQ(0, response.result_code());
          CASE_EXPECT_TRUE(response.not_found_product_key().empty());
          CASE_EXPECT_EQ(expected_products, response.sales_product_basic_info_size());
          bool found_available = false;
          bool found_omitted = false;
          for (const auto& info : response.sales_product_basic_info()) {
            found_available = found_available || info.trade_product_key().trade_product_id() == kAvailableProduct;
            found_omitted = found_omitted || info.trade_product_key().trade_product_id() == kOmittedProduct;
          }
          CASE_EXPECT_TRUE(found_available);
          CASE_EXPECT_EQ(expected_products == 2, found_omitted);
        }
        for (int32_t product_id : {kAvailableProduct + 1, kAvailableProduct + 2}) {
          auto& extra = *request.add_trade_product_key();
          extra.CopyFrom(product);
          extra.set_trade_product_id(product_id);
          const auto status = RPC_AWAIT_CODE_RESULT(
              atfw::testing::invoke_ss_action<handle::trade_search::task_action_batch_get_sales_basic>(
                  ctx, request,
                  make_invoke_options(rpc::trade_search::packer::get_full_name_of_batch_get_sales_basic(),
                                      ++sequence)));
          if (status < 0) {
            RPC_RETURN_CODE(status);
          }
          SSTradeSearchBatchGetSalesBasicIndexRsp response;
          CASE_EXPECT_TRUE(read_response(test, sequence, response));
          const bool at_limit = product_id == kAvailableProduct + 1;
          CASE_EXPECT_EQ(at_limit ? 0 : PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM, response.result_code());
          CASE_EXPECT_EQ(at_limit ? 3 : 0, response.sales_product_basic_info_size());
          CASE_EXPECT_TRUE(response.not_found_product_key().empty());
        }

        request.mutable_trade_product_key()->RemoveLast();
        request.mutable_trade_product_key(2)->set_trade_product_id(kDelayedProduct);
        for (int32_t expected : {kTimeout, 0, 0}) {
          const auto status = RPC_AWAIT_CODE_RESULT(
              atfw::testing::invoke_ss_action<handle::trade_search::task_action_batch_get_sales_basic>(
                  ctx, request,
                  make_invoke_options(rpc::trade_search::packer::get_full_name_of_batch_get_sales_basic(),
                                      ++sequence)));
          if (status < 0) {
            RPC_RETURN_CODE(status);
          }
          SSTradeSearchBatchGetSalesBasicIndexRsp response;
          CASE_EXPECT_TRUE(read_response(test, sequence, response));
          CASE_EXPECT_EQ(expected, response.result_code());
          CASE_EXPECT_TRUE(response.not_found_product_key().empty());
          std::unordered_set<int32_t> returned_ids;
          for (const auto& info : response.sales_product_basic_info()) {
            returned_ids.insert(info.trade_product_key().trade_product_id());
          }
          CASE_EXPECT_EQ(expected == 0 ? 3 : 2, response.sales_product_basic_info_size());
          CASE_EXPECT_EQ(1U, returned_ids.count(kOmittedProduct));
          CASE_EXPECT_EQ(1U, returned_ids.count(kAvailableProduct));
          CASE_EXPECT_EQ(expected == 0 ? 1U : 0U, returned_ids.count(kDelayedProduct));
        }
        RPC_RETURN_CODE(0);
      });
  const auto completion = test.wait(task, std::chrono::seconds{6});
  CASE_EXPECT_TRUE(completion.task_exited);
  CASE_EXPECT_EQ(0, completion.result_code);
  CASE_EXPECT_EQ(7U, index_calls);
  CASE_EXPECT_EQ(2U, missing_product_queries);
  CASE_EXPECT_EQ(2U, delayed_product_queries);
  CASE_EXPECT_EQ(0, test.stop());
}
