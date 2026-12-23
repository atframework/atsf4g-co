// Copyright 2026 atframework

#include "logic/global_price_manager.h"

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/config/com.struct.trade.config.pb.h>
#include <protocol/config/trade_price.config.pb.h>
#include <protocol/pbdesc/com.const.pb.h>
#include <protocol/pbdesc/svr.const.err.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <config/excel/config_easy_api.h>
#include <config/excel/config_manager.h>
#include <config/excel_config_trade_market_index.h>
#include <config/logic_config.h>
#include <gsl/select-gsl.h>
#include <logic/logic_server_setup.h>
#include <rpc/db/local_db_interface.atfw.gen.h>
#include <rpc/rpc_async_invoke.h>
#include <rpc/rpc_shared_message.h>
#include <rpc/rpc_utils.h>
#include <rpc/trade_order/tradeorderservice.atfw.gen.h>
#include <rpc/trade_price/tradepriceservice.atfw.gen.h>
#include <time/time_utility.h>
#include <trade/sharding.h>

#include <algorithm>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if defined(PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS) && PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS
#  include <testing/unit_test_case_cleanup.h>
#  include <testing/unit_test_global_register.h>
#endif

namespace {
using atfw::util::time::time_utility;
using product_key = atfw::trade::DTradeMarketProductKey;
using price_key = atfw::trade::DTradeStandardPriceKey;
using price_summary = atfw::trade::trade_product_standard_price_summary;
using price_info = atfw::trade::trade_product_standard_price_info;
using order_type = atfw::trade::DTradeOrderTicketMeta;
using selector = PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg;
namespace pool_table = rpc::db::table_trade_product_price_pool;
namespace config = PROJECT_NAMESPACE_ID::config;
namespace trade = atfw::trade_api;

constexpr int32_t kUnavailable = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_SERVICE_UNAVAILABLE;
constexpr int32_t kMaxForwards = 2;
constexpr int64_t kRetrySeconds = 1;
constexpr int32_t kPercent = 100;

static const atfw::trade::config::tradesvr_price_cfg& settings() {
  return logic_config::me()->get_server_instance_config<atfw::trade::config::tradesvr_price_cfg>();
}

static uint64_t owner(const product_key& product) {
  const auto slot = atfw::trade_api::get_standard_price_controller_slot_id(product);
  if (slot <= 0) {
    return 0;
  }
  const auto node = atfw::trade_api::get_server_node_of_standard_price_controller_slot(product.area_code(), slot);
  return node ? node->get_discovery_info().id() : 0;
}

static product_key market_product(const price_key& key, int32_t market) {
  product_key result;
  result.set_area_code(key.area_code());
  result.set_trade_market_id(market);
  result.set_trade_product_id(key.trade_product_id());
  return result;
}

struct deal_totals {
  int64_t total_count = 0;
  int64_t total_price = 0;
  std::vector<int64_t> extra_prices;
  int64_t max_price = 0;
  int64_t min_price = 0;

  bool add(const atfw::trade::trade_product_local_deal_statistics& deals) {
    if (deals.total_count() < 0 || deals.total_price() < 0) {
      return false;
    }
    if (deals.total_count() > 0) {
      total_count += deals.total_count();
      if (deals.total_price() > std::numeric_limits<int64_t>::max() - total_price) {
        extra_prices.push_back(deals.total_price());
      } else {
        total_price += deals.total_price();
      }
      max_price = std::max(max_price, deals.max_price());
      if (deals.min_price() > 0 && (min_price == 0 || deals.min_price() < min_price)) {
        min_price = deals.min_price();
      }
    }
    return true;
  }

  int64_t average_price() const {
    if (total_count <= 0) {
      return 0;
    }
    // 只有金额超出 int64 才分段求均价。把余数带到下一段，避免逐段取整丢失精度。
    const auto count = static_cast<uint64_t>(total_count);
    uint64_t amount = static_cast<uint64_t>(total_price);
    uint64_t average = 0;
    for (auto price : extra_prices) {
      average += amount / count;
      amount = (amount % count) + static_cast<uint64_t>(price);
    }
    return static_cast<int64_t>(average + (amount / count));
  }

