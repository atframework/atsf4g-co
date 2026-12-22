// Copyright 2026 atframework

#include "data/order_transaction_client_handle.h"

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/pbdesc/svr.const.err.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <config/logic_config.h>
#include <memory/object_allocator.h>
#include <rpc/rpc_context.h>
#include <rpc/rpc_shared_message.h>
#include <rpc/trade_order/tradeorderservice.atfw.gen.h>
#include <rpc/transaction/transaction_api.h>
#include <time/time_utility.h>
#include <trade/sharding.h>
#include <trade/trade_rpc.h>
#include <utility/protobuf_mini_dumper.h>

namespace trade_matchmaking {
namespace {
using client_type = order_transaction_client_handle;
using transaction_data = atfw::trade::trade_order_transaction_data;
using ticket_detail = atfw::trade::DTradeOrderTicketDetail;

template <class Request>
static uint64_t pack_request(Request& request, const client_type::storage_type& storage,
                             const client_type::participator_type& participant) {
  auto& key = *request.mutable_ticket_key();
  key = atfw::trade_api::transaction_participator_key_to_trade_ticket(participant.participator_key());
  rpc::transaction_api::pack_participator_request(*request.mutable_transaction_request(), storage.data, participant);
  return get_order_server_id(key.area_code(), key.slot_id(), key.order_type());
}

static void fill_profile(atfw::trade::trade_server_profile& profile, const ticket_detail& order) {
  const auto& meta = order.meta();
  if (meta.sales_order().has_user_key()) {
    *profile.mutable_user_key() = meta.sales_order().user_key();
  } else if (meta.purchase_order().has_user_key()) {
    *profile.mutable_user_key() = meta.purchase_order().user_key();
  } else {
    *profile.mutable_user_key() = order.publisher();
  }
}

static void add_order_pair_transaction_data(transaction_data& data, const order_pair& pair, const ticket_detail& sale,
                                            const ticket_detail* purchase, int32_t currency, int64_t trace_id,
                                            int64_t confirmation_id, time_point now) {
  auto& event = *data.add_event_data();
  protobuf_from_system_clock(*event.mutable_create_timepoint(), now);
  auto& confirmation = *event.mutable_confirmation();
  confirmation.set_confirmation_type(atfw::trade::EN_TRADE_CONFIRMATION_TYPE_MATCHMAKING);
  confirmation.set_confirmation_key(confirmation_id);
  confirmation.set_trace_confirmation_key(trace_id);
  protobuf_from_system_clock(*confirmation.mutable_confirm_timepoint(), now);
  *confirmation.mutable_sales_item_data() = sale.item_data();
  confirmation.mutable_sales_item_data()->mutable_item_basic()->set_count(pair.count);
  *confirmation.mutable_sales_client_profile() = sale.publisher_client_profile();
  fill_profile(*confirmation.mutable_sales_server_profile(), sale);
  if (purchase != nullptr) {
    *confirmation.mutable_purchase_item_data() = purchase->item_data();
    *confirmation.mutable_purchase_client_profile() = purchase->publisher_client_profile();
    fill_profile(*confirmation.mutable_purchase_server_profile(), *purchase);
    const auto& buyer = confirmation.purchase_server_profile().user_key();
    const auto& seller = confirmation.sales_server_profile().user_key();
    confirmation.set_sale_type(buyer.user_id() != 0 && buyer.user_id() == seller.user_id() &&
                                       buyer.zone_id() == seller.zone_id()
                                   ? atfw::trade::EN_TRADE_CONFIRMATION_SALE_TYPE_SELF
                                   : atfw::trade::EN_TRADE_CONFIRMATION_SALE_TYPE_OTHER);
  } else {
    // GM 回收没有买单，按市场配置支付卖方。
    confirmation.mutable_purchase_item_data()->mutable_item_basic()->set_type_id(currency);
  }
  confirmation.mutable_purchase_item_data()->mutable_item_basic()->set_count(pair.price());
  if (sale.has_product_profile()) {
    *confirmation.mutable_product_profile() = sale.product_profile();
  } else if (purchase != nullptr && purchase->has_product_profile()) {
    *confirmation.mutable_product_profile() = purchase->product_profile();
  }
}

static int32_t add_participator(rpc::context& ctx, client_type& client, client_type::storage_ptr_type& storage,
                                const order_meta& meta, transaction_data& data, time_point deadline) {
  const auto name = logic_config::me()->get_local_server_name();
  data.set_lock_by_server_id(logic_config::me()->get_local_server_id());
  data.set_lock_by_server_name(name.data(), name.size());
  protobuf_from_system_clock(*data.mutable_lock_timeout(), deadline);
  return client.add_participator(
      ctx, storage,
      atfw::trade_api::trade_ticket_to_transaction_participator_key(
          meta.trade_product_key().area_code(), meta.trade_order_ticket_id(), meta.slot_id(), meta.type_case()),
      data);
}
}  // namespace

uint64_t get_order_server_id(int32_t area, int32_t slot, int32_t type) {
  if (slot <= 0 || (type != order_meta::kPurchaseOrder && type != order_meta::kSalesOrder)) {
    return 0;
  }
  auto node = type == order_meta::kPurchaseOrder ? atfw::trade_api::get_server_node_of_purchase_slot(area, slot)
                                                 : atfw::trade_api::get_server_node_of_sales_slot(area, slot);
  return node ? node->get_discovery_info().id() : 0;
}

transaction_client create_transaction_client() {
  auto callbacks = atfw::memory::object_allocator::make_strong_rc<client_type::vtable_type>();
  callbacks->prepare_participator =
      [](rpc::context& ctx, client_type&, const client_type::storage_type& storage,
         const client_type::participator_type& participant,
         client_type::transaction_participator_failure_reason& reason) -> rpc::result_code_type {
    auto request = rpc::make_shared_message<atfw::trade::SSTradeOrderTransactionPrepareReq>(ctx);
    auto response = rpc::make_shared_message<atfw::trade::SSTradeOrderTransactionPrepareRsp>(ctx);
    const auto server = pack_request(*request, storage, participant);
    if (server == 0) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
    }
    const auto result = RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_prepare(ctx, server, *request, *response));
    if (response->transaction_response().has_reason()) {
      reason = response->transaction_response().reason();
    }
    RPC_RETURN_CODE(result < 0 ? result : response->client_result());
  };
  callbacks->commit_participator = [](rpc::context& ctx, client_type&, const client_type::storage_type& storage,
                                      const client_type::participator_type& participant) -> rpc::result_code_type {
    auto request = rpc::make_shared_message<atfw::trade::SSTradeOrderTransactionCommitReq>(ctx);
    auto response = rpc::make_shared_message<atfw::trade::SSTradeOrderTransactionCommitRsp>(ctx);
    const auto server = pack_request(*request, storage, participant);
    if (server == 0) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
    }
    RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_commit(ctx, server, *request, *response)));
  };
  callbacks->reject_participator = [](rpc::context& ctx, client_type&, const client_type::storage_type& storage,
                                      const client_type::participator_type& participant) -> rpc::result_code_type {
    auto request = rpc::make_shared_message<atfw::trade::SSTradeOrderTransactionRejectReq>(ctx);
    auto response = rpc::make_shared_message<atfw::trade::SSTradeOrderTransactionRejectRsp>(ctx);
    const auto server = pack_request(*request, storage, participant);
    if (server == 0) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
    }
    RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(rpc::trade_order::transaction_reject(ctx, server, *request, *response)));
  };
  return atfw::memory::object_allocator::make_strong_rc<client_type>(callbacks);
}

