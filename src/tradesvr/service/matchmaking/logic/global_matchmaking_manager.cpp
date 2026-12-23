// Copyright 2026 atframework

#include "logic/global_matchmaking_manager.h"

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/config/com.struct.trade.config.pb.h>
#include <protocol/config/trade_matchmaking.config.pb.h>
#include <protocol/pbdesc/com.const.pb.h>
#include <protocol/pbdesc/svr.const.err.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <config/excel/config_easy_api.h>
#include <config/excel/config_manager.h>
#include <config/logic_config.h>
#include <dispatcher/task_manager.h>
#include <gsl/select-gsl.h>
#include <logic/logic_server_setup.h>
#include <rpc/rpc_async_invoke.h>
#include <rpc/rpc_context.h>
#include <rpc/rpc_shared_message.h>
#include <rpc/trade_matchmaking/tradematchmakingservice.atfw.gen.h>
#include <rpc/trade_order/tradeorderservice.atfw.gen.h>
#include <time/time_utility.h>
#include <trade/sharding.h>
#include <utility/protobuf_mini_dumper.h>
#include <utility/random_engine.h>

#include <algorithm>
#include <chrono>
#include <iterator>
#include <limits>
#include <memory>

#if defined(PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS) && PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS
#  include <testing/unit_test_case_cleanup.h>
#  include <testing/unit_test_global_register.h>
#endif

#ifdef max
#  undef max
#endif

#ifdef min
#  undef min
#endif

namespace {
using atfw::util::time::time_utility;
using std::chrono::seconds;
using trade_matchmaking::duration;
using trade_matchmaking::fetch_all_orders_detail_map;
using trade_matchmaking::fetch_orders_meta;
using trade_matchmaking::get_order_server_id;
using trade_matchmaking::gm_recycle_product;
using trade_matchmaking::is_trading;
using trade_matchmaking::lock_type;
using trade_matchmaking::matches;
using trade_matchmaking::matchmaking_orders;
using trade_matchmaking::matchmaking_single_main_order_transaction;
using trade_matchmaking::order_batch;
using trade_matchmaking::order_details;
using trade_matchmaking::order_meta;
using trade_matchmaking::order_page;
using trade_matchmaking::order_pair;
using trade_matchmaking::orders;
using trade_matchmaking::price_bound;
using trade_matchmaking::product_key;
using trade_matchmaking::sort_orders_by_price_time;
constexpr auto kDiscoveryType =
    PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrMatchmakingFieldNumber;
constexpr auto kNoMatch = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MATCHMAKINT_QUICK_NOT_MATCHED;
constexpr auto kInternalError = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MATCHMAKINT_INTERAL_ERROR;
constexpr std::chrono::milliseconds kProductTimerTick{100};

static const atfw::trade::config::tradesvr_matchmaking_cfg& settings() {
  return logic_config::me()->get_server_instance_config<atfw::trade::config::tradesvr_matchmaking_cfg>();
}

static uint64_t get_product_main_node_id(const product_key& key) {
  auto node = atfw::trade_api::get_main_server_node_of_matchmaking(key);
  return node ? node->get_discovery_info().id() : 0;
}

static uint64_t get_product_next_replicated_node_id(uint64_t main) {
  auto* module = logic_server_last_common_module();
  if (module == nullptr) {
    return 0;
  }
  auto nodes = module->get_discovery_index_by_type(kDiscoveryType);
  if (!nodes) {
    return 0;
  }
  const auto local = logic_config::me()->get_local_server_id();
  const auto* ready = logic_hpa_discovery_select(kDiscoveryType, logic_hpa_discovery_select_mode::kReady);
  const auto& sorted = nodes->get_sorted_nodes(ready);
  if (sorted.size() < 2) {
    return 0;
  }
  auto next = nodes->lower_bound_sorted_nodes(local, {}, ready);
  if (next == sorted.end() || (*next)->get_discovery_info().id() != local) {
    return 0;
  }
  // 按节点 ID 升序转发，在末尾回绕，遇到主节点时停止。
  if (++next == sorted.end()) {
    next = sorted.begin();
  }
  const auto id = (*next)->get_discovery_info().id();
  return id == main || id == local ? 0 : id;
}

static bool busy() {
  return task_manager::me()->get_native_manager()->get_task_size() >= settings().global_task_count();
}

static int32_t check_order_valid(const order_meta& order, bool fixed) {
  const auto& key = order.trade_product_key();
  if (!atfw::trade_api::product_key_is_valid(key) || !order.has_purchase_order() ||
      order.purchase_order().is_fixed() != fixed || !is_trading(order, time_utility::now())) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_TICKET_INVAILD_DATA;
  }
  auto commodity = excel::get_ExcelTradeCommodity_by_id_market_id(key.trade_product_id(), key.trade_market_id());
  if (!commodity) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PRODUCT_NOT_FOUND_IN_TABLE;
  }
  if (!commodity->is_on_shelf()) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PRODUCT_NOT_ON_SHELF;
  }
  auto market = excel::get_ExcelTradeMarket_by_id(key.trade_market_id());
  if (!market) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MARKET_NOT_FOUND_IN_TABLE;
  }
  const auto type = fixed ? PROJECT_NAMESPACE_ID::config::EN_TRADE_TICKET_TYPE_FIXED
                          : PROJECT_NAMESPACE_ID::config::EN_TRADE_TICKET_TYPE_PURCHASE;
  if (market->market_type() != PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS ||
      std::find(market->ticket_type().begin(), market->ticket_type().end(), type) == market->ticket_type().end()) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_MARKET_TICKET_TYPE_NOT_MATCH;
  }
  if (!excel::get_ExcelTradeValidTime_by_id(commodity->order_valid_time())) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_VAILD_TIME_NOT_FOUND_IN_TABLE;
  }
  if (commodity->purchase_count_limit() > 0 &&
      order.purchase_order().left_item_count() > commodity->purchase_count_limit()) {
    return PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PURCHASE_COUNT_LIMIT;
  }
  return 0;
}

