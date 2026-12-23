// Copyright 2026 atframework

#include "data/order_batch.h"

#include <config/logic_config.h>
#include <rpc/rpc_context.h>
#include <rpc/rpc_shared_message.h>
#include <rpc/trade/order.h>
#include <rpc/trade_order/tradeorderservice.atfw.gen.h>
#include <time/time_utility.h>
#include <trade/sharding.h>
#include <utility/protobuf_mini_dumper.h>

#include <algorithm>
#include <limits>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace trade_matchmaking {
namespace {
const atfw::trade_api::product_key_equal_type equal_product;

static void set_owner(atfw::trade::trade_order_fetch_lock_data& lock, lock_type type) {
  const auto name = logic_config::me()->get_local_server_name();
  lock.set_lock_by_server_id(logic_config::me()->get_local_server_id());
  lock.set_lock_by_server_name(name.data(), name.size());
  lock.set_lock_type(static_cast<uint32_t>(type));
}

static price_bound price_id(const order_meta& order) {
  return {order.has_sales_order() ? order.sales_order().unit_price() : order.purchase_order().current_unit_price(),
          order.trade_order_ticket_id()};
}

static void set_bounds(atfw::trade::SSTradeOrderPriceIdBoundUnit& interval, price_bound lower, price_bound upper,
                       int64_t count) {
  interval.set_count(count);
  interval.mutable_bound_min()->set_price(lower.first);
  interval.mutable_bound_min()->set_trade_order_ticket_id(lower.second);
  interval.mutable_bound_max()->set_price(upper.first);
  interval.mutable_bound_max()->set_trade_order_ticket_id(upper.second);
}

static price_bound successor(price_bound value) {
  if (value.second < std::numeric_limits<int64_t>::max()) {
    return {value.first, value.second + 1};
  }
  if (value.first < std::numeric_limits<int64_t>::max()) {
    return {value.first + 1, 1};
  }
  return {};
}

static bool same_ticket(const order_meta& expected, const order_meta& actual) {
  return expected.type_case() == actual.type_case() && expected.slot_id() == actual.slot_id() &&
         expected.trade_order_ticket_id() == actual.trade_order_ticket_id() &&
         equal_product(expected.trade_product_key(), actual.trade_product_key());
}

static bool same_balance(const order_meta& expected, const order_meta& actual) {
  if (!same_ticket(expected, actual) || price_id(expected) != price_id(actual)) {
    return false;
  }
  if (expected.has_sales_order()) {
    return expected.sales_order().left_item_count() == actual.sales_order().left_item_count();
  }
  return expected.purchase_order().is_fixed() == actual.purchase_order().is_fixed() &&
         expected.purchase_order().left_item_count() == actual.purchase_order().left_item_count() &&
         expected.purchase_order().left_price() == actual.purchase_order().left_price();
}
}  // namespace