rpc::result_code_type matchmaking_single_main_order_transaction(rpc::context& ctx, client_type& client,
                                                                const matched_order& match,
                                                                const order_details& details, int32_t currency,
                                                                duration timeout, duration sales_timeout,
                                                                time_point fetch_deadline, bool& decision_unknown) {
  decision_unknown = false;
  if (match.pairs.empty() || match.main == nullptr || currency <= 0) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_CONFIRMATION);
  }
  // 同一笔撮合共享追踪号，每张成交单使用独立的确认号。
  const int64_t trace_id = RPC_AWAIT_TYPE_RESULT(rpc::trade_common_api::alloc_ticket_id(ctx));
  if (trace_id <= 0) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ALLOC_ID_FAILED);
  }
  auto main_data = rpc::make_shared_message<transaction_data>(ctx);
  auto part_data = rpc::make_shared_message<transaction_data>(ctx);
  client_type::storage_ptr_type storage;
  auto options = atfw::trade_api::get_normal_transaction_options();
  options.timeout = timeout;
  int32_t result = RPC_AWAIT_CODE_RESULT(client.create_transaction(ctx, storage, options));
  if (result < 0 || !storage) {
    RPC_RETURN_CODE(result < 0 ? result : PROJECT_NAMESPACE_ID::err::EN_SYS_MALLOC);
  }
  const auto now = atfw::util::time::time_utility::now();
  for (const auto& pair : match.pairs) {
    const auto sale = details.find(pair.sales->trade_order_ticket_id());
    const ticket_detail* purchase = nullptr;
    if (pair.purchase != nullptr) {
      auto buyer = details.find(pair.purchase->trade_order_ticket_id());
      if (buyer == details.end() || buyer->second->item_data().item_basic().type_id() != currency) {
        RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_CONFIRMATION);
      }
      purchase = buyer->second;
    }
    if (sale == details.end() || pair.price() == 0) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_CONFIRMATION);
    }
    const auto main_id = RPC_AWAIT_TYPE_RESULT(rpc::trade_common_api::alloc_ticket_id(ctx));
    if (main_id <= 0) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ALLOC_ID_FAILED);
    }
    add_order_pair_transaction_data(*main_data, pair, *sale->second, purchase, currency, trace_id, main_id, now);
    if (pair.purchase == nullptr) {
      continue;
    }
    const auto part_id = RPC_AWAIT_TYPE_RESULT(rpc::trade_common_api::alloc_ticket_id(ctx));
    if (part_id <= 0) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ALLOC_ID_FAILED);
    }
    part_data->Clear();
    add_order_pair_transaction_data(*part_data, pair, *sale->second, purchase, currency, trace_id, part_id, now);
    const auto* part = match.main->has_purchase_order() ? pair.sales : pair.purchase;
    result = add_participator(ctx, client, storage, *part, *part_data, now + timeout);
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
  }
  result = add_participator(ctx, client, storage, *match.main, *main_data, now + timeout);
  if (result < 0) {
    RPC_RETURN_CODE(result);
  }

  // 分配追踪号和确认号可能让出执行权。提交前重新检查拉单锁和每张订单的可撮合时间。
  const auto submit_time = atfw::util::time::time_utility::now();
  if (submit_time >= fetch_deadline) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PURCHASE_SYSTEM_BUSY);
  }
  for (const auto& pair : match.pairs) {
    if (!is_trading(*pair.sales, submit_time, sales_timeout) ||
        (pair.purchase != nullptr && !is_trading(*pair.purchase, submit_time))) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MATCHMAKINT_QUICK_NOT_MATCHED);
    }
  }
  result = RPC_AWAIT_CODE_RESULT(client.submit_transaction(ctx, storage));
  if (result < 0) {
    // 协调者创建失败时客户端还原为 CREATED，此时没有参与者进入 prepare。
    const auto status = storage->data.metadata().status();
    decision_unknown = status != atfw::distributed_system::EN_DISTRIBUTED_TRANSACTION_STATUS_CREATED &&
                       status != atfw::distributed_system::EN_DISTRIBUTED_TRANSACTION_STATUS_REJECTED;
    FCTXLOGERROR(ctx, "Order {} transaction {} failed with {}, status {}", match.main->trade_order_ticket_id(),
                 storage->data.metadata().transaction_uuid(), result,
                 static_cast<int>(storage->data.metadata().status()));
  }
  RPC_RETURN_CODE(result);
}
}  // namespace trade_matchmaking