static time_t product_timer_tick(trade_matchmaking::time_point time) {
  return static_cast<time_t>(time.time_since_epoch() / kProductTimerTick);
}

static duration next_delay(bool traded) {
  if (traded) {
    return std::max<duration>(seconds{1}, protobuf_to_system_clock(settings().preorder_defalut_timer_delta_tick()));
  }
  auto delay = std::max<duration>(seconds{1}, protobuf_to_system_clock(settings().preorder_wait_timer_delta_tick()));
  const auto jitter = protobuf_to_system_clock(settings().preorder_wait_timer_delta_random_cfg());
  if (jitter > duration::zero()) {
    delay += duration{atfw::component::random_engine::random_between<duration::rep>(0, jitter.count())};
  }
  return delay;
}

}  // namespace

void global_matchmaking_manager::tick() {
  if (!is_ready()) {
    return;
  }
  const auto now = time_utility::now();
  bool recover = false;
  if (now >= next_distribution_check_) {
    next_distribution_check_ = now + seconds{1};
    auto* module = logic_server_last_common_module();
    const auto recovery_time = protobuf_to_system_clock(settings().preorder_no_task_recovery_time());
    recover = recovery_time > duration::zero() && running_preorders_ == 0 && now - last_preorder_time_ >= recovery_time;
    // 启动时本机可能尚未进入 Ready 列表，发现节点后再建立主节点的定时器。
    const bool missing_main = !products_.empty() && products_.begin()->second->main_node_id == 0 &&
                              get_product_main_node_id(products_.begin()->first) != 0;
    // 全量重建会替换节点集合，版本号可能保持不变。
    if (recover || missing_main ||
        (module != nullptr && (matchmaking_nodes_ != module->get_discovery_index_by_type(kDiscoveryType) ||
                               discovery_version_ != module->get_service_discovery_version(kDiscoveryType)))) {
      reload();
    }
  }
  preorder_check_product_timer_lost(now, recover);
  preorder_tick_for_timer(now);
}

int global_matchmaking_manager::init() {
  const int result = timers_.init(product_timer_tick(time_utility::now()));
  if (result < 0) {
    return result;
  }
  stopping_ = false;
  ready_ = false;
  transaction_client_ = trade_matchmaking::create_transaction_client();
  return transaction_client_ ? 0 : PROJECT_NAMESPACE_ID::err::EN_SYS_MALLOC;
}

void global_matchmaking_manager::ready() {
  ready_ = true;
  ready_time_ = time_utility::now() + protobuf_to_system_clock(settings().write_time_protect());
  reload();
}

void global_matchmaking_manager::reload() {
  if (!ready_ || stopping_) {
    return;
  }
  auto* module = logic_server_last_common_module();
  matchmaking_nodes_ = module == nullptr ? nullptr : module->get_discovery_index_by_type(kDiscoveryType);
  discovery_version_ = module == nullptr ? 0 : module->get_service_discovery_version(kDiscoveryType);
  last_preorder_time_ = time_utility::now();
  next_timer_check_ = last_preorder_time_ + protobuf_to_system_clock(settings().preorder_check_timer_lost_time());
  next_distribution_check_ = last_preorder_time_ + seconds{1};
  preorder_add_product_timers_by_cfg();
}

void global_matchmaking_manager::stop() {
  if (stopping_) {
    return;
  }
  stopping_ = true;
  ready_ = false;
  for (const auto& entry : products_) {
    preorder_remove_product_timer(*entry.second);
  }
  timers_ = product_timers{};
  products_.clear();
  matchmaking_nodes_.reset();
  transaction_client_.reset();
}

bool global_matchmaking_manager::is_stopped() const { return stopping_ && running_tasks_ == 0; }

bool global_matchmaking_manager::is_ready() const { return ready_ && !stopping_ && time_utility::now() >= ready_time_; }

global_matchmaking_manager::product_pointer global_matchmaking_manager::get_product_matchmaking_data(
    const product_key& key) const {
  auto iter = products_.find(key);
  return iter == products_.end() ? nullptr : iter->second;
}

bool global_matchmaking_manager::is_current_main(const product_matchmaking_data& product) const {
  return is_ready() && product.main_node_id != 0 && product.main_node_id == logic_config::me()->get_local_server_id() &&
         get_product_matchmaking_data(product.key).get() == &product &&
         get_product_main_node_id(product.key) == product.main_node_id;
}

rpc::result_code_type global_matchmaking_manager::matchmaking_orders_transaction(
    rpc::context& ctx, product_matchmaking_data& product, const matches& matched, uint64_t preorder_main,
    time_point fetch_deadline, bool& traded) {
  const bool quick = preorder_main == 0;
  if (matched.empty()) {
    RPC_RETURN_CODE(quick ? kNoMatch : 0);
  }
  auto commodity =
      excel::get_ExcelTradeCommodity_by_id_market_id(product.key.trade_product_id(), product.key.trade_market_id());
  auto market = excel::get_ExcelTradeMarket_by_id(product.key.trade_market_id());
  if (!market || !commodity) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_PRODUCT);
  }
  const auto sales_timeout = protobuf_to_system_clock(settings().sales_order_timeout_pre());
  order_details details;
  int32_t result =
      RPC_AWAIT_CODE_RESULT(fetch_all_orders_detail_map(ctx, matched, details, commodity->item_id(), sales_timeout));
  if (result < 0) {
    RPC_RETURN_CODE(result);
  }
  // 一笔事务包含一张主单和多张对手单。同一批中可能有多张主单共用一张对手单，依次提交。
  for (const auto& match : matched) {
    if (stopping_ || get_product_matchmaking_data(product.key).get() != &product ||
        (!quick && (product.main_node_id != preorder_main || get_product_main_node_id(product.key) != preorder_main))) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_MAINTENANCE);
    }
    bool unknown = false;
    const auto current = time_utility::now();
    if (current >= fetch_deadline) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PURCHASE_SYSTEM_BUSY);
    }
    const bool expired =
        std::any_of(match.pairs.begin(), match.pairs.end(), [current, sales_timeout](const order_pair& pair) {
          return !is_trading(*pair.sales, current, sales_timeout) || !is_trading(*pair.purchase, current);
        });
    if (expired) {
      result = kNoMatch;
    } else {
      result = RPC_AWAIT_CODE_RESULT(
          submit_order_transaction(ctx, match, details, market->currency_type(), fetch_deadline, unknown));
    }
    if (result == 0) {
      traded = true;
    }
    if (quick) {
      auto& item = *product.running.at(match.main->trade_order_ticket_id());
      item.done = true;
      item.decision_unknown = unknown;
      item.result.set_result_code(result);
      if (result == 0) {
        auto& info = *item.result.mutable_matchmaking_info();
        for (const auto& pair : match.pairs) {
          info.set_confirmation_price(info.confirmation_price() + pair.price());
          info.set_confirmation_count(info.confirmation_count() + pair.count);
        }
      }
    }
    if (result < 0 && (!quick || unknown)) {
      RPC_RETURN_CODE(result);
    }
  }
  RPC_RETURN_CODE(0);
}

