// Copyright 2026 atframework
// Create by owent on 2026-12-09

#include "logic/global_index_manager.h"

#include <gsl/select-gsl.h>
#include <log/log_wrapper.h>
#include <time/time_utility.h>

#include <atframe/atapp.h>
#include <atframe/modules/service_discovery_module.h>

#include <xxh3.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <google/protobuf/duration.pb.h>
#include <google/protobuf/repeated_field.h>
#include <protocol/common/com.struct.item.common.pb.h>
#include <protocol/common/svr.trade.common.pb.h>
#include <protocol/config/com.const.config.pb.h>
#include <protocol/config/trade_index.config.pb.h>
#include <protocol/extension/atframework.pb.h>
#include <protocol/pbdesc/com.const.pb.h>
#include <protocol/pbdesc/com.struct.trade.pb.h>
#include <protocol/pbdesc/svr.const.err.pb.h>
#include <protocol/pbdesc/trade_index_service.pb.h>
#include <protocol/pbdesc/trade_order_service.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <config/server_frame_build_feature.h>

#include <dispatcher/dispatcher_type_defines.h>
#include <dispatcher/task_type_traits.h>

#include <trade/sharding.h>

#include <config/excel/config_easy_api.h>
#include <config/excel/config_manager.h>
#include <config/excel/config_set_ExcelItemType.h>
#include <config/excel/config_set_ExcelTradeCommodity.h>
#include <config/excel_config_const_index.h>
#include <config/logic_config.h>
#include <logic/logic_server_setup.h>

#include <rpc/db/db_utils.h>
#include <rpc/rpc_async_invoke.h>
#include <rpc/rpc_common_types.h>
#include <rpc/rpc_context.h>
#include <rpc/rpc_utils.h>
#include <rpc/trade_index/tradeindexservice.atfw.gen.h>
#include <rpc/trade_order/tradeorderservice.atfw.gen.h>

#include <utility/protobuf_mini_dumper.h>
#include <utility/random_engine.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include "data/index_algorithm.h"
#include "trade/trade_index_ulility.h"

namespace {
// <ordering_key, product_id>
struct ordering_key_priduct_id_hash {
  std::size_t operator()(const std::pair<int64_t, int64_t>& input) const noexcept {
    static_assert(sizeof(input) == sizeof(int64_t) * 2, "size invalid");
    return XXH64(&input, sizeof(input), 100000007);
  }
};

struct index_order_types {
  atfw::trade::DTradeOrderTicketMeta::TypeCase __buffer[3] = {
      atfw::trade::DTradeOrderTicketMeta::TYPE_NOT_SET,
      atfw::trade::DTradeOrderTicketMeta::TYPE_NOT_SET,
      atfw::trade::DTradeOrderTicketMeta::TYPE_NOT_SET,
  };
  std::size_t count = 0;

  gsl::span<const atfw::trade::DTradeOrderTicketMeta::TypeCase> types() const noexcept { return {__buffer, count}; }
};

// 多条件查询沿用普通搜索的升序游标。自定义索引的稀有度降序，按段从后往前取，段内仍按原顺序遍历。
template <class IndexMap, class IndexKey, class Append>
static void append_custom_index_by_ascending_rarity(const IndexMap& index_data,
                                                    const atfw::trade::DTradeProductSearchRule& rule,
                                                    const IndexKey* bound, Append append) {
  for (bool has_order : {true, false}) {
    if (bound && has_order && !bound->has_order) {
      continue;
    }

    const bool resume = bound && bound->has_order == has_order;
    auto tail = IndexKey::max();
    tail.has_order = has_order;
    if (rule.min_rarity() > 0) {
      tail.rarity = rule.min_rarity();
    }
    if (resume) {
      tail.rarity = std::max(tail.rarity, bound->rarity);
    }
    auto end = index_data.upper_bound(tail);
    while (end != index_data.begin()) {
      const auto& last = std::prev(end)->first;
      if (last.has_order != has_order || (rule.max_rarity() > 0 && last.rarity > rule.max_rarity())) {
        break;
      }
      auto head = IndexKey::min();
      head.has_order = has_order;
      head.rarity = last.rarity;
      const auto first = index_data.lower_bound(head);
      auto iter = resume && last.rarity == bound->rarity ? index_data.upper_bound(*bound) : first;
      for (; iter != end; ++iter) {
        if (!append(iter->second)) {
          return;
        }
      }
      end = first;
    }
  }
}

// 两个索引都先按上架状态分组，组内的稀有度方向由各自的比较器决定。
template <class IndexKey, class IndexMap>
static void append_product_search_page(const atfw::trade::DTradeIndexCustomSearchRule& rule, const IndexMap& index_data,
                                       const atfw::trade_api::product_label_view_key* query_label,
                                       atfw::trade::DTradeIndexCustomSearchResult& output) {
  const auto& filter = rule.filter_rule();
  const auto& product_rule = filter.product_rule();
  const auto minimum = IndexKey::min();
  const bool rarity_ascending = minimum.rarity < IndexKey::max().rarity;
  auto first_key = minimum;
  if (rarity_ascending && product_rule.min_rarity() > 0) {
    first_key.rarity = product_rule.min_rarity();
  } else if (!rarity_ascending && product_rule.max_rarity() > 0) {
    first_key.rarity = product_rule.max_rarity();
  }

  auto page_key = first_key;
  if (filter.has_bound()) {
    const auto& bound = filter.bound();
    page_key.has_order = bound.has_order();
    page_key.rarity = bound.rarity();
    page_key.search_order = bound.search_order();
    page_key.recommend_score = bound.recommend_score();
    page_key.lowest_price = bound.lowest_price();
    page_key.product_id = bound.trade_product_id();
  }

  auto append = [&](const product_distribution::ptr_type& product) {
    if (!product || (query_label && !product->match(*query_label))) {
      return true;
    }
    if (output.info_size() >= rule.count()) {
      output.set_more_info(true);
      return false;
    }
    product->dump(*output.add_info());
    return true;
  };

  if (!rarity_ascending && product_rule.custom_index_type_size() > 1) {
    append_custom_index_by_ascending_rarity(index_data, product_rule, filter.has_bound() ? &page_key : nullptr, append);
    return;
  }

  bool has_order = page_key.has_order;
  auto search_iter = filter.has_bound() ? index_data.upper_bound(page_key) : index_data.lower_bound(page_key);
  for (;;) {
    for (; search_iter != index_data.end() && search_iter->first.has_order == has_order; ++search_iter) {
      const auto rarity = search_iter->first.rarity;
      if ((rarity_ascending && product_rule.max_rarity() > 0 && rarity > product_rule.max_rarity()) ||
          (!rarity_ascending && product_rule.min_rarity() > 0 && rarity < product_rule.min_rarity())) {
        break;
      }

      if (!append(search_iter->second)) {
        return;
      }
    }

    if (!has_order) {
      return;
    }

    // 有订单的排前面
    has_order = false;
    first_key.has_order = false;
    search_iter = index_data.lower_bound(first_key);
  }
}

static index_order_types get_available_order_types(PROJECT_NAMESPACE_ID::config::EnTradeMarketType market_type,
                                                   const ::google::protobuf::RepeatedField<int>& ticket_types) {
  bool has_purchase = false;
  bool has_sales = market_type == PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS;
  bool has_auction = false;
  for (const auto& ticket_type : ticket_types) {
    if (has_purchase && has_auction) {
      break;
    }
    if (ticket_type == PROJECT_NAMESPACE_ID::config::EN_TRADE_TICKET_TYPE_PURCHASE ||
        ticket_type == PROJECT_NAMESPACE_ID::config::EN_TRADE_TICKET_TYPE_FIXED) {
      has_purchase = true;
    } else if (ticket_type == PROJECT_NAMESPACE_ID::config::EN_TRADE_TICKET_TYPE_AUCTION) {
      has_auction = true;
    }
  }

  std::size_t idx = 0;
  index_order_types ret;
  if (has_sales) {
    ret.__buffer[idx++] = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  }
  if (has_purchase) {
    ret.__buffer[idx++] = atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder;
  }
  if (has_auction) {
    ret.__buffer[idx++] = atfw::trade::DTradeOrderTicketMeta::kAuctionOrder;
  }
  ret.count = idx;
  return ret;
}

static bool is_available_order_types(atfw::trade::DTradeOrderTicketMeta::TypeCase checked,
                                     const index_order_types& available_order_types) {
  for (const auto& item : available_order_types.types()) {
    if (item == checked) {
      return true;
    }
  }

  return false;
}

static bool is_available_market_type(PROJECT_NAMESPACE_ID::config::EnTradeMarketType market_type) {
  switch (market_type) {
    case PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS:
    case PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_AUCTION: {
      return true;
    }
    default:
      break;
  }

  return false;
}

static std::string collect_all_product_keys(const atfw::trade::SSTradeProductDistributionReplicateChangeSync& input) {
  std::stringstream ss;
  for (int i = 0; i < input.product_summary_size(); ++i) {
    if (i > 0) {
      ss << ", ";
    }
    ss << input.product_summary(i).product_key().area_code() << ":"
       << input.product_summary(i).product_key().trade_market_id() << ":"
       << input.product_summary(i).product_key().trade_product_id();
  }

  return ss.str();
}

static std::string collect_all_product_keys(const atfw::trade::SSTradeProductDistributionHeartbeatSync& input) {
  std::stringstream ss;
  for (int i = 0; i < input.product_hearteat_size(); ++i) {
    if (i > 0) {
      ss << ", ";
    }
    ss << "[" << input.product_hearteat(i).product_index_key().product_key().area_code() << ":"
       << input.product_hearteat(i).product_index_key().product_key().trade_market_id() << ":"
       << input.product_hearteat(i).product_index_key().product_key().trade_product_id()
       << ",summary_version=" << input.product_hearteat(i).summary_version()
       << ",price_pool_cycle=" << input.product_hearteat(i).price_pool_cycle_id() << "]";
  }

  return ss.str();
}

static std::string collect_all_product_keys(const atfw::trade::SSTradeOrderProductHeartbeatSync& input) {
  std::stringstream ss;
  for (int i = 0; i < input.product_hearteat_size(); ++i) {
    if (i > 0) {
      ss << ", ";
    }
    ss << "[" << input.product_hearteat(i).product_order_key().product_key().area_code() << ":"
       << input.product_hearteat(i).product_order_key().product_key().trade_market_id() << ":"
       << input.product_hearteat(i).product_order_key().product_key().trade_product_id()
       << ",price_pool_cycle=" << input.product_hearteat(i).price_pool_cycle_id() << "]";
  }

  return ss.str();
}

template <class Rep, class Period>
time_t convert_to_timer_tick(std::chrono::duration<Rep, Period> delta) {
  // 100ms per tick
  auto ret = static_cast<time_t>(std::chrono::duration_cast<std::chrono::milliseconds>(delta).count() / 100);

  // 确保定时器一定是有效值
  if (ret <= 0) {
    ret = 1;
  }

  return ret;
}

time_t convert_to_timer_tick(std::chrono::system_clock::time_point tp) {
  // 100ms per tick
  return convert_to_timer_tick(tp.time_since_epoch());
}

template <class Rep, class Period>
std::chrono::system_clock::duration random_duration(const ::google::protobuf::Duration& base,
                                                    const ::google::protobuf::Duration& delta,
                                                    std::chrono::duration<Rep, Period> min_threshold,
                                                    int32_t factor = 1) {
  factor = std::max(1, factor);

  auto ret = protobuf_to_system_clock(base) * factor;
  const auto offset = std::chrono::duration_cast<std::chrono::microseconds>(protobuf_to_system_clock(delta)).count();
  if (offset > 0) {
    ret += std::chrono::duration_cast<std::chrono::system_clock::duration>(
        std::chrono::microseconds{atfw::component::random_engine::fast_random_between<int64_t>(0, offset + 1)});
  }

  if (ret < min_threshold) {
    ret = std::chrono::duration_cast<std::chrono::system_clock::duration>(min_threshold);
  }

  return ret;
}

}  // namespace

const atfw::trade::config::tradesvr_index_cfg& tradesvr_index_get_service_cfg() {
  return logic_config::me()->get_server_instance_config<atfw::trade::config::tradesvr_index_cfg>();
}

std::size_t global_index_manager::group_market_index_set::custom_index_pair_hash::operator()(
    const product_index_custom_index_pair& key) const noexcept {
  const int64_t fields[] = {key.index_type, key.index_value};
  return static_cast<std::size_t>(XXH64(fields, sizeof(fields), 100000007));
}

#if !((defined(__cplusplus) && __cplusplus >= 201703L) || (defined(_MSVC_LANG) && _MSVC_LANG >= 201703L))
constexpr const int32_t global_index_manager::kIndexMarkeType;
#endif

global_index_manager::global_index_manager()
    : last_process_slot_timepoint_(0),
      next_leak_checking_timepoint_(std::chrono::system_clock::from_time_t(0)),
      index_distribute_etcd_revision_(0),
      index_loaded_etcd_revision_(0),
      order_distribute_etcd_revision_(0),
      order_loaded_etcd_revision_(0),
      last_process_slot_index_(0),
      hpa_need_ready_timepoint_(0),
      hpa_stop_timepoint_(0) {
  schedule_reload_action_.first = false;
  schedule_order_distribution_action_.first = false;
  schedule_index_distribution_action_.first = false;
}