  void save(price_info& info) const {
    info.set_total_price(extra_prices.empty() ? total_price : std::numeric_limits<int64_t>::max());
    info.set_total_count(total_count);
    info.set_max_price(max_price);
    info.set_min_price(min_price);
  }
};

// 先除后乘，余数小于 100，与 int32 百分比相乘不会溢出。
static int64_t percentage_of(int64_t value, int32_t percent) {
  if (percent <= 0) {
    return 0;
  }
  const auto whole = value / kPercent;
  const auto fraction = (value % kPercent) * percent / kPercent;
  const auto limit = std::numeric_limits<int64_t>::max();
  if (whole > (limit - fraction) / percent) {
    return limit;
  }
  return (whole * percent) + fraction;
}

static int64_t calculate_price(const config::ExcelTradeCommodity& commodity, int64_t previous,
                               const deal_totals& deals) {
  if (previous <= 0) {
    previous = commodity.price_def();
  }
  switch (commodity.price_method()) {
    case config::EN_TRADE_PRICE_METHOD_LOCK_BY_CONFIG:
      return commodity.price_locked() <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())
                 ? static_cast<int64_t>(commodity.price_locked())
                 : 0;
    case config::EN_TRADE_PRICE_METHOD_LOCK:
      return previous;
    case config::EN_TRADE_PRICE_METHOD_AUTO:
      break;
    default:
      return 0;
  }
  const auto average = deals.average_price();
  if (average == 0 || previous <= 0 || average == previous) {
    return previous;
  }
  const int32_t coefficient =
      excel::trade_market_index_get_trade_amount_coefficient(commodity.trade_amount_coefficient(), deals.total_count);
  if (coefficient <= 0) {
    return previous;
  }
  if (average > previous) {
    const auto increase = std::min(percentage_of(average - previous, coefficient),
                                   percentage_of(previous, commodity.increse_percentage_limit()));
    return increase > std::numeric_limits<int64_t>::max() - previous ? 0 : previous + increase;
  }
  // 降价幅度先按绝对值截断，再从原价扣除。价格下限则对原价乘剩余百分比后截断。
  const auto decrease = percentage_of(previous - average, coefficient);
  const auto limit = std::max<int32_t>(0, commodity.decrease_percentage_limit());
  const auto minimum = percentage_of(previous, kPercent - limit);
  return std::max(previous - decrease, minimum);
}

struct order_slot {
  product_key product;
  int32_t type;
  int32_t slot;
  uint64_t server;
  bool collect;
};

static bool append_slots(std::vector<order_slot>& slots, const product_key& product, int32_t type, bool collect,
                         size_t count, int32_t (*slot_id)(const product_key&, size_t),
                         atfw::atapp::etcd_discovery_node::ptr_t (*resolve)(int32_t, int32_t)) {
  std::set<int32_t> unique;
  for (size_t i = 0; i < count; ++i) {
    const int32_t slot = slot_id(product, i);
    if (!unique.insert(slot).second) {
      continue;
    }
    const auto node = resolve(product.area_code(), slot);
    if (!node || slot <= 0) {
      return false;
    }
    slots.push_back({product, type, slot, node->get_discovery_info().id(), collect});
  }
  return !unique.empty();
}

// 同质化交易的买卖双方都需要新价，只有卖方成交计入均价。
static bool get_order_slots(const price_key& key, std::vector<order_slot>& slots) {
  const auto* markets = excel::get_trade_product_sharing_market_by_calculate_pool_id_and_product_id(
      key.price_pool_id(), key.trade_product_id());
  if (markets == nullptr) {
    return false;
  }
  for (auto market_id : *markets) {
    const auto product = market_product(key, market_id);
    const auto market = excel::get_ExcelTradeMarket_by_id(market_id);
    const auto commodity = excel::get_ExcelTradeCommodity_by_id_market_id(key.trade_product_id(), market_id);
    if (!market || !commodity) {
      return false;
    }
    if (market->market_type() == config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS) {
      if (!append_slots(slots, product, order_type::kSalesOrder, commodity->is_calculate_standard_price(),
                        trade::get_sales_slot_count(product), trade::get_sales_slot_id,
                        trade::get_server_node_of_sales_slot) ||
          !append_slots(slots, product, order_type::kPurchaseOrder, false, trade::get_purchase_slot_count(product),
                        trade::get_purchase_slot_id, trade::get_server_node_of_purchase_slot)) {
        return false;
      }
    } else if (market->market_type() == config::EN_TRADE_MARKET_TYPE_AUCTION) {
      if (!append_slots(slots, product, order_type::kAuctionOrder, commodity->is_calculate_standard_price(),
                        trade::get_auction_slot_count(product), trade::get_auction_slot_id,
                        trade::get_server_node_of_auction_slot)) {
        return false;
      }
    } else {
      return false;
    }
  }
  return !slots.empty();
}

