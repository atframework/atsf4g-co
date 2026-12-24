// Copyright 2026 atframework
// Create by owent on 2026-12-09

#include "data/product_distribution.h"

#include <log/log_wrapper.h>
#include <time/time_utility.h>

#include <config/compile_optimize.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/common/com.struct.item.common.pb.h>
#include <protocol/config/com.const.config.pb.h>
#include <protocol/config/trade_index.config.pb.h>
#include <protocol/pbdesc/com.struct.trade.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <config/excel/config_easy_api.h>

#include <config/excel/config_set_ExcelTradeSearchOrder.h>

#include <rpc/rpc_async_invoke.h>
#include <rpc/rpc_common_types.h>
#include <rpc/rpc_context.h>
#include <rpc/rpc_utils.h>
#include <rpc/trade_order/tradeorderservice.atfw.gen.h>

#include <dispatcher/task_manager.h>

#include <utility/protobuf_mini_dumper.h>

#include <memory/object_allocator.h>

#include <algorithm>
#include <iterator>
#include <limits>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "data/index_algorithm.h"
#include "data/product_price_pool.h"
#include "logic/global_index_manager.h"
#include "trade/trade_index_ulility.h"

#if defined(PROJECT_TRADE_DEBUG_VERBOSE) && PROJECT_TRADE_DEBUG_VERBOSE
#  define TRADE_INDEX_DEBUG_VERBOSE 1
#else
#  define TRADE_INDEX_DEBUG_VERBOSE 0
#endif

#ifdef max
#  undef max
#endif

#ifdef min
#  undef min
#endif

namespace {
constexpr static const size_t kSlotCycleKeepCount = 3;

using price_range = atfw::trade::DTradeMarketProductOnSaleDistribution;

constexpr uint64_t kPercentBase = PROJECT_NAMESPACE_ID::config::EN_GCC_PERCENT_BASE;
constexpr uint64_t kMaxCount = std::numeric_limits<uint64_t>::max();

static int64_t next_summary_version(int64_t version) {
  return version == std::numeric_limits<int64_t>::max() ? version : version + 1;
}

static int64_t calculate_permille(uint64_t value, uint64_t total) {
  if (total == 0) {
    return 0;
  }
  constexpr auto limit = std::numeric_limits<int64_t>::max();
  if (value <= limit / kPercentBase) {
    return static_cast<int64_t>(value * kPercentBase / total);
  }

  const double scaled = static_cast<double>(value) * kPercentBase / static_cast<double>(total);
  if (scaled >= static_cast<double>(limit)) {
    return limit;
  }
  auto result = static_cast<uint64_t>(scaled);
  // 大数转浮点可能向上舍入到下一个千分点。用达到该千分点所需的最小数量校正。
  if (result <= kPercentBase) {
    const auto whole = (total / kPercentBase) * result;
    const auto remainder = (total % kPercentBase) * result;
    const auto threshold = whole + ((remainder + kPercentBase - 1) / kPercentBase);
    if (value < threshold) {
      --result;
    }
  }
  return static_cast<int64_t>(result);
}

static int64_t add_price_count(int64_t count, int64_t delta) {
  return count + std::min(delta, std::numeric_limits<int64_t>::max() - count);
}

static void merge_price_range(price_range& target, const price_range& range) {
  target.set_highest_price(range.highest_price());
  target.set_order_ticket_count(add_price_count(target.order_ticket_count(), range.order_ticket_count()));
  target.set_item_count(add_price_count(target.item_count(), range.item_count()));
}

// 订单服和主索引按价格递增输出。直接更新已有档位，只有乱序或重复的输入需要临时归并。
template <class OnChange>
static bool replace_price_ranges(int32_t market_id, const excel::valid_price_rules_ptr& history_rules,
                                 const google::protobuf::RepeatedPtrField<price_range>& ranges,
                                 product_distribution::price_buckets_type& prices, const OnChange& on_change) {
  if (ranges.empty() && prices.empty()) {
    return false;
  }
  const auto& rules = history_rules ? *history_rules : global_index_manager::me()->get_onsale_price_rules(market_id);
  auto valid = [&rules](const price_range& range) {
    if (range.lowest_price() <= 0 || range.order_ticket_count() <= 0 || range.item_count() <= 0) {
      return false;
    }
    const auto bounds = excel::find_valid_price_range(rules, range.lowest_price());
    return bounds.low == range.lowest_price() && bounds.high == range.highest_price();
  };

  bool changed = false;
  auto current = prices.begin();
  auto remove_current = [&] {
    on_change(&current->second, nullptr);
    current = prices.erase(current);
    changed = true;
  };
  auto apply = [&](const price_range& range) {
    const auto low = range.lowest_price();
    while (current != prices.end() && current->first < low) {
      remove_current();
    }
    if (current == prices.end() || current->first != low) {
      on_change(nullptr, &range);
      current = prices.emplace_hint(current, low, price_range{});
      current->second.set_lowest_price(low);
      merge_price_range(current->second, range);
      changed = true;
    } else if (current->second.order_ticket_count() != range.order_ticket_count() ||
               current->second.item_count() != range.item_count() ||
               current->second.highest_price() != range.highest_price()) {
      on_change(&current->second, &range);
      current->second.set_highest_price(range.highest_price());
      current->second.set_order_ticket_count(range.order_ticket_count());
      current->second.set_item_count(range.item_count());
      changed = true;
    }
    ++current;
  };

  bool ordered = true;
  for (int i = 1; i < ranges.size(); ++i) {
    if (ranges.Get(i - 1).lowest_price() >= ranges.Get(i).lowest_price()) {
      ordered = false;
      break;
    }
  }
  if (ordered) {
    for (const auto& range : ranges) {
      if (valid(range)) {
        apply(range);
      }
    }
  } else {
    product_distribution::price_buckets_type normalized;
    for (const auto& range : ranges) {
      if (valid(range)) {
        auto& entry = normalized[range.lowest_price()];
        entry.set_lowest_price(range.lowest_price());
        merge_price_range(entry, range);
      }
    }
    for (const auto& entry : normalized) {
      apply(entry.second);
    }
  }
  while (current != prices.end()) {
    remove_current();
  }
  return changed;
}

static atapp::etcd_discovery_node::ptr_t get_order_service_node(const product_distribution& pd, int32_t order_slot_id) {
  const atapp::etcd_discovery_node::ptr_t order_node;
  switch (pd.get_order_type()) {
    case atfw::trade::DTradeOrderTicketMeta::kSalesOrder: {
      return atfw::trade_api::get_server_node_of_sales_slot(pd.get_product_key().area_code(), order_slot_id);
    }
    case atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder: {
      return atfw::trade_api::get_server_node_of_purchase_slot(pd.get_product_key().area_code(), order_slot_id);
    }
    case atfw::trade::DTradeOrderTicketMeta::kAuctionOrder: {
      return atfw::trade_api::get_server_node_of_auction_slot(pd.get_product_key().area_code(), order_slot_id);
    }
    default:
      break;
  }

  return nullptr;
}
}  // namespace

// 这个类型用于记录slot的某个批次更新时，记录最小的价格档位。
// 因为后续要计算百分比和累计值数量，如果总数不变会优化成影响最小变化价格的开始的档位数据。
struct product_distribution::price_summary_change {
  uint64_t total_count = 0;
  int64_t first_price = 0;
  int64_t last_price = 0;

  void record(int64_t price, int64_t delta) {
    if (delta == 0) {
      return;
    }
    if (total_count != kMaxCount) {
      if (delta > 0) {
        total_count += std::min(static_cast<uint64_t>(delta), kMaxCount - total_count);
      } else {
        total_count -= static_cast<uint64_t>(-delta);
      }
    }
    if (first_price == 0 || price < first_price) {
      first_price = price;
    }
    last_price = std::max(last_price, price);
  }
};

product_distribution::order_slot_data_type::order_slot_data_type(int32_t sid) : order_slot_id(sid), version(0) {
  next_io_timepoint = atfw::util::time::time_utility::now();
}

product_distribution::order_slot_cycle::order_slot_cycle(int64_t cid, int64_t initialize_version)
    : cycle_id(cid),
      ready(false),
      next_heartbeat_timepoint(std::chrono::system_clock::from_time_t(0)),
      summary_version(initialize_version) {}

product_distribution::order_slot_set::order_slot_set()
    : current_order_distribution_version(0),
      next_pull_latest_timepoint(atfw::util::time::time_utility::now()),
      unready_replicate_protect_timepoint(next_pull_latest_timepoint),
      configure_index_main_slot_id(0),
      runtime_with_main_slot(false),
      runtime_with_replicate_slot(false) {}

product_distribution::product_distribution(atfw::trade::DTradeOrderTicketMeta::TypeCase order_type,
                                           atfw::trade::DTradeMarketProductKey product_key)
    : order_type_(order_type),
      product_key_(std::move(product_key)),
      last_leak_check_valid_timepoint_(atfw::util::time::time_utility::sys_now()),
      process_timer_callback_(false),
      need_update_index_(false),
      next_retry_update_index_timepoint_(std::chrono::system_clock::from_time_t(0)) {
  FWLOGINFO("{} created", *this);
}

product_distribution::~product_distribution() {
  FWLOGINFO("{} destroy", *this);
  auto timer = timer_handle_.lock();
  if (timer) {
    trade_index_timer_type::remove_timer(*timer);
  }

  // 解绑价格池
  product_price_pool_access::unbind(*this);
}

void product_distribution::init(int64_t order_distribution_version) {
  process_timer_callback_ = false;
  slot_set_.current_order_distribution_version = order_distribution_version;
  reload();
  process("initialize");
}

void product_distribution::process(gsl::string_view source) {
  if (process_timer_callback_) {
    return;
  }
  bool check_previous_timer = true;

  {
    process_timer_callback_ = true;
    auto callback_guard = gsl::finally([this] { this->process_timer_callback_ = false; });

    FWLOGDEBUG("{} process(from {})", *this, source);

    if (source == gsl::string_view{kProcessSourceTimer}) {
      auto timer_handle = timer_handle_.lock();
      if (timer_handle) {
        trade_index_timer_type::remove_timer(*timer_handle);
      }
      timer_handle_.reset();
      check_previous_timer = false;
    }

    // 没有任何需要服务的slot，可以不用再设置定时器
    if (!slot_set_.runtime_with_main_slot && !slot_set_.runtime_with_replicate_slot) {
      return;
    }

    process_internal();

    // 更新推荐和搜索索引
    bool need_update_index = need_update_index_;
    if (need_update_index) {
      update_index();
    }
    FWLOGDEBUG("{} process done, update index: {}", *this, (need_update_index ? "yes" : "no"));
  }

  // 清理备份的replicate数据
  if (slot_set_.backup_replicate_cycle && !slot_set_.cycle.empty()) {
    if ((*slot_set_.cycle.rbegin()).ready) {
      slot_set_.backup_replicate_cycle.reset();
    }
  }

  // 如果有正在进行的IO任务，不能重复插入定时器。等IO任务结束后统一插入
  if (!is_io_task_running()) {
    update_timer(check_previous_timer);
  }
}

