// Copyright 2026 atframework

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/pbdesc/com.const.pb.h>
#include <protocol/pbdesc/com.protocol.trade.pb.h>
#include <protocol/pbdesc/svr.global.table.pb.h>
#include <protocol/pbdesc/svr.local.table.pb.h>
#include <protocol/pbdesc/trade_order_service.pb.h>
#include <protocol/pbdesc/trade_search_service.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <atframe/atapp.h>
#include <atframework/testing/mock_cs.h>
#include <atframework/testing/mock_db.h>
#include <atframework/testing/mock_discovery.h>
#include <atframework/testing/mock_ss.h>
#include <atframework/testing/runtime.h>
#include <config/excel/item_type_config.h>
#include <config/extern_service_types.h>
#include <config/logic_config.h>
#include <logic/logic_server_setup.h>
#include <router/router_user_manager.h>
#include <rpc/db/local_db_interface.atfw.gen.h>
#include <rpc/db/uuid.h>
#include <rpc/internal/rpc_template_cs_message.h>
#include <rpc/lobbysvrclientservice/lobbysvrclientservice.atfw.gen.h>
#include <rpc/trade_order/tradeorderservice.atfw.gen.h>
#include <rpc/trade_search/tradesearchservice.atfw.gen.h>
#include <trade/sharding.h>
#include <trade/trade_algorithm.h>

#include <chrono>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "app/handle_cs_rpc_lobbysvrclientservice.atfw.gen.h"
#include "data/session.h"
#include "data/user.h"
#include "frame/test_macros.h"
#include "lobbysvr_test_runtime_helper.h"  // NOLINT: build/include_subdir
#include "logic/item/user_item_container_manager.h"
#include "logic/item/user_item_manager.h"
#include "logic/session_manager.h"
#include "logic/trade/user_trade_manager.h"

namespace {
namespace client_rpc = rpc::lobbysvrclientservice::packer;
namespace trade = atfw::trade;

constexpr int32_t kMarketId = 3;
constexpr int32_t kProductId = 3010000;
constexpr int32_t kItemTypeId = 301000;
constexpr int64_t kTicketId = 7091;
constexpr int32_t kCurrency = 1001;

// 示例资源没有 UE 格子数据。只替换位置配置查询，注册、路由和扣减均使用大厅的实际容器。
class auction_inventory : public user_item_finite_container {
 public:
  explicit auction_inventory(user* owner) : user_item_finite_container(owner) {
    config_.set_row_size(1);
    config_.set_column_size(1);
    config_.set_accumulation_limit(5);
  }

 protected:
  const PROJECT_NAMESPACE_ID::DItemPositionCfg* get_item_position_cfg(
      const ::excel::excel_config_type_traits::shared_ptr<::excel::config_group_t>&,
      const PROJECT_NAMESPACE_ID::DItemBasic& basic) const override {
    return basic.type_id() == kItemTypeId ? &config_ : nullptr;
  }