void global_index_manager::tick() {
  if (!timer_tick()) {
    return;
  }

  rpc::context ctx{rpc::context::create_without_task()};

  auto sys_now = atfw::util::time::time_utility::sys_now();
  if (schedule_reload_action_.first && sys_now >= schedule_reload_action_.second) {
    schedule_reload_action_.first = false;
    schedule_index_distribution_action_.first = false;
    reload_slot_configure();
  } else if (schedule_index_distribution_action_.first && sys_now >= schedule_index_distribution_action_.second) {
    schedule_index_distribution_action_.first = false;
    update_index_slot_distribution(false);
  }

  if (schedule_order_distribution_action_.first && sys_now >= schedule_order_distribution_action_.second) {
    schedule_order_distribution_action_.first = false;
    update_order_slot_distribution();
  }

  // 合并发送心跳
  if (!pending_hearbeat_product_distribution_.empty()) {
    do_product_distribution_heartbeat(ctx);
  }

  // 合并发送同步通知
  if (!pending_sync_product_distribution_.empty()) {
    do_product_distribution_sync(ctx);
  }

  // 泄露检查
  if (atfw::util::time::time_utility::sys_now() > next_leak_checking_timepoint_) {
    next_leak_checking_timepoint_ =
        atfw::util::time::time_utility::sys_now() +
        random_duration(tradesvr_index_get_service_cfg().slot_leak_check_interval(),
                        tradesvr_index_get_service_cfg().slot_leak_check_interval_floor(), std::chrono::seconds{600});

    leak_checking_global_index();
  }
}

int global_index_manager::init() {
  product_index_versions_ = {};
  index_distribute_etcd_revision_ = 0;
  order_distribute_etcd_revision_ = 0;

  last_process_slot_index_ = 0;
  next_leak_checking_timepoint_ = atfw::util::time::time_utility::sys_now();

  last_process_slot_timepoint_ = convert_to_timer_tick(atfw::util::time::time_utility::now());
  timers_.init(last_process_slot_timepoint_);

  // init时设置一次
  hpa_need_ready_timepoint_ = atfw::util::time::time_utility::get_sys_now();
  return 0;
}

void global_index_manager::ready() {
  auto* common_module = logic_server_last_common_module();
  if (common_module == nullptr) {
    FWLOGERROR("logic_server_common_module not found");
    return;
  }
  auto discovery_module = common_module->get_service_discovery_module();
  if (!discovery_module) {
    FWLOGERROR("service_discovery module not found");
    return;
  }

  order_distribute_etcd_revision_ = common_module->get_service_discovery_version(
      atfw::shared::config::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber);
  discovery_module->add_on_node_discovery_event(
      [](atapp::service_discovery_module::node_action_t, const atapp::etcd_discovery_node::ptr_t& discovery) {
        if (!discovery) {
          return;
        }

        if (global_index_manager::is_instance_destroyed()) {
          return;
        }

        if (atfw::shared::config::logic_discovery_selector_cfg::kTradesvrIndexFieldNumber ==
            discovery->get_discovery_info().type_id()) {
          global_index_manager::me()->schedule_index_distribution_change();
        } else if (atfw::shared::config::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber ==
                   discovery->get_discovery_info().type_id()) {
          global_index_manager::me()->schedule_order_distribution_change();
        }
      });

  schedule_reload();
}

void global_index_manager::reload() { schedule_reload(); }

void global_index_manager::stop() {
  if (hpa_stop_timepoint_ == 0) {
    // 只设置一次
    hpa_stop_timepoint_ = atfw::util::time::time_utility::get_sys_now();
  }
}

bool global_index_manager::is_stopped() { return true; }

bool global_index_manager::is_hpa_ready() {
  auto gap = std::chrono::seconds{atfw::util::time::time_utility::get_sys_now() - hpa_need_ready_timepoint_};
  // reload后冷静窗口，额外加载hpa_append_delay_window_seconds_等待
  if (gap < protobuf_to_system_clock(tradesvr_index_get_service_cfg().index_reload_delay_window()) +
                protobuf_to_system_clock(tradesvr_index_get_service_cfg().hpa_append_delay_window())) {
    return false;
  }
  // 冷静窗口后
  return true;
}

bool global_index_manager::is_hpa_stateful() {
  if (hpa_stop_timepoint_ == 0) {
    // 没有调用过stop
    return true;
  }
  auto gap = std::chrono::seconds{atfw::util::time::time_utility::get_sys_now() - hpa_stop_timepoint_};
  // hpa_append_delay_window_seconds_等待
  if (gap < protobuf_to_system_clock(tradesvr_index_get_service_cfg().hpa_append_delay_window())) {
    return true;
  }
  return false;
}

void global_index_manager::force_trigger_leak_checking() {
  next_leak_checking_timepoint_ = atfw::util::time::time_utility::sys_now();
}

global_index_manager::cycle_id_type global_index_manager::get_cycle_id(const ::google::protobuf::Timestamp& timestamp) {
  return get_cycle_id(std::chrono::system_clock::to_time_t(protobuf_to_system_clock(timestamp)));
}

void global_index_manager::update_index_etcd_revision(int64_t discovery_version) {
  FWLOGINFO("index etcd version from {} to {}", index_distribute_etcd_revision_, discovery_version);
  index_distribute_etcd_revision_ = discovery_version;
}

int64_t global_index_manager::get_loaded_index_etcd_revision() const noexcept { return index_loaded_etcd_revision_; }

void global_index_manager::update_order_etcd_revision(int64_t discovery_version) {
  FWLOGINFO("order etcd version from {} to {}", order_distribute_etcd_revision_, discovery_version);
  order_distribute_etcd_revision_ = discovery_version;
}

int64_t global_index_manager::get_loaded_order_etcd_revision() const noexcept { return order_loaded_etcd_revision_; }

bool global_index_manager::timer_tick() {
  auto now = atfw::util::time::time_utility::now();
  time_t now_tick = convert_to_timer_tick(now);
  if (now_tick == last_process_slot_timepoint_) {
    return false;
  }

  last_process_slot_timepoint_ = now_tick;
  timers_.tick(now_tick);
  return true;
}

rpc::result_code_type global_index_manager::condition_index(rpc::context& ctx,
                                                            const atfw::trade::SSTradeConditionIndexReq& req,
                                                            atfw::trade::SSTradeConditionIndexRsp& rsp) {
  int32_t ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;
  rsp.mutable_search_result()->set_area_code(req.query().area_code());
  rsp.mutable_search_result()->set_trade_market_id(req.query().trade_market_id());

  if (req.query().has_hot_sale_rule()) {
    ret = search_hot_product(ctx, req.slot_id(), req.query(), *rsp.mutable_search_result());
    if (ret != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
      FCTXLOGERROR(ctx, "search hot product index failed by query {}, errcode {}({})",
                   protobuf_mini_dumper_get_readable(req.query()), ret, protobuf_mini_dumper_get_error_msg(ret));
      rsp.set_result_code(ret);
    }
  }

  if (req.query().custom_search_rule_size() > 0) {
    ret = custom_search_product(ctx, req.slot_id(), req.query(), *rsp.mutable_search_result());
    if (ret != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
      FCTXLOGERROR(ctx, "search custom product index failed by query {}, errcode {}({})",
                   protobuf_mini_dumper_get_readable(req.query()), ret, protobuf_mini_dumper_get_error_msg(ret));
      rsp.set_result_code(ret);
    }
  }

  rsp.set_slot_id(req.slot_id());
  rsp.set_ttl(req.ttl());
  RPC_RETURN_CODE(rsp.result_code());
}

rpc::result_code_type global_index_manager::query_standard_price(
    rpc::context& ctx, const atfw::trade::SSTradeIndexQueryStandardPriceReq& req,
    atfw::trade::SSTradeIndexQueryStandardPriceRsp& rsp) {
  rsp.mutable_result()->set_area_code(req.query().area_code());
  rsp.mutable_result()->set_trade_market_id(req.query().trade_market_id());
  group_market_data_type* market_data =
      get_market_data(req.query().area_code(), req.slot_id(), req.query().trade_market_id());

  for (const auto& req_query : req.query().batch_query_standard_price_rule()) {
    auto* rsp_result = rsp.mutable_result()->add_query_standard_price_result();
    if (nullptr == rsp_result) {
      FCTXLOGERROR(ctx, "malloc standard price result failed");
      continue;
    }

    rsp_result->set_order_type(req_query.order_type());
    rsp_result->set_sort_by(req_query.sort_by());
    rsp_result->set_callback_sequence(req_query.callback_sequence());
    if (nullptr == market_data) {
      continue;
    }

    if (req_query.count() <= 0) {
      continue;
    }

    auto iter_order_type = market_data->product_data.find(req_query.order_type());
    if (iter_order_type == market_data->product_data.end()) {
      continue;
    }

    std::unique_ptr<atfw::trade_api::product_label_view_key> view_key;
    if (req_query.has_product_rule()) {
      view_key = std::make_unique<atfw::trade_api::product_label_view_key>(req.query().trade_market_id(),
                                                                           req_query.product_rule());
    }

    absl::btree_map<atfw::trade_api::standard_price_index_key, atfw::trade::DTradeMarketProductBasicIndexInfo>
        sorted_products;
    for (auto& product_pair : iter_order_type->second) {
      if (!product_pair.second) {
        continue;
      }

      if (!product_pair.second->with_main_index_slot() && !product_pair.second->with_replicate_index_slot()) {
        continue;
      }

      if (nullptr ==
          product_pair.second->get_price_pool_standard_price_info(product_distribution::cycle_mode::kCurrent)) {
        continue;
      }

      if (view_key) {
        if (!product_pair.second->match(*view_key)) {
          continue;
        }
      }

      atfw::trade::DTradeMarketProductBasicIndexInfo basic_info;
      product_pair.second->dump(basic_info);
      atfw::trade_api::standard_price_index_key key{req_query, basic_info};
      sorted_products.insert_or_assign(key, std::move(basic_info));
    }

    for (auto& product : sorted_products) {
      if (rsp_result->basic_info_size() >= req_query.count()) {
        rsp_result->set_has_more(true);
        break;
      }
      protobuf_move_message(*rsp_result->add_basic_info(), std::move(product.second));
    }
  }

  rsp.set_slot_id(req.slot_id());
  rsp.set_ttl(req.ttl());
  RPC_RETURN_CODE(rsp.result_code());
}

bool global_index_manager::compare_timer_less_equal(const trade_index_timer_type::timer_t& timer_inst,
                                                    std::chrono::system_clock::time_point timepoint) {
  return trade_index_timer_type::get_timer_timeout(timer_inst) <= convert_to_timer_tick(timepoint);
}

trade_index_timer_type::timer_wptr_t global_index_manager::insert_timer(std::chrono::system_clock::time_point timeout,
                                                                        const product_distribution::ptr_type& pd,
                                                                        gsl::string_view timer_type) {
  trade_index_timer_type::timer_wptr_t ret;
  if (!pd) {
    return ret;
  }

  atfw::util::memory::weak_rc_ptr<product_distribution> pd_watcher = pd;
  time_t tick_offset = convert_to_timer_tick(timeout) - timers_.get_last_tick();
  timers_.add_timer(
      tick_offset,
      [pd_watcher](time_t, const trade_index_timer_type::timer_t&) {
        auto ptr = pd_watcher.lock();
        if (!ptr) {
          return;
        }

        ptr->process(product_distribution::kProcessSourceTimer);
      },
      nullptr, &ret);

  FWLOGDEBUG("{} add timer(type={})", *pd, timer_type);
  return ret;
}

product_price_pool::ptr_type global_index_manager::mutable_price_pool(
    const atfw::trade::DTradeMarketProductKey& product_key) {
  auto market_cfg = excel::get_ExcelTradeMarket_by_id(product_key.trade_market_id());
  if (!market_cfg) {
    return nullptr;
  }

  atfw::trade::DTradeStandardPriceKey product_price_key;
  product_price_key.set_area_code(product_key.area_code());
  product_price_key.set_price_pool_id(market_cfg->calculate_pool_id());
  product_price_key.set_trade_product_id(product_key.trade_product_id());
  return mutable_price_pool(product_price_key, atfw::trade_api::get_index_slot_group_id(product_key));
}

product_price_pool::ptr_type global_index_manager::mutable_price_pool(
    const atfw::trade::DTradeStandardPriceKey& product_price_key, int32_t group_id) {
  if (product_price_key.price_pool_id() <= 0 || product_price_key.trade_product_id() <= 0 || group_id <= 0 ||
      group_id > atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE) {
    return nullptr;
  }

  auto iter_area = global_index_.find(product_price_key.area_code());
  if (iter_area == global_index_.end()) {
    return nullptr;
  }
  if (!iter_area->second) {
    return nullptr;
  }

  auto iter_group = iter_area->second->find(group_id);
  if (iter_group == iter_area->second->end()) {
    return nullptr;
  }
  if (!iter_group->second) {
    return nullptr;
  }

  auto& price_pool_ptr = iter_group->second->price_pool_data[product_price_key];
  if (!price_pool_ptr) {
    price_pool_ptr = atfw::util::memory::make_strong_rc<product_price_pool>(product_price_key);
  }

  return price_pool_ptr;
}

product_price_pool::ptr_type global_index_manager::get_price_pool(
    const atfw::trade::DTradeStandardPriceKey& product_price_key, int32_t group_id) const {
  if (product_price_key.price_pool_id() <= 0 || product_price_key.trade_product_id() <= 0 || group_id <= 0 ||
      group_id > atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE) {
    return nullptr;
  }

  auto iter_area = global_index_.find(product_price_key.area_code());
  if (iter_area == global_index_.end()) {
    return nullptr;
  }
  if (!iter_area->second) {
    return nullptr;
  }

  auto iter_group = iter_area->second->find(group_id);
  if (iter_group == iter_area->second->end()) {
    return nullptr;
  }
  if (!iter_group->second) {
    return nullptr;
  }

  auto iter_pool = iter_group->second->price_pool_data.find(product_price_key);
  if (iter_pool == iter_group->second->price_pool_data.end()) {
    return nullptr;
  }

  return iter_pool->second;
}