rpc::result_code_type fetch_orders_meta(rpc::context& ctx, const product_key& key, lock_type type, int64_t count,
                                        price_bound lower, price_bound upper, duration sales_timeout,
                                        order_page& page) {
  const bool purchase = type == lock_type::preorder_purchase;
  const size_t slot_count =
      purchase ? atfw::trade_api::get_purchase_slot_count(key) : atfw::trade_api::get_sales_slot_count(key);
  std::unordered_map<uint64_t, std::set<int32_t>> slots;
  for (size_t index = 0; index < slot_count; ++index) {
    const auto slot =
        purchase ? atfw::trade_api::get_purchase_slot_id(key, index) : atfw::trade_api::get_sales_slot_id(key, index);
    const auto server =
        get_order_server_id(key.area_code(), slot, purchase ? order_meta::kPurchaseOrder : order_meta::kSalesOrder);
    if (server == 0) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
    }
    slots[server].insert(slot);
  }

  std::unordered_set<int64_t> seen;
  for (const auto& destination : slots) {
    auto fill = [&](auto& request) {
      *request.mutable_product_key() = key;
      set_owner(*request.mutable_check_fetch_lock(), type);
      for (int32_t slot : destination.second) {
        request.add_slot_ids(slot);
      }
    };
    auto collect = [&](const auto& response) {
      // 同一节点可同时托管已就绪和未就绪的槽。仅未就绪允许使用回包中的其余订单。
      if (response.result_code() == PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY) {
        page.incomplete = true;
      } else if (response.result_code() < 0) {
        return false;
      }
      const auto now = atfw::util::time::time_utility::now();
      page.has_more = page.has_more || response.has_more_data();
      // 按首批实际回包预留，避免按请求上限乘以分片数分配空间。
      if (page.tickets.empty()) {
        page.tickets.reserve(static_cast<size_t>(response.orders().size()));
      }
      for (const auto& order : response.orders()) {
        if (!equal_product(order.trade_product_key(), key) || destination.second.count(order.slot_id()) == 0 ||
            order.has_purchase_order() != purchase || (purchase && order.purchase_order().is_fixed()) ||
            !is_trading(order, now, sales_timeout) || price_id(order) < lower ||
            (upper.first > 0 && price_id(order) >= upper) || !seen.emplace(order.trade_order_ticket_id()).second) {
          continue;
        }
        page.tickets.push_back(&order);
      }
      return true;
    };
    if (purchase) {
      auto request = rpc::make_shared_message<atfw::trade::SSTradeOrderFetchPurchaseOrderReq>(ctx);
      auto* response = ctx.create<atfw::trade::SSTradeOrderFetchPurchaseOrderRsp>();
      fill(*request);
      set_bounds(*request->add_price_id_bound_infos(), lower, upper, count);
      const auto result =
          RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_purchase_order(ctx, destination.first, *request, *response));
      if (result < 0 || !collect(*response)) {
        RPC_RETURN_CODE(result < 0 ? result : response->result_code());
      }
    } else {
      auto request = rpc::make_shared_message<atfw::trade::SSTradeOrderFetchSalesOrderReq>(ctx);
      auto* response = ctx.create<atfw::trade::SSTradeOrderFetchSalesOrderRsp>();
      fill(*request);
      set_bounds(*request->mutable_price_id_bound_info(), lower, upper, count);
      const auto result =
          RPC_AWAIT_CODE_RESULT(rpc::trade_order::fetch_sales_order(ctx, destination.first, *request, *response));
      if (result < 0 || !collect(*response)) {
        RPC_RETURN_CODE(result < 0 ? result : response->result_code());
      }
    }
  }
  // 缺少分片的空页不能当作无可成交订单，也不能写入无卖单缓存。
  if (page.incomplete && page.tickets.empty()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY);
  }
  // 订单服按槽分页。归并后截取全局的一页，不能跳过其他槽中还没处理的单。
  std::sort(page.tickets.begin(), page.tickets.end(), [purchase](const order_meta* left, const order_meta* right) {
    return purchase ? price_id(*left) > price_id(*right) : price_id(*left) < price_id(*right);
  });
  if (page.tickets.size() > static_cast<size_t>(count)) {
    page.tickets.resize(static_cast<size_t>(count));
    page.has_more = true;
  }
  if (!page.tickets.empty()) {
    const auto last = price_id(*page.tickets.back());
    page.next = purchase ? last : successor(last);
  }
  sort_orders_by_price_time(page.tickets);
  RPC_RETURN_CODE(0);
}

rpc::result_code_type order_batch::try_lock(rpc::context& ctx, const orders& candidates, duration timeout,
                                            duration sales_timeout) {
  if (candidates.empty()) {
    RPC_RETURN_CODE(0);
  }
  const bool purchase = type_ == lock_type::preorder_purchase;
  deadline_ = atfw::util::time::time_utility::now() + timeout;
  std::unordered_map<uint64_t, atfw::trade::SSTradeOrderFetchLockOrderReq*> requests;
  std::unordered_map<uint64_t, atfw::trade::SSTradeOrderFetchLockOrderRsp*> responses;
  std::unordered_map<int64_t, const order_meta*> requested;
  for (const auto* order : candidates) {
    if (!requested.emplace(order->trade_order_ticket_id(), order).second) {
      continue;
    }
    auto server = get_order_server_id(key_.area_code(), order->slot_id(), order->type_case());
    if (server == 0) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
    }
    auto& request = requests[server];
    if (request == nullptr) {
      request = ctx.create<atfw::trade::SSTradeOrderFetchLockOrderReq>();
      set_owner(*request->mutable_fetch_lock_data(), type_);
      protobuf_from_system_clock(*request->mutable_fetch_lock_data()->mutable_lock_timeout(), deadline_);
      auto* product = request->add_try_lock();
      *product->mutable_product_key() = key_;
      product->set_order_type(order->type_case());
      product->set_reverse_order(purchase);
    }
    const auto bound = price_id(*order);
    set_bounds(*request->mutable_try_lock(0)->add_lock_unit(), bound, successor(bound), 1);
  }

  int32_t result = RPC_AWAIT_CODE_RESULT(atfw::trade::batch_try_fetch_lock(ctx, requests, responses));
  const auto now = atfw::util::time::time_utility::now();
  locked_.reserve(requested.size());
  for (const auto& response : responses) {
    if (response.second == nullptr) {
      continue;
    }
    if (response.second->invalid_area_codes_size() > 0) {
      result = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_AREA_CODE;
    }
    for (const auto& product : response.second->locked()) {
      for (const auto& unit : product.lock_unit()) {
        for (const auto& order : unit.order_tickets()) {
          auto& release = unlock_requests_[response.first];
          if (release == nullptr) {
            release = ctx.create<atfw::trade::SSTradeOrderFetchUnlockOrderReq>();
            set_owner(*release->mutable_check_lock_data(), type_);
            protobuf_from_system_clock(*release->mutable_check_lock_data()->mutable_lock_timeout(), deadline_);
            *release->add_unlock()->mutable_product_key() = key_;
          }
          release->mutable_unlock(0)->add_trade_order_ticket_id(order.trade_order_ticket_id());
          auto expected = requested.find(order.trade_order_ticket_id());
          if (expected != requested.end() && same_ticket(*expected->second, order) &&
              is_trading(order, now, sales_timeout) && !order.purchase_order().is_fixed()) {
            locked_.push_back(&order);
            requested.erase(expected);
          }
        }
      }
    }
  }
  sort_orders_by_price_time(locked_);
  RPC_RETURN_CODE(result);
}