void product_distribution::reload(reload_mode mode, bool price_rules_changed) {
  if (price_rules_changed && has_price_stat() && !slot_set_.cycle.empty()) {
    const auto now = atfw::util::time::time_utility::now();
    auto& latest = slot_set_.cycle.back();
    for (auto& cycle : slot_set_.cycle) {
      if (cycle.price_ranges_frozen || cycle.pending_history_rules) {
        continue;
      }
      const auto end_time = protobuf_to_system_clock(cycle.end_time);
      if (&cycle == &latest && (cycle.end_time.seconds() <= 0 || end_time > now)) {
        continue;
      }
      if (cycle.ready) {
        cycle.price_ranges_frozen = true;
      } else {
        // 价格池或部分槽位先到时，保留换表前的规则，等完整快照到达再冻结。
        cycle.pending_history_rules =
            global_index_manager::me()->get_previous_price_rules(product_key_.trade_market_id(), end_time);
      }
    }

    // 只有正在统计的周期需要从订单服重新拉取。历史和升主备份继续用于查询数据。
    if (!latest.price_ranges_frozen && !latest.pending_history_rules) {
      latest.summary_price_stat_by_price.clear();
      latest.summary_price_percentage.clear();
      latest.summary_order_ticket_count = 0;
      for (auto& slot : latest.order_slots) {
        if (slot.second) {
          slot.second->price_stat.reset();
          slot.second->next_io_timepoint = now;
        }
      }
      set_slot_cycle_unready(latest, false);
      if (!slot_set_.runtime_with_main_slot) {
        latest.next_heartbeat_timepoint = now;
      }
      need_update_index_ = true;
    }
  }
  // 重算Slot数量
  slot_set_.configure_index_main_slot_id = atfw::trade_api::get_index_main_slot(product_key_);
  size_t order_slot_count = 0;
  int32_t (*get_order_slot_id_fn)(const atfw::trade::DTradeMarketProductKey&, size_t) = nullptr;
  switch (order_type_) {
    case atfw::trade::DTradeOrderTicketMeta::kSalesOrder: {
      order_slot_count = atfw::trade_api::get_sales_slot_count(product_key_);
      get_order_slot_id_fn = atfw::trade_api::get_sales_slot_id;
      break;
    }
    case atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder: {
      order_slot_count = atfw::trade_api::get_purchase_slot_count(product_key_);
      get_order_slot_id_fn = atfw::trade_api::get_purchase_slot_id;
      break;
    }
    case atfw::trade::DTradeOrderTicketMeta::kAuctionOrder: {
      order_slot_count = atfw::trade_api::get_auction_slot_count(product_key_);
      get_order_slot_id_fn = atfw::trade_api::get_auction_slot_id;
      break;
    }
    default: {
      break;
    }
  }
  // 商品键和订单类型固定，槽位 ID 仅随配置数量变化。哈希可能冲突，不能用集合大小代替配置数量。
  if (get_order_slot_id_fn != nullptr && order_slot_count != slot_set_.configure_order_slot_count) {
    slot_set_.configure_order_slot_count = order_slot_count;
    slot_set_.configure_order_slot_ids.clear();
    slot_set_.configure_order_slot_ids.reserve(order_slot_count);
    for (size_t i = 0; i < order_slot_count; ++i) {
      int32_t order_slot_id = get_order_slot_id_fn(product_key_, i);
      if (order_slot_id <= 0) {
        continue;
      }
      slot_set_.configure_order_slot_ids.insert(order_slot_id);
    }
  }

  // 重新绑定价格池
  product_price_pool_access::bind(*this, global_index_manager::me()->mutable_price_pool(product_key_));

  do {
    if (slot_set_.cycle.empty()) {
      break;
    }

    auto back_iter = slot_set_.cycle.rbegin();
    const order_slot_cycle* previous_cycle = nullptr;
    auto& last_cycle = *back_iter;
    back_iter++;
    if (back_iter != slot_set_.cycle.rend()) {
      previous_cycle = &(*back_iter);
    }

    setup_slot_cycle(last_cycle, previous_cycle);
  } while (false);

  if (mode == reload_mode::kLabelsAndCustomIndex) {
    label_.Clear();
    custom_index_.clear();
    atfw::trade_api::initialize_product_label_and_custom_index(get_product_key(), label_, custom_index_);
    atfw::trade_api::normalize(label_);
    normalize_custom_index();
  }

  // 搜索排序在 update_index 中按当前标签读取。
  if (mode != reload_mode::kSlotsOnly) {
    need_update_index_ = true;
    if (slot_set_.runtime_with_main_slot || slot_set_.runtime_with_replicate_slot) {
      update_timer(true);
    }
  }
}

bool product_distribution::reset_order_slot_cache() {
  // 重置心跳定时器
  if (slot_set_.cycle.empty()) {
    return false;
  }

  bool has_action = false;
  auto order_stable_time = global_index_manager::me()->get_order_distribution_stable_timepoint();
  auto now = atfw::util::time::time_utility::now();
  for (auto& order_slot : (*slot_set_.cycle.rbegin()).order_slots) {
    if (!order_slot.second) {
      continue;
    }

    if (order_stable_time > now) {
      order_slot.second->next_io_timepoint = order_stable_time;
    } else {
      order_slot.second->next_io_timepoint = now;
    }
    order_slot.second->version = 0;
    has_action = true;
  }

  return has_action;
}

void product_distribution::dump(atfw::trade::trade_product_distribution_summary& output, bool with_summary,
                                bool with_price_pool, int64_t cycle_id) {
  output.set_order_type(static_cast<int32_t>(get_order_type()));
  protobuf_copy_message(*output.mutable_product_key(), product_key_);

  const auto* cycle_data = cycle_id == 0 ? get_cycle_data(cycle_mode::kLatest) : get_cycle_data(cycle_id);
  if (nullptr != cycle_data) {
    cycle_id = cycle_data->cycle_id;
    output.set_cycle_id(cycle_data->cycle_id);

    // 时间周期
    protobuf_copy_message(*output.mutable_cycle_begin_time(), cycle_data->begin_time);
    protobuf_copy_message(*output.mutable_cycle_end_time(), cycle_data->end_time);

    if (with_summary) {
      output.set_summary_version(cycle_data->summary_version);
      output.set_summary_ready(cycle_data->ready);

      if (has_price_stat()) {
        for (const auto& price : cycle_data->summary_price_stat_by_price) {
          protobuf_copy_message(*output.add_summary_price_ranges(), price.second);
        }
        for (const auto& price : cycle_data->summary_price_percentage) {
          protobuf_copy_message(*output.add_summary_price_percentage(), price.second);
        }
      }

      if (has_deal_stat()) {
        protobuf_copy_message(*output.mutable_summary_deal_stat(), cycle_data->summary_deal_stat);
      }

      if (has_single_price_stat()) {
        protobuf_copy_message(*output.mutable_product_single_price_statistics(), cycle_data->summary_single_price_stat);
      }
    }
  }

  if (with_price_pool) {
    auto price_pool = get_price_pool();
    if (price_pool) {
      const auto* standard_price_info = price_pool->get_standard_price_info(cycle_id);
      if (nullptr != standard_price_info) {
        protobuf_copy_message(*output.mutable_price_pool(), *standard_price_info);
      }
    }
  }
}

void product_distribution::dump_index_key(atfw::trade::trade_product_index_key& output, bool need_summary,
                                          bool need_price_pool) {
  output.set_order_type(static_cast<int32_t>(get_order_type()));
  protobuf_copy_message(*output.mutable_product_key(), product_key_);
  output.set_need_summary(need_summary);
  output.set_need_price_pool(need_price_pool);
  if (!slot_set_.cycle.empty()) {
    output.set_cycle_id((*slot_set_.cycle.rbegin()).cycle_id);
  }
}

void product_distribution::dump_order_key(atfw::trade::trade_product_distribution_order_key& output, int64_t cycle_id,
                                          int32_t order_slot_id, bool need_price_pool) {
  output.set_order_type(static_cast<int32_t>(get_order_type()));
  protobuf_copy_message(*output.mutable_product_key(), product_key_);

  output.set_cycle_id(cycle_id);
  output.set_order_slot_id(order_slot_id);
  output.set_need_price_pool(need_price_pool);
}

void product_distribution::dump(atfw::trade::DTradeMarketProductBasicIndexInfo& output) {
  protobuf_copy_message(*output.mutable_trade_product_key(), get_product_key());

  const atfw::trade::trade_product_standard_price_info* standard_price_info = nullptr;
  if (slot_set_.price_pool) {
    standard_price_info = slot_set_.price_pool->get_standard_price_info(0);
  }
  const auto* cycle_data = get_cycle_data(cycle_mode::kCurrent);
  const auto lowest_price = get_lowest_price(cycle_data);
  output.set_lowest_price(lowest_price);
  output.set_standard_price(standard_price_info != nullptr ? standard_price_info->standard_price() : lowest_price);

  if (nullptr != cycle_data) {
    protobuf_copy_message(*output.mutable_timestamp(), cycle_data->begin_time);
    protobuf_copy_message(*output.mutable_next_update_standard_price_time(), cycle_data->end_time);
    output.set_summary_version(cycle_data->summary_version);
  } else if (nullptr != standard_price_info) {
    protobuf_copy_message(*output.mutable_timestamp(), standard_price_info->timestamp());
    protobuf_from_system_clock(
        *output.mutable_next_update_standard_price_time(),
        std::chrono::system_clock::time_point{std::chrono::seconds{standard_price_info->next_calculate_ts()}});
  }
}

void product_distribution::dump(atfw::trade::DTradeIndexRecommendIndexInfo& output) {
  atfw::trade::DTradeMarketProductBasicIndexInfo* basic_info = output.mutable_basic_info();
  if (nullptr != basic_info) {
    dump(*basic_info);
  }

  atfw::trade::DTradeIndexSearchBound* extra_info = output.mutable_extra_info();
  if (nullptr != extra_info) {
    extra_info->set_search_order(stored_index_search_.search_order);
    extra_info->set_lowest_price(stored_index_search_.lowest_price);
    extra_info->set_rarity(stored_index_search_.rarity);
    extra_info->set_recommend_score(stored_index_search_.recommend_score);
    extra_info->set_sale_count(stored_index_hot_sale_.deal_count);
    extra_info->set_trade_product_id(get_product_key().trade_product_id());
    extra_info->set_has_order(stored_index_hot_sale_.has_order);
  }
}

void product_distribution::on_index_slot_move_inout(const std::unordered_set<int32_t>& main_slot_ids,
                                                    bool has_replicate) {
  bool previous_with_main_slot = slot_set_.runtime_with_main_slot;
  bool previous_with_replicate_slot = slot_set_.runtime_with_replicate_slot;
  bool need_update_timer = false;
  slot_set_.runtime_with_main_slot = main_slot_ids.end() != main_slot_ids.find(slot_set_.configure_index_main_slot_id);
  // 包含任意main slot则也属于有其他的商品的replicate slot
  slot_set_.runtime_with_replicate_slot = has_replicate || !main_slot_ids.empty();

  // 没有has_main且没有has_replicate则清空 slot_set_.cycle
  if ((previous_with_main_slot || previous_with_replicate_slot) &&
      (!slot_set_.runtime_with_main_slot && !slot_set_.runtime_with_replicate_slot)) {
    FWLOGINFO("MOVEINOUT {} move out all", *this);
    slot_set_.cycle.clear();
    slot_set_.backup_replicate_cycle.reset();
    // 分组已清空查询索引，迁回时即使排序键不变也需要重新插入。
    stored_index_hot_sale_ = {};
    stored_index_search_ = {};
    stored_index_custom_index_ = {};
    auto timer = timer_handle_.lock();
    if (timer) {
      trade_index_timer_type::remove_timer(*timer);
      timer_handle_.reset();
    }
  } else if (previous_with_main_slot && !slot_set_.runtime_with_main_slot) {
    FWLOGINFO("MOVEINOUT {} move out main(set replicate)", *this);
    for (auto& cycle_data : slot_set_.cycle) {
      cycle_data.order_slots.clear();
      cycle_data.heartbeat_order_slots.clear();
    }
  }

  // has_main迁入则设置定时器，准备全新拉取
  if (slot_set_.runtime_with_main_slot && !previous_with_main_slot) {
    slot_set_.next_pull_latest_timepoint = atfw::util::time::time_utility::now();
    slot_set_.unready_replicate_protect_timepoint = slot_set_.next_pull_latest_timepoint;
    // 默认重试间隔窗口,和拉取保持一致
    std::chrono::system_clock::duration retry_interval =
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::seconds{tradesvr_index_get_service_cfg().product_distribution_next_io_retry_interval()});
    slot_set_.unready_replicate_protect_timepoint += retry_interval;

    if (!slot_set_.cycle.empty()) {
      order_slot_cycle* previous_cycle = nullptr;
      auto back_iter = slot_set_.cycle.rbegin();
      auto& cycle_data = *back_iter;
      ++back_iter;
      if (back_iter != slot_set_.cycle.rend()) {
        previous_cycle = &(*back_iter);
      }

      // 从replicate转为main的时候备份数据，以供给拉取数据的临界区使用
      // 并且当前cycle数据要重置summary，防止重复计数
      if (previous_with_replicate_slot) {
        make_replicate_cycle_backup(cycle_data);
      }
      // 刷新心跳时间
      update_next_heartbeat_timepoint();
      // 重建Order slot
      setup_slot_cycle(cycle_data, previous_cycle);
      if (cycle_data.ready) {
        set_slot_cycle_unready(cycle_data, true);
      } else {
        reset_order_slot_cache();
      }
    }
    need_update_timer = true;

    FWLOGINFO("MOVEINOUT {} move in main", *this);
  } else if ((!previous_with_main_slot && !previous_with_replicate_slot) &&
             (slot_set_.runtime_with_main_slot || slot_set_.runtime_with_replicate_slot)) {
    FWLOGINFO("MOVEINOUT {} move in replicate", *this);

    if (!slot_set_.cycle.empty()) {
      order_slot_cycle* previous_cycle = nullptr;
      auto back_iter = slot_set_.cycle.rbegin();
      auto& cycle_data = *back_iter;
      ++back_iter;
      if (back_iter != slot_set_.cycle.rend()) {
        previous_cycle = &(*back_iter);
      }

      setup_slot_cycle(cycle_data, previous_cycle);
    }

    // 空数据迁入则准备全新拉取
    need_update_timer = true;
    slot_set_.next_pull_latest_timepoint = atfw::util::time::time_utility::now();
  }

  if (need_update_timer) {
    FWLOGDEBUG("MOVEINOUT {} update_timer on_index_slot_move_inout", *this);
    update_timer();
  }
}

void product_distribution::on_order_slot_update(int64_t version) {
  if (slot_set_.current_order_distribution_version == version) {
    return;
  }
  slot_set_.current_order_distribution_version = version;

  // 当前负责main slot且order服务变化则强制拉取每个order slot数据
  if (slot_set_.runtime_with_main_slot) {
    if (!slot_set_.cycle.empty()) {
      auto last_cycle = slot_set_.cycle.rbegin();
      set_slot_cycle_unready(*last_cycle, true);
      update_timer();
    }
  }
}