product_distribution::ptr_type global_index_manager::get_product_distribution(
    int32_t order_type, const atfw::trade::DTradeMarketProductKey& product_key) const {
  const auto* market = get_market_data(product_key);
  return market ? market->find_product(order_type, product_key) : nullptr;
}

product_distribution::ptr_type global_index_manager::group_market_data_type::find_product(
    int32_t order_type, const atfw::trade::DTradeMarketProductKey& product_key) const {
  auto iter_order_type = product_data.find(order_type);
  if (iter_order_type == product_data.end()) {
    return nullptr;
  }

  auto iter_product = iter_order_type->second.find(product_key);
  if (iter_product == iter_order_type->second.end()) {
    return nullptr;
  }
  return iter_product->second;
}

product_histogram::ptr_type global_index_manager::get_product_histogram(
    const atfw::trade::DTradeMarketProductKey& product_key) {
  group_data_type* group_data = get_global_index(product_key);
  if (nullptr == group_data) {
    return nullptr;
  }

  auto iter_hist = group_data->product_histogram_data.find(product_key);
  if (iter_hist == group_data->product_histogram_data.end()) {
    return nullptr;
  }

  return iter_hist->second;
}

void global_index_manager::schedule_reload() {
  // reload冷静窗口
  std::chrono::system_clock::duration delay_window =
      protobuf_to_system_clock(tradesvr_index_get_service_cfg().index_reload_delay_window());

  schedule_reload_action_.first = true;
  schedule_reload_action_.second = atfw::util::time::time_utility::sys_now() + delay_window;
  if (schedule_index_distribution_action_.first) {
    schedule_index_distribution_action_.second = schedule_reload_action_.second;
  }
}

void global_index_manager::schedule_index_distribution_change() {
  // reload冷静窗口
  std::chrono::system_clock::duration delay_window =
      protobuf_to_system_clock(tradesvr_index_get_service_cfg().index_reload_delay_window());

  schedule_index_distribution_action_.first = true;
  schedule_index_distribution_action_.second = atfw::util::time::time_utility::sys_now() + delay_window;
  if (schedule_reload_action_.first) {
    schedule_reload_action_.second = schedule_index_distribution_action_.second;
  }
}

void global_index_manager::schedule_order_distribution_change() {
  // order服务冷静窗口（和order服保持一致）
  const auto& order_slot_stabilization_window =
      tradesvr_index_get_service_cfg().shared_setting().order_slot_stabilization_window();
  std::chrono::system_clock::duration delay_window = protobuf_to_system_clock(order_slot_stabilization_window);

  schedule_order_distribution_action_.first = true;
  schedule_order_distribution_action_.second = atfw::util::time::time_utility::sys_now() + delay_window;
}

std::chrono::system_clock::time_point global_index_manager::get_order_distribution_stable_timepoint() const noexcept {
  return atfw::util::time::time_utility::now() +
         (schedule_order_distribution_action_.second - atfw::util::time::time_utility::sys_now());
}

bool global_index_manager::update_index(const product_distribution::ptr_type::weak_type& watcher) {
  product_distribution::ptr_type product_ptr = watcher.lock();
  if (!product_ptr) {
    FWLOGERROR("product should remove indexes before is destroyed");
    return false;
  }

  auto* market_ptr = get_market_data(product_ptr->get_product_key());
  if (nullptr == market_ptr) {
    FWLOGWARNING("{} can not find market when update indexes", *product_ptr);
    return false;
  }

  // 异步任务可能仍持有已移除或被替换的商品，不能再用它覆盖当前索引。
  if (market_ptr->find_product(product_ptr->get_order_type(), product_ptr->get_product_key()).get() !=
      product_ptr.get()) {
    return false;
  }

  auto& query_index = market_ptr->query_index[product_ptr->get_order_type()];

  std::size_t remove_index_count = 0;
  std::size_t insert_index_count = 0;

  // 刷新索引
  if (product_ptr->get_stored_index_hot_sale() != product_ptr->get_current_index_hot_sale()) {
    if (query_index.hot_sale.erase(product_ptr->get_stored_index_hot_sale()) > 0) {
      ++remove_index_count;
    }
    query_index.hot_sale[product_ptr->get_current_index_hot_sale()] = product_ptr;
    ++insert_index_count;
  }

  const bool custom_index_changed =
      product_ptr->get_stored_index_custom_index() != product_ptr->get_current_index_custom_index();
  if (custom_index_changed) {
    remove_index_count += query_index.erase_custom_index(product_ptr->get_stored_index_custom_index());
    for (const auto& custom_index : product_ptr->get_current_index_custom_index().custom_index) {
      query_index.custom_index[custom_index][product_ptr->get_current_index_custom_index().index] = product_ptr;
      ++insert_index_count;
    }
  }

  if (product_ptr->get_stored_index_search() != product_ptr->get_current_index_search()) {
    if (query_index.search_index.erase(product_ptr->get_stored_index_search()) > 0) {
      ++remove_index_count;
    }
    query_index.search_index[product_ptr->get_current_index_search()] = product_ptr;
    ++insert_index_count;
  }

  FWLOGDEBUG("{} has remove {} indexes and add {} indexes, custom index changed {}", *product_ptr, remove_index_count,
             insert_index_count, custom_index_changed);
  return remove_index_count > 0 || insert_index_count > 0 || custom_index_changed;
}

std::size_t global_index_manager::group_market_index_set::erase_custom_index(
    const product_index_custom_index_store_key& stored) {
  std::size_t removed = 0;
  for (const auto& key : stored.custom_index) {
    auto entry = custom_index.find(key);
    if (entry == custom_index.end()) {
      continue;
    }
    removed += entry->second.erase(stored.index);
    if (entry->second.empty()) {
      custom_index.erase(entry);
    }
  }
  return removed;
}

void global_index_manager::remove_index(product_distribution& pd) {
  auto* market = get_market_data(pd.get_product_key());
  if (market && market->find_product(pd.get_order_type(), pd.get_product_key()).get() == &pd) {
    market->remove_index(pd);
  }
}

void global_index_manager::group_market_data_type::remove_index(const product_distribution& pd) {
  auto iter_query_index = query_index.find(pd.get_order_type());
  if (iter_query_index == query_index.end()) {
    return;
  }

  std::size_t remove_index_count = 0;

  if (iter_query_index->second.hot_sale.erase(pd.get_stored_index_hot_sale()) > 0) {
    ++remove_index_count;
  }
  remove_index_count += iter_query_index->second.erase_custom_index(pd.get_stored_index_custom_index());

  if (iter_query_index->second.search_index.erase(pd.get_stored_index_search()) > 0) {
    ++remove_index_count;
  }

  FWLOGDEBUG("Has remove {} indexes", remove_index_count);
}

void global_index_manager::leak_checking_global_index() {
  for (auto& area_data : global_index_) {
    if (!area_data.second) {
      continue;
    }

    for (auto& group_data : *area_data.second) {
      if (!group_data.second) {
        continue;
      }

      leak_checking_group(area_data.first, group_data.first, *group_data.second);
    }
  }
}

void global_index_manager::leak_checking_group(int32_t area_code, int32_t group_id, group_data_type& group) {
  std::unordered_set<product_price_pool*> valid_price_pools;
  std::unordered_set<product_distribution*> valid_product_distribution;

  std::unordered_set<atfw::trade::DTradeStandardPriceKey, atfw::trade_api::standard_price_key_hash_type,
                     atfw::trade_api::standard_price_key_equal_type>
      invalid_price_pool_keys;

  // 没有托管档位的分组会在清理时整体删除。
  if (group.current_main_slot_ids.empty() && group.current_replicate_slot_ids.empty()) {
    return;
  }

  std::unordered_set<int32_t> invalid_market_id;
  for (auto& market_data : group.market_data) {
    if (!market_data.second) {
      continue;
    }

    std::unordered_set<int32_t> invalid_product_type;
    for (auto& order_type_data : market_data.second->product_data) {
      std::unordered_set<atfw::trade::DTradeMarketProductKey, atfw::trade_api::product_key_hash_type,
                         atfw::trade_api::product_key_equal_type>
          invalid_product_keys;

      for (auto& product_inst : order_type_data.second) {
        if (!product_inst.second) {
          continue;
        }

        // 记录有效的商品数据
        valid_product_distribution.insert(product_inst.second.get());

        // 记录有效的价格池
        if (product_inst.second->get_price_pool()) {
          valid_price_pools.insert(product_inst.second->get_price_pool().get());
        }

        // 检测档位
        if (product_inst.second->run_leak_checking(group_id, order_type_data.first)) {
          invalid_product_keys.insert(product_inst.first);
        }
      }

      for (const auto& leak_key : invalid_product_keys) {
        FWLOGWARNING("[LEAK]: Area {}, group {} found leak product {}:{}:{}", area_code, group_id, leak_key.area_code(),
                     leak_key.trade_market_id(), leak_key.trade_product_id());
        // TODO(any): OSSLOG
        remove_product_from_group(group, *market_data.second,
                                  static_cast<atfw::trade::DTradeOrderTicketMeta::TypeCase>(order_type_data.first),
                                  leak_key);
      }
      if (order_type_data.second.empty()) {
        invalid_product_type.insert(order_type_data.first);
      }
    }
    for (const auto& product_type : invalid_product_type) {
      market_data.second->product_data.erase(product_type);
    }

    if (market_data.second->product_data.empty()) {
      invalid_market_id.insert(market_data.first);
    }
  }
  for (const auto& market_id : invalid_market_id) {
    group.market_data.erase(market_id);
  }

  // 无效的价格池
  for (auto& price_pool : group.price_pool_data) {
    if (valid_price_pools.end() == valid_price_pools.find(price_pool.second.get())) {
      invalid_price_pool_keys.insert(price_pool.first);
    }
  }

  for (const auto& leak_key : invalid_price_pool_keys) {
    FWLOGWARNING("[LEAK]: Area {}, group {} found leak price pool {}:{}:{}", area_code, group_id, leak_key.area_code(),
                 leak_key.price_pool_id(), leak_key.trade_product_id());
    // TODO(any): OSSLOG
    group.price_pool_data.erase(leak_key);
  }

  // 无效的价格曲线
  std::unordered_set<atfw::trade::DTradeMarketProductKey, atfw::trade_api::product_key_hash_type,
                     atfw::trade_api::product_key_equal_type>
      invalid_product_histogram_keys;
  for (auto& product_histogram : group.product_histogram_data) {
    if (!product_histogram.second) {
      invalid_product_histogram_keys.insert(product_histogram.first);
      continue;
    }

    if (!excel::get_ExcelTradeCommodity_by_id_market_id(product_histogram.first.trade_product_id(),
                                                        product_histogram.first.trade_market_id())) {
      invalid_product_histogram_keys.insert(product_histogram.first);
    }
  }

  for (const auto& leak_key : invalid_product_histogram_keys) {
    FWLOGWARNING("[LEAK]: Area {}, group {} found leak product histogram {}:{}:{}", area_code, group_id,
                 leak_key.area_code(), leak_key.trade_market_id(), leak_key.trade_product_id());
    // TODO(any): OSSLOG
    group.product_histogram_data.erase(leak_key);
  }

  // 无效的价格索引
  for (auto& market_data : group.market_data) {
    if (!market_data.second) {
      continue;
    }

    for (auto& query_data : market_data.second->query_index) {
      std::set<product_index_hot_sale_key> invalid_hot_sale_keys;
      std::unordered_map<product_index_custom_index_pair, std::set<product_index_custom_index_key>,
                         group_market_index_set::custom_index_pair_hash>
          invalid_custom_index_keys;
      std::set<product_index_search_key> invalid_search_keys;

      // 热销
      for (auto& product_inst : query_data.second.hot_sale) {
        if (!product_inst.second) {
          invalid_hot_sale_keys.insert(product_inst.first);
          continue;
        }

        if (valid_product_distribution.end() == valid_product_distribution.find(product_inst.second.get())) {
          invalid_hot_sale_keys.insert(product_inst.first);
        }
      }

      // 自定义索引
      for (auto& custom_index_inst : query_data.second.custom_index) {
        for (auto& product_inst : custom_index_inst.second) {
          if (!product_inst.second) {
            invalid_custom_index_keys[custom_index_inst.first].insert(product_inst.first);
            continue;
          }

          if (valid_product_distribution.end() == valid_product_distribution.find(product_inst.second.get())) {
            invalid_custom_index_keys[custom_index_inst.first].insert(product_inst.first);
          }
        }
      }

      // 搜索
      for (auto& product_inst : query_data.second.search_index) {
        if (!product_inst.second) {
          invalid_search_keys.insert(product_inst.first);
          continue;
        }

        if (valid_product_distribution.end() == valid_product_distribution.find(product_inst.second.get())) {
          invalid_search_keys.insert(product_inst.first);
        }
      }

      // 热销
      for (const auto& leak_key : invalid_hot_sale_keys) {
        FWLOGWARNING(
            "[LEAK]: Area {}, group {}, market {} found leak hot sale index "
            "has_order={},deal_count={},product_id={}",
            area_code, group_id, market_data.first, leak_key.has_order, leak_key.deal_count, leak_key.product_id);
        // TODO(any): OSSLOG
        query_data.second.hot_sale.erase(leak_key);
      }

      // 自定义索引
      for (auto& leak_key_l1 : invalid_custom_index_keys) {
        auto& custom_index_map = query_data.second.custom_index[leak_key_l1.first];
        for (const auto& leak_key_l2 : leak_key_l1.second) {
          FWLOGWARNING(
              "[LEAK]: Area {}, group {}, market {} found leak custom index {}:{} "
              "has_order={},rarity={},recommend_score={},search_order={},product_id={}",
              area_code, group_id, market_data.first, leak_key_l1.first.index_type, leak_key_l1.first.index_value,
              leak_key_l2.has_order, leak_key_l2.rarity, leak_key_l2.recommend_score, leak_key_l2.search_order,
              leak_key_l2.product_id);
          // TODO(any): OSSLOG
          custom_index_map.erase(leak_key_l2);
        }
        if (custom_index_map.empty()) {
          query_data.second.custom_index.erase(leak_key_l1.first);
        }
      }

      // 搜索
      for (const auto& leak_key : invalid_search_keys) {
        FWLOGWARNING(
            "[LEAK]: Area {}, group {}, market {} found leak search index "
            "has_order={},rarity={},recommend_score={},search_order={},lowest_price={},product_id={}",
            area_code, group_id, market_data.first, leak_key.has_order, leak_key.rarity, leak_key.recommend_score,
            leak_key.search_order, leak_key.lowest_price, leak_key.product_id);

        // TODO(any): OSSLOG
        query_data.second.search_index.erase(leak_key);
      }
    }
  }
}

