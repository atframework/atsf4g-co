// Copyright 2026 atframework
//

#include "logic/trade/user_trade_manager.h"

#include <common/string_oprs.h>
#include <log/log_wrapper.h>
#include <time/time_utility.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/pbdesc/trade_search_service.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <rpc/rpc_context.h>
#include <rpc/trade_matchmaking/tradematchmakingservice.atfw.gen.h>
#include <rpc/trade_order/tradeorderservice.atfw.gen.h>
#include <trade/sharding.h>

#include <map>
#include <utility>

#include "config/server_frame_build_feature.h"
#include "data/user.h"

rpc::result_code_type user_trade_manager::cancel_order(rpc::context& ctx,
                                                       const atframework::trade::DTradeOrderTicketMeta& order_meta,
                                                       int32_t& result_code, bool auction_no_bidder) {
  rpc::context::message_holder<atframework::trade::SSTradeOrderCancelOrderReq> rpc_req_body{ctx};
  rpc::context::message_holder<atframework::trade::SSTradeOrderCancelOrderRsp> rpc_rsp_body{ctx};

  uint64_t dst_node_id = 0;
  if (order_meta.has_purchase_order()) {
    auto node = atframework::trade_api::get_server_node_of_purchase_slot(order_meta.trade_product_key().area_code(),
                                                                         order_meta.slot_id());
    if (node == nullptr) {
      result_code = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE;
      RPC_RETURN_CODE(0);
    }
    dst_node_id = node->get_discovery_info().id();
  } else if (order_meta.has_sales_order()) {
    auto node = atframework::trade_api::get_server_node_of_sales_slot(order_meta.trade_product_key().area_code(),
                                                                      order_meta.slot_id());
    if (node == nullptr) {
      result_code = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE;
      RPC_RETURN_CODE(0);
    }
    dst_node_id = node->get_discovery_info().id();
  } else if (order_meta.has_auction_order()) {
    auto node = atframework::trade_api::get_server_node_of_auction_slot(order_meta.trade_product_key().area_code(),
                                                                        order_meta.slot_id());
    if (node == nullptr) {
      result_code = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE;
      RPC_RETURN_CODE(0);
    }
    dst_node_id = node->get_discovery_info().id();
  } else {
    result_code = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_INVAILD_DATA;
    RPC_RETURN_CODE(0);
  }
  auto ticket_key = rpc_req_body->mutable_ticket_key();
  ticket_key->set_area_code(order_meta.trade_product_key().area_code());
  ticket_key->set_slot_id(order_meta.slot_id());
  ticket_key->set_trade_order_ticket_id(order_meta.trade_order_ticket_id());
  ticket_key->set_order_type(order_meta.type_case());
  rpc_req_body->set_acknowledge_event_id(order_meta.event_id());
  rpc_req_body->mutable_options()->set_auction_no_bidder(auction_no_bidder);
  int32_t ret = RPC_AWAIT_CODE_RESULT(rpc::trade_order::cancel_order(
      ctx, dst_node_id, owner_->get_zone_id(), owner_->get_user_id(), *rpc_req_body, *rpc_rsp_body));
  result_code = rpc_rsp_body->result_code();
  RPC_RETURN_CODE(ret);
}

rpc::result_code_type user_trade_manager::publish_sales_order(
    rpc::context& ctx, const atframework::trade::DTradeOrderTicketMeta& order_meta, int32_t& result_code) {
  rpc::context::message_holder<atframework::trade::SSTradeOrderPublishSalesOrderReq> rpc_req_body{ctx};
  rpc::context::message_holder<atframework::trade::SSTradeOrderPublishSalesOrderRsp> rpc_rsp_body{ctx};
  auto node = atframework::trade_api::get_server_node_of_sales_slot(order_meta.trade_product_key().area_code(),
                                                                    order_meta.slot_id());
  if (node == nullptr) {
    result_code = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE;
    RPC_RETURN_CODE(0);
  }
  uint64_t dst_node_id = node->get_discovery_info().id();
  protobuf_copy_message(*rpc_req_body->mutable_order(), order_meta);
  int32_t ret = RPC_AWAIT_CODE_RESULT(rpc::trade_order::publish_sales_order(
      ctx, dst_node_id, owner_->get_zone_id(), owner_->get_user_id(), *rpc_req_body, *rpc_rsp_body));
  result_code = rpc_rsp_body->result_code();
  RPC_RETURN_CODE(ret);
}