bool product_distribution::has_price_stat() const noexcept {
  return atfw::trade::DTradeOrderTicketMeta::kAuctionOrder != order_type_;
}

bool product_distribution::has_deal_stat() const noexcept {
  switch (order_type_) {
    case atfw::trade::DTradeOrderTicketMeta::kSalesOrder:
    case atfw::trade::DTradeOrderTicketMeta::kAuctionOrder: {
      return true;
    }
    default:
      break;
  }

  return false;
}

bool product_distribution::has_single_price_stat() const noexcept {
  switch (order_type_) {
    case atfw::trade::DTradeOrderTicketMeta::kSalesOrder:
    case atfw::trade::DTradeOrderTicketMeta::kAuctionOrder:
      return true;
    case atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder:
      return false;
    default:
      break;
  }

  return false;
}

bool product_distribution::is_io_task_running() const noexcept {
  if (task_type_trait::empty(io_task_)) {
    return false;
  }

  if (task_type_trait::is_exiting(io_task_)) {
    task_type_trait::reset_task(io_task_);
    return false;
  }

  return true;
}

ATFW_EXPLICIT_NODISCARD_ATTR rpc::result_code_type product_distribution::await_io_task(rpc::context& ctx) {
  if (task_type_trait::empty(io_task_)) {
    RPC_RETURN_CODE(0);
  }

  if (task_type_trait::is_exiting(io_task_)) {
    task_type_trait::reset_task(io_task_);
    RPC_RETURN_CODE(0);
  }

  rpc::result_code_type::value_type ret = RPC_AWAIT_CODE_RESULT(rpc::wait_task(ctx, io_task_));
  if (task_type_trait::is_exiting(io_task_)) {
    task_type_trait::reset_task(io_task_);
  }

  RPC_RETURN_CODE(ret);
}

int64_t product_distribution::get_cycle_id(cycle_mode mode) const noexcept {
  const order_slot_cycle* cycle_data = get_cycle_data(mode);
  if (nullptr == cycle_data) {
    return 0;
  }

  return cycle_data->cycle_id;
}

int64_t product_distribution::get_lowest_price(const order_slot_cycle* cycle_data) const noexcept {
  if (cycle_data == nullptr) {
    return 0;
  }

  // 拍卖单不维护价格档位，直接使用订单服同步的各槽位最低价汇总。
  if (order_type_ == atfw::trade::DTradeOrderTicketMeta::kAuctionOrder) {
    return std::max<int64_t>(0, cycle_data->summary_single_price_stat.min_price());
  }
  const auto& prices = cycle_data->summary_price_stat_by_price;
  return prices.empty() ? 0 : prices.begin()->first;
}

const product_distribution::price_buckets_type* product_distribution::get_summary_price_stat_by_price(
    cycle_mode mode) const noexcept {
  const order_slot_cycle* cycle_data = get_cycle_data(mode);
  if (nullptr == cycle_data) {
    return nullptr;
  }

  return &cycle_data->summary_price_stat_by_price;
}

const product_distribution::price_percent_distribution_type* product_distribution::get_summary_price_percentage(
    cycle_mode mode) const noexcept {
  const order_slot_cycle* cycle_data = get_cycle_data(mode);
  if (nullptr == cycle_data) {
    return nullptr;
  }

  return &cycle_data->summary_price_percentage;
}

const atfw::trade::trade_product_deal_statistics_data* product_distribution::get_summary_deal_stat(
    cycle_mode mode) const noexcept {
  const order_slot_cycle* cycle_data = get_cycle_data(mode);
  if (nullptr == cycle_data) {
    return nullptr;
  }

  return &cycle_data->summary_deal_stat;
}

int64_t product_distribution::get_summary_version(cycle_mode mode) const noexcept {
  const order_slot_cycle* cycle_data = get_cycle_data(mode);
  // 副本未就绪时用版本 0 请求重发，本地保留最新版本以拒绝迟到的旧快照。
  if (nullptr == cycle_data || (!slot_set_.runtime_with_main_slot && !cycle_data->ready)) {
    return 0;
  }

  return cycle_data->summary_version;
}

int64_t product_distribution::get_price_pool_cycle_id(cycle_mode mode) const noexcept {
  if (!slot_set_.price_pool) {
    return 0;
  }

  const order_slot_cycle* cycle_data = get_cycle_data(mode);
  if (nullptr == cycle_data) {
    return 0;
  }

  const auto* standard_price_info = slot_set_.price_pool->get_standard_price_info(cycle_data->cycle_id);
  if (nullptr == standard_price_info) {
    return 0;
  }

  return standard_price_info->timestamp().seconds();
}

const atfw::trade::trade_product_standard_price_info* product_distribution::get_price_pool_standard_price_info(
    cycle_mode mode) const noexcept {
  if (!slot_set_.price_pool) {
    return nullptr;
  }

  const order_slot_cycle* cycle_data = get_cycle_data(mode);
  if (nullptr == cycle_data) {
    return nullptr;
  }

  const auto* standard_price_info = slot_set_.price_pool->get_standard_price_info(cycle_data->cycle_id);
  if (nullptr == standard_price_info) {
    return nullptr;
  }

  return standard_price_info;
}

void product_distribution::merge_order_slot_price_deal_standard_price(
    const atfw::trade::trade_product_distribution_order_detail& sync_data, bool update_timer_when_need) {
  // 仅仅主节点允许Merge order数据
  if (!slot_set_.runtime_with_main_slot) {
    return;
  }

  int32_t order_slot_id = sync_data.order_slot_id();
  int64_t cycle_id = sync_data.cycle_id();

  // 查询和可能要创建新周期数据
  const auto cycle_entry = mutable_cycle_data(cycle_id, sync_data.cycle_end_time(), order_slot_id);
  auto* target_cycle = cycle_entry.first;
  const bool is_new_cycle = cycle_entry.second;
  if (nullptr == target_cycle) {
    FWLOGERROR("{} is_main {} slot_id {}. fail to mutable cycle {}.return", *this, slot_set_.runtime_with_main_slot,
               order_slot_id, cycle_id);
    return;
  }

  auto iter_slot = target_cycle->order_slots.find(order_slot_id);
  if (iter_slot == target_cycle->order_slots.end() || !iter_slot->second) {
    FWLOGWARNING("{} ignore unmaintained order slot {}, cycle_id {}", *this, order_slot_id, cycle_id);
    return;
  }
  // 刷新时间周期
  if (protobuf_to_system_clock(sync_data.cycle_begin_time()) > protobuf_to_system_clock(target_cycle->begin_time)) {
    protobuf_copy_message(target_cycle->begin_time, sync_data.cycle_begin_time());
  }
  if (protobuf_to_system_clock(sync_data.cycle_end_time()) > protobuf_to_system_clock(target_cycle->end_time)) {
    protobuf_copy_message(target_cycle->end_time, sync_data.cycle_end_time());
  }

  bool has_change_data = false;
  do {
    // 如果该版本的数据已经处理过则忽略
    if (iter_slot->second->version > sync_data.order_slot_data_version() ||
        (iter_slot->second->version == sync_data.order_slot_data_version() &&
         (!has_deal_stat() || iter_slot->second->deal_stat) && (!has_price_stat() || iter_slot->second->price_stat) &&
         (!has_single_price_stat() || iter_slot->second->single_price_stat))) {
      FWLOGDEBUG("{} is_main {} slot_id {}. version skip. version {} >= {}", *this, slot_set_.runtime_with_main_slot,
                 order_slot_id, iter_slot->second->version, sync_data.order_slot_data_version());
      break;
    }

    // 首次收到快照或重置后重新拉取时，即使区间未变，也必须检查周期是否就绪。
    has_change_data = iter_slot->second->version <= 0;
    if (has_price_stat() && !target_cycle->price_ranges_frozen) {
      auto& prices = iter_slot->second->price_stat;
      if (!prices) {
        prices = std::make_unique<price_buckets_type>();
        has_change_data = true;
      }
      price_summary_change change{target_cycle->summary_order_ticket_count};
      auto update = [&](const price_range* from, const price_range* to) {
        internal_update_summary(*target_cycle, from, to, order_slot_id, change);
      };
      if (replace_price_ranges(product_key_.trade_market_id(), target_cycle->pending_history_rules,
                               sync_data.price_ranges(), *prices, update)) {
        internal_update_summary_percentage(*target_cycle, change);
        need_update_index_ = true;
        has_change_data = true;
      }
    }

    // 合并成交统计数据
    if (has_deal_stat()) {
      if (internal_update_summary_deal_stat(*target_cycle, iter_slot->second->deal_stat.get(),
                                            &sync_data.order_deal_statistics())) {
        has_change_data = true;
      }
      if (!iter_slot->second->deal_stat) {
        iter_slot->second->deal_stat = std::make_unique<order_slot_stats_type>(sync_data.order_deal_statistics());
      } else {
        protobuf_copy_message(*iter_slot->second->deal_stat, sync_data.order_deal_statistics());
      }
    }

    // 单个价格信息（最低价等）
    if (has_single_price_stat()) {
      if (internal_update_summary_single_price_stat(*target_cycle, iter_slot->second->single_price_stat.get(),
                                                    &sync_data.product_single_price_statistics(),
                                                    iter_slot->second->order_slot_id)) {
        has_change_data = true;
        FWLOGDEBUG("{} summary_single_price_stat change min_price to {}", *this,
                   target_cycle->summary_single_price_stat.min_price());
      }
      if (!iter_slot->second->single_price_stat) {
        iter_slot->second->single_price_stat =
            std::make_unique<atfw::trade::trade_product_single_price_info>(sync_data.product_single_price_statistics());
      } else {
        protobuf_copy_message(*iter_slot->second->single_price_stat, sync_data.product_single_price_statistics());
      }
    }

    // 版本号
    iter_slot->second->version = sync_data.order_slot_data_version();
  } while (false);

  // Merge 价格池数据
  if (slot_set_.price_pool && sync_data.has_price_pool() && sync_data.price_pool().has_total_standard_price()) {
    if (slot_set_.price_pool->merge(sync_data.price_pool().total_standard_price(), sync_data.price_pool().version())) {
      has_change_data = true;
      global_index_manager::me()->schedule_product_distribution_sync(weak_from_this(), true);
      // 价格池新cycle，通知product_histogram标记可以db拉新
      global_index_manager::me()->mark_product_histogram_db_new_data(product_key_);
    }
  }

  if (has_change_data && !is_new_cycle) {
    increase_summary_version(*target_cycle);
  }

  if (!target_cycle->ready) {
    if (has_change_data || is_new_cycle) {
      check_slot_cycle_ready(*target_cycle);
    }
  } else if (has_change_data && target_cycle == get_cycle_data(cycle_mode::kCurrent)) {
    // 新周期就绪前，迟到的最低价和成交统计仍会影响当前查询。
    need_update_index_ = true;
  }

  if ((has_change_data || is_new_cycle) && update_timer_when_need) {
    update_timer(true);
  }
}

bool product_distribution::internal_update_summary_single_price_stat(
    order_slot_cycle& cycle_data, atfw::trade::trade_product_single_price_info* from,
    const atfw::trade::trade_product_single_price_info* to, int32_t slot_id) {
  if (from == to) {
    return false;
  }
  bool is_remove_op = from != nullptr && to == nullptr;
  if (is_remove_op) {
    // 删除slot操作
    // 只有from数据
    auto& old_stat = *from;
    if (need_update_summary_single_price_stat(old_stat, cycle_data.summary_single_price_stat, true /*is_remove_op*/)) {
      return internal_rebuild_summary_single_price_stat(cycle_data, slot_id);
    }
    return false;
  }
  // 添加操作
  if (from == nullptr) {
    // 当前slot无历史数据
    if (to == nullptr) {
      return false;
    }
    if (need_update_summary_single_price_stat(*to, cycle_data.summary_single_price_stat, false /*is_remove_op*/)) {
      protobuf_copy_message(cycle_data.summary_single_price_stat, *to);
      FWLOGDEBUG("{} update summary_single_price_stat to {}", *this, cycle_data.summary_single_price_stat.min_price());
      return true;
    }
  } else {
    // 当前slot有历史数据
    auto& old_stat = *from;
    if (atapp::protobuf_equal(old_stat, *to)) {
      // slot数据相同，跳过最低价summary更新
      return false;
    }
    if (atapp::protobuf_equal(old_stat, cycle_data.summary_single_price_stat)) {
      // summary的数据就是当前slot，且当前slot更新
      if (need_update_summary_single_price_stat(*to, cycle_data.summary_single_price_stat, false /*is_remove_op*/)) {
        // 更新了全局最低价
        protobuf_copy_message(cycle_data.summary_single_price_stat, *to);
        FWLOGDEBUG("{} update summary_single_price_stat to {}", *this,
                   cycle_data.summary_single_price_stat.min_price());
        return true;
      }
      // 当前slot低价变高了，需要重建最低价信息
      // 先更新，再重建
      protobuf_copy_message(*from, *to);
      return internal_rebuild_summary_single_price_stat(cycle_data, 0);
    }
    // summary的数据不是当前slot
    if (need_update_summary_single_price_stat(*to, cycle_data.summary_single_price_stat, false /*is_remove_op*/)) {
      // 更新了全局最低价
      protobuf_copy_message(cycle_data.summary_single_price_stat, *to);
      FWLOGDEBUG("{} update summary_single_price_stat to {}", *this, cycle_data.summary_single_price_stat.min_price());
      return true;
    }
  }
  return false;
}