global_index_manager::group_data_type* global_index_manager::get_global_index(int32_t area_code,
                                                                              int32_t slot_id) const {
  group_data_type* global_index_ptr = nullptr;

  do {
    auto area_iter = global_index_.find(area_code);
    if (area_iter == global_index_.end()) {
      break;
    }

    const auto& area_info = area_iter->second;
    if (!area_info) {
      break;
    }

    int32_t group_id = atfw::trade_api::get_index_slot_group_id(slot_id);
    if (group_id <= 0) {
      break;
    }

    auto group_iter = area_info->find(group_id);
    if (group_iter == area_info->end()) {
      break;
    }

    auto& group_info = group_iter->second;
    if (!group_info) {
      break;
    }

    global_index_ptr = group_info.get();
  } while (false);

  return global_index_ptr;
}

global_index_manager::group_data_type* global_index_manager::get_global_index(
    const atfw::trade::DTradeMarketProductKey& product_key) const {
  int32_t group_id = atfw::trade_api::get_index_slot_group_id(product_key);
  if (group_id <= 0) {
    return nullptr;
  }

  auto iter_area = global_index_.find(product_key.area_code());
  if (iter_area == global_index_.end()) {
    return nullptr;
  }
  if (!iter_area->second) {
    return nullptr;
  }

  auto iter_group = iter_area->second->find(group_id);
  if (iter_group == iter_area->second->end()) {
    return nullptr;
  }

  return iter_group->second.get();
}

global_index_manager::group_market_data_type* global_index_manager::get_market_data(int32_t area_code, int32_t slot_id,
                                                                                    int32_t market_id) const {
  group_data_type* group_data = get_global_index(area_code, slot_id);
  if (nullptr == group_data) {
    return nullptr;
  }

  auto iter_market = group_data->market_data.find(market_id);
  if (iter_market == group_data->market_data.end()) {
    return nullptr;
  }

  return iter_market->second.get();
}

global_index_manager::group_market_data_type* global_index_manager::get_market_data(
    const atfw::trade::DTradeMarketProductKey& product_key) const {
  group_data_type* group_data = get_global_index(product_key);
  if (nullptr == group_data) {
    return nullptr;
  }

  auto iter_market = group_data->market_data.find(product_key.trade_market_id());
  if (iter_market == group_data->market_data.end()) {
    return nullptr;
  }

  return iter_market->second.get();
}

bool global_index_manager::group_market_index_set::select_custom_index(
    const atfw::trade::DTradeProductSearchRule& rule, const custom_index_one_index_type*& selected) const {
  selected = nullptr;
  // 各条件取交集，同一条件的多个值取并集。单值条件中选择候选商品最少的一组。
  for (const auto& condition : rule.custom_index_type()) {
    if (condition.type_id() == 0 || condition.type_value_size() != 1) {
      continue;
    }
    auto entry = custom_index.find({condition.type_id(), condition.type_value(0)});
    if (entry == custom_index.end() || entry->second.empty()) {
      return false;
    }
    if (selected == nullptr || entry->second.size() < selected->size()) {
      selected = &entry->second;
    }
  }
  return true;
}

int32_t global_index_manager::search_custom_search_combined_index(
    rpc::context& ctx, int32_t slot_id, const atfw::trade::DTradeRecommendProductRule& search_rule,
    const atfw::trade::DTradeIndexCustomSearchRule& custom_query, atfw::trade::DTradeRecommendProductResult& data) {
  auto& output = *data.add_custom_search_result();
  output.set_sequence(custom_query.sequence());
  if (custom_query.has_private_data()) {
    protobuf_copy_message(*output.mutable_private_data(), custom_query.private_data());
  }
  if (custom_query.count() <= 0) {
    return PROJECT_NAMESPACE_ID::EN_SUCCESS;
  }

  auto* index = get_global_index_order_type_data(ctx, search_rule.area_code(), slot_id, search_rule.trade_market_id(),
                                                 search_rule.order_type());
  if (index == nullptr) {
    return PROJECT_NAMESPACE_ID::EN_SUCCESS;
  }

  const auto& filter = custom_query.filter_rule();
  const group_market_index_set::custom_index_one_index_type* selected = nullptr;
  if (!index->select_custom_index(filter.product_rule(), selected)) {
    return PROJECT_NAMESPACE_ID::EN_SUCCESS;
  }

  std::unique_ptr<atfw::trade_api::product_label_view_key> query_label;
  if (filter.has_product_rule()) {
    query_label =
        std::make_unique<atfw::trade_api::product_label_view_key>(search_rule.trade_market_id(), filter.product_rule());
  }

  if (selected != nullptr) {
    return search_global_by_custom_search(custom_query, *selected, query_label.get(), output);
  }

  append_product_search_page<product_index_search_key>(custom_query, index->search_index, query_label.get(), output);
  return PROJECT_NAMESPACE_ID::EN_SUCCESS;
}

int32_t global_index_manager::search_global_by_custom_search(
    const atfw::trade::DTradeIndexCustomSearchRule& search_rule,
    const group_market_index_set::custom_index_one_index_type& index_data,
    const atfw::trade_api::product_label_view_key* query_label, atfw::trade::DTradeIndexCustomSearchResult& output) {
  append_product_search_page<product_index_custom_index_key>(search_rule, index_data, query_label, output);
  return PROJECT_NAMESPACE_ID::EN_SUCCESS;
}

global_index_manager::group_market_index_set* global_index_manager::get_global_index_order_type_data(
    rpc::context& ctx, int32_t area_code, int32_t slot_id, int32_t market_id, int32_t order_type) {
  if (slot_id <= 0) {
    return nullptr;
  }
  auto* const global_index_ptr = get_global_index(area_code, slot_id);
  if (nullptr == global_index_ptr) {
    FCTXLOGINFO(ctx, "cannot find global index by area_code {}, slot_id {}", area_code, slot_id);
    return nullptr;
  }

  auto market_index = global_index_ptr->market_data.find(market_id);
  if (market_index == global_index_ptr->market_data.end() || !market_index->second) {
    FCTXLOGINFO(ctx, "cannot find market {} in global index by area_code {}, slot_id {}", market_id, area_code,
                slot_id);
    return nullptr;
  }

  // Fallback to sales
  if (0 == order_type) {
    order_type = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  }

  auto iter_order_type = market_index->second->query_index.find(order_type);
  if (iter_order_type == market_index->second->query_index.end()) {
    FCTXLOGINFO(ctx, "cannot find order type {} in global index by area_code {}, slot_id {}, market {}", order_type,
                area_code, slot_id, market_id);
    return nullptr;
  }
  return &iter_order_type->second;
}

int32_t global_index_manager::search_hot_product(rpc::context& ctx, int32_t slot_id,
                                                 const atfw::trade::DTradeRecommendProductRule& search_rule,
                                                 atfw::trade::DTradeRecommendProductResult& output) {
  int32_t ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;
  const int64_t search_count = search_rule.hot_sale_rule().count();
  if (search_count <= 0) {
    return ret;
  }

  auto* const global_index_ptr = get_global_index(search_rule.area_code(), slot_id);
  if (nullptr == global_index_ptr) {
    FCTXLOGINFO(ctx, "cannot find global index by area_code {}, slot_id {}", search_rule.area_code(), slot_id);
    return ret;
  }

  // Fallback to sales
  int32_t order_type = search_rule.order_type();
  if (0 == order_type) {
    order_type = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  }

  auto market_index = global_index_ptr->market_data.find(search_rule.trade_market_id());
  if (market_index == global_index_ptr->market_data.end() || !market_index->second) {
    FCTXLOGINFO(ctx, "cannot find market {} in global index by area_code {}, slot_id {}", search_rule.trade_market_id(),
                search_rule.area_code(), slot_id);
    return ret;
  }

  auto iter_order_type = market_index->second->query_index.find(order_type);
  if (iter_order_type == market_index->second->query_index.end()) {
    FCTXLOGINFO(ctx, "cannot find order type {} in global index by area_code {}, slot_id {}, market {}", order_type,
                search_rule.area_code(), slot_id, search_rule.trade_market_id());
    return ret;
  }

  product_index_hot_sale_key search_key = product_index_hot_sale_key::min();
  if (search_rule.hot_sale_rule().filter_rule().has_bound()) {
    search_key.product_id = search_rule.hot_sale_rule().filter_rule().bound().trade_product_id();
    search_key.deal_count = search_rule.hot_sale_rule().filter_rule().bound().sale_count();
    search_key.has_order = search_rule.hot_sale_rule().filter_rule().bound().has_order();
    search_key.lowest_price = search_rule.hot_sale_rule().filter_rule().bound().lowest_price();
  }

  std::unique_ptr<atfw::trade_api::product_label_view_key> query_label;
  if (search_rule.hot_sale_rule().filter_rule().has_product_rule()) {
    query_label = std::make_unique<atfw::trade_api::product_label_view_key>(
        search_rule.trade_market_id(), search_rule.hot_sale_rule().filter_rule().product_rule());
  }

  auto& hot_sale_result = *output.mutable_hot_sale_result();
  do {
    const auto& index = iter_order_type->second.hot_sale;
    auto search_iter = search_rule.hot_sale_rule().filter_rule().has_bound() ? index.upper_bound(search_key)
                                                                             : index.lower_bound(search_key);
    if (search_iter == iter_order_type->second.hot_sale.end()) {
      return ret;
    }
    for (; search_iter != iter_order_type->second.hot_sale.end(); ++search_iter) {
      if (!search_iter->second) {
        continue;
      }

      // Label 过滤
      if (query_label) {
        if (!search_iter->second->match(*query_label)) {
          continue;
        }
      }

      if (hot_sale_result.info_size() >= search_count) {
        hot_sale_result.set_more_info(true);
        break;
      }

      search_iter->second->dump(*hot_sale_result.add_info());
    }
  } while (false);

  return ret;
}

int32_t global_index_manager::custom_search_product(rpc::context& ctx, int32_t slot_id,
                                                    const atfw::trade::DTradeRecommendProductRule& input_rule,
                                                    atfw::trade::DTradeRecommendProductResult& output) {
  for (const auto& rule : input_rule.custom_search_rule()) {
    const int32_t result = search_custom_search_combined_index(ctx, slot_id, input_rule, rule, output);
    if (result != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
      return result;
    }
  }
  return PROJECT_NAMESPACE_ID::EN_SUCCESS;
}

void global_index_manager::reload_slot_configure() {
  // Reload模式要重建商品列表
  update_index_slot_distribution(true);

  // 设置自动清理
  FWLOGINFO("MOVEINOUT setup_delay_cleaup");
  setup_delay_cleaup();
}

product_distribution::reload_mode global_index_manager::update_product_index_versions() {
  using reload_mode = product_distribution::reload_mode;
  const auto& group = excel::get_current_config_group();
  // 按需加载时，表读入后才有内容哈希。加载失败时保留上次成功的版本。
  if (!group || group->ExcelTradeCommodity.load_all() < 0 || group->ExcelItemType.load_all() < 0 ||
      group->ExcelTradeSearchOrder.load_all() < 0) {
    return reload_mode::kSlotsOnly;
  }

  const auto commodity = excel::get_ExcelTradeCommodity_version(group);
  const auto item_type = excel::get_ExcelItemType_version(group);
  const auto search_order = excel::get_ExcelTradeSearchOrder_version(group);
  auto mode = reload_mode::kSlotsOnly;
  if (!product_index_versions_.initialized || product_index_versions_.commodity != commodity ||
      product_index_versions_.item_type != item_type) {
    mode = reload_mode::kLabelsAndCustomIndex;
  } else if (product_index_versions_.search_order != search_order) {
    mode = reload_mode::kSearchOrder;
  }
  product_index_versions_ = {commodity, item_type, search_order, true};
  return mode;
}