rpc::result_code_type user_trade_manager::publish_purchase_order(
    rpc::context& ctx, const atframework::trade::DTradeOrderTicketMeta& order_meta, int32_t& result_code) {
  rpc::context::message_holder<atframework::trade::SSTradeOrderPublishPurchaseOrderReq> rpc_req_body{ctx};
  rpc::context::message_holder<atframework::trade::SSTradeOrderPublishPurchaseOrderRsp> rpc_rsp_body{ctx};
  auto node = atframework::trade_api::get_server_node_of_purchase_slot(order_meta.trade_product_key().area_code(),
                                                                       order_meta.slot_id());
  if (node == nullptr) {
    result_code = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE;
    RPC_RETURN_CODE(0);
  }
  uint64_t dst_node_id = node->get_discovery_info().id();
  protobuf_copy_message(*rpc_req_body->mutable_order(), order_meta);
  int32_t ret = RPC_AWAIT_CODE_RESULT(rpc::trade_order::publish_purchase_order(
      ctx, dst_node_id, owner_->get_zone_id(), owner_->get_user_id(), *rpc_req_body, *rpc_rsp_body));
  result_code = rpc_rsp_body->result_code();
  RPC_RETURN_CODE(ret);
}

rpc::result_code_type user_trade_manager::publish_auction_order(
    rpc::context& ctx, const atframework::trade::DTradeOrderTicketMeta& order_meta, int32_t& result_code) {
  rpc::context::message_holder<atframework::trade::SSTradeOrderPublishAuctionOrderReq> rpc_req_body{ctx};
  rpc::context::message_holder<atframework::trade::SSTradeOrderPublishAuctionOrderRsp> rpc_rsp_body{ctx};
  auto node = atframework::trade_api::get_server_node_of_auction_slot(order_meta.trade_product_key().area_code(),
                                                                      order_meta.slot_id());
  if (node == nullptr) {
    result_code = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE;
    RPC_RETURN_CODE(0);
  }
  uint64_t dst_node_id = node->get_discovery_info().id();
  protobuf_copy_message(*rpc_req_body->mutable_order(), order_meta);
  int32_t ret = RPC_AWAIT_CODE_RESULT(rpc::trade_order::publish_auction_order(
      ctx, dst_node_id, owner_->get_zone_id(), owner_->get_user_id(), *rpc_req_body, *rpc_rsp_body));
  result_code = rpc_rsp_body->result_code();
  RPC_RETURN_CODE(ret);
}

rpc::result_code_type user_trade_manager::publish_bid_order(rpc::context& ctx,
                                                            const atframework::trade::DTradeOrderTicketMeta& order_meta,
                                                            atframework::trade::DTradeOrderTicketMeta& meta,
                                                            int32_t& result_code) {
  rpc::context::message_holder<atframework::trade::SSTradeOrderPublishBidOrderReq> rpc_req_body{ctx};
  rpc::context::message_holder<atframework::trade::SSTradeOrderPublishBidOrderRsp> rpc_rsp_body{ctx};
  auto node = atframework::trade_api::get_server_node_of_auction_slot(order_meta.trade_product_key().area_code(),
                                                                      order_meta.slot_id());
  if (node == nullptr) {
    result_code = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE;
    RPC_RETURN_CODE(0);
  }
  uint64_t dst_node_id = node->get_discovery_info().id();

  fill_client_profile(*rpc_req_body->mutable_client_profile());

  auto& ticket_key = *rpc_req_body->mutable_ticket_key();
  ticket_key.set_area_code(order_meta.trade_product_key().area_code());
  ticket_key.set_order_type(order_meta.type_case());
  ticket_key.set_slot_id(order_meta.slot_id());
  ticket_key.set_trade_order_ticket_id(order_meta.auction_order().auction_order_meta().auction_trade_order_ticket_id());
  protobuf_copy_message(*rpc_req_body->mutable_bid_data(), order_meta.auction_order().bid_order_meta());
  int32_t ret = RPC_AWAIT_CODE_RESULT(rpc::trade_order::publish_bid_order(
      ctx, dst_node_id, owner_->get_zone_id(), owner_->get_user_id(), *rpc_req_body, *rpc_rsp_body));
  protobuf_move_message(meta, std::move(*rpc_rsp_body->mutable_meta()));
  result_code = rpc_rsp_body->result_code();
  RPC_RETURN_CODE(ret);
}