 private:
  PROJECT_NAMESPACE_ID::DItemPositionCfg config_;
};

template <class Request>
atfw::CSMsg request_auction(atfw::testing::runtime& test, const atfw::testing::mock_client& client,
                            gsl::string_view name, const Request& request) {
  atfw::CSMsg envelope;
  rpc::internal::setup_cs_rpc_request_header(*envelope.mutable_head(), "1.0.0.0", "auction-test",
                                             "atframework.shared.LobbysvrClientService", name,
                                             Request::descriptor()->full_name());
  envelope.mutable_head()->set_timestamp(atfw::util::time::time_utility::get_now());
  CASE_EXPECT_TRUE(request.SerializeToString(envelope.mutable_body_bin()));
  auto index = test.cs().call_count();
  CASE_EXPECT_EQ(0, client.post(envelope));
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
  do {
    for (; index < test.cs().call_count(); ++index) {
      const auto* record = test.cs().call_at(index);
      if (record == nullptr || record->session_id != client.session_id() ||
          record->op != atfw::testing::cs_downstream_record::op_type::post) {
        continue;
      }
      atfw::CSMsg response;
      if (response.ParseFromString(record->message.body().post().content()) && response.head().has_rpc_response() &&
          response.head().rpc_response().rpc_name() == name) {
        return response;
      }
    }
    test.pump_once();
  } while (std::chrono::steady_clock::now() < deadline);
  CASE_MSG_INFO() << "Missing auction response for " << name << '\n';
  CASE_EXPECT_TRUE(false);
  return {};
}

void check_auction_requests(atfw::testing::runtime& test, const atfw::testing::mock_client& client) {
  trade::DTradeMarketProductKey key;
  key.set_trade_market_id(kMarketId);
  key.set_trade_product_id(kProductId);
  trade::DTradeOrderTicketLabel label;
  std::unordered_map<int32_t, std::vector<int64_t>> custom_index;
  CASE_EXPECT_TRUE(atfw::trade_api::initialize_product_label_and_custom_index(key, label, custom_index));
  const auto* item_type = ItemAlgorithmTypeOption::GetItemType(kItemTypeId);
  CASE_EXPECT_TRUE(item_type != nullptr);
  if (!item_type) return;
  CASE_EXPECT_EQ(item_type->item_type, label.major_index_type());
  CASE_EXPECT_GT(label.major_index_type(), 0);
  CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ITEM_MINOR_TYPE_NONE, label.minor_index_type());
  CASE_EXPECT_EQ(20, label.rarity());
  CASE_EXPECT_EQ(1, label.recommend_score());

  trade::DTradeOrderTicketDetail detail;
  detail.add_custom_index_type()->set_type_id(42);
  CASE_EXPECT_TRUE(atfw::trade_api::initialize_product_label_and_custom_index(key, detail));
  CASE_EXPECT_EQ(label.SerializeAsString(), detail.label().SerializeAsString());
  CASE_EXPECT_EQ(custom_index.size(), static_cast<size_t>(detail.custom_index_type_size()));