void global_index_manager::update_index_slot_distribution(bool reload_configure) {
  auto* common_module = logic_server_last_common_module();
  if (common_module != nullptr) {
    update_index_etcd_revision(common_module->get_service_discovery_version(
        atfw::shared::config::logic_discovery_selector_cfg::kTradesvrIndexFieldNumber));
  }
  index_loaded_etcd_revision_ = index_distribute_etcd_revision_;
  FWLOGINFO("MOVEINOUT update_index_slot_distribution reload_configure {} global_index size {}, etcd revision: {}",
            reload_configure, global_index_.size(), index_loaded_etcd_revision_);
  rebuild_local_slot_distribution();

  const auto mode = reload_configure ? update_product_index_versions() : product_distribution::reload_mode::kSlotsOnly;
  bool need_setup_cleanup = false;
  std::unordered_set<const product_distribution*> triggered_product;

  for (auto& area_index : global_index_) {
    if (!area_index.second) {
      continue;
    }

    // 先所有Slot分布设为就绪状态,然后完成初始化流程
    for (auto& group_data : *area_index.second) {
      if (!group_data.second) {
        continue;
      }

      group_data.second->slot_distribution_ready = true;
      if (!group_data.second->initialized) {
        initialize_group(area_index.first, group_data.first, *group_data.second);

        // 新增的商品全部都会自动触发on_slot_move_inout，不需要再触发一次
        for (auto& market_data : group_data.second->market_data) {
          if (!market_data.second) {
            continue;
          }
          for (auto& product_type_data : market_data.second->product_data) {
            for (auto& product_data : product_type_data.second) {
              if (!product_data.second) {
                continue;
              }

              triggered_product.insert(product_data.second.get());
            }
          }
        }
      }
      // product_historgram reload
      for (auto& product_data : group_data.second->product_histogram_data) {
        if (!product_data.second) {
          continue;
        }
        product_data.second->reload();
      }
    }

    if (reload_configure) {
      reload_area_products(area_index.first, *area_index.second, triggered_product);
    }

    // 商品列表触发
    for (auto& group_data : *area_index.second) {
      if (!group_data.second) {
        continue;
      }
      // 如果虚拟分组有新增或减少，设置自动清理
      if (!need_setup_cleanup &&
          (group_data.second->current_main_slot_ids.empty() && group_data.second->current_replicate_slot_ids.empty()) !=
              (group_data.second->previous_main_slot_ids.empty() &&
               group_data.second->previous_replicate_slot_ids.empty())) {
        FWLOGINFO("MOVEINOUT need_setup_cleanup = true");
        need_setup_cleanup = true;
      }

      // 未变化则不需要触发
      bool replicate_status_changes = group_data.second->current_replicate_slot_ids.empty() !=
                                      group_data.second->previous_replicate_slot_ids.empty();

      FWLOGINFO("MOVEINOUT group {} -> main slot id size: {}, replicate slot id size: {}", group_data.first,
                group_data.second->current_main_slot_ids.size(), group_data.second->current_replicate_slot_ids.size());

      for (auto& market_data : group_data.second->market_data) {
        if (!market_data.second) {
          continue;
        }
        for (auto& product_type_data : market_data.second->product_data) {
          for (auto& product_data : product_type_data.second) {
            if (!product_data.second) {
              continue;
            }

            if (triggered_product.end() != triggered_product.find(product_data.second.get())) {
              continue;
            }

            triggered_product.insert(product_data.second.get());
            product_data.second->reload(mode);
            if (replicate_status_changes) {
              FWLOGDEBUG("MOVEINOUT {} on_index_slot_move_inout", *product_data.second);
              product_data.second->on_index_slot_move_inout(group_data.second->current_main_slot_ids,
                                                            !group_data.second->current_replicate_slot_ids.empty());
            } else {
              bool previous_hold_main_slot = group_data.second->previous_main_slot_ids.end() !=
                                             group_data.second->previous_main_slot_ids.find(
                                                 product_data.second->get_configure_index_main_slot_id());
              bool current_hold_main_slot = group_data.second->current_main_slot_ids.end() !=
                                            group_data.second->current_main_slot_ids.find(
                                                product_data.second->get_configure_index_main_slot_id());
              if (previous_hold_main_slot != current_hold_main_slot) {
                FWLOGDEBUG("MOVEINOUT {} on_index_slot_move_inout", *product_data.second);
                product_data.second->on_index_slot_move_inout(group_data.second->current_main_slot_ids,
                                                              !group_data.second->current_replicate_slot_ids.empty());
              }
            }
          }
        }
      }
    }
  }

  // 如果虚拟分组有新增或减少，设置自动清理
  // Reload模式caller会设置清理定时器，这里不用重复设置
  if (need_setup_cleanup && !reload_configure) {
    FWLOGINFO("MOVEINOUT setup_delay_cleaup");
    setup_delay_cleaup();
  }

  // TODO(any): OSSLOG
}

void global_index_manager::rebuild_local_slot_distribution() {
  // 第一步，清空所有的slot id一会儿重算
  for (auto& area_index : global_index_) {
    if (!area_index.second) {
      continue;
    }

    for (auto& group_data : *area_index.second) {
      if (!group_data.second) {
        continue;
      }

      group_data.second->slot_distribution_ready = false;
      group_data.second->previous_main_slot_ids.clear();
      group_data.second->previous_replicate_slot_ids.clear();
      group_data.second->current_main_slot_ids.swap(group_data.second->previous_main_slot_ids);
      group_data.second->current_replicate_slot_ids.swap(group_data.second->previous_replicate_slot_ids);
      group_data.second->current_group_service_server_ids.clear();
    }
  }

  // 重设Main slot和replicate slot集合
  uint64_t local_server_id = logic_config::me()->get_local_server_id();
  gsl::string_view local_server_name = logic_config::me()->get_local_server_name();
  for (const auto& area_code : logic_config::me()->get_logic_cfg().trade().available_area_code()) {
    for (int32_t slot_id = 1; slot_id <= atfw::trade::EN_TRADE_CONST_SETTING_SHARDING_SIZE; ++slot_id) {
      // 用于数据同步，也要同步到scaling目标节点
      logic_hpa_discovery_select_mode target_mode[] = {
          logic_hpa_discovery_select_mode::kReady,
          logic_hpa_discovery_select_mode::kTarget,
      };
      for (const auto& mode : target_mode) {
        auto service_node = atfw::trade_api::get_server_node_of_index_slot(area_code, slot_id, mode);
        if (!service_node) {
          FWLOGWARNING("MOVEINOUT fail to get index node for area_code {} slot_id {}.continue", area_code, slot_id);
          continue;
        }

        if (service_node->get_discovery_info().id() != 0) {
          if (service_node->get_discovery_info().id() != local_server_id) {
            continue;
          }
        } else {
          if (local_server_name != gsl::string_view{service_node->get_discovery_info().name()}) {
            continue;
          }
        }

        int32_t group_id = atfw::trade_api::get_index_slot_group_id(slot_id);
        if (group_id <= 0) {
          FWLOGERROR("Invalid group id {} for slot id {}", group_id, slot_id);
          continue;
        }

        std::unique_ptr<group_map_type>& area_ptr = global_index_[area_code];
        if (!area_ptr) {
          area_ptr = std::make_unique<group_map_type>();
        }
        if (!area_ptr) {
          FWLOGERROR("malloc {} failed", "group_map_type");
          continue;
        }

        std::unique_ptr<group_data_type>& group_ptr = (*area_ptr)[group_id];
        if (!group_ptr) {
          group_ptr = std::make_unique<group_data_type>();
          group_ptr->initialized = false;
          group_ptr->slot_distribution_ready = false;
        }
        if (atfw::trade_api::is_main_index_slot(slot_id) && mode == logic_hpa_discovery_select_mode::kReady) {
          group_ptr->current_main_slot_ids.insert(slot_id);
        } else {
          group_ptr->current_replicate_slot_ids.insert(slot_id);
        }
      }
    }
  }
}

void global_index_manager::reload_area_products(int32_t area_code, group_map_type& area_groups,
                                                std::unordered_set<const product_distribution*>& triggered_product) {
  const auto& config_group = excel::get_current_config_group();
  for (const auto& market_cfg : excel::get_ExcelTradeMarket_all_of_id(config_group)) {
    if (!market_cfg.second) {
      continue;
    }
    if (!is_available_market_type(market_cfg.second->market_type())) {
      continue;
    }

    auto product_list_cfg = excel::get_ExcelTradeCommodity_by_market_id(config_group, market_cfg.second->id());
    if (!product_list_cfg) {
      continue;
    }

    for (const auto& product_cfg : *product_list_cfg) {
      if (!product_cfg) {
        continue;
      }

      atfw::trade::DTradeMarketProductKey product_key;
      product_key.set_area_code(area_code);
      product_key.set_trade_market_id(product_cfg->market_id());
      product_key.set_trade_product_id(product_cfg->id());

      int32_t group_id = atfw::trade_api::get_index_slot_group_id(product_key);
      if (group_id <= 0) {
        FWLOGERROR("product {} do not have a valid group id", product_key.ShortDebugString());
        continue;
      }

      auto iter_group = area_groups.find(group_id);
      // 找不到说明本服务节点未处理该group的任何slot
      if (iter_group == area_groups.end()) {
        continue;
      }
      if (!iter_group->second) {
        continue;
      }

      auto& group_ptr = iter_group->second;

      // 新增商品
      auto& market_data = group_ptr->market_data[product_key.trade_market_id()];
      if (!market_data) {
        market_data = std::make_unique<group_market_data_type>();
      }
      if (!market_data) {
        FWLOGERROR("malloc {} failed", "group_market_data_type");
        continue;
      }

      index_order_types order_types =
          get_available_order_types(market_cfg.second->market_type(), market_cfg.second->ticket_type());
      for (const auto& product_type : order_types.types()) {
        auto& product_ptr = market_data->product_data[static_cast<int32_t>(product_type)][product_key];
        if (product_ptr) {
          continue;
        }

        product_ptr = atfw::util::memory::make_strong_rc<product_distribution>(product_type, product_key);
        if (product_ptr) {
          triggered_product.insert(product_ptr.get());
          product_ptr->init(order_distribute_etcd_revision_);
          FWLOGDEBUG("MOVEINOUT {} on_index_slot_move_inout", *product_ptr);
          product_ptr->on_index_slot_move_inout(group_ptr->current_main_slot_ids,
                                                !group_ptr->current_replicate_slot_ids.empty());
        }
      }
    }
  }
}

void global_index_manager::update_order_slot_distribution() {
  auto* common_module = logic_server_last_common_module();
  if (common_module != nullptr) {
    update_order_etcd_revision(common_module->get_service_discovery_version(
        atfw::shared::config::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber));
  }
  order_loaded_etcd_revision_ = order_distribute_etcd_revision_;
  FWLOGINFO("Update order slot distribution to etcd version {}", order_loaded_etcd_revision_);

  for (auto& area_index : global_index_) {
    if (!area_index.second) {
      continue;
    }

    // 先所有Slot分布设为就绪状态,然后完成初始化流程
    for (auto& group_data : *area_index.second) {
      if (!group_data.second) {
        continue;
      }

      for (auto& market_data : group_data.second->market_data) {
        if (!market_data.second) {
          continue;
        }
        for (auto& product_type_data : market_data.second->product_data) {
          for (auto& product_data : product_type_data.second) {
            if (!product_data.second) {
              continue;
            }

            product_data.second->on_order_slot_update(order_loaded_etcd_revision_);
          }
        }
      }
    }
  }
}

void global_index_manager::initialize_group(int32_t area_code, int32_t group_id, group_data_type& group_data) {
  group_data.area_code = area_code;
  group_data.group_id = group_id;
  group_data.initialized = true;
  FWLOGINFO("Index initialize group {}:{} with {} main slot(s) and {} replicate slot(s)", area_code, group_id,
            group_data.current_main_slot_ids.size(), group_data.current_replicate_slot_ids.size());

  // 当前group不管理任何数据
  if (group_data.current_main_slot_ids.empty() && group_data.current_replicate_slot_ids.empty()) {
    return;
  }

  // 遍历所有的商品，加入到当前分组索引
  auto config_group = excel::get_current_config_group();
  for (const auto& market_cfg : excel::get_ExcelTradeMarket_all_of_id(config_group)) {
    if (!market_cfg.second) {
      continue;
    }
    if (!is_available_market_type(market_cfg.second->market_type())) {
      continue;
    }

    auto product_list_cfg = excel::get_ExcelTradeCommodity_by_market_id(config_group, market_cfg.second->id());
    if (!product_list_cfg) {
      continue;
    }
    for (const auto& product_cfg : *product_list_cfg) {
      if (!product_cfg) {
        continue;
      }

      atfw::trade::DTradeMarketProductKey product_key;
      product_key.set_area_code(area_code);
      product_key.set_trade_market_id(product_cfg->market_id());
      product_key.set_trade_product_id(product_cfg->id());

      if (group_id != atfw::trade_api::get_index_slot_group_id(product_key)) {
        continue;
      }

      // 新增商品
      auto& market_data = group_data.market_data[product_cfg->market_id()];
      if (!market_data) {
        market_data = std::make_unique<group_market_data_type>();
      }
      if (!market_data) {
        FWLOGERROR("malloc {} failed", "group_market_data_type");
        continue;
      }

      index_order_types order_types =
          get_available_order_types(market_cfg.second->market_type(), market_cfg.second->ticket_type());
      for (const auto& product_type : order_types.types()) {
        auto& product_ptr = market_data->product_data[static_cast<int32_t>(product_type)][product_key];
        if (!product_ptr) {
          product_ptr = atfw::util::memory::make_strong_rc<product_distribution>(product_type, product_key);
        }

        if (!group_data.slot_distribution_ready) {
          FWLOGERROR("initialize group {}:{} will have error if slot distribution is not ready", area_code, group_id);
        }

        if (product_ptr) {
          product_ptr->init(order_distribute_etcd_revision_);
          FWLOGDEBUG("MOVEINOUT {} on_index_slot_move_inout", *product_ptr);
          product_ptr->on_index_slot_move_inout(group_data.current_main_slot_ids,
                                                !group_data.current_replicate_slot_ids.empty());
        }
      }
    }
  }
}