rpc::result_code_type global_matchmaking_manager::submit_order_transaction(
    rpc::context& ctx, const trade_matchmaking::matched_order& match, const order_details& details, int32_t currency,
    time_point fetch_deadline, bool& decision_unknown) {
  auto client = transaction_client_;
  if (client == nullptr) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
  }
  // 快速购买、预购和回收共享事务并发上限。
  if (running_transactions_ >= settings().transaction_batch_task_count()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PURCHASE_SYSTEM_BUSY);
  }
  ++running_transactions_;
  auto finish = gsl::finally([this] { --running_transactions_; });
  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(matchmaking_single_main_order_transaction(
      ctx, *client, match, details, currency, protobuf_to_system_clock(settings().transaction_expired_time()),
      protobuf_to_system_clock(settings().sales_order_timeout_pre()), fetch_deadline, decision_unknown)));
}

// 快速购买
namespace {
static rpc::result_code_type cancel_fixed_purchase(rpc::context& ctx, const order_meta& order) {
  const auto server = get_order_server_id(order.trade_product_key().area_code(), order.slot_id(), order.type_case());
  if (server == 0) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
  }
  auto request = rpc::make_shared_message<atfw::trade::SSTradeOrderCancelOrderReq>(ctx);
  auto response = rpc::make_shared_message<atfw::trade::SSTradeOrderCancelOrderRsp>(ctx);
  *request->mutable_ticket_key() = atfw::trade_api::trade_ticket_meta_to_key(order);
  const auto& user = order.purchase_order().user_key();
  auto result = RPC_AWAIT_CODE_RESULT(
      rpc::trade_order::cancel_order(ctx, server, user.zone_id(), user.user_id(), *request, *response));
  RPC_RETURN_CODE(result < 0 ? result : response->result_code());
}

static size_t count_order_pairs(const matches& selected) {
  size_t count = 0;
  for (const auto& match : selected) {
    count += match.pairs.size();
  }
  return count;
}

static rpc::result_code_type quick_purchase_try_lock_ordersvr_prematch_orders(rpc::context& ctx, const orders& sales,
                                                                              const orders& purchases,
                                                                              order_batch& locked_sales) {
  const auto selected = matchmaking_orders(sales, purchases, true, settings().max_matched_order_count());
  orders candidates;
  candidates.reserve(count_order_pairs(selected));
  for (const auto& match : selected) {
    for (const auto& pair : match.pairs) {
      candidates.push_back(pair.sales);
    }
  }
  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(
      locked_sales.try_lock(ctx, candidates, protobuf_to_system_clock(settings().transaction_expired_time()),
                            protobuf_to_system_clock(settings().sales_order_timeout_pre()))));
}
}  // namespace

bool global_matchmaking_manager::product_matchmaking_data::is_no_sales_cached(int64_t budget, time_point now) const {
  const auto iter = no_sales_until.lower_bound(budget);
  return iter != no_sales_until.end() && iter->second > now;
}

void global_matchmaking_manager::product_matchmaking_data::record_no_sales(int64_t budget, time_point now,
                                                                           time_point until) {
  clear_expired_no_sales(now);
  if (until <= now) {
    return;
  }
  auto next = no_sales_until.lower_bound(budget);
  if (next != no_sales_until.end() && next->second >= until) {
    return;
  }

  // 只删除预算更低且不晚于新记录过期的连续区间。
  auto first = next;
  while (first != no_sales_until.begin() && std::prev(first)->second <= until) {
    --first;
  }
  if (first != next) {
    next = no_sales_until.erase(first, next);
  }
  no_sales_until.insert_or_assign(next, budget, until);
}

void global_matchmaking_manager::product_matchmaking_data::clear_expired_no_sales(time_point now) {
  while (!no_sales_until.empty() && no_sales_until.rbegin()->second <= now) {
    no_sales_until.erase(std::prev(no_sales_until.end()));
  }
}

rpc::result_code_type global_matchmaking_manager::quick_purchase_start_matchmaking_task(
    rpc::context& ctx, product_matchmaking_data& product, const std::shared_ptr<quick_purchase>& item) {
  const auto id = item->order.trade_order_ticket_id();
  product.pending.emplace(id, item);
  // 等待者只共享订单副本和结果。等待超时不会把 RPC 回包指针留给后续批次。
  while (!item->done && product.owner_task_id != 0) {
    auto owner = task_manager::me()->get_task(product.owner_task_id);
    if (task_type_trait::empty(owner) || product.owner_task_id == ctx.get_task_context().task_id) {
      product.pending.erase(id);
      RPC_RETURN_CODE(kInternalError);
    }
    const auto result = RPC_AWAIT_CODE_RESULT(rpc::wait_task(ctx, owner));
    if (result < 0 && !item->done) {
      product.pending.erase(id);
      RPC_RETURN_CODE(result);
    }
  }
  if (!item->done) {
    product.owner_task_id = ctx.get_task_context().task_id;
    // 整批接管等待队列的节点，订单地址不变。后续请求进入下一批。
    product.running.swap(product.pending);
    const auto result = RPC_AWAIT_CODE_RESULT(quick_purchase_matchmaking_internal(ctx, product));
    for (auto& entry : product.running) {
      auto& current = *entry.second;
      if (!current.done && result < 0) {
        current.result.set_result_code(result);
      }
      current.done = true;
    }
    product.running.clear();
    product.owner_task_id = 0;
  }
  RPC_RETURN_CODE(0);
}