  trade::CSTradeAuctionIndexReq search;
  auto query = rpc::trade_search::mock::query(
      [&label, &search](rpc::context&, const trade::SSTradeSearchQueryReq& request,
                        trade::SSTradeSearchQueryRsp& response) -> rpc::result_code_type {
        CASE_EXPECT_EQ(trade::DTradeOrderTicketMeta::kAuctionOrder, request.order_type());
        CASE_EXPECT_EQ(kMarketId, request.query().trade_market_id());
        CASE_EXPECT_EQ(search.search_rule().major_index_type(), request.query().major_index_type());
        CASE_EXPECT_EQ(label.minor_index_type(), request.query().minor_index_type());
        CASE_EXPECT_EQ(label.rarity(), request.query().min_rarity());
        CASE_EXPECT_EQ(label.rarity(), request.query().max_rarity());
        CASE_EXPECT_EQ(-1, request.query().max_price());
        CASE_EXPECT_GT(request.count(), 0);
        CASE_EXPECT_TRUE(atfw::trade_api::product_label_view_key{request.query()}.match(label));
        response.add_orders()->set_trade_order_ticket_id(kTicketId);
        response.set_query_has_more_data(true);
        RPC_RETURN_CODE(0);
      });
  CASE_EXPECT_TRUE(!!query);
  search.mutable_search_rule()->set_trade_market_id(kMarketId);
  search.mutable_search_rule()->set_min_rarity(label.rarity());
  search.mutable_search_rule()->set_max_rarity(label.rarity());
  search.mutable_search_rule()->set_max_price(-1);
  for (int32_t category : {0, label.major_index_type()}) {
    search.mutable_search_rule()->set_major_index_type(category);
    auto response = request_auction(test, client, client_rpc::get_full_name_of_trade_auction_index(), search);
    CASE_EXPECT_EQ(0, response.head().error_code());
    trade::SCTradeAuctionIndexRsp result;
    CASE_EXPECT_TRUE(result.ParseFromString(response.body_bin()));
    CASE_EXPECT_TRUE(result.next_page());
    CASE_EXPECT_EQ(1, result.order_ticket_size());
    if (result.order_ticket_size() == 1) {
      CASE_EXPECT_EQ(kTicketId, result.order_ticket(0).trade_order_ticket_id());
    }
  }
  search.mutable_search_rule()->set_major_index_type(-1);
  auto invalid = request_auction(test, client, client_rpc::get_full_name_of_trade_auction_index(), search);
  CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM, invalid.head().error_code());
  CASE_EXPECT_EQ(2U, test.ss().calls(rpc::trade_search::packer::get_full_name_of_query()));

  auto recommend = rpc::trade_search::mock::get_recommend_order_ticket(
      [](rpc::context&, const trade::SSTradeSearchGetRecommendOrderTicketReq& request,
         trade::SSTradeSearchGetRecommendOrderTicketRsp& response) -> rpc::result_code_type {
        CASE_EXPECT_EQ(kMarketId, request.query().trade_market_id());
        CASE_EXPECT_EQ(trade::DTradeOrderTicketMeta::kAuctionOrder, request.query().order_ticket_type());
        CASE_EXPECT_EQ(1, request.query().batch_recommend_score_rule_size());
        if (request.query().batch_recommend_score_rule_size() == 1) {
          const auto& rule = request.query().batch_recommend_score_rule(0);
          CASE_EXPECT_EQ(1, rule.rule().count());
          CASE_EXPECT_EQ(0, rule.rule().filter_rule().major_index_type());
          CASE_EXPECT_EQ(20, rule.rule().filter_rule().min_rarity());
          CASE_EXPECT_EQ(20, rule.rule().filter_rule().max_rarity());
          CASE_EXPECT_EQ(-1, rule.rule().filter_rule().max_price());
          auto* group = response.mutable_result()->add_batch_recommend_score_result();
          group->set_sequence(rule.sequence());
          group->mutable_result()->add_order_ticket()->set_trade_order_ticket_id(kTicketId);
        }
        RPC_RETURN_CODE(0);
      });
  CASE_EXPECT_TRUE(!!recommend);
  trade::CSTradeAuctionRecommendOrderTicketReq recommendation;
  recommendation.set_trade_market_id(kMarketId);
  auto* group = recommendation.add_batch_recommend_score_rule();
  group->set_sequence(7);
  group->mutable_rule()->set_count(1);
  auto* filter = group->mutable_rule()->mutable_filter_rule();
  filter->set_min_rarity(label.rarity());
  filter->set_max_rarity(label.rarity());
  filter->set_max_price(-1);
  auto response = request_auction(test, client, client_rpc::get_full_name_of_trade_auction_recommend_order_ticket(),
                                  recommendation);
  CASE_EXPECT_EQ(0, response.head().error_code());
  trade::SCTradeAuctionRecommendOrderTicketRsp result;
  CASE_EXPECT_TRUE(result.ParseFromString(response.body_bin()));
  CASE_EXPECT_EQ(1, result.result().batch_recommend_score_result_size());
  if (result.result().batch_recommend_score_result_size() == 1) {
    const auto& batch = result.result().batch_recommend_score_result(0);
    CASE_EXPECT_EQ(7U, batch.sequence());
    CASE_EXPECT_EQ(1, batch.result().order_ticket_size());
    if (batch.result().order_ticket_size() == 1) {
      CASE_EXPECT_EQ(kTicketId, batch.result().order_ticket(0).trade_order_ticket_id());
    }
  }

  // 通过登录会话到达各自业务校验，不应被协议禁用或限频拦截。
  trade::CSTradeAuctionOrderPublishReq publish;
  *publish.mutable_trade_product_key() = key;
  response = request_auction(test, client, client_rpc::get_full_name_of_trade_auction_order_publish(), publish);
  CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM, response.head().error_code());
  trade::CSTradeBidOrderPublishReq bid;
  bid.mutable_auction_ticket_key()->mutable_trade_product_key()->set_trade_market_id(kMarketId);
  response = request_auction(test, client, client_rpc::get_full_name_of_trade_bid_order_publish(), bid);
  CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PRODUCT_NOT_FOUND_IN_TABLE, response.head().error_code());
  *bid.mutable_auction_ticket_key()->mutable_trade_product_key() = key;
  bid.mutable_auction_ticket_key()->set_trade_order_ticket_id(kTicketId);
  bid.mutable_auction_ticket_key()->set_slot_id(atfw::trade_api::get_auction_slot_id(key, 0));
  bid.set_price(50);
  response = request_auction(test, client, client_rpc::get_full_name_of_trade_bid_order_publish(), bid);
  CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_ITEM_NOT_ENOUGH, response.head().error_code());
}