static rpc::result_code_type collect(rpc::context& ctx, const std::vector<order_slot>& slots, int64_t cycle,
                                     deal_totals& total) {
  std::unordered_set<dispatcher_await_options> waiters;
  std::unordered_map<uint64_t, atframework::SSMsg> replies;
  std::set<std::tuple<int32_t, int32_t, int32_t>> expected;
  int32_t result = 0;
  for (const auto& slot : slots) {
    if (!slot.collect) {
      continue;
    }
    auto request = rpc::make_shared_message<atfw::trade::SSTradeOrderGetProductStatisticsReq>(ctx);
    auto response = rpc::make_shared_message<atfw::trade::SSTradeOrderGetProductStatisticsRsp>(ctx);
    *request->mutable_product_key() = slot.product;
    request->set_order_type(slot.type);
    request->set_slot_id(slot.slot);
    request->set_calculate_cycle_idx(cycle);
    auto options = dispatcher_make_default<dispatcher_await_options>();
    result = RPC_AWAIT_CODE_RESULT(
        rpc::trade_order::get_product_stat_info(ctx, slot.server, *request, *response, false, &options));
    if (result != 0) {
      break;
    }
    waiters.insert(options);
    expected.emplace(slot.product.trade_market_id(), slot.type, slot.slot);
  }
  if (!waiters.empty()) {
    const auto status = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, waiters, replies));
    if (status != 0) {
      RPC_RETURN_CODE(status);
    }
  }
  if (result != 0) {
    RPC_RETURN_CODE(result);
  }
  if (expected.empty() || replies.size() != expected.size()) {
    RPC_RETURN_CODE(kUnavailable);
  }
  auto response = rpc::make_shared_message<atfw::trade::SSTradeOrderGetProductStatisticsRsp>(ctx);
  for (const auto& reply : replies) {
    if (reply.second.head().error_code() != 0) {
      RPC_RETURN_CODE(reply.second.head().error_code());
    }
    if (!rpc::trade_order::packer::unpack_get_product_stat_info(reply.second.body_bin(), *response)) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PACK);
    }
    if (response->error_code() != 0) {
      RPC_RETURN_CODE(response->error_code());
    }
    // 订单服可能尚未跨过周期边界，等所有分片都结束后再结算。
    if (!response->cycle_finished()) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY);
    }
    const auto& request = response->ss_req();
    const auto& product = request.product_key();
    const auto& stats = response->statistics_info();
    if (request.calculate_cycle_idx() != cycle || stats.timestamp().seconds() != cycle ||
        product.area_code() != slots.front().product.area_code() ||
        product.trade_product_id() != slots.front().product.trade_product_id() ||
        expected.erase(std::make_tuple(product.trade_market_id(), request.order_type(), request.slot_id())) == 0 ||
        !total.add(stats.local_deal_summary().local_deal())) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM);
    }
  }
  RPC_RETURN_CODE(0);
}

// 订单服按分片合并通知，再用现有的挂单快照将同一周期的价格和统计一起发给主索引。
static int32_t notify_orders(rpc::context& ctx, const std::vector<order_slot>& slots, const price_summary& summary) {
  using sync = atfw::trade::SSTradeOrderProductStandardPriceSync;
  std::map<uint64_t, rpc::shared_message<sync>> messages;
  for (const auto& slot : slots) {
    auto iter = messages.find(slot.server);
    if (iter == messages.end()) {
      iter = messages.emplace(slot.server, rpc::make_shared_message<sync>(ctx)).first;
    }
    auto* entry = iter->second->add_product_standard_price_list();
    *entry->mutable_product_key() = slot.product;
    entry->set_slot_id(slot.slot);
    entry->set_order_type(slot.type);
    *entry->mutable_standard_price_info() = summary;
  }
  for (auto& message : messages) {
    const auto result = rpc::trade_order::product_standard_price_sync(ctx, message.first, *message.second).unwrap();
    if (result != 0) {
      return result;
    }
  }
  return 0;
}
}  // namespace

void global_price_manager::ready() {
  ready_ = true;
  next_check_ = 0;
  reload();
}