void global_index_manager::cleanup_invalid_area_codes() {
  std::unordered_set<int32_t> invalid_area_codes;
  invalid_area_codes.reserve(global_index_.size());
  for (auto& area_data : global_index_) {
    invalid_area_codes.insert(area_data.first);
  }

  for (const auto& current_service_area_code : logic_config::me()->get_logic_cfg().trade().available_area_code()) {
    invalid_area_codes.erase(current_service_area_code);
  }

  for (const auto& invalid_area_code : invalid_area_codes) {
    auto iter = global_index_.find(invalid_area_code);
    if (iter == global_index_.end()) {
      continue;
    }

    FWLOGINFO("Index destroy area {}", invalid_area_code);
    if (!iter->second) {
      global_index_.erase(iter);
      continue;
    }

    for (auto& group : *iter->second) {
      FWLOGINFO("Index destroy group {}:{}", invalid_area_code, group.first);
    }

    global_index_.erase(iter);
  }
}

void global_index_manager::cleanup_invalid_groups() {
  std::unordered_set<int32_t> invalid_area_codes;
  for (auto& area_index : global_index_) {
    if (!area_index.second) {
      invalid_area_codes.insert(area_index.first);
      continue;
    }

    std::unordered_set<int32_t> invalid_group_ids;
    for (auto& group_data : *area_index.second) {
      if (!group_data.second) {
        invalid_group_ids.insert(group_data.first);
        continue;
      }

      if (group_data.second->current_main_slot_ids.empty() && group_data.second->current_replicate_slot_ids.empty()) {
        invalid_group_ids.insert(group_data.first);
      }
    }

    for (const auto& invalid_group_id : invalid_group_ids) {
      auto iter = area_index.second->find(invalid_group_id);
      if (iter == area_index.second->end()) {
        continue;
      }
      if (!iter->second) {
        FWLOGINFO("Index destroy group {}:{}", area_index.first, invalid_group_id);
        area_index.second->erase(iter);
        continue;
      }

      // 清理关联资源
      // 最后再清理虚拟分组

      FWLOGINFO("Index destroy group {}:{}", area_index.first, invalid_group_id);
      area_index.second->erase(iter);
    }
    if (area_index.second->empty()) {
      invalid_area_codes.insert(area_index.first);
    }
  }

  for (const auto& invalid_area_code : invalid_area_codes) {
    FWLOGINFO("Index destroy area {}", invalid_area_code);
    global_index_.erase(invalid_area_code);
  }
}

void global_index_manager::cleanup_group_data(int32_t area_code, group_data_type& group_data) {
  auto config_group = excel::get_current_config_group();

  // 收集有效的价格池
  std::unordered_set<atfw::trade::DTradeStandardPriceKey, atfw::trade_api::standard_price_key_hash_type,
                     atfw::trade_api::standard_price_key_equal_type>
      valid_price_pools;

  // 分组数变化后，商品可能仍在配置表中，但已经迁到其他组。
  auto is_current_product = [&](const atfw::trade::DTradeMarketProductKey& key) {
    return group_data.group_id == atfw::trade_api::get_index_slot_group_id(key) &&
           nullptr != excel::get_ExcelTradeCommodity_by_id_market_id(config_group, key.trade_product_id(),
                                                                     key.trade_market_id());
  };

  // 剔除无效的商品
  std::unordered_set<int32_t> invalid_market_id;
  atfw::trade::DTradeStandardPriceKey current_price_key;
  current_price_key.set_area_code(area_code);
  for (auto& market_data : group_data.market_data) {
    if (!market_data.second) {
      invalid_market_id.insert(market_data.first);
      continue;
    }
    auto market_cfg = excel::get_ExcelTradeMarket_by_id(config_group, market_data.first);
    bool is_market_available = false;
    index_order_types available_order_types;
    if (market_cfg) {
      current_price_key.set_price_pool_id(market_cfg->calculate_pool_id());
      is_market_available = is_available_market_type(market_cfg->market_type());
      available_order_types = get_available_order_types(market_cfg->market_type(), market_cfg->ticket_type());
    }

    std::unordered_set<int32_t> invalid_product_type;
    for (auto& product_type_data : market_data.second->product_data) {
      std::unordered_set<atfw::trade::DTradeMarketProductKey, atfw::trade_api::product_key_hash_type,
                         atfw::trade_api::product_key_equal_type>
          invalid_product_id;
      bool is_product_type_available = is_available_order_types(
          static_cast<atfw::trade::DTradeOrderTicketMeta::TypeCase>(product_type_data.first), available_order_types);
      for (auto& product_data : product_type_data.second) {
        if (!market_cfg || !is_market_available || !is_product_type_available || !product_data.second) {
          FWLOGDEBUG(
              "product {}:{}:{} market_cfg {} is_market_available {} is_product_type_available {} "
              "product_type_data.first {} product_data.second "
              "{}",
              product_data.first.area_code(), product_data.first.trade_market_id(),
              product_data.first.trade_product_id(), reinterpret_cast<const void*>(market_cfg.get()),
              is_market_available, is_product_type_available, static_cast<int32_t>(product_type_data.first),
              reinterpret_cast<const void*>(product_data.second.get()));
          invalid_product_id.insert(product_data.first);
          continue;
        }

        if (!is_current_product(product_data.first)) {
          FWLOGDEBUG("product {}:{}:{} no longer belongs to group {}", area_code, market_data.first,
                     product_data.first.trade_product_id(), group_data.group_id);
          invalid_product_id.insert(product_data.first);
          continue;
        }

        // 记录有效的价格池
        current_price_key.set_trade_product_id(product_data.first.trade_product_id());
        valid_price_pools.insert(current_price_key);
      }
      for (const auto& product_key : invalid_product_id) {
        remove_product_from_group(group_data, *market_data.second,
                                  static_cast<atfw::trade::DTradeOrderTicketMeta::TypeCase>(product_type_data.first),
                                  product_key);
      }

      if (product_type_data.second.empty()) {
        invalid_product_type.insert(product_type_data.first);
      }
    }
    for (const auto& product_type : invalid_product_type) {
      market_data.second->product_data.erase(product_type);
    }

    if (market_data.second->product_data.empty()) {
      invalid_market_id.insert(market_data.first);
    }
  }
  for (const auto& market_id : invalid_market_id) {
    group_data.market_data.erase(market_id);
  }

  // 移除无效的商品历史指标
  {
    std::unordered_set<atfw::trade::DTradeMarketProductKey, atfw::trade_api::product_key_hash_type,
                       atfw::trade_api::product_key_equal_type>
        invalid_product_id;
    for (auto& product_hist : group_data.product_histogram_data) {
      if (!product_hist.second || !is_current_product(product_hist.first)) {
        invalid_product_id.insert(product_hist.first);
      }
    }

    for (const auto& product_key : invalid_product_id) {
      group_data.product_histogram_data.erase(product_key);
    }
  }

  // 收集有效的价格池
  std::unordered_set<atfw::trade::DTradeStandardPriceKey, atfw::trade_api::standard_price_key_hash_type,
                     atfw::trade_api::standard_price_key_equal_type>
      invalid_price_pools;
  for (auto& price_pool_data : group_data.price_pool_data) {
    if (valid_price_pools.end() == valid_price_pools.find(price_pool_data.first)) {
      invalid_price_pools.insert(price_pool_data.first);
    }
  }
  for (const auto& price_pool_key : invalid_price_pools) {
    remove_price_pool_from_group(group_data, price_pool_key);
  }
}

void global_index_manager::setup_delay_cleaup() {
  // 清理冷静窗口
  time_t cleanup_tick =
      convert_to_timer_tick(protobuf_to_system_clock(tradesvr_index_get_service_cfg().index_cleanup_delay_window()));
  time_t new_timeout = timers_.get_last_tick() + cleanup_tick;

  auto old_timer = global_index_cleanup_timer_handle_.lock();
  if (old_timer) {
    time_t old_timeout = trade_index_timer_type::get_timer_timeout(*old_timer);
    // 可能再回调中会错位一个tick，短期内重复插入也没必要延期
    if (old_timeout + 1 + (cleanup_tick / 16) >= new_timeout) {
      return;
    }

    trade_index_timer_type::remove_timer(*old_timer);
  }

  timers_.add_timer(
      cleanup_tick,
      [](time_t, const trade_index_timer_type::timer_t&) {
        if (global_index_manager::is_instance_destroyed()) {
          return;
        }

        global_index_manager::me()->cleanup_by_configure();
      },
      nullptr, &global_index_cleanup_timer_handle_);
}

void global_index_manager::cleanup_by_configure() {
  FWLOGINFO("{}", "Start to cleanup invalid datas by configure");
  // 剔除无效区域
  cleanup_invalid_area_codes();

  // 剔除无效虚拟分组
  cleanup_invalid_groups();

  for (auto& area_index : global_index_) {
    if (!area_index.second) {
      continue;
    }

    for (auto& group_data : *area_index.second) {
      if (!group_data.second) {
        continue;
      }

      cleanup_group_data(area_index.first, *group_data.second);
    }
  }
}

void global_index_manager::remove_product_from_group(group_data_type& /*group_data*/,
                                                     group_market_data_type& market_data,
                                                     atfw::trade::DTradeOrderTicketMeta::TypeCase order_type,
                                                     const atfw::trade::DTradeMarketProductKey& product_key) {
  auto iter_product_type = market_data.product_data.find(static_cast<int32_t>(order_type));
  if (iter_product_type == market_data.product_data.end()) {
    return;
  }

  auto iter_product = iter_product_type->second.find(product_key);
  if (iter_product == iter_product_type->second.end()) {
    return;
  }

  // 分组配置可能已更新，直接从原市场移除，避免按新路由误删其他分组的索引。
  if (iter_product->second) {
    market_data.remove_index(*iter_product->second);
  }

  iter_product_type->second.erase(iter_product);
  // 可能在迭代中，不能删除上层
}

void global_index_manager::remove_price_pool_from_group(group_data_type& group_data,
                                                        const atfw::trade::DTradeStandardPriceKey& price_key) {
  group_data.price_pool_data.erase(price_key);
}

product_histogram::ptr_type global_index_manager::mutable_product_histogram(
    const atfw::trade::DTradeMarketProductKey& product_key, bool& is_main_node) {
  product_histogram::ptr_type product_histogram_ptr = nullptr;
  // 获取group_data
  if (global_index_.find(product_key.area_code()) == global_index_.end()) {
    FWLOGERROR("PRODUCT_HISTOGRAM fail to get area_code {} in global_index_", product_key.area_code());
    return product_histogram_ptr;
  }
  auto iter_area = global_index_.find(product_key.area_code());
  if (iter_area == global_index_.end()) {
    return product_histogram_ptr;
  }
  auto& area_index = iter_area->second;
  if (!area_index) {
    return product_histogram_ptr;
  }
  int32_t group_id = atfw::trade_api::get_index_slot_group_id(product_key);
  if (area_index->find(group_id) == area_index->end()) {
    FWLOGERROR("PRODUCT_HISTOGRAM fail to get area_code {} group_id {} in area_index", product_key.area_code(),
               group_id);
    return product_histogram_ptr;
  }

  auto iter_group = area_index->find(group_id);
  if (iter_group == area_index->end()) {
    return product_histogram_ptr;
  }
  auto& group_data = iter_group->second;
  if (!group_data) {
    return product_histogram_ptr;
  }
  if (!group_data->slot_distribution_ready) {
    FWLOGERROR("PRODUCT_HISTOGRAM slot_distribution_ready not ready area_code {} group_id {}", product_key.area_code(),
               group_id);
    return product_histogram_ptr;
  }
  // 判断是否main node
  auto main_slot_id = atfw::trade_api::get_index_main_slot(product_key);
  if (group_data->current_main_slot_ids.find(main_slot_id) != group_data->current_main_slot_ids.end()) {
    // 当前主节点所在svr
    is_main_node = true;
  }
  FWLOGDEBUG("PRODUCT_HISTOGRAM area_code {} group_id {} is_main_slot {} product_id {}", product_key.area_code(),
             group_id, is_main_node, product_key.trade_product_id());

  // 获取product_histogram_data
  auto& product_histogram_data = group_data->product_histogram_data;
  if (product_histogram_data.find(product_key) == product_histogram_data.end()) {
    product_histogram_data[product_key] =
        atfw::util::memory::make_strong_rc<product_histogram>(product_key, is_main_node);
  }
  return product_histogram_data[product_key];
}