rpc::result_code_type bind_auction_user(rpc::context& ctx, user& player) {
  auto owner = player.shared_from_this();
  router_user_manager::me()->set_create_object_fn([owner](uint64_t, uint32_t, const std::string&) { return owner; });
  rpc::shared_message<PROJECT_NAMESPACE_ID::table_login_lock> lock{ctx};
  lock->set_user_id(player.get_user_id());
  lock->set_login_zone_id(player.get_zone_id());
  uint64_t version = 0;
  auto result = RPC_AWAIT_CODE_RESULT(rpc::db::login_lock::insert(ctx, lock, &version));
  if (result < 0) {
    RPC_RETURN_CODE(result);
  }
  router_user_private_type parameter{&lock, version, player.get_open_id()};
  router_user_manager::ptr_t cache;
  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(router_user_manager::me()->mutable_object(
      ctx, cache,
      router_object_base::key_t{PROJECT_NAMESPACE_ID::EN_ROT_USER, player.get_zone_id(), player.get_user_id()},
      &parameter)));
}

void deliver_auction_snapshot(atfw::testing::runtime& test, user& player, const trade::DTradeOrderTicketMeta& order,
                              const PROJECT_NAMESPACE_ID::DItemBasic& item, int64_t confirmation_id) {
  trade::user_trade_order_update update;
  auto& detail = *update.mutable_snapshot();
  auto& meta = *detail.mutable_meta();
  meta = order;
  meta.set_event_id(order.event_id() + 1);
  update.mutable_ticket_key()->set_trade_order_ticket_id(meta.trade_order_ticket_id());
  update.mutable_ticket_key()->set_order_type(meta.type_case());
  update.mutable_ticket_key()->set_slot_id(meta.slot_id());
  *detail.mutable_item_data()->mutable_item_basic() = item;
  if (confirmation_id == 0) {
    meta.set_ticket_state(trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL);
  } else {
    meta.set_ticket_state(trade::EN_TRADE_ORDER_TICKET_STATE_CONFIRMATION);
    meta.mutable_auction_order()->mutable_auction_order_meta()->set_current_price(50);
    auto& confirmation = (*detail.mutable_confirmation())[confirmation_id];
    confirmation.set_confirmation_key(confirmation_id);
    confirmation.set_confirmation_type(trade::EN_TRADE_CONFIRMATION_TYPE_MATCHMAKING);
    confirmation.set_virtual_trade_count(1);
    confirmation.set_total_price(50);
    confirmation.set_final_price(38);
    confirmation.set_virtual_final_price(38);
    *confirmation.mutable_item_data() = detail.item_data();
  }
  CASE_EXPECT_TRUE(
      lobbysvr_test::run_sync_task(test, "auction.snapshot", [&](rpc::context& ctx) -> rpc::result_code_type {
        player.get_user_trade_manager().notify_order_status_update(ctx, update, false);
        RPC_RETURN_CODE(0);
      }));
}