rpc::result_code_type order_batch::unlock(rpc::context& ctx) {
  if (unlock_requests_.empty()) {
    RPC_RETURN_CODE(0);
  }
  std::unordered_map<uint64_t, atfw::trade::SSTradeOrderFetchUnlockOrderRsp*> responses;
  auto result = RPC_AWAIT_CODE_RESULT(atfw::trade::batch_fetch_unlock(ctx, unlock_requests_, responses));
  for (const auto& response : responses) {
    if (response.second != nullptr && response.second->invalid_area_codes_size() > 0) {
      result = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_AREA_CODE;
    }
  }
  unlock_requests_.clear();
  if (result < 0) {
    FCTXLOGERROR(ctx, "Failed to release fetch locks for product {} with {}", key_.trade_product_id(), result);
  }
  RPC_RETURN_CODE(result);
}

rpc::result_code_type fetch_all_orders_detail_map(rpc::context& ctx, const matches& matched, order_details& details,
                                                  int32_t item_type, duration sales_timeout) {
  std::unordered_map<uint64_t, atfw::trade::SSTradeOrderGetOrderReq*> requests;
  std::unordered_map<int64_t, const order_meta*> expected;
  for (const auto& match : matched) {
    for (const auto& pair : match.pairs) {
      for (const auto* order : {pair.sales, pair.purchase}) {
        if (order == nullptr || !expected.emplace(order->trade_order_ticket_id(), order).second) {
          continue;
        }
        const auto server =
            get_order_server_id(order->trade_product_key().area_code(), order->slot_id(), order->type_case());
        if (server == 0) {
          RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
        }
        auto& request = requests[server];
        if (request == nullptr) {
          request = ctx.create<atfw::trade::SSTradeOrderGetOrderReq>();
        }
        *request->add_ticket_key() = atfw::trade_api::trade_ticket_meta_to_key(*order);
      }
    }
  }
  for (auto& destination : requests) {
    auto* response = ctx.create<atfw::trade::SSTradeOrderGetOrderRsp>();
    const auto result =
        RPC_AWAIT_CODE_RESULT(rpc::trade_order::get_order(ctx, destination.first, *destination.second, *response));
    if (result < 0 || response->result_code() < 0) {
      RPC_RETURN_CODE(result < 0 ? result : response->result_code());
    }
    const auto now = atfw::util::time::time_utility::now();
    for (const auto& detail : response->order_detail()) {
      auto iter = expected.find(detail.meta().trade_order_ticket_id());
      if (iter == expected.end() || !same_balance(*iter->second, detail.meta()) ||
          !is_trading(detail.meta(), now, sales_timeout) ||
          (detail.meta().has_sales_order() && detail.item_data().item_basic().type_id() != item_type)) {
        RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_INVAILD_DATA);
      }
      details.emplace(iter->first, &detail);
      expected.erase(iter);
    }
  }
  RPC_RETURN_CODE(expected.empty() ? 0 : PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_TICKET_NOT_FOUND);
}
}  // namespace trade_matchmaking