bool product_distribution::need_update_summary_single_price_stat(
    const atfw::trade::trade_product_single_price_info& single,
    const atfw::trade::trade_product_single_price_info& summary, bool is_remove_op) {
  // 目前仅使用了最低价，后续如果增加均价等信息，直接在下方增加判断即可
  bool need_update = false;
  do {
    if (is_remove_op) {
      // 删除slot操作，single表示slot的旧数据
      if (single.min_price() <= 0) {
        break;
      }
      if (single.min_price() == summary.min_price()) {
        // 当前删除slot的数据就是总体最低价，需要重建最低价
        need_update = true;
        break;
      }
      if (single.min_price() > summary.min_price()) {
        break;
      }
      if (single.min_price() < summary.min_price()) {
        need_update = true;
        break;
      }
    } else {
      // 更新操作，single表示slot的新数据
      if (atapp::protobuf_equal(single, summary)) {
        // 无需更新
        break;
      }
      if (single.min_price() <= 0) {
        break;
      }
      if (summary.min_price() <= 0) {
        need_update = true;
        break;
      }
      if (single.min_price() < summary.min_price()) {
        need_update = true;
        break;
      }
    }
  } while (false);
  return need_update;
}

bool product_distribution::internal_rebuild_summary_single_price_stat(order_slot_cycle& cycle_data,
                                                                      int32_t skip_slot_id) {
  if (!has_single_price_stat()) {
    return false;
  }
  atfw::trade::trade_product_single_price_info previous_single_price_stat = cycle_data.summary_single_price_stat;
  cycle_data.summary_single_price_stat.Clear();

  // 重算交易量和索引
  for (auto& slot_data : cycle_data.order_slots) {
    if (!slot_data.second) {
      continue;
    }
    // 尚未同步，先忽略
    if (!slot_data.second->single_price_stat) {
      continue;
    }
    if (skip_slot_id > 0 && slot_data.second->order_slot_id == skip_slot_id) {
      continue;
    }
    if (need_update_summary_single_price_stat(*slot_data.second->single_price_stat,
                                              cycle_data.summary_single_price_stat, false /*is_remove_op*/)) {
      protobuf_copy_message(cycle_data.summary_single_price_stat, *slot_data.second->single_price_stat);
      FWLOGDEBUG("{} update summary_single_price_stat to {}", *this, cycle_data.summary_single_price_stat.min_price());
    }
  }

  if (!atapp::protobuf_equal(previous_single_price_stat, cycle_data.summary_single_price_stat)) {
    // 更新了summary_single_price_stat
    return true;
  }

  return false;
}

void product_distribution::merge_order_slot(const atfw::trade::trade_product_distribution_order_detail& sync_data,
                                            bool update_timer_when_need) {
  // 仅仅主节点允许Merge order数据
  if (!slot_set_.runtime_with_main_slot) {
    return;
  }
  merge_order_slot_price_deal_standard_price(sync_data, update_timer_when_need);
}

void product_distribution::merge_order_slot_price_deal_standard_price(
    const atfw::trade::trade_product_distribution_summary& sync_data, bool update_timer_when_need) {
  // 仅仅副本节点允许Merge index数据
  if (slot_set_.runtime_with_main_slot || !slot_set_.runtime_with_replicate_slot) {
    return;
  }

  int64_t cycle_id = sync_data.cycle_id();

  // 查询和可能要创建新周期数据
  auto* target_cycle = mutable_cycle_data(cycle_id, sync_data.cycle_end_time()).first;
  if (nullptr == target_cycle) {
    return;
  }

  // 刷新时间周期
  if (protobuf_to_system_clock(sync_data.cycle_begin_time()) > protobuf_to_system_clock(target_cycle->begin_time)) {
    protobuf_copy_message(target_cycle->begin_time, sync_data.cycle_begin_time());
  }
  if (protobuf_to_system_clock(sync_data.cycle_end_time()) > protobuf_to_system_clock(target_cycle->end_time)) {
    protobuf_copy_message(target_cycle->end_time, sync_data.cycle_end_time());
  }

  bool has_change_data = false;
  // 仅同步价格池时不携带汇总版本，保留副本已有的汇总及就绪状态。
  // 未就绪时允许同版本补拉，已就绪的重复汇总仍可能携带新的价格池数据。
  const bool apply_summary = sync_data.summary_version() > 0 &&
                             (sync_data.summary_version() > target_cycle->summary_version ||
                              (!target_cycle->ready && sync_data.summary_version() == target_cycle->summary_version));
  if (apply_summary) {
    target_cycle->summary_version = sync_data.summary_version();
    if (has_price_stat() && !target_cycle->price_ranges_frozen) {
      price_summary_change change{target_cycle->summary_order_ticket_count};
      auto update = [&](const price_range* from, const price_range* to) {
        if (to == nullptr) {
          target_cycle->summary_price_percentage.erase(from->lowest_price());
          change.record(from->lowest_price(), -from->order_ticket_count());
        } else {
          if (from == nullptr) {
            target_cycle->summary_price_percentage[to->lowest_price()].set_min_price(to->lowest_price());
          }
          change.record(to->lowest_price(), to->order_ticket_count() - (from ? from->order_ticket_count() : 0));
        }
      };
      if (replace_price_ranges(product_key_.trade_market_id(), target_cycle->pending_history_rules,
                               sync_data.summary_price_ranges(), target_cycle->summary_price_stat_by_price, update)) {
        internal_update_summary_percentage(*target_cycle, change);
        has_change_data = true;
      }
    }

    // 合并成交统计数据
    if (has_deal_stat()) {
      if (sync_data.summary_deal_stat().deal_count() != target_cycle->summary_deal_stat.deal_count() ||
          sync_data.summary_deal_stat().max_premium_price_rate() !=
              target_cycle->summary_deal_stat.max_premium_price_rate()) {
        protobuf_copy_message(target_cycle->summary_deal_stat, sync_data.summary_deal_stat());
        has_change_data = true;
      }
    }

    if (has_single_price_stat()) {
      if (!atapp::protobuf_equal(target_cycle->summary_single_price_stat,
                                 sync_data.product_single_price_statistics())) {
        protobuf_copy_message(target_cycle->summary_single_price_stat, sync_data.product_single_price_statistics());
        has_change_data = true;
        FWLOGDEBUG("{} summary_single_price_stat change min_price to {}", *this,
                   target_cycle->summary_single_price_stat.min_price());
      }
    }
  }

  // 仅同步价格时版本为 0，同版本补发也可以修正价格。迟到的旧汇总不能回滚价格。
  if (slot_set_.price_pool && sync_data.has_price_pool() &&
      (sync_data.summary_version() == 0 || sync_data.summary_version() >= target_cycle->summary_version)) {
    if (slot_set_.price_pool->merge(sync_data.price_pool())) {
      has_change_data = true;
    }
  }

  if (apply_summary && target_cycle->ready != sync_data.summary_ready()) {
    if (sync_data.summary_ready()) {
      set_slot_cycle_ready(*target_cycle);
    } else {
      set_slot_cycle_unready(*target_cycle, false);
    }
    has_change_data = true;
  }

  if (has_change_data) {
    need_update_index_ = true;
    if (update_timer_when_need) {
      update_timer(true);
    }
  }
}

void product_distribution::merge_order_slot(const atfw::trade::trade_product_distribution_summary& sync_data,
                                            bool update_timer_when_need) {
  merge_order_slot_price_deal_standard_price(sync_data, update_timer_when_need);
}

void product_distribution::dump_order_heartbeat(
    std::unordered_map<uint64_t,
                       ::google::protobuf::RepeatedPtrField<atfw::trade::trade_product_distribution_order_heartbeat>>&
        output) {
  if (slot_set_.cycle.empty()) {
    return;
  }
  auto* cycle_data = &slot_set_.cycle.back();

  if (!slot_set_.runtime_with_main_slot) {
    cycle_data->heartbeat_order_slots.clear();
    return;
  }

  std::unordered_set<atfw::util::memory::strong_rc_ptr<order_slot_data_type>> heartbeat_order_slots;
  heartbeat_order_slots.swap(cycle_data->heartbeat_order_slots);

  for (const auto& order_slot_data : heartbeat_order_slots) {
    if (!order_slot_data) {
      continue;
    }

    atapp::etcd_discovery_node::ptr_t order_node = get_order_service_node(*this, order_slot_data->order_slot_id);

    if (!order_node) {
      FWLOGWARNING(
          "{} can not find order server node of order slot id {}, heartbeat "
          "will be ingnored.",
          *this, order_slot_data->order_slot_id);
      continue;
    }

    auto* one_slot = output[order_node->get_discovery_info().id()].Add();
    if (nullptr == one_slot) {
      FWLOGWARNING(
          "{} can not malloc trade_product_distribution_order_heartbeat for "
          "order slot id {}, heartbeat will be ingnored.",
          *this, order_slot_data->order_slot_id);
      continue;
    }

    dump_order_key(*one_slot->mutable_product_order_key(), cycle_data->cycle_id, order_slot_data->order_slot_id);
    one_slot->set_order_slot_data_version(order_slot_data->version);
    if (slot_set_.price_pool) {
      one_slot->set_price_pool_cycle_id(slot_set_.price_pool->get_latest_cycle_id());
    }
  }
}

bool product_distribution::match(const atfw::trade_api::product_label_view_key& label_view) const {
  const auto& rule = label_view.get_search_rule();
  if (rule.min_price() > 0 || rule.max_price() > 0) {
    const auto lowest_price = get_lowest_price(cycle_mode::kCurrent);
    if (lowest_price <= 0 || lowest_price < rule.min_price() ||
        (rule.max_price() > 0 && lowest_price > rule.max_price())) {
      return false;
    }
  }

  if (!label_view.match(get_query_label(), custom_index_)) {
    return false;
  }

  return true;
}

bool product_distribution::run_leak_checking(int32_t group_id, int32_t /*order_type*/) {
  if (!slot_set_.runtime_with_main_slot) {
    for (auto& cycle_data : slot_set_.cycle) {
      if (!cycle_data.order_slots.empty() || !cycle_data.heartbeat_order_slots.empty()) {
        cycle_data.order_slots.clear();
        cycle_data.heartbeat_order_slots.clear();

        FWLOGWARNING("[LEAK]: Area {}, group {} found order slot cache leak for product {}:{}:{}",
                     get_product_key().area_code(), group_id, get_product_key().area_code(),
                     get_product_key().trade_market_id(), get_product_key().trade_product_id());
        // TODO(any): OSSLOG
      }
    }

    while (slot_set_.cycle.size() > kSlotCycleKeepCount) {
      FWLOGWARNING("[LEAK]: Area {}, group {} found cycle leak(cycle_id={}) for product {}:{}:{}",
                   get_product_key().area_code(), group_id, (*slot_set_.cycle.begin()).cycle_id,
                   get_product_key().area_code(), get_product_key().trade_market_id(),
                   get_product_key().trade_product_id());
      slot_set_.cycle.pop_front();
      // TODO(any): OSSLOG
    }
  }

  if (slot_set_.runtime_with_main_slot || slot_set_.runtime_with_replicate_slot) {
    last_leak_check_valid_timepoint_ = atfw::util::time::time_utility::sys_now();
    return false;
  }
  auto timeout = last_leak_check_valid_timepoint_;

  // 增加清理稳定窗口和垃圾收集窗口
  const auto& config = tradesvr_index_get_service_cfg();
  timeout += protobuf_to_system_clock(config.index_cleanup_delay_window());
  timeout += protobuf_to_system_clock(config.slot_leak_check_interval());
  timeout += protobuf_to_system_clock(config.slot_leak_check_interval_floor());
  timeout += std::chrono::seconds{600};

  return atfw::util::time::time_utility::sys_now() > timeout;
}

product_distribution::order_slot_cycle* product_distribution::get_cycle_data(int64_t cycle_id) noexcept {
  for (auto iter = slot_set_.cycle.rbegin(); iter != slot_set_.cycle.rend(); ++iter) {
    if (0 == cycle_id || cycle_id == (*iter).cycle_id) {
      return &(*iter);
    }
  }

  if (slot_set_.backup_replicate_cycle) {
    if (slot_set_.backup_replicate_cycle->cycle_id == cycle_id) {
      return slot_set_.backup_replicate_cycle.get();
    }
  }

  return nullptr;
}