rpc::result_code_type global_matchmaking_manager::quick_purchase_matchmaking_internal(
    rpc::context& ctx, product_matchmaking_data& product) {
  if (stopping_ || get_product_matchmaking_data(product.key).get() != &product) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_MAINTENANCE);
  }
  orders purchases;
  purchases.reserve(product.running.size());
  int64_t budget = 0;
  int64_t count = 0;
  const auto now = time_utility::now();
  for (const auto& entry : product.running) {
    const auto& order = entry.second->order;
    if (!is_trading(order, now)) {
      continue;
    }
    purchases.push_back(&order);
    budget = std::max(budget, order.purchase_order().left_price());
    count += std::min<int64_t>(order.purchase_order().left_item_count(),
                               settings().quick_purchase_fetch_sales_order_count());
  }
  if (purchases.empty()) {
    RPC_RETURN_CODE(kNoMatch);
  }
  sort_orders_by_price_time(purchases);
  const auto sales_timeout = protobuf_to_system_clock(settings().sales_order_timeout_pre());
  const auto limit = settings().max_matched_order_count();
  order_page page;
  const price_bound upper{budget, std::numeric_limits<int64_t>::max()};
  int32_t result = RPC_AWAIT_CODE_RESULT(
      fetch_orders_meta(ctx, product.key, lock_type::quick_sales, count, {}, upper, sales_timeout, page));
  if (result < 0) {
    RPC_RETURN_CODE(result);
  }
  if (page.tickets.empty()) {
    // 本页卖单可能全部被临期等条件过滤，只有查完所有分片才能缓存整批的预算上限。
    if (!page.has_more) {
      const auto until = now + protobuf_to_system_clock(settings().quick_purchase_no_sales_wait());
      product.record_no_sales(budget, time_utility::now(), until);
    }
    RPC_RETURN_CODE(kNoMatch);
  }
  order_batch sales(product.key, lock_type::quick_sales);
  result = RPC_AWAIT_CODE_RESULT(quick_purchase_try_lock_ordersvr_prematch_orders(ctx, page.tickets, purchases, sales));
  if (result == 0) {
    const auto matched = matchmaking_orders(sales.locked(), purchases, true, limit);
    bool traded = false;
    result = RPC_AWAIT_CODE_RESULT(matchmaking_orders_transaction(ctx, product, matched, 0, sales.deadline(), traded));
  }
  RPC_AWAIT_IGNORE_RESULT(sales.unlock(ctx));
  // 批次结果只交给未完成的买单。已有事务结果的买单保留各自的成交状态。
  if (page.incomplete && (result == 0 || result == kNoMatch)) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY);
  }
  RPC_RETURN_CODE(result);
}

rpc::result_code_type global_matchmaking_manager::matchmaking_for_publish_purchase_order(rpc::context& ctx,
                                                                                         const publish_request& request,
                                                                                         publish_response& response) {
  response.Clear();
  if (!is_ready()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_MAINTENANCE);
  }
  auto item = std::make_shared<quick_purchase>();
  item->order = request.order();
  // Lobby 发送的是发布时的快照，成交前仍须从订单服确认订单已生效、余量未变。
  if (item->order.ticket_state() == atfw::trade::EN_TRADE_ORDER_TICKET_STATE_UNPROCESSED) {
    item->order.set_ticket_state(atfw::trade::EN_TRADE_ORDER_TICKET_STATE_TRADING);
  }
  const auto& meta = item->order;
  const auto valid = check_order_valid(meta, request.is_fixed());
  if (valid < 0) {
    RPC_RETURN_CODE(valid);
  }
  auto product = get_product_matchmaking_data(meta.trade_product_key());
  if (!product) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_PRODUCT);
  }
  const auto id = meta.trade_order_ticket_id();
  if (product->pending.count(id) != 0 || product->running.count(id) != 0) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PURCHASE_SYSTEM_BUSY);
  }

  ++running_tasks_;
  auto finish = gsl::finally([&] { --running_tasks_; });
  auto& info = *item->result.mutable_matchmaking_info();
  info.set_origin_price(meta.purchase_order().left_price());
  info.set_origin_count(meta.purchase_order().left_item_count());
  item->result.set_result_code(kNoMatch);
  if (!busy() && !product->is_no_sales_cached(info.origin_price(), time_utility::now())) {
    const auto result = RPC_AWAIT_CODE_RESULT(quick_purchase_start_matchmaking_task(ctx, *product, item));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
  }

  response = item->result;
  if (response.result_code() < 0 && request.is_fixed() && !item->decision_unknown && !stopping_) {
    const auto result = RPC_AWAIT_CODE_RESULT(cancel_fixed_purchase(ctx, meta));
    if (result < 0) {
      FCTXLOGERROR(ctx, "Cancel fixed purchase {} failed with {}", id, result);
      RPC_RETURN_CODE(kInternalError);
    }
  }
  RPC_RETURN_CODE(response.result_code());
}