void global_price_manager::reload() {
  if (!ready_) {
    return;
  }
  ++generation_;
  pending_.clear();
  notified_until_.clear();
  auto* module = logic_server_last_common_module();
  if (module == nullptr) {
    return;
  }
  price_nodes_ = module->get_discovery_index_by_type(selector::kTradesvrPriceFieldNumber);
  order_nodes_ = module->get_discovery_index_by_type(selector::kTradesvrOrderFieldNumber);
  price_discovery_version_ = module->get_service_discovery_version(selector::kTradesvrPriceFieldNumber);
  order_discovery_version_ = module->get_service_discovery_version(selector::kTradesvrOrderFieldNumber);
  const auto local = logic_config::me()->get_local_server_id();
  const auto& areas = logic_config::me()->get_logic_cfg().trade().available_area_code();
  const std::set<int32_t> unique_areas(areas.begin(), areas.end());
  for (const auto& pool : excel::get_ExcelTradeMarket_all_of_calculate_pool_id()) {
    const auto pool_id = std::get<0>(pool.first);
    const auto* products = excel::get_trade_product_sharing_makert_by_calculate_pool_id(pool_id);
    if (products == nullptr) {
      continue;
    }
    for (const auto& product : *products) {
      if (product.second.empty() ||
          !excel::get_trade_product_cfg_by_calculate_pool_id_and_product_id(pool_id, product.first)) {
        continue;
      }
      for (const auto area : unique_areas) {
        price_key key;
        key.set_area_code(area);
        key.set_price_pool_id(pool_id);
        key.set_trade_product_id(product.first);
        if (atfw::trade_api::price_key_is_valid(key) && local != 0 &&
            owner(market_product(key, product.second.front())) == local) {
          pending_.emplace(0, key);
        }
      }
    }
  }
}

void global_price_manager::tick() {
  if (!ready_) {
    return;
  }
  const int64_t now = time_utility::get_now();
  if (now >= next_check_) {
    next_check_ = now + kRetrySeconds;
    auto* module = logic_server_last_common_module();
    // 服务发现全量重建会替换节点集合，只有增量事件才一定会推进版本号。
    if (module != nullptr &&
        (price_nodes_ != module->get_discovery_index_by_type(selector::kTradesvrPriceFieldNumber) ||
         order_nodes_ != module->get_discovery_index_by_type(selector::kTradesvrOrderFieldNumber) ||
         price_discovery_version_ != module->get_service_discovery_version(selector::kTradesvrPriceFieldNumber) ||
         order_discovery_version_ != module->get_service_discovery_version(selector::kTradesvrOrderFieldNumber))) {
      reload();
    }
  }
  const auto limit = std::max<uint32_t>(1, settings().max_concurrent_products());
  for (uint32_t started = 0; started < limit && tasks_ < limit && !pending_.empty() && pending_.begin()->first <= now;
       ++started) {
    auto key = pending_.begin()->second;
    pending_.erase(pending_.begin());
    ++tasks_;
    auto task =
        rpc::async_invoke("global_price_manager.tick", "trade.price",
                          [this, key, generation = generation_](rpc::context& ctx) -> rpc::result_code_type {
                            int64_t next = 0;
                            auto finish = gsl::finally([&] {
                              --tasks_;
                              if (ready_ && generation == generation_) {
                                pending_.emplace(next > 0 ? next : time_utility::get_now() + kRetrySeconds, key);
                              }
                            });
                            if (generation != generation_) {
                              RPC_RETURN_CODE(0);
                            }
                            const auto result = RPC_AWAIT_CODE_RESULT(settle(ctx, key, next));
                            if (result != 0) {
                              FCTXLOGWARNING(ctx, "Price settlement {}:{}:{} failed with {}", key.area_code(),
                                             key.price_pool_id(), key.trade_product_id(), result);
                            }
                            RPC_RETURN_CODE(result);
                          });
    if (task.is_error()) {
      --tasks_;
      pending_.emplace(now + kRetrySeconds, key);
      FWLOGERROR("Cannot start price settlement task: {}", *task.get_error());
    }
  }
}

void global_price_manager::stop() {
  ready_ = false;
  ++generation_;
  price_nodes_.reset();
  order_nodes_.reset();
  pending_.clear();
  notified_until_.clear();
}

bool global_price_manager::is_stopped() const { return !ready_ && tasks_ == 0 && running_.empty(); }