const product_distribution::order_slot_cycle* product_distribution::get_cycle_data(cycle_mode mode) const noexcept {
  const auto* backup = slot_set_.backup_replicate_cycle.get();
  if (slot_set_.cycle.empty()) {
    return backup;
  }

  const auto& latest = slot_set_.cycle.back();
  if (mode == cycle_mode::kLatest || latest.ready) {
    return &latest;
  }

  // 连续多个周期未就绪时，在历史和升主备份中选择最近的就绪快照。
  for (auto iter = slot_set_.cycle.rbegin(); iter != slot_set_.cycle.rend(); ++iter) {
    if (iter->ready) {
      return backup != nullptr && backup->ready && backup->cycle_id > iter->cycle_id ? backup : &*iter;
    }
  }
  return backup != nullptr && backup->ready ? backup : &latest;
}
bool product_distribution::is_order_slot_ready(const order_slot_data_type& order_slot_data) const noexcept {
  bool is_ready = order_slot_data.version > 0 && (!has_price_stat() || order_slot_data.price_stat) &&
                  (!has_deal_stat() || order_slot_data.deal_stat) &&
                  (!has_single_price_stat() || order_slot_data.single_price_stat);

  FWLOGDEBUG(
      "{} is_order_slot_ready slot_id {} is_ready {} version {} has_price_stat {} price_stat {} "
      "has_deal_stat {} deal_stat {} has_single_price_stat {} single_price_stat {}",
      *this, order_slot_data.order_slot_id, is_ready, order_slot_data.version, has_price_stat(),
      reinterpret_cast<const void*>(order_slot_data.price_stat.get()), has_deal_stat(),
      reinterpret_cast<const void*>(order_slot_data.deal_stat.get()), has_single_price_stat(),
      reinterpret_cast<const void*>(order_slot_data.single_price_stat.get()));

  return is_ready;
}

void product_distribution::make_replicate_cycle_backup(order_slot_cycle& cycle) {
  order_slot_cycle next_cycle{cycle.cycle_id, 0};
  next_cycle.next_heartbeat_timepoint = cycle.next_heartbeat_timepoint;
  next_cycle.begin_time = cycle.begin_time;
  next_cycle.end_time = cycle.end_time;

  // 连续切主时，尚未补齐的槽位不能替换上一次就绪的副本快照。
  auto& backup = slot_set_.backup_replicate_cycle;
  if (cycle.ready || !backup || !backup->ready) {
    if (!backup) {
      backup = std::make_unique<order_slot_cycle>(cycle.cycle_id, 0);
    }
    *backup = std::move(cycle);
    backup->order_slots.clear();
    backup->heartbeat_order_slots.clear();
  }
  cycle = std::move(next_cycle);
}

void product_distribution::update_next_heartbeat_timepoint() {
  if (is_latest_cycle_expired()) {
    return;
  }

  auto& last_cycle = (*slot_set_.cycle.rbegin());
  // 默认心跳间隔窗口
  std::chrono::system_clock::duration heartbeat_interval =
      std::chrono::duration_cast<std::chrono::system_clock::duration>(
          std::chrono::seconds{tradesvr_index_get_service_cfg().product_distribution_heartbeat_interval()});

  last_cycle.next_heartbeat_timepoint = atfw::util::time::time_utility::now();
  last_cycle.next_heartbeat_timepoint += heartbeat_interval;
}

void product_distribution::update_next_pull_latest_timepoint() {
  if (is_latest_cycle_expired()) {
    // 默认重试拉取间隔
    std::chrono::system_clock::duration timeout = std::chrono::duration_cast<std::chrono::system_clock::duration>(
        std::chrono::seconds{tradesvr_index_get_service_cfg().product_distribution_next_pull_interval()});
    slot_set_.next_pull_latest_timepoint = atfw::util::time::time_utility::now() + timeout;
    return;
  }

  // 只有unready的replicate节点，通过全局重试拉取，main节点通过order slot分别拉取
  auto& last_cycle = (*slot_set_.cycle.rbegin());
  if (slot_set_.runtime_with_main_slot) {
    return;
  }

  if (last_cycle.ready) {
    return;
  }

  // 默认重试拉取间隔
  std::chrono::system_clock::duration timeout = std::chrono::duration_cast<std::chrono::system_clock::duration>(
      std::chrono::seconds{tradesvr_index_get_service_cfg().product_distribution_next_pull_interval()});
  slot_set_.next_pull_latest_timepoint = atfw::util::time::time_utility::now() + timeout;
}

bool product_distribution::is_latest_cycle_expired() const noexcept {
  if (slot_set_.cycle.empty()) {
    return true;
  }

  const auto& cycle_data = *slot_set_.cycle.rbegin();
  return atfw::util::time::time_utility::now() >= protobuf_to_system_clock(cycle_data.end_time);
}

void product_distribution::process_internal() {
  if (is_io_task_running()) {
    return;
  }

  const auto now = atfw::util::time::time_utility::now();
  std::vector<atfw::util::memory::strong_rc_ptr<order_slot_data_type>> pull_order_slots;
  bool pull_latest = false;
  bool pull_price_pool = false;
  bool send_heartbeat = false;
  int64_t cycle_id = 0;
  do {
    // (main slot)完全无数据则启动全新拉取
    if (is_latest_cycle_expired()) {
      pull_latest = has_deal_stat() || has_price_stat() || has_single_price_stat();
      pull_price_pool = true;
      break;
    }

    auto& last_cycle = *slot_set_.cycle.rbegin();
    cycle_id = last_cycle.cycle_id;
    if (slot_set_.price_pool) {
      pull_price_pool = !slot_set_.price_pool->is_cycle_ready(cycle_id);

      // 如果价格池周期ID大于数据周期ID，说明也有新数据了
      if (slot_set_.price_pool->get_latest_cycle_id() > cycle_id) {
        pull_latest = true;
      }
    }
    send_heartbeat = now >= last_cycle.next_heartbeat_timepoint;

    // 默认重试间隔窗口
    std::chrono::system_clock::duration retry_interval =
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::seconds{tradesvr_index_get_service_cfg().product_distribution_next_io_retry_interval()});

    if (!last_cycle.ready) {
      // 如果价格没准备好，也不能ready
      bool should_be_ready = !pull_price_pool;
      for (auto& order_slot_data : last_cycle.order_slots) {
        if (!order_slot_data.second) {
          should_be_ready = false;
          order_slot_data.second = atfw::util::memory::make_strong_rc<order_slot_data_type>(order_slot_data.first);
          if (!order_slot_data.second) {
            continue;
          }
        }

        if (!is_order_slot_ready(*order_slot_data.second)) {
          should_be_ready = false;

          // Next pull IO
          if (now >= order_slot_data.second->next_io_timepoint) {
            if (pull_order_slots.empty()) {
              pull_order_slots.reserve(last_cycle.order_slots.size());
            }
            order_slot_data.second->next_io_timepoint = now + retry_interval;
            pull_order_slots.push_back(order_slot_data.second);
          }
        }
      }

      if (should_be_ready && slot_set_.runtime_with_main_slot) {
        update_next_heartbeat_timepoint();
        set_slot_cycle_ready(last_cycle);
      }
    }

    if (send_heartbeat) {
      for (auto& order_slot_data : last_cycle.order_slots) {
        if (!order_slot_data.second) {
          continue;
        }
        if (!is_order_slot_ready(*order_slot_data.second)) {
          continue;
        }

        // Heartbeat
        last_cycle.heartbeat_order_slots.insert(order_slot_data.second);
      }
    }
  } while (false);
  FWLOGDEBUG("{} pull_latest {} pull_price_pool {} pull_order_slots.size {} send_heartbeat {} cycle.size {}", *this,
             pull_latest, pull_price_pool, pull_order_slots.size(), send_heartbeat, slot_set_.cycle.size());

  // 移除失效的cycle
  while (slot_set_.cycle.size() > kSlotCycleKeepCount) {
    slot_set_.cycle.pop_front();
  }

  if (!pull_latest && !pull_price_pool && pull_order_slots.empty() && !send_heartbeat) {
    return;
  }

  if (pull_latest || pull_price_pool || !pull_order_slots.empty()) {
    update_next_pull_latest_timepoint();

    rpc::context ctx{rpc::context::create_without_task()};
    process_in_task(ctx, cycle_id, pull_latest, pull_price_pool, std::move(pull_order_slots));
  }

  // 已有数据的replicate slot可能需要发送心跳到index服务
  if (!send_heartbeat) {
    return;
  }

  update_next_heartbeat_timepoint();
  global_index_manager::me()->schedule_product_distribution_heartbeat(weak_from_this());
}

void product_distribution::process_in_task(
    rpc::context& ctx, int64_t cycle_id, bool pull_latest, bool pull_price_pool,
    std::vector<atfw::util::memory::strong_rc_ptr<order_slot_data_type>>&& pull_order_slots) {
  atfw::util::memory::weak_rc_ptr<product_distribution> watcher = weak_from_this();
  auto invoke_result = rpc::async_invoke(
      ctx, "product_distribution.process_in_task",
      [watcher, cycle_id, pull_latest, pull_price_pool,
       pull_order_slots = std::move(pull_order_slots)](rpc::context& child_ctx) -> rpc::result_code_type {
        auto self = watcher.lock();
        if (!self) {
          RPC_RETURN_CODE(0);
        }

        rpc::result_code_type::value_type ret = 0;
        do {
          ret = RPC_AWAIT_CODE_RESULT(self->await_io_task(child_ctx));
          if (ret < 0) {
            FWLOGERROR("{} await_io_task failed ret {}", *self, ret);
            break;
          }

          auto self_task_id = child_ctx.get_task_context().task_id;
          self->io_task_ = task_manager::me()->get_task(self_task_id);
          auto io_task_guard = gsl::finally([&self, self_task_id] {
            if (self_task_id == task_type_trait::get_task_id(self->io_task_)) {
              task_type_trait::reset_task(self->io_task_);
            }
          });

          // 仅拉取价格池
          if (pull_price_pool && !pull_latest && pull_order_slots.empty()) {
            ret = RPC_AWAIT_CODE_RESULT(self->pull_price_pool_only(child_ctx));
            break;
          }

          // 未初始化或
          if (pull_latest) {
            ret = RPC_AWAIT_CODE_RESULT(self->pull_latest_cycle(child_ctx));
            break;
          }

          // (main slot)有部分数据则启动补全拉取

          // 数据不完整则启动补充拉取
          if (self->has_deal_stat() || self->has_price_stat() || self->has_single_price_stat()) {
            ret = RPC_AWAIT_CODE_RESULT(
                self->pull_product_distribution_from_order(child_ctx, cycle_id, pull_order_slots, pull_price_pool));
          }
        } while (false);

        // 先重置掉 io_task_ 再插定时器
        self->update_timer(true);
        RPC_RETURN_CODE(ret);
      });
}

void product_distribution::update_timer(bool check_previous) {
  // 在定时器回调中，不需要重复更新定时器，结尾会再添加一次
  if (process_timer_callback_ || (!slot_set_.runtime_with_main_slot && !slot_set_.runtime_with_replicate_slot)) {
    return;
  }

  // 如果没有历史cycle数据则使用全局重试时间
  gsl::string_view timer_type = "fallback";
  auto now = atfw::util::time::time_utility::now();
  std::chrono::system_clock::time_point zero = std::chrono::system_clock::from_time_t(0);
  std::chrono::system_clock::time_point use_timepoint = zero;

  do {
    if (need_update_index_) {
      break;
    }

    // 如果最后的cycle已过期，则走全量拉取流程
    if (is_latest_cycle_expired()) {
      use_timepoint = slot_set_.next_pull_latest_timepoint;
      timer_type = "pull latest";
      break;
    }

    auto& last_cycle = *slot_set_.cycle.rbegin();

    // 心跳定时器
    if (use_timepoint == zero || last_cycle.next_heartbeat_timepoint < use_timepoint) {
      use_timepoint = last_cycle.next_heartbeat_timepoint;
      if (slot_set_.runtime_with_main_slot) {
        timer_type = "heartbeat(main to order)";
      } else {
        timer_type = "heartbeat(replicate to main)";
      }
    }

    // 在order服分布变化，即使最新cycle已经ready，也需要遍历slot
    if (last_cycle.ready) {
      break;
    }
    // 分slot拉取
    for (auto& order_slot_data : last_cycle.order_slots) {
      if (!order_slot_data.second) {
        continue;
      }

      if (is_order_slot_ready(*order_slot_data.second)) {
        continue;
      }

      if (use_timepoint == zero || order_slot_data.second->next_io_timepoint < use_timepoint) {
        use_timepoint = order_slot_data.second->next_io_timepoint;
        if (slot_set_.runtime_with_main_slot) {
          timer_type = "pull data(main to order)";
        } else {
          timer_type = "pull data(replicate to main)";
        }
      }
    }
  } while (false);

  // 需要更新索引，立刻触发定时器
  if (need_update_index_) {
    timer_type = "update index";
    if (now >= next_retry_update_index_timepoint_) {
      use_timepoint = now;
    } else {
      use_timepoint = next_retry_update_index_timepoint_;
    }
  } else if (use_timepoint == zero) {
    if (now >= slot_set_.next_pull_latest_timepoint) {
      update_next_pull_latest_timepoint();
      use_timepoint = now;
    } else {
      use_timepoint = slot_set_.next_pull_latest_timepoint;
    }
  }

  // 如果上层确保过已经删除了定时器，则这里不需要重复检查
  if (check_previous) {
    auto timer_handle = timer_handle_.lock();
    // 已有的超时更短则忽略
    if (timer_handle) {
      if (global_index_manager::compare_timer_less_equal(*timer_handle, use_timepoint)) {
        return;
      }
      trade_index_timer_type::remove_timer(*timer_handle);
      timer_handle_.reset();
    }
  }
  timer_handle_ = global_index_manager::me()->insert_timer(use_timepoint, shared_from_this(), timer_type);
}