// 预购调度
void global_matchmaking_manager::preorder_add_product_timers_by_cfg() {
  const auto& group = excel::get_current_config_group();
  const auto now = time_utility::now();
  const auto local = logic_config::me()->get_local_server_id();
  for (const auto& market : excel::get_ExcelTradeMarket_all_of_id(group)) {
    if (!market.second ||
        market.second->market_type() != PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS) {
      continue;
    }
    auto products = excel::get_ExcelTradeCommodity_by_market_id(group, market.second->id());
    if (!products) {
      continue;
    }
    for (const auto& commodity : *products) {
      if (!commodity || !commodity->is_on_shelf()) {
        continue;
      }
      for (auto area : logic_config::me()->get_logic_cfg().trade().available_area_code()) {
        product_key key;
        key.set_area_code(area);
        key.set_trade_market_id(market.second->id());
        key.set_trade_product_id(commodity->id());
        init_product_matchmaking_data(key, local, now);
      }
    }
  }

  // 配置扫描期间只增补和更新，扫描完成后再移除已下架或不再属于本服的商品。
  for (auto iter = products_.begin(); iter != products_.end();) {
    auto& product = *iter->second;
    if (product.seen_in_config) {
      product.seen_in_config = false;
      ++iter;
    } else {
      remove_product_not_main_node_old_recycle_and_timer(product);
      iter = products_.erase(iter);
    }
  }
}

void global_matchmaking_manager::init_product_matchmaking_data(const product_key& key, uint64_t local, time_point now) {
  auto& product = products_[key];
  if (!product) {
    product = std::make_shared<product_matchmaking_data>(key, ready_products_);
  }
  product->seen_in_config = true;
  product->main_node_id = get_product_main_node_id(key);
  if (local == 0 || local != product->main_node_id) {
    remove_product_not_main_node_old_recycle_and_timer(*product);
    return;
  }

  // 继续担任主节点时保留回收额度、保护期和原定的撮合时间。
  if (!product->recycle) {
    product->recycle = std::make_shared<gm_recycle_product>(key);
    product->recycle_ready_time = now + protobuf_to_system_clock(settings().recycle_system_wait_protect_time());
  } else if (preorder_has_product_timer(*product) || product->owner_task_id != 0) {
    return;
  }
  preorder_insert_product_timer(product, std::max(ready_time_, now));
}

void global_matchmaking_manager::remove_product_not_main_node_old_recycle_and_timer(product_matchmaking_data& product) {
  preorder_remove_product_timer(product);
  product.recycle.reset();
}

void global_matchmaking_manager::preorder_tick_for_timer(time_point now) {
  // 时间轮一次取出所有到期商品，超过本轮派发上限的商品留在队列中。
  timers_.tick(product_timer_tick(now));
  for (uint32_t count = 0; count < settings().preorder_batch_product_count() && !ready_products_.empty(); ++count) {
    if (running_preorders_ >= settings().preorder_product_batch_task_count() || busy()) {
      break;
    }
    auto product = ready_products_.front();
    preorder_remove_product_timer(*product);
    // 超出时间轮量程的定时器分段挂载，实际派发以原始截止时间为准。
    if (product->timer_deadline > now) {
      preorder_insert_product_timer(product, product->timer_deadline);
      continue;
    }
    if (!is_current_main(*product) || product->owner_task_id != 0 || !product->pending.empty()) {
      preorder_insert_product_timer(product, now + next_delay(true));
      continue;
    }
    ++running_tasks_;
    ++running_preorders_;
    last_preorder_time_ = now;
    auto job = rpc::async_invoke(
        "global_matchmaking_manager.tick", "trade.preorder",
        [this, product](rpc::context& ctx) -> rpc::result_code_type {
          bool traded = false;
          auto finish = gsl::finally([&] {
            --running_preorders_;
            --running_tasks_;
            if (product->owner_task_id == ctx.get_task_context().task_id) {
              product->owner_task_id = 0;
            }
            preorder_process_product_timer_for_main_node(product, traded);
          });
          product->owner_task_id = ctx.get_task_context().task_id;
          auto request = rpc::make_shared_message<preorder_request>(ctx);
          *request->mutable_trade_product_key() = product->key;
          request->set_main_node_id(product->main_node_id);
          const auto result =
              RPC_AWAIT_CODE_RESULT(preorder_matchmaking_for_single_product(ctx, *product, *request, traded));
          if (result < 0) {
            FCTXLOGERROR(ctx, "Preorder product {} failed with {}", product->key.trade_product_id(), result);
          }
          RPC_RETURN_CODE(result);
        });
    if (job.is_error()) {
      --running_preorders_;
      --running_tasks_;
      preorder_process_product_timer_for_main_node(product, false);
      FWLOGERROR("Cannot start preorder task for product {}, result {}", product->key.trade_product_id(),
                 *job.get_error());
    }
  }
}

void global_matchmaking_manager::preorder_process_product_timer_for_main_node(const product_pointer& product,
                                                                              bool traded) {
  if (stopping_ || get_product_matchmaking_data(product->key) != product || !product->recycle) {
    return;
  }
  const auto now = time_utility::now();
  auto next = now + next_delay(traded);
  // 先比较 Unix 秒，避免将远期指令直接转成系统时钟时溢出。
  const auto change = product->recycle->next_running_time(time_utility::get_now());
  if (change > 0 && change <= std::chrono::duration_cast<seconds>(next.time_since_epoch()).count()) {
    next = time_point{seconds{change}};
  }
  if (product->recycle_ready_time > now) {
    next = std::min(next, product->recycle_ready_time);
  }
  preorder_insert_product_timer(product, next);
}

bool global_matchmaking_manager::preorder_has_product_timer(const product_matchmaking_data& product) const {
  return !product.timer.expired() || product.ready_position != ready_products_.end();
}

void global_matchmaking_manager::preorder_insert_product_timer(const product_pointer& product, time_point time) {
  if (preorder_has_product_timer(*product)) {
    if (product->timer_deadline <= time) {
      return;
    }
    preorder_remove_product_timer(*product);
  }
  product->timer_deadline = time;
  if (time > time_utility::now()) {
    // 当前时间向下取整，截止时间向上取整，避免在 100ms 边界之前触发。
    auto deadline = product_timer_tick(time);
    if (kProductTimerTick * deadline < time.time_since_epoch()) {
      ++deadline;
    }
    const auto delta = std::min(deadline - timers_.get_last_tick(), product_timers::get_max_tick_distance());
    const int result = timers_.add_timer(
        delta, [this, product](time_t, const product_timers::timer_t&) { preorder_enqueue_product(product); }, nullptr,
        &product->timer);
    if (result == 0) {
      return;
    }
    FWLOGERROR("Cannot schedule preorder timer for product {}, result {}", product->key.trade_product_id(), result);
  }
  preorder_enqueue_product(product);
}