rpc::result_code_type global_price_manager::update_standard_price(rpc::context& ctx, const product_key& product,
                                                                  int32_t ttl) {
  if (!ready_) {
    RPC_RETURN_CODE(kUnavailable);
  }
  const auto& areas = logic_config::me()->get_logic_cfg().trade().available_area_code();
  if (!atfw::trade_api::product_key_is_valid(product) ||
      std::find(areas.begin(), areas.end(), product.area_code()) == areas.end() ||
      !excel::get_ExcelTradeCommodity_by_id_market_id(product.trade_product_id(), product.trade_market_id())) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_PRODUCT);
  }
  const auto market = excel::get_ExcelTradeMarket_by_id(product.trade_market_id());
  const auto server = owner(product);
  if (!market || server == 0) {
    RPC_RETURN_CODE(kUnavailable);
  }
  if (server != logic_config::me()->get_local_server_id()) {
    if (ttl < 0 || ttl >= kMaxForwards) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_RETRY_TIMES_EXCEED);
    }
    auto request = rpc::make_shared_message<atfw::trade::SSTradePriceUpdateStandardPriceReq>(ctx);
    auto response = rpc::make_shared_message<atfw::trade::SSTradePriceUpdateStandardPriceRsp>(ctx);
    *request->mutable_trade_product_key() = product;
    request->set_ttl(ttl + 1);
    const auto status =
        RPC_AWAIT_CODE_RESULT(rpc::trade_price::update_standard_price(ctx, server, *request, *response));
    RPC_RETURN_CODE(status != 0 ? status : response->result_code());
  }

  price_key key;
  key.set_area_code(product.area_code());
  key.set_price_pool_id(market->calculate_pool_id());
  key.set_trade_product_id(product.trade_product_id());
  int64_t next = 0;
  RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(settle(ctx, key, next)));
}