void check_auction_details(atfw::testing::runtime& test, const atfw::testing::mock_client& client,
                           const trade::DTradeAuctionTicketKey& key, const trade::DTradeOrderTicketMeta& purchased) {
  // 同一竞价单连续读到不同搜索副本，较旧的快照不能把当前价格回退。
  auto remote = purchased;
  auto lookup =
      rpc::trade_search::mock::get_order([&remote](rpc::context&, const trade::SSTradeSearchGetOrderReq& req,
                                                   trade::SSTradeSearchGetOrderRsp& rsp) -> rpc::result_code_type {
        CASE_EXPECT_EQ(1, req.ticket_key_size());
        if (req.ticket_key_size() == 1) {
          CASE_EXPECT_EQ(kTicketId, req.ticket_key(0).trade_order_ticket_id());
        }
        auto* detail = rsp.add_order_detail();
        *detail->mutable_meta() = remote;
        auto* basic = detail->mutable_item_data()->mutable_item_basic();
        basic->set_type_id(kItemTypeId);
        basic->set_count(1);
        basic->mutable_position()->set_container_guid(2);
        RPC_RETURN_CODE(0);
      });
  CASE_EXPECT_TRUE(!!lookup);
  trade::CSTradeAuctionFetchOrderInfoReq details;
  *details.add_auction_ticket_key() = key;
  for (int64_t event : {2, 1}) {
    remote.set_event_id(event);
    if (event == 1) {
      remote.mutable_auction_order()->clear_bid_order_meta();
      remote.mutable_auction_order()->mutable_auction_order_meta()->set_current_price(0);
    }
    auto response =
        request_auction(test, client, client_rpc::get_full_name_of_trade_auction_fetch_order_info(), details);
    CASE_EXPECT_EQ(0, response.head().error_code());
    trade::SCTradeAuctionFetchOrderInfoRsp result;
    CASE_EXPECT_TRUE(result.ParseFromString(response.body_bin()));
    CASE_EXPECT_EQ(1, result.auction_order_info_size());
    if (result.auction_order_info_size() == 1) {
      const auto& order = result.auction_order_info(0).order();
      CASE_EXPECT_EQ(50, order.meta().auction_order().auction_order_meta().current_price());
      CASE_EXPECT_EQ(kItemTypeId, order.item_data().item_basic().type_id());
      CASE_EXPECT_FALSE(order.item_data().item_basic().has_position());
    }
  }
}