void global_matchmaking_manager::preorder_enqueue_product(const product_pointer& product) {
  product->timer.reset();
  product->ready_position = ready_products_.insert(ready_products_.end(), product);
}

void global_matchmaking_manager::preorder_remove_product_timer(product_matchmaking_data& product) {
  auto timer = product.timer.lock();
  if (timer != nullptr) {
    product_timers::remove_timer(*timer);
    product.timer.reset();
  }
  if (product.ready_position != ready_products_.end()) {
    ready_products_.erase(product.ready_position);
    product.ready_position = ready_products_.end();
  }
}

void global_matchmaking_manager::preorder_check_product_timer_lost(time_point now, bool recover) {
  if (recover || now >= next_timer_check_) {
    next_timer_check_ =
        now + std::max<duration>(seconds{1}, protobuf_to_system_clock(settings().preorder_check_timer_lost_time()));
    for (const auto& entry : products_) {
      const auto& product = entry.second;
      product->clear_expired_no_sales(now);
      if (product->recycle && (recover || !preorder_has_product_timer(*product)) && product->owner_task_id == 0 &&
          is_current_main(*product)) {
        preorder_insert_product_timer(product, now);
      }
    }
  }
}

// 主从节点按价格和订单号分段撮合
rpc::result_code_type global_matchmaking_manager::matchmaking_main_notify_replicated(rpc::context& ctx,
                                                                                     const preorder_request& request) {
  if (!is_ready()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_MAINTENANCE);
  }
  if (request.ttl() >= settings().preorder_max_ttl()) {
    RPC_RETURN_CODE(0);
  }
  auto product = get_product_matchmaking_data(request.trade_product_key());
  if (!product || request.main_node_id() == 0 || product->main_node_id != request.main_node_id() ||
      get_product_main_node_id(product->key) != request.main_node_id() ||
      request.main_node_id() == logic_config::me()->get_local_server_id()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
  }
  if (product->owner_task_id != 0 || busy()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PURCHASE_SYSTEM_BUSY);
  }
  ++running_tasks_;
  product->owner_task_id = ctx.get_task_context().task_id;
  auto finish = gsl::finally([&] {
    --running_tasks_;
    product->owner_task_id = 0;
  });
  bool traded = false;
  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(preorder_matchmaking_for_single_product(ctx, *product, request, traded)));
}

rpc::result_code_type global_matchmaking_manager::preorder_matchmaking_for_single_product(
    rpc::context& ctx, product_matchmaking_data& product, const preorder_request& request, bool& traded) {
  const auto count = settings().preorder_sales_order_fetch_count();
  const auto sales_timeout = protobuf_to_system_clock(settings().sales_order_timeout_pre());
  const price_bound lower{request.sales_order_bound().price(), request.sales_order_bound().trade_order_ticket_id()};
  const price_bound upper{request.purchase_order_bound().price(),
                          request.purchase_order_bound().trade_order_ticket_id()};
  // 1. 拉取本页卖单。
  order_page sales_page;
  auto result = RPC_AWAIT_CODE_RESULT(
      fetch_orders_meta(ctx, product.key, lock_type::preorder_sales, count, lower, {}, sales_timeout, sales_page));
  if (result < 0 || sales_page.tickets.empty()) {
    RPC_RETURN_CODE(result);
  }

  // 2. 主节点先回收（系统回收）符合条件的卖单，剩余卖单继续普通撮合。
  if (is_current_main(product)) {
    result =
        RPC_AWAIT_CODE_RESULT(preorder_matchmaking_for_recycle_sales_orders(ctx, product, sales_page.tickets, traded));
    if (result < 0 || sales_page.tickets.empty()) {
      RPC_RETURN_CODE(result);
    }
  }

  // 3. 以最低卖价为下界，按买单游标倒序拉取。
  order_page purchase_page;
  const price_bound minimum{sales_page.tickets.front()->sales_order().unit_price(), 0};
  result = RPC_AWAIT_CODE_RESULT(fetch_orders_meta(ctx, product.key, lock_type::preorder_purchase, count, minimum,
                                                   upper, sales_timeout, purchase_page));
  if (result < 0 || purchase_page.tickets.empty()) {
    RPC_RETURN_CODE(result);
  }

  // 4. 对本页买卖单做两阶段撮合。
  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(
      preorder_matchmaking_for_sales_purchase_orders(ctx, product, request, sales_page, purchase_page, traded)));
}