rpc::result_code_type user_trade_manager::update_order_heartbeat(
    rpc::context& ctx,
    const google::protobuf::RepeatedPtrField<atframework::trade::DTradeOrderHeartbeatData>& heartbeat_data) {
  rpc::context::message_holder<atframework::trade::SSTradeUpdateOrderHeartbeatReq> rpc_req_body{ctx};
  rpc::context::message_holder<atframework::trade::SSTradeUpdateOrderHeartbeatRsp> rpc_rsp_body{ctx};

  std::map<uint64_t, google::protobuf::RepeatedPtrField<atframework::trade::DTradeOrderHeartbeatData>>
      dst_heartbeat_data;
  for (const auto& data : heartbeat_data) {
    atapp::etcd_discovery_node::ptr_t node = nullptr;
    bool ignore = false;
    switch (data.ticket_key().order_type()) {
      case atframework::trade::DTradeOrderTicketMeta::kSalesOrder: {
        node = atframework::trade_api::get_server_node_of_sales_slot(data.ticket_key().area_code(),
                                                                     data.ticket_key().slot_id());
        break;
      }
      case atframework::trade::DTradeOrderTicketMeta::kPurchaseOrder: {
        node = atframework::trade_api::get_server_node_of_purchase_slot(data.ticket_key().area_code(),
                                                                        data.ticket_key().slot_id());
        break;
      }
      case atframework::trade::DTradeOrderTicketMeta::kAuctionOrder: {
        node = atframework::trade_api::get_server_node_of_auction_slot(data.ticket_key().area_code(),
                                                                       data.ticket_key().slot_id());
        break;
      }
      default: {
        ignore = true;
        break;
      }
    }
    if (ignore) {
      continue;
    }
    if (node == nullptr) {
      mark_heartbeat_retry();
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
    }
    uint64_t dst_node_id = node->get_discovery_info().id();
    protobuf_copy_message(*dst_heartbeat_data[dst_node_id].Add(), data);
  }

  int32_t res = 0;
  for (const auto& data : dst_heartbeat_data) {
    protobuf_copy_message(*rpc_req_body->mutable_heartbeat_data(), data.second);
    rpc_rsp_body->Clear();
    res = RPC_AWAIT_CODE_RESULT(rpc::trade_order::update_order_heartbeat(
        ctx, data.first, owner_->get_zone_id(), owner_->get_user_id(), *rpc_req_body, *rpc_rsp_body));
    for (const auto& not_found_key : rpc_rsp_body->not_found_ticket_key()) {
      blob_data_cache_.ticket_not_found(ctx, not_found_key.trade_order_ticket_id());
    }

    for (const auto& event_id_error_key : rpc_rsp_body->event_id_error_ticket_key()) {
      blob_data_cache_.ticket_clear_event_id(ctx, event_id_error_key.trade_order_ticket_id());
      mark_heartbeat_retry(event_id_error_key.trade_order_ticket_id());
    }

    if (res != 0) {
      for (const auto& heartbeat_data_iter : data.second) {
        mark_heartbeat_retry_slow(heartbeat_data_iter.ticket_key().trade_order_ticket_id());
      }
    } else if (rpc_rsp_body->result_code() != 0) {
      res = rpc_rsp_body->result_code();
      for (const auto& heartbeat_data_iter : data.second) {
        mark_heartbeat_retry(heartbeat_data_iter.ticket_key().trade_order_ticket_id());
      }
    }
  }
  RPC_RETURN_CODE(res);
}

EXPLICIT_NODISCARD_ATTR rpc::result_code_type user_trade_manager::publish_fixed_purchase_order(
    rpc::context& ctx, const atframework::trade::DTradeOrderTicketMeta& meta_data, bool is_fixed, int32_t& result_code,
    atframework::trade::DTradeOrderMatchMakingBasicInfo& matchmaking_info) {
  rpc::context::message_holder<atframework::trade::SSMatchMakingPublishFixedPurchaseOrderReq> rpc_req_body{ctx};
  rpc::context::message_holder<atframework::trade::SSMatchMakingPublishFixedPurchaseOrderRsp> rpc_rsp_body{ctx};

  protobuf_copy_message(*rpc_req_body->mutable_order(), meta_data);
  rpc_req_body->set_is_fixed(is_fixed);

  // sharding
  atapp::etcd_discovery_node::ptr_t node = nullptr;
  auto sharding_info = is_quick_pruchase_order_sharding(meta_data.trade_product_key());
  if (sharding_info.first) {
    FWLOGDEBUG("SHARDING get_random_replicated_server_node_of_matchmaking sharding count {}", sharding_info.second);
    node = atframework::trade_api::get_random_replicated_server_node_of_matchmaking(meta_data.trade_product_key(),
                                                                                    sharding_info.second);
  } else {
    FWLOGDEBUG("SHARDING get_main_server_node_of_matchmaking");
    node = atframework::trade_api::get_main_server_node_of_matchmaking(meta_data.trade_product_key());
  }
  if (node == nullptr) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND);
  }
  rpc_req_body->set_sharding_count(sharding_info.second);

  uint64_t dst_node_id = node->get_discovery_info().id();
  int32_t ret = RPC_AWAIT_CODE_RESULT(rpc::trade_matchmaking::publish_fixed_purchase_order(
      ctx, dst_node_id, owner_->get_zone_id(), owner_->get_user_id(), *rpc_req_body, *rpc_rsp_body));
  result_code = rpc_rsp_body->result_code();
  protobuf_move_message(matchmaking_info, std::move(*rpc_rsp_body->mutable_matchmaking_info()));
  RPC_RETURN_CODE(ret);
}