void check_auction_costs(atfw::testing::runtime& test, const atfw::testing::mock_client& client, user& player) {
  auto inventory = atfw::component::memory::stl::make_strong_rc<auction_inventory>(&player);
  auto& manager = player.get_user_item_manager();
  PROJECT_NAMESPACE_ID::DItemBasic item;
  CASE_EXPECT_TRUE(
      lobbysvr_test::run_sync_task(test, "auction.prepare", [&](rpc::context& ctx) -> rpc::result_code_type {
        inventory->init(2, 2, PROJECT_NAMESPACE_ID::DItemGridPosition::kUserInventory,
                        player.get_user_item_container_manager().allocate_container_guid());
        item.set_type_id(kItemTypeId);
        item.set_count(3);
        item.mutable_position()->set_container_guid(inventory->get_container_guid());
        item.mutable_position()->mutable_grid_position()->mutable_user_inventory();
        google::protobuf::RepeatedPtrField<PROJECT_NAMESPACE_ID::DItemInstance> items;
        auto* money = items.Add()->mutable_item_basic();
        money->set_type_id(kCurrency);
        money->set_count(100);
        CASE_EXPECT_TRUE(manager.find_position(ctx, items));
        *items.Add()->mutable_item_basic() = item;
        auto checked = manager.check_add(ctx, std::move(items), item_algorithm::ItemOperationSource{});
        CASE_EXPECT_EQ(0, checked.get_check_result().error_code);
        CASE_EXPECT_EQ(0, checked.do_operation(ctx).error_code);
        CASE_EXPECT_EQ(100, manager.get_count(ctx, kCurrency));
        CASE_EXPECT_EQ(3, manager.get_count(ctx, kItemTypeId));
        RPC_RETURN_CODE(0);
      }));

  auto price = rpc::trade_search::mock::batch_get_sales_basic(
      [](rpc::context&, const trade::SSTradeSearchBatchGetSalesBasicIndexReq& req,
         trade::SSTradeSearchBatchGetSalesBasicIndexRsp& rsp) -> rpc::result_code_type {
        for (const auto& key : req.trade_product_key()) {
          auto* info = rsp.add_sales_product_basic_info();
          *info->mutable_trade_product_key() = key;
          info->set_standard_price(50);
        }
        RPC_RETURN_CODE(0);
      });
  trade::DTradeOrderTicketMeta listed;
  auto sale = rpc::trade_order::mock::publish_auction_order(
      [&listed](rpc::context&, const trade::SSTradeOrderPublishAuctionOrderReq& req,
                trade::SSTradeOrderPublishAuctionOrderRsp&) -> rpc::result_code_type {
        CASE_EXPECT_EQ(kProductId, req.order().trade_product_key().trade_product_id());
        CASE_EXPECT_EQ(50, req.order().auction_order().auction_order_meta().origin_price());
        listed = req.order();
        RPC_RETURN_CODE(0);
      });
  trade::DTradeOrderTicketMeta purchased;
  auto payment = rpc::trade_order::mock::publish_bid_order(
      [&purchased, &listed](rpc::context&, const trade::SSTradeOrderPublishBidOrderReq& req,
                            trade::SSTradeOrderPublishBidOrderRsp& rsp) -> rpc::result_code_type {
        CASE_EXPECT_EQ(kTicketId, req.ticket_key().trade_order_ticket_id());
        CASE_EXPECT_EQ(50, req.bid_data().price());
        purchased = listed;
        purchased.set_trade_order_ticket_id(kTicketId);
        purchased.set_slot_id(req.ticket_key().slot_id());
        purchased.set_event_id(2);
        purchased.set_ticket_state(trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
        auto* auction = purchased.mutable_auction_order()->mutable_auction_order_meta();
        auction->set_auction_trade_order_ticket_id(kTicketId);
        auction->set_current_price(50);
        auction->mutable_user_key()->set_user_id(71002);
        *purchased.mutable_auction_order()->mutable_bid_order_meta() = req.bid_data();
        *rsp.mutable_meta() = purchased;
        RPC_RETURN_CODE(0);
      });
  CASE_EXPECT_TRUE(!!price && !!sale && !!payment);

  trade::CSTradeAuctionOrderPublishReq publish;
  auto& key = *publish.mutable_trade_product_key();
  key.set_trade_market_id(kMarketId);
  key.set_trade_product_id(kProductId);
  item.set_count(1);
  *publish.add_item_basic() = item;
  publish.set_price(50);
  auto response = request_auction(test, client, client_rpc::get_full_name_of_trade_auction_order_publish(), publish);
  CASE_EXPECT_EQ(0, response.head().error_code());
  trade::SCTradeAuctionOrderPublishRsp result;
  CASE_EXPECT_TRUE(result.ParseFromString(response.body_bin()));
  CASE_EXPECT_GT(result.trade_order_ticket_id(), 0);
  CASE_EXPECT_EQ(1U, test.ss().calls(rpc::trade_order::packer::get_full_name_of_publish_auction_order()));

  trade::CSTradeBidOrderPublishReq bid;
  *bid.mutable_auction_ticket_key()->mutable_trade_product_key() = key;
  bid.mutable_auction_ticket_key()->set_trade_order_ticket_id(kTicketId);
  bid.mutable_auction_ticket_key()->set_slot_id(atfw::trade_api::get_auction_slot_id(key, 0));
  bid.set_price(50);
  response = request_auction(test, client, client_rpc::get_full_name_of_trade_bid_order_publish(), bid);
  CASE_EXPECT_EQ(0, response.head().error_code());
  CASE_EXPECT_EQ(1U, test.ss().calls(rpc::trade_order::packer::get_full_name_of_publish_bid_order()));
  check_auction_details(test, client, bid.auction_ticket_key(), purchased);

  CASE_EXPECT_TRUE(
      lobbysvr_test::run_sync_task(test, "auction.verify", [&](rpc::context& ctx) -> rpc::result_code_type {
        CASE_EXPECT_EQ(50, manager.get_count(ctx, kCurrency));
        CASE_EXPECT_EQ(2, manager.get_count(ctx, kItemTypeId));
        PROJECT_NAMESPACE_ID::table_trade_order_ticket_detail stored;
        uint64_t version = 0;
        auto ret = RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_order_ticket_detail::get_all(
            ctx, logic_config::me()->get_deployment_environment_name(), 0, result.trade_order_ticket_id(), stored,
            version));
        CASE_EXPECT_EQ(0, ret);
        const auto& detail = stored.order_detail_stable().order_ticket_data_immutable();
        CASE_EXPECT_EQ(1, detail.item_data().item_basic().count());
        CASE_EXPECT_EQ(kItemTypeId, detail.item_data().item_basic().type_id());
        CASE_EXPECT_EQ(20, detail.label().rarity());
        CASE_EXPECT_EQ(1, detail.label().recommend_score());
        trade::DTradeOrderTicketLabel label;
        std::unordered_map<int32_t, std::vector<int64_t>> indexes;
        CASE_EXPECT_TRUE(atfw::trade_api::initialize_product_label_and_custom_index(key, label, indexes));
        CASE_EXPECT_EQ(label.SerializeAsString(), detail.label().SerializeAsString());
        atfw::trade_api::normalize(indexes);
        for (const auto& group : detail.custom_index_type()) {
          const auto iter = indexes.find(group.type_id());
          CASE_EXPECT_TRUE(iter != indexes.end());
          if (iter != indexes.end()) {
            CASE_EXPECT_TRUE(iter->second ==
                             std::vector<int64_t>(group.type_value().begin(), group.type_value().end()));
            indexes.erase(iter);
          }
        }
        CASE_EXPECT_TRUE(indexes.empty());
        RPC_RETURN_CODE(0);
      }));
  // 另一位卖家的商品成交。没有接收格子时保留待领记录，指定格子后只能领一次。
  deliver_auction_snapshot(test, player, purchased, item, 8011);
  auto receive = [&](int64_t id, int32_t type, int64_t count, const PROJECT_NAMESPACE_ID::DItemPosition* target) {
    trade::CSTradeReceiveConfirmationProductReq req;
    auto* claim = req.add_receive_confirmation_product();
    claim->set_confirmation_id(id);
    claim->set_type_id(type);
    claim->set_count(count);
    if (target) {
      *claim->mutable_target_position() = *target;
    }
    return request_auction(test, client, client_rpc::get_full_name_of_trade_receive_confirmation_product(), req)
        .head()
        .error_code();
  };
  CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM, receive(8011, kItemTypeId, 1, nullptr));
  CASE_EXPECT_EQ(0, receive(8011, kItemTypeId, 1, &item.position()));
  CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_CONFIRMATION_ITEM_NOT_ENOUGH,
                 receive(8011, kItemTypeId, 1, &item.position()));

  // 自己的挂单成交。订单服确认的税后货款进入虚拟仓库。
  auto* buyer = listed.mutable_auction_order()->mutable_bid_order_meta();
  buyer->set_bid_trade_order_ticket_id(7092);
  buyer->mutable_user_key()->set_user_id(71003);
  buyer->mutable_user_key()->set_zone_id(1);
  buyer->set_price(50);
  deliver_auction_snapshot(test, player, listed, item, 8012);
  CASE_EXPECT_EQ(0, receive(8012, kCurrency, 38, nullptr));

  // 新挂一单，无人竞价时撤销，退回指定格子。
  response = request_auction(test, client, client_rpc::get_full_name_of_trade_auction_order_publish(), publish);
  CASE_EXPECT_EQ(0, response.head().error_code());
  CASE_EXPECT_NE(result.trade_order_ticket_id(), listed.trade_order_ticket_id());
  auto cancel =
      rpc::trade_order::mock::cancel_order([&listed](rpc::context&, const trade::SSTradeOrderCancelOrderReq& req,
                                                     trade::SSTradeOrderCancelOrderRsp&) -> rpc::result_code_type {
        CASE_EXPECT_EQ(listed.trade_order_ticket_id(), req.ticket_key().trade_order_ticket_id());
        CASE_EXPECT_TRUE(req.options().auction_no_bidder());
        RPC_RETURN_CODE(0);
      });
  CASE_EXPECT_TRUE(!!cancel);
  trade::CSTradeOrderCancelReq withdraw;
  withdraw.set_trade_order_ticket_id(listed.trade_order_ticket_id());
  response = request_auction(test, client, client_rpc::get_full_name_of_trade_order_cancel(), withdraw);
  CASE_EXPECT_EQ(0, response.head().error_code());
  CASE_EXPECT_EQ(1U, test.ss().calls(rpc::trade_order::packer::get_full_name_of_cancel_order()));
  deliver_auction_snapshot(test, player, listed, item, 0);
  CASE_EXPECT_EQ(0, receive(listed.trade_order_ticket_id(), kItemTypeId, 1, &item.position()));
  CASE_EXPECT_TRUE(
      lobbysvr_test::run_sync_task(test, "auction.balance", [&](rpc::context& ctx) -> rpc::result_code_type {
        CASE_EXPECT_EQ(88, manager.get_count(ctx, kCurrency));
        CASE_EXPECT_EQ(3, manager.get_count(ctx, kItemTypeId));
        RPC_RETURN_CODE(0);
      }));
  inventory->destroy();
}