rpc::result_code_type product_distribution::pull_product_distribution_from_index_main(rpc::context& ctx,
                                                                                      bool need_summary,
                                                                                      bool need_price_pool) {
  // 从main slot拉取价格池
  auto main_slot_node = atfw::trade_api::get_server_node_of_index_slot(
      get_product_key().area_code(), slot_set_.configure_index_main_slot_id, logic_hpa_discovery_select_mode::kReady);
  if (!main_slot_node) {
    FWLOGWARNING("{} can not find service node for main slot {}, we will retry later", *this,
                 slot_set_.configure_index_main_slot_id);
    RPC_RETURN_CODE(0);
  }

  rpc::context::message_holder<atfw::trade::SSTradeProductDistributionLoadReq> rpc_req{ctx};
  rpc::context::message_holder<atfw::trade::SSTradeProductDistributionLoadRsp> rpc_rsp{ctx};

  auto* index_key = rpc_req->add_product_index_key();
  if (nullptr == index_key) {
    FWLOGERROR("{} can not malloc product_index_key, we will retry later", *this);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_MALLOC);
  }

  dump_index_key(*index_key, need_summary, need_price_pool);
  // 主从拉取总是拉最新即可
  index_key->set_cycle_id(0);

  const auto price_pool = slot_set_.price_pool;
  int32_t res = RPC_AWAIT_CODE_RESULT(
      rpc::trade_index::unicast::load_product_distribution(ctx, *main_slot_node, *rpc_req, *rpc_rsp));
  if (res >= 0 && rpc_rsp->result_code() < 0) {
    res = rpc_rsp->result_code();
  }
  if (res < 0) {
    FWLOGWARNING("{} load data from main slot {} failed, result : {}({})", *this, slot_set_.runtime_with_main_slot, res,
                 protobuf_mini_dumper_get_error_msg(res));
  }

  // 回包没有结算池 ID，换池前发起的拉取不能写入新池。
  if (price_pool != slot_set_.price_pool) {
    RPC_RETURN_CODE(res);
  }
  for (const auto& data : rpc_rsp->product_summary()) {
    if (data.order_type() != static_cast<int32_t>(get_order_type()) ||
        !atfw::trade_api::product_key_equal_type()(data.product_key(), get_product_key())) {
      FWLOGERROR("{} load invalid data: {}", *this, protobuf_mini_dumper_get_readable(data));
      continue;
    }

    merge_order_slot(data);
  }

  // TODO(any): OSSLOG

  RPC_RETURN_CODE(res);
}

namespace {
static rpc::result_code_type wait_load_product_from_order(
    rpc::context& ctx, const product_distribution& pd,
    const std::unordered_map<uint64_t,
                             ::google::protobuf::RepeatedPtrField<atfw::trade::trade_product_distribution_order_key>>&
        group_by_server_node,
    atfw::trade::SSTradeOrderProductLoadRsp& output_response) {
  std::vector<atfw::trade::SSTradeOrderProductLoadReq*> order_requests;
  std::vector<atfw::trade::SSTradeOrderProductLoadRsp*> order_responses;
  std::unordered_set<dispatcher_await_options> rpc_waiters;
  std::unordered_map<uint64_t, atframework::SSMsg> received_message;

  const auto price_pool = pd.get_price_pool();
  order_requests.reserve(group_by_server_node.size());
  order_responses.reserve(group_by_server_node.size());
  rpc_waiters.reserve(group_by_server_node.size());
  output_response.mutable_product_detail()->Reserve(static_cast<int>(group_by_server_node.size()));

  for (const auto& request_data : group_by_server_node) {
    if (request_data.first == 0) {
      continue;
    }

    auto* request_body = ctx.create<atfw::trade::SSTradeOrderProductLoadReq>();
    auto* response_body = ctx.create<atfw::trade::SSTradeOrderProductLoadRsp>();

    if (request_body == nullptr || response_body == nullptr) {
      continue;
    }
    order_requests.push_back(request_body);
    order_responses.push_back(response_body);

    protobuf_copy_message(*request_body->mutable_product_order_key(), request_data.second);

    dispatcher_await_options await_option = dispatcher_make_default<dispatcher_await_options>();
    int32_t res = RPC_AWAIT_CODE_RESULT(rpc::trade_order::load_product_from_order(
        ctx, request_data.first, *request_body, *response_body, false, &await_option));
    if (res < 0) {
      FWLOGERROR("{} load_product_from_order to {}({:#x}) failed, result: {}({})", pd, request_data.first,
                 request_data.first, res, protobuf_mini_dumper_get_error_msg(res));
    } else {
      rpc_waiters.insert(await_option);
    }
  }

  int32_t ret = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, rpc_waiters, received_message));
  // 全量和补拉共用这里的回包，切换结算池后都需要重新拉取。
  if (ret < 0 || price_pool != pd.get_price_pool()) {
    RPC_RETURN_CODE(ret);
  }

  for (auto& ss_msg : received_message) {
    if (ss_msg.second.body_bin().empty()) {
      FCTXLOGDEBUG(ctx, "Order search got empty response from: {:#x}, sequence={}", ss_msg.second.head().node_id(),
                   ss_msg.first);
      continue;
    }

    rpc::context::message_holder<atfw::trade::SSTradeOrderProductLoadRsp> response_body{ctx};

    if (rpc::trade_order::packer::unpack_load_product_from_order(ss_msg.second.body_bin(), *response_body)) {
      if (response_body->result_code() < 0) {
        output_response.set_result_code(response_body->result_code());
      }
      for (int i = 0; i < response_body->product_detail_size(); ++i) {
        output_response.add_product_detail()->Swap(response_body->mutable_product_detail(i));
      }
    }
  }

  RPC_RETURN_CODE(ret);
}
}  // namespace

rpc::result_code_type product_distribution::pull_product_distribution_from_order(rpc::context& ctx,
                                                                                 bool need_price_pool) {
  std::unordered_map<uint64_t, ::google::protobuf::RepeatedPtrField<atfw::trade::trade_product_distribution_order_key>>
      group_by_server_node;
  for (const auto& slot_id : slot_set_.configure_order_slot_ids) {
    auto service_node = get_order_service_node(*this, slot_id);
    if (!service_node) {
      FWLOGWARNING("{} can not find service node for order slot id {}", *this, slot_id);
      continue;
    }

    auto* order_key = group_by_server_node[service_node->get_discovery_info().id()].Add();
    if (nullptr == order_key) {
      FWLOGERROR(
          "{} can not malloc trade_product_distribution_order_key for order "
          "slot id {}",
          *this, slot_id);
      continue;
    }

    dump_order_key(*order_key, 0, slot_id);
    order_key->set_need_price_pool(need_price_pool);
  }

  // 并发发包
  if (group_by_server_node.empty()) {
    RPC_RETURN_CODE(0);
  }

  rpc::context::message_holder<atfw::trade::SSTradeOrderProductLoadRsp> response_body{ctx};
  const auto order_version = slot_set_.current_order_distribution_version;
  int32_t result =
      RPC_AWAIT_CODE_RESULT(wait_load_product_from_order(ctx, *this, group_by_server_node, *response_body));
  if (order_version != slot_set_.current_order_distribution_version) {
    RPC_RETURN_CODE(0);
  }
  if (result < 0) {
    FWLOGERROR("{} wait and load from order with error, result: {}({})", *this, result,
               protobuf_mini_dumper_get_error_msg(result));
  }

  // Merge数据
  for (const auto& received_data : response_body->product_detail()) {
    if (received_data.order_type() != static_cast<int32_t>(get_order_type()) ||
        !atfw::trade_api::product_key_equal_type()(received_data.product_key(), get_product_key())) {
      FWLOGERROR("{} load invalid data: {}", *this, protobuf_mini_dumper_get_readable(received_data));
      continue;
    }

    merge_order_slot(received_data, false);
  }

  // TODO(any): OSSLOG

  RPC_RETURN_CODE(0);
}

rpc::result_code_type product_distribution::pull_product_distribution_from_order(
    rpc::context& ctx, int64_t cycle_id,
    const std::vector<atfw::util::memory::strong_rc_ptr<order_slot_data_type>>& target_slots, bool need_price_pool) {
  std::unordered_map<uint64_t, ::google::protobuf::RepeatedPtrField<atfw::trade::trade_product_distribution_order_key>>
      group_by_server_node;

  for (const auto& target_slot : target_slots) {
    if (!target_slot) {
      continue;
    }

    auto service_node = get_order_service_node(*this, target_slot->order_slot_id);
    if (!service_node) {
      FWLOGWARNING("{} can not find service node for order slot id {}", *this, target_slot->order_slot_id);
      continue;
    }

    auto* order_key = group_by_server_node[service_node->get_discovery_info().id()].Add();
    if (nullptr == order_key) {
      FWLOGERROR(
          "{} can not malloc trade_product_distribution_order_key for order "
          "slot id {}",
          *this, target_slot->order_slot_id);
      continue;
    }

    dump_order_key(*order_key, cycle_id, target_slot->order_slot_id);
    order_key->set_need_price_pool(need_price_pool);
  }

  // 并发发包
  if (group_by_server_node.empty()) {
    RPC_RETURN_CODE(0);
  }

  rpc::context::message_holder<atfw::trade::SSTradeOrderProductLoadRsp> response_body{ctx};
  const auto order_version = slot_set_.current_order_distribution_version;
  int32_t result =
      RPC_AWAIT_CODE_RESULT(wait_load_product_from_order(ctx, *this, group_by_server_node, *response_body));
  if (order_version != slot_set_.current_order_distribution_version) {
    RPC_RETURN_CODE(0);
  }
  if (result < 0) {
    FWLOGERROR("{} wait and load from order with error, result: {}({})", *this, result,
               protobuf_mini_dumper_get_error_msg(result));
  }

  // Merge数据
  for (const auto& received_data : response_body->product_detail()) {
    if (received_data.order_type() != static_cast<int32_t>(get_order_type()) ||
        !atfw::trade_api::product_key_equal_type()(received_data.product_key(), get_product_key())) {
      FWLOGERROR("{} load invalid data: {}", *this, protobuf_mini_dumper_get_readable(received_data));
      continue;
    }

    merge_order_slot(received_data, false);
  }

  // TODO(any): OSSLOG

  RPC_RETURN_CODE(0);
}

rpc::result_code_type product_distribution::pull_price_pool_only(rpc::context& ctx) {
  int32_t ret = 0;

  if (slot_set_.runtime_with_main_slot) {
    FWLOGINFO("{} try to pull price pool from order", *this);
    ret = RPC_AWAIT_CODE_RESULT(pull_product_distribution_from_order(ctx, true));
  } else {
    FWLOGINFO("{} try to pull price pool from main index slot", *this);
    ret = RPC_AWAIT_CODE_RESULT(pull_product_distribution_from_index_main(ctx, false, true));
  }

  if (need_update_index_ && ret >= 0) {
    update_timer(true);
  }

  RPC_RETURN_CODE(ret);
}

rpc::result_code_type product_distribution::pull_latest_cycle(rpc::context& ctx) {
  int32_t ret = 0;

  if (slot_set_.runtime_with_main_slot) {
    FWLOGINFO("{} try to pull latest cycle from order", *this);
    ret = RPC_AWAIT_CODE_RESULT(pull_product_distribution_from_order(ctx, true));
  } else {
    FWLOGINFO("{} try to pull latest cycle from main index slot", *this);
    ret = RPC_AWAIT_CODE_RESULT(pull_product_distribution_from_index_main(ctx, true, true));
  }

  if (need_update_index_ && ret >= 0) {
    update_timer(true);
  }

  RPC_RETURN_CODE(ret);
}

void product_distribution::check_slot_cycle_ready(order_slot_cycle& cycle_data) {
  if (cycle_data.ready) {
    return;
  }

  if (slot_set_.price_pool) {
    if (!slot_set_.price_pool->is_cycle_ready(cycle_data.cycle_id)) {
      return;
    }
  }

  // Replicate 节点仅从 main 节点同步数据才能转为 ready状态
  if (!slot_set_.runtime_with_main_slot) {
    return;
  }

  for (auto& order_slot_data : cycle_data.order_slots) {
    if (!order_slot_data.second) {
      return;
    }

    if (order_slot_data.second->version <= 0 || (has_price_stat() && !order_slot_data.second->price_stat) ||
        (has_deal_stat() && !order_slot_data.second->deal_stat) ||
        (has_single_price_stat() && !order_slot_data.second->single_price_stat)) {
      return;
    }
  }

  set_slot_cycle_ready(cycle_data);
}