rpc::result_code_type global_index_manager::fetch_product_histogram(
    rpc::context& ctx, const atfw::trade::DTradeMarketProductKey& product_key, int64_t cycle,
    atfw::trade::SSTradeProductHistogramPullRsp& rsp) {
  // 获取histogram
  bool is_main_node = false;
  auto histogram_ptr = mutable_product_histogram(product_key, is_main_node);
  if (!histogram_ptr) {
    FWLOGERROR("PRODUCT_HISTOGRAM cannot find histogram for product_key {}", product_key.DebugString());
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY);
  }
  auto& histogram = *histogram_ptr;

  // 包含特定cycle数据，直接返回
  if (cycle > 0 && histogram.has_cycle_between(cycle)) {
    histogram.get_product_calculate_pool_by_cycle(cycle, is_main_node, rsp);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_SUCCESS);
  }

  // 是否需要按需拉取新数据
  auto ret = RPC_AWAIT_CODE_RESULT(histogram.maybe_update(ctx, is_main_node));
  if (ret != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
    FWLOGWARNING("PRODUCT_HISTOGRAM maybe_update failed. ret {}", ret);
  }

  // 填充cycle数据
  histogram.get_product_calculate_pool_by_cycle(cycle, is_main_node, rsp);
  RPC_RETURN_CODE(ret);
}

rpc::result_code_type global_index_manager::pull_main_product_histogram(
    rpc::context& ctx, const atfw::trade::DTradeMarketProductKey& product_key, int32_t ttl,
    atfw::trade::SSTradeProductHistogramPullRsp& rsp) {
  if (ttl > tradesvr_index_get_service_cfg().fetch_index_max_ttl()) {
    FWLOGERROR("PRODUCT_HISTOGRAM pull_main_product_histogram {} touch max ttl req {}", product_key.DebugString(), ttl);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SYSTEM_BUSY);
  }

  bool is_main_node = false;
  auto product_histogram_ptr = mutable_product_histogram(product_key, is_main_node);
  if (!product_histogram_ptr) {
    FWLOGERROR("PRODUCT_HISTOGRAM cannot find histogram for product_key {}", product_key.DebugString());
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY);
  }
  auto& product_histogram = *product_histogram_ptr;
  if (!is_main_node) {
    // 当前为从节点，继续转发
    FWLOGWARNING("PRODUCT_HISTOGRAM replicated node. continue pull_from_main_internal. ttl {}", ttl + 1);
    auto ret = RPC_AWAIT_CODE_RESULT(product_histogram.pull_from_main_internal(ctx, rsp, ttl + 1));
    RPC_RETURN_CODE(ret);
  }
  // 当前为主节点
  auto res = RPC_AWAIT_CODE_RESULT(fetch_product_histogram(ctx, product_key, 0, rsp));
  if (res != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
    FWLOGWARNING("PRODUCT_HISTOGRAM fetch_product_histogram failed. ret {}", res);
  }
  RPC_RETURN_CODE(res);
}

rpc::result_code_type global_index_manager::fetch_product_histogram_distribution(
    rpc::context& ctx, const atfw::trade::SSTradeIndexGetReq& req, atfw::trade::SSTradeIndexGetRsp& rsp) {
  do {
    const auto& index_cfg = tradesvr_index_get_service_cfg();
    if (req.ttl() > index_cfg.fetch_index_max_ttl()) {
      FCTXLOGERROR(ctx, "PRODUCT_HISTOGRAM get get_product_index failed, req {}",
                   protobuf_mini_dumper_get_readable(req));
      rsp.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SYSTEM_BUSY);
      break;
    }

    // rsp通用数据填充
    protobuf_copy_message(*rsp.mutable_info()->mutable_trade_product_key(), req.trade_product_key());
    int32_t order_type = req.order_type();
    rsp.set_order_type(order_type);
    rsp.set_slot_id(req.slot_id());
    rsp.set_ttl(req.ttl() + 1);

    if (order_type == 0) {
      order_type = static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
    }

    // 获取product histogram
    // 决定了客户端单个商品页面：一周最高和最低和价格曲线
    atfw::trade::SSTradeProductHistogramPullRsp product_histogram_rsp;
    auto cycle = get_cycle_id(req.timestamp());
    auto res =
        RPC_AWAIT_CODE_RESULT(fetch_product_histogram(ctx, req.trade_product_key(), cycle, product_histogram_rsp));
    if (res != PROJECT_NAMESPACE_ID::EN_SUCCESS) {
      FWLOGWARNING("PRODUCT_HISTOGRAM fetch_product_histogram failed. ret {}", res);
      // 获取历史商品失败，可以不return，可继续获取product distribution
    } else {
      for (const auto& product_histogram : product_histogram_rsp.product_standard_price_infos()) {
        auto* metric_point_ptr = rsp.mutable_info()->add_metric_point();
        protobuf_copy_message(*metric_point_ptr->mutable_timestamp(),
                              product_histogram.total_standard_price().timestamp());
        metric_point_ptr->set_lowest_price(product_histogram.total_standard_price().min_price());
        metric_point_ptr->set_standard_price(product_histogram.total_standard_price().standard_price());
        metric_point_ptr->set_highest_price(product_histogram.total_standard_price().max_price());
        // TODO(supercwang) 未来填充商品分组对应数据
      }
    }
    FWLOGDEBUG("PRODUCT_HISTOGRAM fetch_product_histogram rsp {}", rsp.DebugString());

    // 获取product distribution
    // 决定了客户端单个商品页面，当前最低和商品代售列表内的数据
    auto product_ptr = get_product_distribution(order_type, req.trade_product_key());
    if (!product_ptr) {
      FWLOGWARNING("PRODUCT_DISTRIBUTION get_product_distribution failed {}:{}:{} type={}",
                   req.trade_product_key().area_code(), req.trade_product_key().trade_market_id(),
                   req.trade_product_key().trade_product_id(), order_type);
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY);
    }

    product_ptr->dump(*rsp.mutable_info()->mutable_basic_info());
    const auto* price_buckets_data =
        product_ptr->get_summary_price_stat_by_price(product_distribution::cycle_mode::kCurrent);
    if (price_buckets_data == nullptr) {
      FWLOGWARNING("PRODUCT_DISTRIBUTION get_summary_price_stat_by_price failed {}:{}:{} type={} mode {}",
                   req.trade_product_key().area_code(), req.trade_product_key().trade_market_id(),
                   req.trade_product_key().trade_product_id(), order_type,
                   static_cast<int32_t>(product_distribution::cycle_mode::kCurrent));
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY);
    }
    // 填充DTradeMarketProductOnSaleDistribution数据
    int64_t trade_market_product_show_price_stat_bound =
        excel::get_const_config().trade_market_product_show_price_stat_bound();
    int64_t remaining_order_tickets = trade_market_product_show_price_stat_bound;
    for (const auto& onsale_state : *price_buckets_data) {
      auto* onsale_ptr = rsp.mutable_info()->add_on_sale();
      if (onsale_ptr != nullptr) {
        protobuf_copy_message(*onsale_ptr, onsale_state.second);

        if (trade_market_product_show_price_stat_bound > 0) {
          if (onsale_state.second.order_ticket_count() >= remaining_order_tickets) {
            onsale_ptr->set_hide_more(true);
            break;
          }
          remaining_order_tickets -= onsale_state.second.order_ticket_count();
        }
      }
    }
    FWLOGDEBUG("PRODUCT_DISTRIBUTION get_summary_price_stat_by_price rsp {}", rsp.DebugString());

    const auto* price_percentage =
        product_ptr->get_summary_price_percentage(product_distribution::cycle_mode::kCurrent);
    if (price_percentage == nullptr) {
      FWLOGWARNING("PRODUCT_PERCENTAGE fetch_product_price_percentage failed {}:{}:{} type {} mode {}",
                   req.trade_product_key().area_code(), req.trade_product_key().trade_market_id(),
                   req.trade_product_key().trade_product_id(), req.order_type(),
                   static_cast<int32_t>(product_distribution::cycle_mode::kCurrent));
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY);
    }

    int32_t trade_market_product_show_permillage_bound =
        excel::get_const_config().trade_market_product_show_permillage_bound();
    for (const auto& info : *price_percentage) {
      bool last_break = false;
      if (req.order_type() == atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder) {
        if (info.second.percentage() < trade_market_product_show_permillage_bound) {
          continue;
        }
      } else {
        // 卖单要多下发一档
        if (info.second.percentage() >
            (PROJECT_NAMESPACE_ID::config::EN_GCC_PERCENT_BASE - trade_market_product_show_permillage_bound)) {
          last_break = true;
        }
      }

      auto* percent = rsp.mutable_info()->add_permille();
      percent->set_permille(info.second.percentage());
      percent->set_min_price(info.second.min_price());

      if (last_break) {
        break;
      }
    }

    FWLOGDEBUG("PRODUCT_PRECENTAGE get_summary_price_percentage rsp {}", rsp.DebugString());
  } while (false);

  RPC_RETURN_CODE(0);
}

rpc::result_code_type global_index_manager::batch_fetch_product_distribution(
    rpc::context& ctx, const atfw::trade::SSTradeBatchGetBasicIndexReq& req,
    atfw::trade::SSTradeBatchGetBasicIndexRsp& rsp) {
  const auto& index_cfg = tradesvr_index_get_service_cfg();
  if (req.ttl() > index_cfg.fetch_index_max_ttl()) {
    FCTXLOGERROR(ctx, "PRODUCT_DISTRIBUTION batch_fetch_product_distribution req {}",
                 protobuf_mini_dumper_get_readable(req));
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SYSTEM_BUSY);
  }

  // rsp通用数据填充
  int32_t order_type = req.order_type();
  rsp.set_order_type(order_type);
  rsp.set_slot_id(req.slot_id());
  rsp.set_ttl(req.ttl() + 1);

  if (order_type == 0) {
    order_type = static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kSalesOrder);
  }

  bool has_standard_price = false;

  // price pool获取最新可用数据
  for (const auto& product : req.trade_product_key()) {
    // 获取product distribution
    // 决定了客户端商品列表页面，当前最低价格和商品SP
    auto product_ptr = get_product_distribution(order_type, product);
    if (!product_ptr) {
      FWLOGWARNING("PRODUCT_DISTRIBUTION batch_fetch_product_distribution failed {}:{}:{} type={}", product.area_code(),
                   product.trade_market_id(), product.trade_product_id(), order_type);
      // RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY);
      continue;
    }

    // 获取基准价格
    const auto* standard_price_info =
        product_ptr->get_price_pool_standard_price_info(product_distribution::cycle_mode::kCurrent);
    if (standard_price_info == nullptr) {
      FWLOGERROR("PRODUCT_DISTRIBUTION get_price_pool_standard_price_info failed {}:{}:{} type={} mode {}",
                 product.area_code(), product.trade_market_id(), product.trade_product_id(), order_type,
                 static_cast<int32_t>(product_distribution::cycle_mode::kCurrent));
      // RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY);
      continue;
    }
    auto* rsp_info_ptr = rsp.add_info();
    if (rsp_info_ptr != nullptr) {
      protobuf_copy_message(*rsp_info_ptr->mutable_trade_product_key(), product);
      // 批量接口以 -1 表示没有在售挂单。
      const auto lowest_price = product_ptr->get_lowest_price(product_distribution::cycle_mode::kCurrent);
      rsp_info_ptr->set_lowest_price(lowest_price > 0 ? lowest_price : -1);
      rsp_info_ptr->set_standard_price(standard_price_info->standard_price());
      protobuf_from_system_clock(
          *rsp_info_ptr->mutable_next_update_standard_price_time(),
          std::chrono::system_clock::time_point{std::chrono::seconds{standard_price_info->next_calculate_ts()}});
      protobuf_copy_message(*rsp_info_ptr->mutable_timestamp(), standard_price_info->timestamp());
      has_standard_price = true;
    }
  }
  if (!has_standard_price) {
    FWLOGERROR("PRODUCT_DISTRIBUTION batch_fetch_product_distribution fail to get standard price. req {}",
               req.ShortDebugString());
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_STANDARD_PRICE_NOT_FOUND);
  }
  // FWLOGDEBUG("PRODUCT_DISTRIBUTION batch_fetch_product_distribution rsp {}", rsp.DebugString());

  RPC_RETURN_CODE(0);
}

rpc::result_code_type global_index_manager::fetch_product_price_percentage(
    rpc::context& ctx, const atfw::trade::SSTradeGetProductPermilleReq& req,
    atfw::trade::SSTradeGetProductPermilleRsp& rsp) {
  const auto& index_cfg = tradesvr_index_get_service_cfg();
  if (req.ttl() > index_cfg.fetch_index_max_ttl()) {
    FCTXLOGERROR(ctx, "PRODUCT_PERCENTAGE fetch_product_price_percentage req {}",
                 protobuf_mini_dumper_get_readable(req));
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SYSTEM_BUSY);
  }

  rsp.set_slot_id(req.slot_id());
  rsp.set_ttl(req.ttl() + 1);
  protobuf_copy_message(*rsp.mutable_info()->mutable_trade_product_key(), req.trade_product_key());

  int32_t ret = PROJECT_NAMESPACE_ID::EN_SUCCESS;
  do {
    auto product_ptr =
        get_product_distribution(atfw::trade::DTradeOrderTicketMeta::kSalesOrder, req.trade_product_key());
    if (!product_ptr) {
      FWLOGWARNING("PRODUCT_PERCENTAGE fetch_product_price_percentage failed {}:{}:{} type {}",
                   req.trade_product_key().area_code(), req.trade_product_key().trade_market_id(),
                   req.trade_product_key().trade_product_id(),
                   static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kSalesOrder));
      ret = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY;
      break;
    }

    const auto* price_percentage =
        product_ptr->get_summary_price_percentage(product_distribution::cycle_mode::kCurrent);
    if (price_percentage == nullptr) {
      FWLOGWARNING("PRODUCT_PERCENTAGE fetch_product_price_percentage failed {}:{}:{} type {} mode {}",
                   req.trade_product_key().area_code(), req.trade_product_key().trade_market_id(),
                   req.trade_product_key().trade_product_id(),
                   static_cast<int32_t>(atfw::trade::DTradeOrderTicketMeta::kSalesOrder),
                   static_cast<int32_t>(product_distribution::cycle_mode::kCurrent));
      ret = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY;
      break;
    }

    int32_t trade_market_product_show_permillage_bound =
        excel::get_const_config().trade_market_product_show_permillage_bound();
    for (const auto& info : *price_percentage) {
      bool last_break = false;
      if (info.second.percentage() >
          (PROJECT_NAMESPACE_ID::config::EN_GCC_PERCENT_BASE - trade_market_product_show_permillage_bound)) {
        last_break = true;
      }

      auto* percent = rsp.mutable_info()->add_permille();
      percent->set_permille(info.second.percentage());
      percent->set_min_price(info.second.min_price());

      if (last_break) {
        break;
      }
    }

    FWLOGDEBUG("PRODUCT_PRECENTAGE get_summary_price_percentage rsp {}", rsp.DebugString());
  } while (false);

  RPC_RETURN_CODE(ret);
}