rpc::result_code_type global_price_manager::settle(rpc::context& ctx, const price_key& key, int64_t& next_cycle) {
  const auto commodity =
      excel::get_trade_product_cfg_by_calculate_pool_id_and_product_id(key.price_pool_id(), key.trade_product_id());
  const auto pool = excel::get_ExcelTradeStandardPrice_by_id(key.price_pool_id());
  if (!pool || !commodity) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_PRODUCT);
  }
  const int64_t start = settings().global_standard_price_calculate_cycle_start_time_point();
  const int64_t interval = pool->update_interval().seconds();
  // 周期 0 是订单服的实时查询，不能用作结算起点。除法和取模共用同一个已校验的间隔。
  if (start <= 0 || interval <= 0 || interval > std::numeric_limits<int32_t>::max()) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INVALID_PRODUCT);
  }
  const auto product = market_product(key, commodity->market_id());
  const auto local = logic_config::me()->get_local_server_id();
  const auto generation = generation_;
  auto is_owner = [&] { return ready_ && generation == generation_ && local != 0 && owner(product) == local; };
  if (!is_owner()) {
    RPC_RETURN_CODE(kUnavailable);
  }
  const int64_t now = time_utility::get_now();
  if (now < start) {
    next_cycle = start;
    RPC_RETURN_CODE(0);
  }
  const int64_t current = now - ((now - start) % interval);
  // 本次结算或补发的周期至多为 current，下一次调度还需加上一个间隔。
  if (current > std::numeric_limits<int64_t>::max() - interval) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM);
  }
  auto notified = notified_until_.find(key);
  if (notified != notified_until_.end() && notified->second > current) {
    next_cycle = notified->second;
    RPC_RETURN_CODE(0);
  }
  if (!running_.insert(key).second) {
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_BUSY);
  }
  auto finish = gsl::finally([&] { running_.erase(key); });

  const auto environment = static_cast<std::string>(logic_config::me()->get_deployment_environment_name());
  std::vector<pool_table::table_trade_product_price_pool_list_message> history;
  auto result = RPC_AWAIT_CODE_RESULT(
      pool_table::get_all(ctx, environment, key.area_code(), key.price_pool_id(), key.trade_product_id(), history));
  if (result != 0 && result != PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND &&
      result != PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND) {
    RPC_RETURN_CODE(result);
  }

  // 以已落库的最新周期为准。切主、重启或上次通知失败时只补发，不重复加权和落库。
  const price_summary* latest = nullptr;
  int64_t last_cycle = 0;
  for (const auto& record : history) {
    if (!record.message) {
      continue;
    }
    const auto& summary = (**record.message).product_metric_blob_data().product_standard_price_summary();
    const auto cycle = summary.total_standard_price().timestamp().seconds();
    if (cycle > last_cycle || (cycle == last_cycle && latest != nullptr && summary.version() > latest->version())) {
      latest = &summary;
      last_cycle = cycle;
    }
  }
  if (last_cycle > current || !is_owner()) {
    RPC_RETURN_CODE(kUnavailable);
  }
  // 按本次解析分片时的路由检查。收集成交和写库都会让出执行权，订单分片可能在下次 tick 前已切主。
  auto* module = logic_server_last_common_module();
  if (module == nullptr) {
    RPC_RETURN_CODE(kUnavailable);
  }
  const auto nodes = module->get_discovery_index_by_type(selector::kTradesvrOrderFieldNumber);
  const auto version = module->get_service_discovery_version(selector::kTradesvrOrderFieldNumber);
  auto routes_current = [&] {
    auto* discovery = logic_server_last_common_module();
    return is_owner() && discovery != nullptr &&
           nodes == discovery->get_discovery_index_by_type(selector::kTradesvrOrderFieldNumber) &&
           version == discovery->get_service_discovery_version(selector::kTradesvrOrderFieldNumber);
  };
  std::vector<order_slot> slots;
  if (!get_order_slots(key, slots)) {
    RPC_RETURN_CODE(kUnavailable);
  }

  auto settled = rpc::make_shared_message<price_summary>(ctx);
  if (latest != nullptr && last_cycle == current) {
    *settled = *latest;
  } else {
    // 停服跨过多个周期时逐期补算。没有历史记录时从最近一个完整周期开始。
    const int64_t cycle = latest != nullptr && last_cycle >= start && (current - last_cycle) % interval == 0
                              ? last_cycle + interval
                              : current;
    deal_totals deals;
    if (cycle > start) {
      result = RPC_AWAIT_CODE_RESULT(collect(ctx, slots, cycle - interval, deals));
      if (result != 0) {
        RPC_RETURN_CODE(result);
      }
    }
    if (!routes_current()) {
      RPC_RETURN_CODE(kUnavailable);
    }
    const int64_t previous = latest == nullptr ? 0 : latest->total_standard_price().standard_price();
    const auto price = calculate_price(*commodity, previous, deals);
    if (price <= 0 || (latest != nullptr && latest->version() == std::numeric_limits<int64_t>::max())) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_PRICE_INVAILD);
    }
    auto* info = settled->mutable_total_standard_price();
    deals.save(*info);
    info->set_standard_price(price);
    info->mutable_timestamp()->set_seconds(cycle);
    info->set_next_calculate_ts(cycle + interval);
    settled->set_version(latest == nullptr ? 1 : latest->version() + 1);

    rpc::shared_message<PROJECT_NAMESPACE_ID::table_trade_product_price_pool> record{ctx};
    record->set_deployment_environment(environment);
    record->set_area_code(key.area_code());
    record->set_pool_id(key.price_pool_id());
    record->set_product_id(key.trade_product_id());
    record->set_timestamp(cycle);
    auto* blob = record->mutable_product_metric_blob_data();
    *blob->mutable_price_key() = key;
    *blob->mutable_product_standard_price_summary() = *settled;
    result = RPC_AWAIT_CODE_RESULT(pool_table::add(ctx, std::move(record)));
    if (result != 0) {
      RPC_RETURN_CODE(result);
    }
  }
  if (!routes_current()) {
    RPC_RETURN_CODE(kUnavailable);
  }
  result = notify_orders(ctx, slots, *settled);
  if (result == 0) {
    next_cycle = settled->total_standard_price().timestamp().seconds() + interval;
    notified_until_[key] = next_cycle;
  }
  RPC_RETURN_CODE(result);
}

#if defined(PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS) && PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS
namespace {
ATFW_SERVER_FRAME_TESTING_SETUP(tradesvr_price_cleanup_registered) {
  server_frame_unit_test_register_case_cleanup("tradesvr-price.manager", kUnitTestCaseCleanupLevelBusiness, [] {
    if (!global_price_manager::is_instance_destroyed()) {
      global_price_manager::me()->stop();
    }
  });
}
}  // namespace
#endif