template <class Check>
void run_auction_client(Check check) {
  atfw::testing::runtime test;
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss, atfw::testing::feature::cs, atfw::testing::feature::db,
                      atfw::testing::feature::router, atfw::testing::feature::resource};
  options.setup_callback = [](atfw::testing::runtime&) {
    return handle::lobbysvrclientservice::register_handles_for_lobbysvrclientservice();
  };
  CASE_EXPECT_EQ(0, test.start(options));
  if (!test.is_running()) {
    return;
  }
  rpc::db::uuid::reset_global_unique_id_pools_for_test();
  auto reset_allocator = gsl::finally([] { rpc::db::uuid::reset_global_unique_id_pools_for_test(); });
  test.get_app()->mutable_area().set_zone_id(1);
  CASE_EXPECT_GE(router_manager_set::me()->tick(), 0);
  test.db().register_message_type<PROJECT_NAMESPACE_ID::table_uuid_allocator>();
  test.db().register_message_type<PROJECT_NAMESPACE_ID::table_user>();
  test.db().register_message_type<PROJECT_NAMESPACE_ID::table_login_lock>();
  test.db().register_message_type<PROJECT_NAMESPACE_ID::table_trade_order_ticket_detail>();
  atfw::testing::mock_node search;
  search.set_id(0x350001)
      .set_name("auction-search")
      .set_type_id(PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrSearchFieldNumber)
      .set_type_name("tradesvr-search")
      .add_label("hpa_scaling_ready", "1");
  CASE_EXPECT_TRUE(!!test.discovery().add_node(search));
  atfw::testing::mock_node order;
  order.set_id(0x350002)
      .set_name("auction-order")
      .set_type_id(PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber)
      .set_type_name("tradesvr-order")
      .add_label("hpa_scaling_ready", "1");
  CASE_EXPECT_TRUE(!!test.discovery().add_node(order));
  logic_server_last_common_module()->reload();
  auto client = test.cs().create_client(0x82000001, 71001);
  CASE_EXPECT_EQ(0, client.add());
  session::key_t session_key;
  session_key.node_id = client.node_id();
  session_key.session_id = client.session_id();
  auto connection = session_manager::me()->find(session_key);
  auto player = user::create(71001, 1, "auction-test");
  CASE_EXPECT_TRUE(!!connection);
  CASE_EXPECT_TRUE(!!player);
  if (connection && player) {
    CASE_EXPECT_TRUE(lobbysvr_test::run_sync_task(
        test, "auction.bind", [connection, player](rpc::context& ctx) -> rpc::result_code_type {
          auto ret = RPC_AWAIT_CODE_RESULT(bind_auction_user(ctx, *player));
          CASE_EXPECT_EQ(0, ret);
          connection->set_user(player);
          player->set_session(ctx, connection);
          RPC_AWAIT_IGNORE_VOID(player->get_user_item_container_manager().create_init(ctx));
          player->get_user_trade_manager().login_init(ctx);
          RPC_RETURN_CODE(0);
        }));
    check(test, client, *player);
    CASE_EXPECT_TRUE(
        lobbysvr_test::run_sync_task(test, "auction.cleanup", [player](rpc::context& ctx) -> rpc::result_code_type {
          auto users = router_user_manager::me();
          router_object_base::key_t key{users->get_type_id(), player->get_zone_id(), player->get_user_id()};
          CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(users->remove_cache(ctx, key, nullptr, nullptr)));
          users->set_create_object_fn({});
          RPC_RETURN_CODE(0);
        }));
  }
  CASE_EXPECT_EQ(0, test.stop());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(lobbysvr_user_trade, auction_client_requests_use_configured_item_labels) {
  run_auction_client([](atfw::testing::runtime& test, const atfw::testing::mock_client& client, user&) {
    check_auction_requests(test, client);
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(lobbysvr_user_trade, auction_listing_and_bid_charge_registered_containers) {
  run_auction_client(check_auction_costs);
}
}  // namespace