void product_distribution::set_slot_cycle_ready(order_slot_cycle& cycle_data) {
  if (cycle_data.ready) {
    return;
  }
  cycle_data.ready = true;
  // 历史周期可能在新周期到达后才补齐最后一个槽位或标准价。
  if (has_price_stat() &&
      (cycle_data.pending_history_rules || (!slot_set_.cycle.empty() && &cycle_data != &slot_set_.cycle.back()))) {
    cycle_data.price_ranges_frozen = true;
    cycle_data.pending_history_rules.reset();
  }

  // 涉及索引刷新
  need_update_index_ = true;
  if (slot_set_.runtime_with_main_slot) {
    increase_summary_version(cycle_data);
  } else {
    update_next_heartbeat_timepoint();
  }
}

void product_distribution::set_slot_cycle_unready(order_slot_cycle& cycle_data, bool reset_order_slot_version) {
  cycle_data.ready = false;

  // 分片归属变化时，未就绪周期也可能已经收到了部分旧节点的数据。
  if (reset_order_slot_version) {
    reset_order_slot_cache();
  }
}

void product_distribution::setup_slot_cycle(order_slot_cycle& cycle_data, const order_slot_cycle* previous_cycle) {
  if (cycle_data.price_ranges_frozen) {
    return;
  }
  // 重置价格池和ready关系
  if (slot_set_.price_pool && cycle_data.ready) {
    if (!slot_set_.price_pool->is_cycle_ready(cycle_data.cycle_id)) {
      set_slot_cycle_unready(cycle_data, false);
    }
  }

  price_summary_change change{cycle_data.summary_order_ticket_count};
  std::unordered_set<int32_t> invalid_slot_ids;
  // 移除最新的cycle内无效的order 服务档位
  bool need_check_cycle_ready = false;
  for (auto& slot_data : cycle_data.order_slots) {
    if (slot_set_.configure_order_slot_ids.end() == slot_set_.configure_order_slot_ids.find(slot_data.first)) {
      invalid_slot_ids.insert(slot_data.first);
    }
  }
  for (const auto& slot_id : invalid_slot_ids) {
    remove_slot(cycle_data, slot_id, change);
    need_check_cycle_ready = true;
  }

  // 最新的cycle内新增追加的order服务档位
  bool has_new_slots = false;
  if (slot_set_.runtime_with_main_slot) {
    for (const auto& slot_id : slot_set_.configure_order_slot_ids) {
      if (!cycle_data.order_slots[slot_id]) {
        add_slot(cycle_data, slot_id, previous_cycle, change);

        if (cycle_data.ready) {
          set_slot_cycle_unready(cycle_data, false);
        }
        has_new_slots = true;
      }
    }
    if (nullptr != previous_cycle && cycle_data.summary_version <= previous_cycle->summary_version) {
      cycle_data.summary_version = next_summary_version(previous_cycle->summary_version);
    } else if (has_new_slots || need_check_cycle_ready || cycle_data.summary_version == 0) {
      cycle_data.summary_version = next_summary_version(cycle_data.summary_version);
    }
  }

  internal_update_summary_percentage(cycle_data, change);

  // 检查最新的cycle数据是否ready
  if (need_check_cycle_ready && !has_new_slots) {
    check_slot_cycle_ready(cycle_data);
  }

  // 有新增的slot要重置定时器，确保新slot立刻拉起pull流程
  if (has_new_slots || need_update_index_) {
    update_timer();
  }
}

void product_distribution::remove_slot(order_slot_cycle& cycle_data, int32_t slot_id, price_summary_change& change) {
  auto iter = cycle_data.order_slots.find(slot_id);
  if (iter == cycle_data.order_slots.end()) {
    return;
  }
  if (!iter->second) {
    cycle_data.order_slots.erase(iter);
    return;
  }

  // 从 summary 中移除档位统计
  bool has_update = false;
  if (has_price_stat() && iter->second->price_stat) {
    for (const auto& price : *iter->second->price_stat) {
      internal_update_summary(cycle_data, &price.second, nullptr, slot_id, change);
      has_update = true;
    }
  }

  // 从 summary 中移除成交统计
  if (has_deal_stat()) {
    if (internal_update_summary_deal_stat(cycle_data, iter->second->deal_stat.get(), nullptr)) {
      has_update = true;
    }
  }

  // 单个价格信息（最低价等）
  if (has_single_price_stat()) {
    if (internal_update_summary_single_price_stat(cycle_data, iter->second->single_price_stat.get(), nullptr,
                                                  iter->second->order_slot_id)) {
      has_update = true;
    }
  }

  cycle_data.heartbeat_order_slots.erase(iter->second);
  cycle_data.order_slots.erase(iter);

  if (has_update) {
    need_update_index_ = true;
    increase_summary_version(cycle_data);
  }
}

atfw::util::memory::strong_rc_ptr<product_distribution::order_slot_data_type> product_distribution::add_slot(
    order_slot_cycle& cycle_data, int32_t slot_id, const order_slot_cycle* previous_cycle,
    price_summary_change& change) {
  auto& ret = cycle_data.order_slots[slot_id];
  if (ret) {
    return ret;
  }

  ret = atfw::util::memory::make_strong_rc<order_slot_data_type>(slot_id);
  if (!ret) {
    return ret;
  }

  // 新slot要考虑冷静窗口
  ret->next_io_timepoint = atfw::util::time::time_utility::now();
  if (ret->next_io_timepoint < global_index_manager::me()->get_order_distribution_stable_timepoint()) {
    ret->next_io_timepoint = global_index_manager::me()->get_order_distribution_stable_timepoint();
  }
  ret->version = 0;

  // 如果是cycle切换则要复制档位统计
  do {
    if (previous_cycle == nullptr || previous_cycle->price_ranges_frozen || previous_cycle->pending_history_rules) {
      break;
    }

    auto iter = previous_cycle->order_slots.find(slot_id);
    if (iter == previous_cycle->order_slots.end()) {
      break;
    }
    if (!iter->second) {
      break;
    }
    if (!iter->second->price_stat || !has_price_stat()) {
      break;
    }
    ret->price_stat = std::make_unique<price_buckets_type>(*iter->second->price_stat);
    for (const auto& price_stat : *ret->price_stat) {
      internal_add_to_summary(cycle_data, price_stat.second, change);
    }
  } while (false);

  // 更新版本号
  increase_summary_version(cycle_data);
  return ret;
}

void product_distribution::internal_add_to_summary(order_slot_cycle& cycle_data, const price_range& source_onsale,
                                                   price_summary_change& change) {
  const auto low = source_onsale.lowest_price();
  auto& summary = cycle_data.summary_price_stat_by_price[low];
  const auto count = summary.order_ticket_count();
  summary.set_lowest_price(low);
  merge_price_range(summary, source_onsale);
  change.record(low, summary.order_ticket_count() - count);
  cycle_data.summary_price_percentage[low].set_min_price(low);
}

void product_distribution::internal_remove_from_summary(order_slot_cycle& cycle_data, price_buckets_type::iterator iter,
                                                        const price_range& source_onsale, int32_t order_slot_id,
                                                        price_summary_change& change) {
  const auto low = iter->first;
  auto& summary = iter->second;
  const auto count = summary.order_ticket_count();
  if (count == std::numeric_limits<int64_t>::max() || summary.item_count() == std::numeric_limits<int64_t>::max()) {
    // 饱和计数不能直接做减法，只回查其他 Slot 的同一档。
    summary.set_order_ticket_count(0);
    summary.set_item_count(0);
    for (const auto& slot : cycle_data.order_slots) {
      if (slot.first == order_slot_id || !slot.second || !slot.second->price_stat) {
        continue;
      }
      const auto& prices = *slot.second->price_stat;
      auto price = prices.find(low);
      if (price != prices.end()) {
        merge_price_range(summary, price->second);
      }
    }
  } else {
    summary.set_order_ticket_count(count - source_onsale.order_ticket_count());
    summary.set_item_count(summary.item_count() - source_onsale.item_count());
  }
  change.record(low, summary.order_ticket_count() - count);
  if (summary.order_ticket_count() <= 0 || summary.item_count() <= 0) {
    cycle_data.summary_price_stat_by_price.erase(iter);
    cycle_data.summary_price_percentage.erase(low);
  }
}

void product_distribution::internal_update_summary(order_slot_cycle& cycle_data, const price_range* from,
                                                   const price_range* to, int32_t order_slot_id,
                                                   price_summary_change& change) {
  if (from != nullptr) {
    auto iter = cycle_data.summary_price_stat_by_price.find(from->lowest_price());
    if (iter != cycle_data.summary_price_stat_by_price.end()) {
      auto& summary = iter->second;
      if (to != nullptr && summary.order_ticket_count() < std::numeric_limits<int64_t>::max() &&
          summary.item_count() < std::numeric_limits<int64_t>::max()) {
        const auto count =
            add_price_count(summary.order_ticket_count() - from->order_ticket_count(), to->order_ticket_count());
        change.record(iter->first, count - summary.order_ticket_count());
        summary.set_order_ticket_count(count);
        summary.set_item_count(add_price_count(summary.item_count() - from->item_count(), to->item_count()));
        return;
      }
      internal_remove_from_summary(cycle_data, iter, *from, order_slot_id, change);
    }
  }
  if (to != nullptr) {
    internal_add_to_summary(cycle_data, *to, change);
  }
}

void product_distribution::internal_update_summary_percentage(order_slot_cycle& cycle_data,
                                                              const price_summary_change& change) {
  if (change.first_price == 0) {
    return;
  }

  auto& distribution = cycle_data.summary_price_percentage;
  const auto& prices = cycle_data.summary_price_stat_by_price;
  auto& total_count = cycle_data.summary_order_ticket_count;
  constexpr uint64_t limit = std::numeric_limits<int64_t>::max();
  const bool partial = total_count == change.total_count && total_count <= limit;
  total_count = change.total_count;

  // 只有总数超出 uint64_t 时才重新累计，撤单后可以恢复到正常范围。
  double large_total = 0;
  if (total_count == kMaxCount) {
    total_count = 0;
    for (const auto& price : prices) {
      const auto count = static_cast<uint64_t>(price.second.order_ticket_count());
      total_count += std::min(count, kMaxCount - total_count);
      large_total += static_cast<double>(count);
    }
  }
  // 如果总数没变化，可以只修改后面有变化的价格档位里的数据
  auto iter = partial ? prices.lower_bound(change.first_price) : prices.begin();
  auto entry = partial ? distribution.lower_bound(change.first_price) : distribution.begin();
  uint64_t current_count = entry == distribution.begin() ? 0 : std::prev(entry)->second.accmulate_count();
  double large_count = 0;
  for (; iter != prices.end() && (!partial || iter->first <= change.last_price); ++iter, ++entry) {
    const auto count = static_cast<uint64_t>(iter->second.order_ticket_count());
    current_count += std::min(count, kMaxCount - current_count);
    auto& price_distribution = entry->second;
    price_distribution.set_accmulate_count(static_cast<int64_t>(std::min(current_count, limit)));
    if (total_count == kMaxCount) {
      large_count += static_cast<double>(count);
      price_distribution.set_percentage(static_cast<int64_t>(large_count * kPercentBase / large_total));
    } else {
      price_distribution.set_percentage(calculate_permille(current_count, total_count));
    }
  }
}

bool product_distribution::internal_update_summary_deal_stat(
    order_slot_cycle& cycle_data, const atfw::trade::trade_product_deal_statistics_data* from,
    const atfw::trade::trade_product_deal_statistics_data* to) {
  if (from == to || (from != nullptr && to != nullptr && from->deal_count() == to->deal_count() &&
                     from->max_premium_price_rate() == to->max_premium_price_rate())) {
    return false;
  }

  // 饱和后无法从汇总值扣回旧分片，和最大溢价下降一样需要重新汇总。
  if (nullptr != from) {
    if (cycle_data.summary_deal_stat.deal_count() == std::numeric_limits<int64_t>::max() ||
        (from->max_premium_price_rate() >= cycle_data.summary_deal_stat.max_premium_price_rate() &&
         (nullptr == to || to->max_premium_price_rate() < from->max_premium_price_rate()))) {
      return internal_rebuild_summary_deal_stat(cycle_data, from, to);
    }
  }

  int32_t previous_max_premium_price_rate = cycle_data.summary_deal_stat.max_premium_price_rate();
  int64_t previous_deal_count = cycle_data.summary_deal_stat.deal_count();

  if (nullptr != from) {
    cycle_data.summary_deal_stat.set_deal_count(
        std::max<int64_t>(0, previous_deal_count - std::max<int64_t>(0, from->deal_count())));
  }
  if (nullptr != to) {
    if (to->max_premium_price_rate() > cycle_data.summary_deal_stat.max_premium_price_rate()) {
      cycle_data.summary_deal_stat.set_max_premium_price_rate(to->max_premium_price_rate());
    }
    cycle_data.summary_deal_stat.set_deal_count(
        add_price_count(cycle_data.summary_deal_stat.deal_count(), std::max<int64_t>(0, to->deal_count())));
  }

  if (previous_max_premium_price_rate != cycle_data.summary_deal_stat.max_premium_price_rate() ||
      previous_deal_count != cycle_data.summary_deal_stat.deal_count()) {
    need_update_index_ = true;
  }

  return true;
}