namespace {
static rpc::result_code_type preorder_notify_next_replicated_node(
    rpc::context& ctx, const global_matchmaking_manager::preorder_request& request, const order_page& sales_page,
    const order_page& purchase_page) {
  // 不完整的页尾不能作为全局游标，下一轮从头查询恢复就绪的分片。
  if (sales_page.incomplete || purchase_page.incomplete) {
    RPC_RETURN_CODE(0);
  }
  // 卖单从下一条开始，买单倒序使用本页最小键作为开区间上界。
  if (!sales_page.has_more || !purchase_page.has_more || sales_page.next.first <= 0 ||
      request.ttl() + 1 >= settings().preorder_max_ttl()) {
    RPC_RETURN_CODE(0);
  }
  const auto next = get_product_next_replicated_node_id(request.main_node_id());
  if (next == 0) {
    RPC_RETURN_CODE(0);
  }
  auto notify = rpc::make_shared_message<global_matchmaking_manager::preorder_request>(ctx);
  *notify->mutable_trade_product_key() = request.trade_product_key();
  notify->set_main_node_id(request.main_node_id());
  notify->set_ttl(request.ttl() + 1);
  notify->mutable_sales_order_bound()->set_price(sales_page.next.first);
  notify->mutable_sales_order_bound()->set_trade_order_ticket_id(sales_page.next.second);
  notify->mutable_purchase_order_bound()->set_price(purchase_page.next.first);
  notify->mutable_purchase_order_bound()->set_trade_order_ticket_id(purchase_page.next.second);
  auto response = rpc::make_shared_message<atfw::trade::SSMatchMakingNotifyProductReplicatedProcessRsp>(ctx);
  const auto sent = RPC_AWAIT_CODE_RESULT(
      rpc::trade_matchmaking::matchmaking_main_notify_replicated(ctx, next, *notify, *response, true));
  if (sent < 0) {
    FCTXLOGWARNING(ctx, "Notify matchmaking replica {} failed with {}", next, sent);
  }
  RPC_RETURN_CODE(sent);
}

static rpc::result_code_type preorder_try_lock_ordersvr_prematch_orders(rpc::context& ctx, const orders& sales,
                                                                        const orders& purchases,
                                                                        order_batch& locked_sales,
                                                                        order_batch& locked_purchases) {
  const auto selected = matchmaking_orders(sales, purchases, false, settings().max_matched_order_count());
  if (selected.empty()) {
    RPC_RETURN_CODE(0);
  }
  orders sales_candidates;
  orders purchase_candidates;
  sales_candidates.reserve(selected.size());
  purchase_candidates.reserve(count_order_pairs(selected));
  for (const auto& match : selected) {
    sales_candidates.push_back(match.main);
    for (const auto& pair : match.pairs) {
      purchase_candidates.push_back(pair.purchase);
    }
  }
  const auto timeout = protobuf_to_system_clock(settings().transaction_expired_time());
  const auto sales_timeout = protobuf_to_system_clock(settings().sales_order_timeout_pre());
  const auto result = RPC_AWAIT_CODE_RESULT(locked_sales.try_lock(ctx, sales_candidates, timeout, sales_timeout));
  if (result < 0 || locked_sales.locked().empty()) {
    RPC_RETURN_CODE(result);
  }
  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(locked_purchases.try_lock(ctx, purchase_candidates, timeout, sales_timeout)));
}
}  // namespace

rpc::result_code_type global_matchmaking_manager::preorder_matchmaking_for_sales_purchase_orders(
    rpc::context& ctx, product_matchmaking_data& product, const preorder_request& request, const order_page& sales_page,
    const order_page& purchase_page, bool& traded) {
  // 第一阶段根据预撮合结果向订单服申请卖单锁和买单锁。
  order_batch sales(product.key, lock_type::preorder_sales);
  order_batch purchases(product.key, lock_type::preorder_purchase);
  auto result = RPC_AWAIT_CODE_RESULT(
      preorder_try_lock_ordersvr_prematch_orders(ctx, sales_page.tickets, purchase_page.tickets, sales, purchases));
  if (result == 0 && !sales.locked().empty() && !purchases.locked().empty() && !stopping_ &&
      product.main_node_id == request.main_node_id() &&
      get_product_main_node_id(product.key) == request.main_node_id()) {
    RPC_AWAIT_IGNORE_RESULT(preorder_notify_next_replicated_node(ctx, request, sales_page, purchase_page));

    // 第二阶段只使用订单服成功锁定的最新余量，重新撮合并提交事务。
    const auto matched =
        matchmaking_orders(sales.locked(), purchases.locked(), false, settings().max_matched_order_count());
    result = RPC_AWAIT_CODE_RESULT(matchmaking_orders_transaction(
        ctx, product, matched, request.main_node_id(), std::min(sales.deadline(), purchases.deadline()), traded));
  }
  RPC_AWAIT_IGNORE_RESULT(purchases.unlock(ctx));
  RPC_AWAIT_IGNORE_RESULT(sales.unlock(ctx));
  RPC_RETURN_CODE(result);
}

// 主节点回收
namespace {
static matches preorder_check_recycle_sales_orders(const gm_recycle_product::time_info& active, const orders& sales,
                                                   orders* unmatched) {
  matches selected;
  int64_t remaining = active.left_count();
  // 拉取和加锁后的卖单都按价格升序排列。回收价格区间包含两端，最高价为 0 表示不限。
  const auto first =
      std::lower_bound(sales.begin(), sales.end(), std::max<int64_t>(1, active.min_price()),
                       [](const order_meta* sale, int64_t price) { return sale->sales_order().unit_price() < price; });
  const auto last = active.max_price() > 0 ? std::upper_bound(first, sales.end(), active.max_price(),
                                                              [](int64_t price, const order_meta* sale) {
                                                                return price < sale->sales_order().unit_price();
                                                              })
                                           : sales.end();
  selected.reserve(static_cast<size_t>(std::min<int64_t>(last - first, remaining)));
  auto iter = first;
  for (; iter != last && remaining > 0; ++iter) {
    const auto* sale = *iter;
    const auto price = sale->sales_order().unit_price();
    // 单笔付款不能溢出，未回收的部分留给下一轮。
    const auto count =
        std::min({remaining, sale->sales_order().left_item_count(), std::numeric_limits<int64_t>::max() / price});
    selected.push_back({sale, {{sale, nullptr, count}}});
    remaining -= count;
  }
  if (unmatched != nullptr && !selected.empty()) {
    unmatched->reserve(sales.size() - selected.size());
    unmatched->insert(unmatched->end(), sales.begin(), first);
    unmatched->insert(unmatched->end(), iter, sales.end());
  }
  return selected;
}
}  // namespace