void global_index_manager::schedule_product_distribution_heartbeat(
    const atfw::util::memory::weak_rc_ptr<product_distribution>& watcher) {
  atfw::util::memory::strong_rc_ptr<product_distribution> ptr = watcher.lock();
  if (!ptr) {
    return;
  }

  pending_hearbeat_product_distribution_.insert(ptr);
}

void global_index_manager::schedule_product_distribution_sync(
    const atfw::util::memory::weak_rc_ptr<product_distribution>& watcher, bool with_price_pool) {
  atfw::util::memory::strong_rc_ptr<product_distribution> ptr = watcher.lock();
  if (!ptr) {
    return;
  }

  if (with_price_pool) {
    pending_sync_product_distribution_[ptr] = true;
  } else {
    auto iter = pending_sync_product_distribution_.find(ptr);
    if (iter == pending_sync_product_distribution_.end()) {
      pending_sync_product_distribution_[ptr] = false;
    }
  }
}

void global_index_manager::do_rebuild_group_service_node_ids(group_data_type& group_data) {
  if (!group_data.current_group_service_server_ids.empty()) {
    return;
  }

  uint64_t local_server_id = logic_config::me()->get_local_server_id();
  auto local_server_name = logic_config::me()->get_local_server_name();

  auto slot_id_range = atfw::trade_api::get_index_slot_id_range_in_group_id(group_data.group_id);

  // 用于数据同步，也要同步到scaling目标节点
  logic_hpa_discovery_select_mode target_mode[] = {
      logic_hpa_discovery_select_mode::kReady,
      logic_hpa_discovery_select_mode::kTarget,
  };
  for (const auto& mode : target_mode) {
    for (int32_t slot_id = slot_id_range.first; slot_id <= slot_id_range.second; ++slot_id) {
      auto service_node = atfw::trade_api::get_server_node_of_index_slot(group_data.area_code, slot_id, mode);
      if (!service_node) {
        continue;
      }
      if (service_node->get_discovery_info().id() == 0 && service_node->get_discovery_info().name().empty()) {
        continue;
      }
      if (service_node->get_discovery_info().id() == local_server_id ||
          local_server_name == gsl::string_view{service_node->get_discovery_info().name()}) {
        continue;
      }

      group_data.current_group_service_server_ids.insert(service_node);
    }
  }

  // 至少应该有自己
  if (group_data.current_group_service_server_ids.empty()) {
    FWLOGERROR("Rebuild slot service for area_code {}, group_id {} without any nodes", group_data.area_code,
               group_data.group_id);
  } else {
    FWLOGDEBUG("Rebuild slot service for area_code {}, group_id {} with {} nodes", group_data.area_code,
               group_data.group_id, group_data.current_group_service_server_ids.size());
  }
}

void global_index_manager::do_product_distribution_heartbeat(rpc::context& ctx) {
  std::unordered_set<product_distribution::ptr_type> pending_hearbeat_product_distribution;
  pending_hearbeat_product_distribution.swap(pending_hearbeat_product_distribution_);

  // order 心跳
  std::unordered_map<uint64_t,
                     ::google::protobuf::RepeatedPtrField<atfw::trade::trade_product_distribution_order_heartbeat>>
      pending_order_messages;

  // index 心跳
  using index_heartbeat_group_by_node_type =
      std::unordered_map<atapp::etcd_discovery_node::ptr_t, atfw::trade::SSTradeProductDistributionHeartbeatSync>;
  using index_heartbeat_group_by_area_type = std::unordered_map<int32_t, index_heartbeat_group_by_node_type>;
  index_heartbeat_group_by_area_type pending_index_messages;

  for (const auto& product_ptr : pending_hearbeat_product_distribution) {
    if (!product_ptr) {
      continue;
    }

    // order 心跳数据dump
    if (product_ptr->with_main_index_slot()) {
      product_ptr->dump_order_heartbeat(pending_order_messages);
      continue;
    }

    // index服心跳数据dump
    int32_t slot_id = atfw::trade_api::get_index_main_slot(product_ptr->get_product_key());
    if (slot_id <= 0) {
      FWLOGERROR("{} has invalid index slot id", *product_ptr);
      continue;
    }

    auto node = atfw::trade_api::get_server_node_of_index_slot(product_ptr->get_product_key().area_code(), slot_id,
                                                               logic_hpa_discovery_select_mode::kReady);
    if (!node) {
      FWLOGERROR("{} has invalid index service node", *product_ptr);
      continue;
    }

    auto* heartbeat_body =
        pending_index_messages[product_ptr->get_product_key().area_code()][node].add_product_hearteat();
    if (nullptr == heartbeat_body) {
      FWLOGERROR("{} malloc product_hearteat failed", *product_ptr);
      continue;
    }

    product_ptr->dump_index_key(*heartbeat_body->mutable_product_index_key(), false, false);
    if (product_ptr->has_deal_stat() || product_ptr->has_price_stat() || product_ptr->has_single_price_stat()) {
      heartbeat_body->set_summary_version(product_ptr->get_summary_version(product_distribution::cycle_mode::kLatest));
    }
    auto price_pool = product_ptr->get_price_pool();
    if (price_pool) {
      heartbeat_body->set_price_pool_cycle_id(price_pool->get_latest_cycle_id());
    }
  }

  // 发送order服务心跳
  for (auto& by_server_id : pending_order_messages) {
    rpc::context::message_holder<atfw::trade::SSTradeOrderProductHeartbeatSync> req_body{ctx};
    protobuf_copy_message(*req_body->mutable_product_hearteat(), by_server_id.second);
    for (const auto& one_slot : req_body->product_hearteat()) {
      FWLOGDEBUG(
          "HEARTBEAT_SYNC {}:{}:{}(type={}) rpc::trade_order::heartbeat_product_to_order server id {} slot_id {}",
          one_slot.product_order_key().product_key().area_code(),
          one_slot.product_order_key().product_key().trade_market_id(),
          one_slot.product_order_key().product_key().trade_product_id(),
          static_cast<int32_t>(one_slot.product_order_key().order_type()), by_server_id.first,
          one_slot.product_order_key().order_slot_id());
    }
    int32_t send_result = rpc::trade_order::heartbeat_product_to_order(ctx, by_server_id.first, *req_body).unwrap();
    if (send_result < 0) {
      FWLOGERROR("rpc::trade_index::heartbeat_product_distribution product {} to {}({:#x}) failed, result: {}({})",
                 collect_all_product_keys(*req_body), by_server_id.first, by_server_id.first, send_result,
                 protobuf_mini_dumper_get_error_msg(send_result));
    }
  }

  // index服心跳
  for (auto& by_area_code : pending_index_messages) {
    for (auto& by_server_node : by_area_code.second) {
      if (!by_server_node.first) {
        continue;
      }
      for (const auto& one_slot : by_server_node.second.product_hearteat()) {
        FWLOGDEBUG(
            "HEARTBEAT_SYNC {}:{}:{}(type={}) rpc::trade_index::oneway::heartbeat_product_distribution server id {}",
            one_slot.product_index_key().product_key().area_code(),
            one_slot.product_index_key().product_key().trade_market_id(),
            one_slot.product_index_key().product_key().trade_product_id(),
            static_cast<int32_t>(one_slot.product_index_key().order_type()),
            by_server_node.first->get_discovery_info().id());
      }
      int32_t send_result =
          rpc::trade_index::oneway::heartbeat_product_distribution(ctx, *by_server_node.first, by_server_node.second);
      if (send_result < 0) {
        FWLOGERROR("rpc::trade_index::heartbeat_product_distribution product {} to {:#x}({}) failed, result: {}({})",
                   collect_all_product_keys(by_server_node.second), by_server_node.first->get_discovery_info().id(),
                   by_server_node.first->get_discovery_info().name(), send_result,
                   protobuf_mini_dumper_get_error_msg(send_result));
      }
    }
  }
}

void global_index_manager::do_product_distribution_sync(rpc::context& ctx) {
  std::unordered_map<product_distribution::ptr_type, bool> pending_sync_product_distribution;
  pending_sync_product_distribution.swap(pending_sync_product_distribution_);

  // group by virtual group id
  using group_by_group_id_type =
      std::unordered_map<int32_t, atfw::trade::SSTradeProductDistributionReplicateChangeSync>;
  using group_by_area_type = std::unordered_map<int32_t, group_by_group_id_type>;
  group_by_area_type pending_messages;

  for (auto& product_info : pending_sync_product_distribution) {
    if (!product_info.first) {
      continue;
    }

    // 如果又迁出了，则忽略本次同步
    if (!product_info.first->with_main_index_slot()) {
      continue;
    }

    int32_t group_id = atfw::trade_api::get_index_slot_group_id(product_info.first->get_product_key());
    if (group_id <= 0) {
      FWLOGERROR("product_distribution {}:{}:{}(type={})@{} has invalid group id",
                 product_info.first->get_product_key().area_code(),
                 product_info.first->get_product_key().trade_market_id(),
                 product_info.first->get_product_key().trade_product_id(),
                 static_cast<int>(product_info.first->get_order_type()),
                 reinterpret_cast<const void*>(product_info.first.get()));
      continue;
    }

    auto* product_summary =
        pending_messages[product_info.first->get_product_key().area_code()][group_id].add_product_summary();
    product_info.first->dump(*product_summary, true /*with_summary*/, product_info.second /*with_price_pool*/,
                             0 /*cycle_id*/);

    FWLOGDEBUG("HEARTBEAT_SYNC {} main sync data to replicated. {}", *product_info.first,
               product_summary->DebugString());
  }

  for (auto& by_area_code : pending_messages) {
    for (auto& by_group_id : by_area_code.second) {
      auto iter_area = global_index_.find(by_area_code.first);
      if (iter_area == global_index_.end() || !iter_area->second) {
        FWLOGWARNING("area {} is not under maintained, ignore sync product_distribution {}", by_area_code.first,
                     collect_all_product_keys(by_group_id.second));
        continue;
      }

      auto iter_group = iter_area->second->find(by_group_id.first);
      if (iter_group == iter_area->second->end() || !iter_group->second) {
        FWLOGWARNING("area {} group {} is not under maintained, ignore sync product_distribution {}",
                     by_area_code.first, by_group_id.first, collect_all_product_keys(by_group_id.second));
        continue;
      }

      if (iter_group->second->current_group_service_server_ids.empty()) {
        do_rebuild_group_service_node_ids(*iter_group->second);
      }

      for (const auto& destination_server : iter_group->second->current_group_service_server_ids) {
        if (!destination_server) {
          continue;
        }

        do_product_distribution_sync_one(ctx, *destination_server, by_group_id.second);
      }
    }
  }
}

void global_index_manager::do_product_distribution_sync_one(
    rpc::context& ctx, const atapp::etcd_discovery_node& node,
    atfw::trade::SSTradeProductDistributionReplicateChangeSync& sync_body) {
  int32_t send_result = rpc::trade_index::oneway::sync_product_distribution_replicate(ctx, node, sync_body);
  if (send_result < 0) {
    FWLOGERROR("rpc::trade_index::sync_product_distribution_replicate product {} to {:#x}({}) failed, result: {}({})",
               collect_all_product_keys(sync_body), node.get_discovery_info().id(), node.get_discovery_info().name(),
               send_result, protobuf_mini_dumper_get_error_msg(send_result));
  }
}

void global_index_manager::do_product_distribution_sync_one(
    rpc::context& ctx, uint64_t server_id, atfw::trade::SSTradeProductDistributionReplicateChangeSync& sync_body) {
  int32_t send_result = rpc::trade_index::sync_product_distribution_replicate(ctx, server_id, sync_body).unwrap();
  if (send_result < 0) {
    FWLOGERROR("rpc::trade_index::sync_product_distribution_replicate product {} to {}({:#x}) failed, result: {}({})",
               collect_all_product_keys(sync_body), server_id, server_id, send_result,
               protobuf_mini_dumper_get_error_msg(send_result));
  }
}

void global_index_manager::mark_product_histogram_db_new_data(const atfw::trade::DTradeMarketProductKey& product_key) {
  // 获取histogram
  bool is_main_node = false;
  auto histogram_ptr = mutable_product_histogram(product_key, is_main_node);
  if (!histogram_ptr) {
    FWLOGERROR("PRODUCT_HISTOGRAM cannot find histogram for product_key {}", product_key.DebugString());
    return;
  }
  histogram_ptr->mark_need_pull_db_data();
}