bool product_distribution::internal_rebuild_summary_deal_stat(order_slot_cycle& cycle_data,
                                                              const order_slot_stats_type* previous_slot_stat,
                                                              const order_slot_stats_type* next_slot_stat) {
  int32_t previous_max_premium_price_rate = cycle_data.summary_deal_stat.max_premium_price_rate();
  int64_t previous_deal_count = cycle_data.summary_deal_stat.deal_count();

  cycle_data.summary_deal_stat.set_max_premium_price_rate(0);
  cycle_data.summary_deal_stat.set_deal_count(0);

  // 重算交易量和索引
  for (const auto& slot_data : cycle_data.order_slots) {
    if (!slot_data.second) {
      continue;
    }

    const auto* deal_stat = slot_data.second->deal_stat.get();
    if (deal_stat == previous_slot_stat) {
      deal_stat = next_slot_stat;
    }
    if (nullptr == deal_stat) {
      continue;
    }

    if (deal_stat->max_premium_price_rate() > cycle_data.summary_deal_stat.max_premium_price_rate()) {
      cycle_data.summary_deal_stat.set_max_premium_price_rate(deal_stat->max_premium_price_rate());
    }
    cycle_data.summary_deal_stat.set_deal_count(
        add_price_count(cycle_data.summary_deal_stat.deal_count(), std::max<int64_t>(0, deal_stat->deal_count())));
  }

  if (previous_max_premium_price_rate != cycle_data.summary_deal_stat.max_premium_price_rate() ||
      previous_deal_count != cycle_data.summary_deal_stat.deal_count()) {
    need_update_index_ = true;
  }

  return true;
}

bool product_distribution::match_rarity(int32_t rarity) { return label_.rarity() > 0 && label_.rarity() == rarity; }

bool product_distribution::reset_current_index_single_price(
    const atfw::trade_api::trade_order_ticket_recommend_single_price_value& min_price) {
  FWLOGDEBUG("cur product min price change {} {} {}.{} -> {}.{}", get_product_key().trade_market_id(),
             get_product_key().trade_product_id(), current_index_single_price_.min_price.min_price,
             current_index_single_price_.min_price.has_order ? 1 : 0, min_price.min_price, min_price.has_order ? 1 : 0)
  current_index_single_price_.rarity = label_.rarity();
  current_index_single_price_.min_price = min_price;
  return true;
}

void product_distribution::increase_summary_version(order_slot_cycle& cycle_data) {
  if (cycle_data.summary_version == 0) {
    cycle_data.summary_version = std::chrono::duration_cast<std::chrono::microseconds>(
                                     atfw::util::time::time_utility::sys_now().time_since_epoch())
                                     .count();
  } else {
    cycle_data.summary_version = next_summary_version(cycle_data.summary_version);
  }

  if (slot_set_.runtime_with_main_slot) {
    if (cycle_data.ready || atfw::util::time::time_utility::now() >= slot_set_.unready_replicate_protect_timepoint) {
      global_index_manager::me()->schedule_product_distribution_sync(weak_from_this(), false);
    }
  }
}

void product_distribution::on_price_pool_changed() {
  if (!slot_set_.price_pool || slot_set_.cycle.empty()) {
    return;
  }

  if (slot_set_.runtime_with_main_slot) {
    for (auto& cycle : slot_set_.cycle) {
      check_slot_cycle_ready(cycle);
    }
  }
  need_update_index_ = true;
  if (slot_set_.runtime_with_main_slot || slot_set_.runtime_with_replicate_slot) {
    update_timer(true);
  }
}

void product_distribution::on_histogram_changed(const atfw::util::memory::strong_rc_ptr<product_histogram>& hist) {
  // 刷新数据则可能要触发索引刷新
  if (hist == nullptr) {
    return;
  }

  const auto* current = get_summary_deal_stat(cycle_mode::kCurrent);
  if (current == nullptr) {
    return;
  }
  const auto* hist_data = hist->get_standard_price_info();
  const int64_t count = hist_data != nullptr ? static_cast<int64_t>(hist_data->total_standard_price().total_count())
                                             : current->deal_count();
  if (stored_index_hot_sale_.deal_count != count) {
    need_update_index_ = true;
    update_timer(true);
  }
}

std::pair<product_distribution::order_slot_cycle*, bool> product_distribution::mutable_cycle_data(
    int64_t cycle_id, const google::protobuf::Timestamp& end_time, int32_t order_slot_id) {
  auto& cycles = slot_set_.cycle;
  if (cycle_id <= 0 || (cycles.size() >= kSlotCycleKeepCount && cycle_id < cycles.front().cycle_id)) {
    return {nullptr, false};
  }

  // 倒序查找，命中最新周期和追加新周期都只需比较尾部元素。
  auto iter = cycles.rbegin();
  while (iter != cycles.rend() && iter->cycle_id > cycle_id) {
    ++iter;
  }
  if (iter != cycles.rend() && iter->cycle_id == cycle_id) {
    return {&*iter, false};
  }

  // 已有周期按其自己的槽位集合校验，只有新周期使用当前配置。
  if (slot_set_.runtime_with_main_slot && slot_set_.configure_order_slot_ids.count(order_slot_id) == 0) {
    return {nullptr, false};
  }

  auto* previous_cycle = iter == cycles.rend() ? nullptr : &*iter;
  const bool append = iter == cycles.rbegin();
  // 副本只比较同一周期的汇总版本，新周期可来自不同主节点。
  const auto version =
      slot_set_.runtime_with_main_slot && previous_cycle != nullptr ? previous_cycle->summary_version : 0;
  auto& target_cycle = *cycles.emplace(iter.base(), cycle_id, version);
  if (has_price_stat() && end_time.seconds() > 0) {
    target_cycle.pending_history_rules = global_index_manager::me()->get_previous_price_rules(
        product_key_.trade_market_id(), protobuf_to_system_clock(end_time));
  }
  if (previous_cycle != nullptr) {
    FWLOGINFO("{} create new cycle id {} from old cycle id {}", *this, cycle_id, previous_cycle->cycle_id);
  } else {
    FWLOGINFO("{} create new cycle id {}", *this, cycle_id);
  }
  setup_slot_cycle(target_cycle, target_cycle.pending_history_rules ? nullptr : previous_cycle);
  if (append && previous_cycle != nullptr) {
    // 新周期先继承在售档位，再冻结已就绪的上一周期。
    if (previous_cycle->ready && has_price_stat()) {
      previous_cycle->price_ranges_frozen = true;
    }
    previous_cycle->heartbeat_order_slots.clear();
  }
  if (cycles.size() > kSlotCycleKeepCount) {
    cycles.pop_front();
  }
  return {&target_cycle, true};
}

void product_distribution::normalize_custom_index() {
  atfw::trade_api::normalize(custom_index_);
  auto& current_custom_indexes = current_index_custom_index_.custom_index;
  current_custom_indexes.clear();
  for (const auto& custom_index : custom_index_) {
    for (const auto index_value : custom_index.second) {
      current_custom_indexes.push_back({custom_index.first, index_value});
    }
  }
  std::sort(current_custom_indexes.begin(), current_custom_indexes.end(),
            [](const product_index_custom_index_pair& left, const product_index_custom_index_pair& right) {
              if (left.index_type != right.index_type) {
                return left.index_type < right.index_type;
              }
              return left.index_value < right.index_value;
            });
}

void product_distribution::update_index() {
  need_update_index_ = false;

  bool has_order = false;
  int64_t recommend_score = 0;
  int64_t search_order = std::numeric_limits<int64_t>::max();
  int64_t lowest_price = 0;
  const int32_t rarity = label_.rarity();

  current_index_hot_sale_.deal_count = 0;
  do {
    const order_slot_cycle* cycle_data = get_cycle_data(cycle_mode::kCurrent);
    if (cycle_data == nullptr) {
      break;
    }

    lowest_price = get_lowest_price(cycle_data);
    has_order = lowest_price > 0;

    const auto* standard_price_info =
        slot_set_.price_pool ? slot_set_.price_pool->get_standard_price_info(cycle_data->cycle_id) : nullptr;
    const int64_t standard_price = standard_price_info != nullptr ? standard_price_info->standard_price() : 0;
    if (standard_price > 0) {
      // TODO(any): 临时的推荐分计算逻辑，使用性价比。基于标准价格的百分比。
      recommend_score = calculate_permille(lowest_price, standard_price);
    }

    // 历史周期的交易总量, fallback当前交易量
    current_index_hot_sale_.deal_count = cycle_data->summary_deal_stat.deal_count();
    product_histogram::ptr_type ph_ptr = global_index_manager::me()->get_product_histogram(get_product_key());
    const product_histogram::data_type* histogram_data = nullptr;
    if (ph_ptr) {
      histogram_data = ph_ptr->get_standard_price_info();
    }
    if (nullptr != histogram_data) {
      current_index_hot_sale_.deal_count = static_cast<int64_t>(histogram_data->total_standard_price().total_count());
    }

    // 稀有度和最低价
    auto min_price = cycle_data->summary_single_price_stat.min_price();
    if (min_price > 0) {
      reset_current_index_single_price(
          atfw::trade_api::trade_order_ticket_recommend_single_price_value(min_price, true));
    } else if (standard_price > 0) {
      reset_current_index_single_price(
          atfw::trade_api::trade_order_ticket_recommend_single_price_value(standard_price, false));
    } else {
      reset_current_index_single_price(atfw::trade_api::trade_order_ticket_recommend_single_price_value::max());
    }
  } while (false);

  auto search_order_cfg =
      excel::get_ExcelTradeSearchOrder_by_item_type(label_.major_index_type(), label_.minor_index_type());
  if (search_order_cfg) {
    search_order = search_order_cfg->search_order();
  }

  // 更新推荐索引
  current_index_hot_sale_.has_order = has_order;
  current_index_hot_sale_.lowest_price = lowest_price;
  current_index_hot_sale_.product_id = get_product_key().trade_product_id();

  current_index_custom_index_.index.has_order = has_order;
  current_index_custom_index_.index.search_order = search_order;
  current_index_custom_index_.index.rarity = rarity;
  current_index_custom_index_.index.recommend_score = recommend_score;
  current_index_custom_index_.index.lowest_price = lowest_price;
  current_index_custom_index_.index.product_id = get_product_key().trade_product_id();

  // 更新搜索索引
  current_index_search_.has_order = has_order;
  current_index_search_.search_order = search_order;
  current_index_search_.rarity = rarity;
  current_index_search_.lowest_price = lowest_price;
  current_index_search_.recommend_score = recommend_score;
  current_index_search_.product_id = get_product_key().trade_product_id();

  // single_price（最低价信息等）

#if TRADE_INDEX_DEBUG_VERBOSE
  {
    std::stringstream ss;
    for (const auto& custom_index : current_index_custom_index_.custom_index) {
      ss << custom_index.index_type << ":" << custom_index.index_value << ",";
    }
    FWLOGDEBUG(
        "{} update current index:\n\thas_order: {}\n\tsearch_order: {}\n\trarity: {}\n\tlowest_price: "
        "{}\n\trecommend_score: {}\n\tcustom_index: [{}]\n\tlabel: {}",
        *this, has_order, search_order, rarity, lowest_price, recommend_score, ss.str(),
        protobuf_mini_dumper_get_readable(label_));
  }
#endif

  bool update_hot_sale = current_index_hot_sale_ != stored_index_hot_sale_;
  bool update_custom_index = current_index_custom_index_ != stored_index_custom_index_;
  bool update_search = current_index_search_ != stored_index_search_;

  if (update_hot_sale || update_custom_index || update_search) {
    if (!global_index_manager::me()->update_index(weak_from_this())) {
      FWLOGWARNING("{} update indexes failed, we will retry it later", *this);
      next_retry_update_index_timepoint_ = atfw::util::time::time_utility::now();

      // 建索引重试窗口
      next_retry_update_index_timepoint_ +=
          std::chrono::seconds{tradesvr_index_get_service_cfg().product_distribution_update_index_retry_interval()};
      need_update_index_ = true;
      return;
    }
  } else {
    FWLOGDEBUG("{} all indexes not changed, do not update indexes", *this);
  }

  if (update_hot_sale) {
    stored_index_hot_sale_ = current_index_hot_sale_;
  }
  if (update_custom_index) {
    stored_index_custom_index_ = current_index_custom_index_;
  }
  if (update_search) {
    stored_index_search_ = current_index_search_;
  }
}