rpc::result_code_type global_matchmaking_manager::preorder_matchmaking_for_recycle_sales_orders(
    rpc::context& ctx, product_matchmaking_data& product, orders& sales, bool& traded) {
  auto recycle = product.recycle;
  if (!recycle || time_utility::now() < product.recycle_ready_time) {
    RPC_RETURN_CODE(0);
  }
  int32_t result = RPC_AWAIT_CODE_RESULT(recycle->db_load(ctx));
  if (result < 0) {
    RPC_RETURN_CODE(result);
  }
  const auto* active = recycle->get_running(time_utility::get_now());
  if (active == nullptr || !is_current_main(product) || product.recycle != recycle) {
    RPC_RETURN_CODE(0);
  }

  orders unmatched;
  const auto selected = preorder_check_recycle_sales_orders(*active, sales, &unmatched);
  if (selected.empty()) {
    RPC_RETURN_CODE(0);
  }
  sales.swap(unmatched);
  orders candidates;
  candidates.reserve(selected.size());
  for (const auto& match : selected) {
    candidates.push_back(match.main);
  }
  order_batch locked(product.key, lock_type::preorder_sales);
  result = RPC_AWAIT_CODE_RESULT(locked.try_lock(ctx, candidates,
                                                 protobuf_to_system_clock(settings().transaction_expired_time()),
                                                 protobuf_to_system_clock(settings().sales_order_timeout_pre())));
  if (result == 0 && !locked.locked().empty() && is_current_main(product) && product.recycle == recycle &&
      recycle->get_running(time_utility::get_now()) == active) {
    result = RPC_AWAIT_CODE_RESULT(preorder_recycle_sales_order_transaction(ctx, product, locked, traded));
  }
  RPC_AWAIT_IGNORE_RESULT(locked.unlock(ctx));
  RPC_RETURN_CODE(result);
}

rpc::result_code_type global_matchmaking_manager::preorder_recycle_sales_order_transaction(
    rpc::context& ctx, product_matchmaking_data& product, const order_batch& sales, bool& traded) {
  auto recycle = product.recycle;
  auto* active = recycle->get_running(time_utility::get_now());
  if (active == nullptr) {
    RPC_RETURN_CODE(0);
  }
  const auto fetch_deadline = sales.deadline();
  const auto selected = preorder_check_recycle_sales_orders(*active, sales.locked(), nullptr);
  if (selected.empty()) {
    RPC_RETURN_CODE(0);
  }
  auto commodity =
      excel::get_ExcelTradeCommodity_by_id_market_id(product.key.trade_product_id(), product.key.trade_market_id());
  auto market = excel::get_ExcelTradeMarket_by_id(product.key.trade_market_id());
  if (!market || !commodity) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_PRODUCT);
  }
  order_details details;
  const auto sales_timeout = protobuf_to_system_clock(settings().sales_order_timeout_pre());
  int32_t result =
      RPC_AWAIT_CODE_RESULT(fetch_all_orders_detail_map(ctx, selected, details, commodity->item_id(), sales_timeout));
  if (result < 0) {
    RPC_RETURN_CODE(result);
  }
  for (const auto& match : selected) {
    if (!is_current_main(product) || product.recycle != recycle || time_utility::now() >= fetch_deadline ||
        recycle->get_running(time_utility::get_now()) != active ||
        !is_trading(*match.main, time_utility::now(), sales_timeout)) {
      break;
    }
    // 先以 CAS 预扣额度。明确未成交才退回，协调者决议未知时避免重复回收。
    const int64_t count = match.pairs.front().count;
    active->set_left_count(active->left_count() - count);
    result = RPC_AWAIT_CODE_RESULT(recycle->db_save(ctx));
    if (result < 0) {
      RPC_RETURN_CODE(result);
    }
    bool unknown = false;
    if (is_current_main(product) && product.recycle == recycle && time_utility::now() < fetch_deadline &&
        is_trading(*match.main, time_utility::now(), sales_timeout)) {
      result = RPC_AWAIT_CODE_RESULT(
          submit_order_transaction(ctx, match, details, market->currency_type(), fetch_deadline, unknown));
    } else {
      result = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE;
    }
    if (result < 0) {
      if (!unknown) {
        active->set_left_count(active->left_count() + count);
        const auto restored = RPC_AWAIT_CODE_RESULT(recycle->db_save(ctx));
        if (restored < 0) {
          RPC_RETURN_CODE(restored);
        }
      }
      RPC_RETURN_CODE(result);
    }
    traded = true;
  }
  RPC_RETURN_CODE(0);
}

rpc::result_code_type global_matchmaking_manager::gm_do_on_off_recycle_product(
    rpc::context& ctx, const atfw::trade::SSMatchMakingDoOnOffRecycleProductReq& request) {
  const auto& key = request.trade_product_key();
  if (!atfw::trade_api::product_key_is_valid(key)) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_PRODUCT);
  }
  if (!is_ready()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_MAINTENANCE);
  }
  auto product = get_product_matchmaking_data(key);
  if (!product) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_PRODUCT);
  }
  if (!is_current_main(*product) || !product->recycle || time_utility::now() < product->recycle_ready_time) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
  }
  if (product->owner_task_id != 0) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PURCHASE_SYSTEM_BUSY);
  }
  ++running_tasks_;
  product->owner_task_id = ctx.get_task_context().task_id;
  auto finish = gsl::finally([&] {
    product->owner_task_id = 0;
    --running_tasks_;
  });
  auto recycle = product->recycle;
  int32_t result = RPC_AWAIT_CODE_RESULT(recycle->db_load(ctx));
  if (result < 0) {
    RPC_RETURN_CODE(result);
  }
  if (!is_current_main(*product) || product->recycle != recycle) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE);
  }
  result = recycle->process_gm_cmd(request, time_utility::get_now());
  if (result < 0) {
    RPC_RETURN_CODE(result);
  }
  result = RPC_AWAIT_CODE_RESULT(recycle->db_save(ctx));
  if (result == 0 && is_current_main(*product)) {
    preorder_insert_product_timer(product, time_utility::now());
  }
  RPC_RETURN_CODE(result);
}

#if defined(PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS) && PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS
namespace {
ATFW_SERVER_FRAME_TESTING_SETUP(tradesvr_matchmaking_cleanup_registered) {
  server_frame_unit_test_register_case_cleanup("tradesvr-matchmaking.manager", kUnitTestCaseCleanupLevelBusiness, [] {
    if (!global_matchmaking_manager::is_instance_destroyed()) {
      global_matchmaking_manager::me()->stop();
    }
  });
}
}  // namespace
#endif
