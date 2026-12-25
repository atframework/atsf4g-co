// Copyright 2026 atframework

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/common/com.struct.item_type.common.pb.h>
#include <protocol/config/com.struct.item.config.pb.h>
#include <protocol/config/com.struct.trade.config.pb.h>
#include <protocol/config/pb_header_v3.pb.h>
#include <protocol/config/trade_index.config.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <config/excel/config_manager.h>
#include <gsl/select-gsl.h>
#include <time/time_utility.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "atframework/testing/mock_db.h"
#include "atframework/testing/mock_discovery.h"
#include "atframework/testing/mock_resource.h"
#include "atframework/testing/raw_transport.h"
#include "atframework/testing/runtime.h"
#include "atframework/testing/ss_action.h"
#include "config/logic_config.h"
#include "data/product_price_pool.h"
#include "frame/test_macros.h"
#include "logic/action/task_action_batch_fetch_product_distribution.h"
#include "logic/action/task_action_condition_index.h"
#include "logic/action/task_action_fetch_product_histogram_distribution.h"
#include "logic/action/task_action_fetch_product_price_permille.h"
#include "logic/action/task_action_heartbeat_product_distribution.h"
#include "logic/action/task_action_load_product_distribution.h"
#include "logic/action/task_action_product_histogram_replicated_pull_main.h"
#include "logic/action/task_action_query_standard_price.h"
#include "logic/action/task_action_sync_product_distribution_order_slot.h"
#include "logic/action/task_action_sync_product_distribution_replicate.h"
#include "logic/global_index_manager.h"
#include "logic/logic_server_setup.h"
#include "rpc/db/local_db_interface.atfw.gen.h"
#include "rpc/rpc_context.h"
#include "rpc/rpc_utils.h"
#include "rpc/trade_index/tradeindexservice.atfw.gen.h"
#include "rpc/trade_order/tradeorderservice.atfw.gen.h"
#include "trade/sharding.h"
#include "trade/trade_algorithm.h"

class trade_index_action_test_access {
 public:
  static product_distribution::ptr_type install(
      global_index_manager& manager, const atfw::trade::DTradeMarketProductKey& key, bool primary,
      atfw::trade::DTradeOrderTicketMeta::TypeCase type = atfw::trade::DTradeOrderTicketMeta::kSalesOrder) {
    auto& groups = manager.global_index_[key.area_code()];
    if (!groups) {
      groups = std::make_unique<global_index_manager::group_map_type>();
    }
    const auto group_id = atfw::trade_api::get_index_slot_group_id(key);
    auto& group = (*groups)[group_id];
    group = std::make_unique<global_index_manager::group_data_type>();
    group->area_code = key.area_code();
    group->group_id = group_id;
    group->initialized = true;
    group->slot_distribution_ready = true;
    auto& market = group->market_data[key.trade_market_id()];
    market = std::make_unique<global_index_manager::group_market_data_type>();
    auto product = add_product(manager, key, type);
    if (primary) {
      group->current_main_slot_ids.insert(atfw::trade_api::get_index_main_slot(key));
    } else {
      group->current_replicate_slot_ids.insert(
          atfw::trade_api::get_index_slot_id_range_of_group(group_id, atfw::trade_api::EnIndexSlotType::kReplicate)
              .first);
    }
    product->on_index_slot_move_inout(group->current_main_slot_ids, !primary);

    atfw::trade::DTradeStandardPriceKey pool_key;
    pool_key.set_area_code(key.area_code());
    pool_key.set_price_pool_id(key.trade_market_id());
    pool_key.set_trade_product_id(key.trade_product_id());
    product_price_pool_access::bind(*product, manager.mutable_price_pool(pool_key, group_id));
    return product;
  }

  static product_distribution::ptr_type add_product(
      global_index_manager& manager, const atfw::trade::DTradeMarketProductKey& key,
      atfw::trade::DTradeOrderTicketMeta::TypeCase type = atfw::trade::DTradeOrderTicketMeta::kSalesOrder) {
    auto& product = manager.get_market_data(key)->product_data[type][key];
    product = atfw::util::memory::make_strong_rc<product_distribution>(type, key);
    product->reload();
    return product;
  }

  static void update(product_distribution& product, int32_t rarity, int64_t price,
                     const std::unordered_map<int32_t, std::vector<int64_t>>& keys) {
    product.label_.set_rarity(rarity);
    product.custom_index_ = keys;
    product.normalize_custom_index();
    product.slot_set_.cycle.clear();
    if (price > 0) {
      product.slot_set_.cycle.emplace_back(1, 1);
      auto& cycle = product.slot_set_.cycle.back();
      cycle.ready = true;
      auto& range = cycle.summary_price_stat_by_price[price];
      range.set_lowest_price(price);
      range.set_highest_price(price);
      range.set_order_ticket_count(1);
      range.set_item_count(1);
    }
    product.update_index();
  }

  static void remove(global_index_manager& manager, product_distribution& product, int32_t group_id) {
    const auto& key = product.get_product_key();
    auto& group = *manager.global_index_.at(key.area_code())->at(group_id);
    manager.remove_product_from_group(group, *group.market_data.at(key.trade_market_id()), product.get_order_type(),
                                      key);
  }

  static auto& indexes(global_index_manager& manager, const atfw::trade::DTradeMarketProductKey& key) {
    return manager.get_market_data(key)->query_index[atfw::trade::DTradeOrderTicketMeta::kSalesOrder];
  }

  static void reload(global_index_manager& manager, bool reload_configure) {
    manager.update_index_slot_distribution(reload_configure);
  }

  static product_histogram::ptr_type histogram(global_index_manager& manager,
                                               const atfw::trade::DTradeMarketProductKey& key) {
    bool is_main = false;
    return manager.mutable_product_histogram(key, is_main);
  }

  static void set_last_valid_time(product_distribution& product, std::chrono::system_clock::time_point time) {
    product.last_leak_check_valid_timepoint_ = time;
  }

  static void check_distribution_windows() {
    // 使用独立实例，避免停服时间和延迟任务影响后续用例。
    global_index_manager manager;
    CASE_EXPECT_EQ(0, manager.init());
    CASE_EXPECT_FALSE(manager.is_hpa_ready());
    CASE_EXPECT_TRUE(manager.is_hpa_stateful());
    manager.hpa_need_ready_timepoint_ -= 90;
    CASE_EXPECT_FALSE(manager.is_hpa_ready());
    manager.hpa_need_ready_timepoint_ -= 120;
    CASE_EXPECT_TRUE(manager.is_hpa_ready());

    // 配置刷新和节点变化无论谁先到，都应等到最后一次变化的冷静窗口结束。
    auto& reload = manager.schedule_reload_action_;
    auto& distribution = manager.schedule_index_distribution_action_;
    manager.reload();
    reload.second = {};
    manager.schedule_index_distribution_change();
    CASE_EXPECT_TRUE(reload.first && distribution.first);
    CASE_EXPECT_TRUE(reload.second == distribution.second);
    CASE_EXPECT_TRUE(reload.second > atfw::util::time::time_utility::sys_now());
    distribution.second = {};
    manager.reload();
    CASE_EXPECT_TRUE(reload.second == distribution.second);
    CASE_EXPECT_TRUE(distribution.second > atfw::util::time::time_utility::sys_now());

    manager.stop();
    CASE_EXPECT_TRUE(manager.is_hpa_stateful());
    manager.hpa_stop_timepoint_ -= 180;
    manager.stop();
    CASE_EXPECT_FALSE(manager.is_hpa_stateful());
  }

  static void check_leaks(global_index_manager& manager) { manager.leak_checking_global_index(); }

  static void cleanup(global_index_manager& manager) { manager.cleanup_by_configure(); }

  static void cancel_cleanup(global_index_manager& manager) {
    auto timer = manager.global_index_cleanup_timer_handle_.lock();
    if (timer) {
      trade_index_timer_type::remove_timer(*timer);
      manager.global_index_cleanup_timer_handle_.reset();
    }
  }

  static void sync(global_index_manager& manager, product_distribution& product) {
    rpc::context ctx{rpc::context::create_without_task()};
    manager.schedule_product_distribution_sync(product.weak_from_this(), false);
    manager.do_product_distribution_sync(ctx);
  }

  static int64_t order_version(const product_distribution& product) {
    return product.slot_set_.current_order_distribution_version;
  }

  static bool needs_update(const product_distribution& product) { return product.need_update_index_; }

  static bool flush_index(product_distribution& product) {
    if (!needs_update(product)) {
      return false;
    }
    product.update_index();
    return true;
  }

  static void clear(global_index_manager& manager, int32_t area) {
    cancel_cleanup(manager);
    manager.market_onsale_price_rules_.clear();
    manager.market_price_rule_changes_.clear();
    manager.pending_sync_product_distribution_.clear();
    manager.pending_hearbeat_product_distribution_.clear();
    manager.global_index_.erase(area);
  }
};

namespace {
namespace actions = handle::trade_index;
namespace packer = rpc::trade_index::packer;

constexpr uint64_t kSender = 0x11000901;
constexpr int32_t kArea = 1;
constexpr int32_t kMarket = 2;
constexpr int32_t kProduct = 301;
constexpr int32_t kMaxTtl = 3;
constexpr int64_t kStandardPrice = 260;
constexpr auto kCycleDuration = std::chrono::hours{1};
constexpr auto kOrderType = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
constexpr auto kCurrent = product_distribution::cycle_mode::kCurrent;

static void load_index_config(atfw::atapp::app&, logic_config&, logic_config::server_instance_config_ptr& config) {
  auto settings = atfw::util::memory::make_strong_rc<atfw::trade::config::tradesvr_index_cfg>();
  settings->set_fetch_index_max_ttl(kMaxTtl);
  settings->mutable_index_cleanup_delay_window()->set_seconds(60);
  settings->mutable_slot_cycle_eliminate_interval()->set_seconds(60);
  settings->set_product_histogram_db_delete_batch_max_count(6);
  settings->set_product_histogram_db_saved_histogram_max_count(5);
  settings->mutable_product_histogram_process_remove_interval()->set_seconds(10);
  config = atfw::util::memory::static_pointer_cast<google::protobuf::Message>(settings);
}

static bool start_runtime(atfw::testing::runtime& test, bool enable_db = false) {
  atfw::testing::runtime_options options;
  options.features = {atfw::testing::feature::ss};
  if (enable_db) {
    options.features.push_back(atfw::testing::feature::db);
  }
  if (test.start(options) != 0) {
    return false;
  }
  logic_config::me()->set_server_instance_config_loader(load_index_config);
  atfw::testing::mock_node sender;
  sender.set_id(kSender).set_name("trade-index-action-sender").set_type_id(options.type_id);
  return test.discovery().add_node(sender) && logic_config::me()->reload(*test.get_app()) == 0;
}

template <class Action>
static bool invoke(atfw::testing::runtime& test, gsl::string_view method,
                   const typename Action::rpc_request_type& request, uint64_t sequence) {
  atfw::testing::ss_action_invoke_options options{method};
  options.source.node_id = kSender;
  options.source.node_name = "trade-index-action-sender";
  options.source.source_task_id = sequence;
  options.source.sequence = sequence;
  auto task = test.run_task("trade_index_action", std::chrono::seconds{2},
                            [options, request](rpc::context& context) -> rpc::result_code_type {
                              return atfw::testing::invoke_ss_action<Action>(context, request, options);
                            });
  if (task.empty()) {
    return false;
  }
  const auto result = test.wait(task, std::chrono::seconds{4});
  return result.task_exited && result.result_code == 0;
}

template <class Message, class Match>
static size_t read_messages(atfw::testing::runtime& test, Message& output, Match match, uint64_t target = kSender) {
  size_t count = 0;
  for (size_t index = 0; index < test.transport().outbound_count(); ++index) {
    const auto* sent = test.transport().outbound_at(index);
    if (sent == nullptr || sent->target_node_id != target) {
      continue;
    }
    atfw::SSMsg envelope;
    if (envelope.ParseFromArray(sent->payload.data(), static_cast<int>(sent->payload.size())) &&
        match(envelope.head()) && output.ParseFromString(envelope.body_bin())) {
      ++count;
    }
  }
  return count;
}

template <class Action>
static typename Action::rpc_response_type request(atfw::testing::runtime& test, gsl::string_view method,
                                                  const typename Action::rpc_request_type& body, uint64_t sequence) {
  CASE_EXPECT_TRUE(invoke<Action>(test, method, body, sequence));
  typename Action::rpc_response_type response;
  CASE_EXPECT_EQ(1U, read_messages(test, response, [sequence](const atfw::SSMsgHead& head) {
                   return head.has_rpc_response() && head.sequence() == sequence && head.error_code() == 0;
                 }));
  return response;
}

static atfw::trade::DTradeMarketProductKey make_product_key() {
  atfw::trade::DTradeMarketProductKey key;
  key.set_area_code(kArea);
  key.set_trade_market_id(kMarket);
  key.set_trade_product_id(kProduct);
  return key;
}

using index_access = trade_index_action_test_access;
using reload_mode = product_distribution::reload_mode;

template <atfw::trade::DTradeOrderTicketMeta::TypeCase Type = kOrderType, class Run>
static void with_primary_product(Run run) {
  atfw::testing::runtime test;
  const bool started = start_runtime(test);
  CASE_EXPECT_TRUE(started);
  auto& manager = *global_index_manager::me();
  auto cleanup = gsl::finally([&] {
    index_access::clear(manager, kArea);
    logic_config::me()->set_server_instance_config_loader(nullptr);
    if (test.is_running()) {
      CASE_EXPECT_EQ(0, test.stop());
    }
  });
  if (!started) {
    return;
  }
  CASE_EXPECT_EQ(0, manager.init());
  auto& config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
  const auto previous = config.index_group_count();
  config.set_index_group_count(1);
  auto restore = gsl::finally([&] { config.set_index_group_count(previous); });
  auto product = index_access::install(manager, make_product_key(), true, Type);
  run(test, manager, *product);
}

static void add_local_index_node(atfw::testing::runtime& test) {
  atfw::testing::mock_node local;
  local.set_id(logic_config::me()->get_local_server_id())
      .set_name(logic_config::me()->get_local_server_name())
      .set_type_id(PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrIndexFieldNumber)
      .set_type_name("tradesvr-index")
      .add_label("hpa_scaling_ready", "1");
  CASE_EXPECT_TRUE(test.discovery().add_node(local) != nullptr);
  // 公共模块刷新服务发现时也会重读逻辑配置，保持测试开始时的分组数和订单槽数。
  const auto previous = logic_config::me()->get_logic_cfg().trade();
  CASE_EXPECT_EQ(0, logic_server_last_common_module()->reload());
  auto& config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
  config = previous;
  config.clear_available_area_code();
  config.add_available_area_code(kArea);
  const auto node = atfw::trade_api::get_server_node_of_index_slot(
      kArea, atfw::trade_api::get_index_main_slot(make_product_key()), logic_hpa_discovery_select_mode::kReady);
  CASE_EXPECT_TRUE(node && node->get_discovery_info().id() == logic_config::me()->get_local_server_id());
}

static void add_condition(atfw::trade::DTradeProductSearchRule& rule, int32_t type,
                          std::initializer_list<int64_t> values) {
  auto& condition = *rule.add_custom_index_type();
  condition.set_type_id(type);
  for (auto value : values) {
    condition.add_type_value(value);
  }
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, reload_updates_only_changed_product_index_inputs) {
  with_primary_product([](atfw::testing::runtime& test, global_index_manager& manager, product_distribution& product) {
    auto& config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
    const auto previous_areas = config.available_area_code();
    auto restore_areas = gsl::finally([&] { *config.mutable_available_area_code() = previous_areas; });
    add_local_index_node(test);
    auto& resource = test.resource();
    resource.bind();
    auto restore = gsl::finally([&] {
      resource.unbind();
      CASE_EXPECT_EQ(0, excel::config_manager::me()->reload());
    });
    auto set_table = [&](const char* file, int32_t version, std::initializer_list<std::string> rows) {
      org::xresloader::pb::xresloader_datablocks table;
      table.mutable_header()->set_hash_code(std::to_string(version));
      for (const auto& row : rows) {
        table.add_data_block(row);
      }
      resource.set_file(file, table.SerializeAsString());
    };
    auto load = [&](const char* version) {
      resource.set_version(version);
      CASE_EXPECT_EQ(0, excel::config_manager::me()->reload());
    };

    PROJECT_NAMESPACE_ID::config::ExcelTradeMarket market;
    market.set_id(kMarket);
    market.set_market_type(PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS);
    market.set_calculate_pool_id(kMarket);
    set_table("trade_market.bytes", 1, {market.SerializeAsString()});
    PROJECT_NAMESPACE_ID::config::ExcelItemType item;
    item.set_type_id(100001);
    item.set_rarity(20);
    auto other_item = item;
    other_item.set_type_id(100002);
    other_item.set_rarity(60);
    set_table("item_type.bytes", 1, {item.SerializeAsString(), other_item.SerializeAsString()});
    PROJECT_NAMESPACE_ID::config::ExcelTradeCommodity commodity;
    commodity.set_market_id(kMarket);
    commodity.set_id(kProduct);
    commodity.set_item_id(item.type_id());
    set_table("trade_commodity.bytes", 1, {commodity.SerializeAsString()});
    PROJECT_NAMESPACE_ID::config::ExcelTradeSearchOrder order;
    order.set_item_major_type(PROJECT_NAMESPACE_ID::EN_ITEM_TYPE_ITEM);
    order.set_item_minor_type(item.minor_type());
    order.set_search_order(12);
    set_table("trade_search_order.bytes", 1, {order.SerializeAsString()});

    index_access::update(product, 0, 0, {});
    load("index-initial");
    index_access::reload(manager, true);
    CASE_EXPECT_TRUE(index_access::flush_index(product));
    CASE_EXPECT_EQ(20, product.get_stored_index_search().rarity);
    CASE_EXPECT_EQ(12, product.get_stored_index_search().search_order);

    // 业务扩展键必须跨无关配置重载和单独的排序变更保留。
    index_access::update(product, 20, 0, {{10, {7}}});
    const auto& buckets = index_access::indexes(manager, product.get_product_key()).custom_index;
    load("index-unrelated");
    index_access::reload(manager, true);
    CASE_EXPECT_FALSE(index_access::flush_index(product));

    order.set_search_order(31);
    set_table("trade_search_order.bytes", 2, {order.SerializeAsString()});
    load("index-search-order");
    index_access::reload(manager, false);
    CASE_EXPECT_FALSE(index_access::flush_index(product));
    index_access::reload(manager, true);
    CASE_EXPECT_TRUE(index_access::flush_index(product));
    CASE_EXPECT_EQ(31, product.get_stored_index_search().search_order);
    const auto bucket = buckets.find({10, 7});
    CASE_EXPECT_TRUE(bucket != buckets.end() && bucket->second.size() == 1);
    if (bucket != buckets.end() && !bucket->second.empty()) {
      CASE_EXPECT_EQ(31, bucket->second.begin()->first.search_order);
    }

    item.set_rarity(40);
    set_table("item_type.bytes", 2, {item.SerializeAsString(), other_item.SerializeAsString()});
    load("index-rarity");
    index_access::reload(manager, true);
    // 待处理的更新不能被紧随其后的无变化重载取消。
    index_access::reload(manager, true);
    CASE_EXPECT_TRUE(index_access::flush_index(product));
    CASE_EXPECT_EQ(40, product.get_stored_index_search().rarity);
    CASE_EXPECT_TRUE(buckets.empty());

    commodity.set_item_id(other_item.type_id());
    set_table("trade_commodity.bytes", 2, {commodity.SerializeAsString()});
    load("index-commodity");
    index_access::reload(manager, true);
    CASE_EXPECT_TRUE(index_access::flush_index(product));
    CASE_EXPECT_EQ(60, product.get_stored_index_search().rarity);
    index_access::reload(manager, true);
    CASE_EXPECT_FALSE(index_access::flush_index(product));

    // 版本未变时，重新纳入管理的商品仍要执行完整初始化。
    const auto& key = product.get_product_key();
    index_access::remove(manager, product, atfw::trade_api::get_index_slot_group_id(key));
    index_access::reload(manager, true);
    auto replacement = manager.get_product_distribution(kOrderType, key);
    CASE_EXPECT_TRUE(replacement && replacement.get() != &product);
    if (replacement) {
      CASE_EXPECT_EQ(60, replacement->get_query_label().rarity());
      CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ITEM_TYPE_ITEM, replacement->get_query_label().major_index_type());
    }
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, custom_search_uses_smallest_required_index_and_preserves_page_order) {
  with_primary_product([](atfw::testing::runtime& test, global_index_manager& manager, product_distribution& first) {
    constexpr int64_t kWideValue = 0x100000001LL;
    auto key = make_product_key();
    auto add = [&](int32_t offset, int32_t rarity, int64_t price, int64_t variant, int64_t category) {
      key.set_trade_product_id(kProduct + offset);
      auto product = index_access::add_product(manager, key);
      index_access::update(*product, rarity, price, {{10, {variant}}, {20, {kWideValue}}, {30, {category}}});
    };
    index_access::update(first, 2, 200, {{10, {1}}, {20, {kWideValue}}, {30, {7}}});
    add(1, 2, 100, 2, 7);
    add(2, 4, 100, 1, 7);
    add(3, 2, 0, 1, 7);
    add(4, 4, 0, 2, 7);
    add(5, 3, 100, 3, 7);
    add(6, 3, 100, 1, 8);

    atfw::trade::SSTradeConditionIndexReq body;
    body.set_slot_id(atfw::trade_api::get_index_main_slot(first.get_product_key()));
    body.set_ttl(kMaxTtl);
    body.mutable_query()->set_area_code(kArea);
    body.mutable_query()->set_trade_market_id(kMarket);
    body.mutable_query()->set_order_type(kOrderType);
    auto& query = *body.mutable_query()->add_custom_search_rule();
    query.set_sequence(42);
    auto& filter = *query.mutable_filter_rule();
    auto& rule = *filter.mutable_product_rule();
    rule.set_min_rarity(2);
    rule.set_max_rarity(4);
    add_condition(rule, 10, {1, 2});
    add_condition(rule, 20, {kWideValue});
    add_condition(rule, 30, {7});

    auto& indexes = index_access::indexes(manager, key);
    const auto* selected = &indexes.custom_index.at({20, kWideValue});
    CASE_EXPECT_TRUE(indexes.select_custom_index(rule, selected));
    CASE_EXPECT_TRUE(selected == &indexes.custom_index.at({30, 7}));

    uint64_t sequence = 100;
    auto page = [&](int count, std::initializer_list<int32_t> offsets, bool more) {
      query.set_count(count);
      const auto response = request<actions::task_action_condition_index>(
          test, packer::get_full_name_of_condition_index(), body, ++sequence);
      CASE_EXPECT_EQ(0, response.result_code());
      CASE_EXPECT_EQ(1, response.search_result().custom_search_result_size());
      if (response.search_result().custom_search_result_size() != 1) {
        return;
      }
      const auto& result = response.search_result().custom_search_result(0);
      CASE_EXPECT_EQ(42, result.sequence());
      CASE_EXPECT_EQ(more, result.more_info());
      CASE_EXPECT_EQ(static_cast<int>(offsets.size()), result.info_size());
      if (result.info_size() == 0 || result.info_size() != static_cast<int>(offsets.size())) {
        return;
      }
      int pos = 0;
      for (auto offset : offsets) {
        CASE_EXPECT_EQ(kProduct + offset, result.info(pos).extra_info().trade_product_id());
        ++pos;
      }
      *filter.mutable_bound() = result.info(result.info_size() - 1).extra_info();
    };
    page(1, {1}, true);
    page(2, {0, 2}, true);
    page(1, {3}, true);
    page(1, {4}, false);
    page(1, {}, false);

    filter.clear_bound();
    rule.set_max_rarity(2);
    page(5, {1, 0, 3}, false);
    filter.clear_bound();
    add_condition(rule, 20, {1});
    CASE_EXPECT_FALSE(indexes.select_custom_index(rule, selected));
    page(5, {}, false);

    rule.Clear();
    add_condition(rule, 10, {1});
    add_condition(rule, 30, {7});
    page(3, {0, 2, 3}, false);
    filter.clear_bound();

    rule.Clear();
    add_condition(rule, 30, {7});
    page(1, {2}, true);
    filter.clear_bound();
    rule.Clear();
    add_condition(rule, 10, {1, 2});
    add_condition(rule, 20, {});
    CASE_EXPECT_TRUE(indexes.select_custom_index(rule, selected));
    CASE_EXPECT_TRUE(selected == nullptr);
    page(6, {1, 0, 6, 2, 3, 4}, false);
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, custom_index_rekeys_and_removes_only_the_registered_product) {
  with_primary_product([](atfw::testing::runtime&, global_index_manager& manager, product_distribution& first) {
    auto key = make_product_key();
    key.set_trade_product_id(kProduct + 1);
    auto peer = index_access::add_product(manager, key);
    index_access::update(first, 2, 100, {{10, {2, 1}}, {20, {7}}});
    index_access::update(*peer, 3, 200, {{10, {1}}});
    auto& indexes = index_access::indexes(manager, key);
    const auto& buckets = indexes.custom_index;
    CASE_EXPECT_EQ(3U, buckets.size());
    CASE_EXPECT_EQ(2U, buckets.at({10, 1}).size());

    index_access::update(first, 2, 100, {{10, {1, 3}}});
    CASE_EXPECT_EQ(0U, buckets.count({10, 2}));
    CASE_EXPECT_EQ(0U, buckets.count({20, 7}));
    CASE_EXPECT_EQ(1U, buckets.at({10, 3}).size());
    index_access::update(first, 4, 100, {{10, {1, 3}}});
    CASE_EXPECT_EQ(2U, buckets.at({10, 1}).size());
    CASE_EXPECT_EQ(4, buckets.at({10, 1}).begin()->first.rarity);
    index_access::update(first, 4, 0, {{10, {1, 3}}});
    CASE_EXPECT_EQ(1U, buckets.at({10, 3}).size());
    CASE_EXPECT_FALSE(buckets.at({10, 3}).begin()->first.has_order);

    index_access::remove(manager, first, 1);
    CASE_EXPECT_EQ(1U, buckets.size());
    CASE_EXPECT_EQ(1U, buckets.at({10, 1}).size());
    CASE_EXPECT_TRUE(buckets.at({10, 1}).begin()->second.get() == peer.get());
    index_access::update(*peer, 3, 200, {});
    CASE_EXPECT_TRUE(buckets.empty());
    CASE_EXPECT_EQ(1U, indexes.search_index.size());
    auto replacement = index_access::add_product(manager, first.get_product_key());
    index_access::update(*replacement, 4, 0, {{10, {1, 3}}});
    manager.remove_index(first);
    index_access::update(first, 3, 100, {{20, {8}}});
    CASE_EXPECT_EQ(0U, buckets.count({20, 8}));
    CASE_EXPECT_TRUE(buckets.at({10, 3}).begin()->second.get() == replacement.get());

    replacement->reload(reload_mode::kSlotsOnly);
    CASE_EXPECT_FALSE(index_access::needs_update(*replacement));
    replacement->reload();
    CASE_EXPECT_TRUE(index_access::needs_update(*replacement));
    index_access::remove(manager, *replacement, 1);
    index_access::remove(manager, *peer, 1);
    CASE_EXPECT_TRUE(buckets.empty());
    CASE_EXPECT_TRUE(indexes.search_index.empty());
    CASE_EXPECT_TRUE(indexes.hot_sale.empty());
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, leak_check_releases_abandoned_product_indexes_after_the_move_window) {
  with_primary_product([](atfw::testing::runtime&, global_index_manager& manager, product_distribution& live) {
    auto key = make_product_key();
    key.set_trade_product_id(kProduct + 1);
    auto retiring = index_access::add_product(manager, key);
    retiring->on_index_slot_move_inout({}, true);
    index_access::update(live, 2, 100, {{10, {1}}});
    index_access::update(*retiring, 3, 200, {{10, {1, 2}}});
    auto watcher = retiring->weak_from_this();
    // 模拟迁出后分组仍在托管其他商品，但旧商品的索引没有随迁出清理。
    retiring->on_index_slot_move_inout({}, false);
    // 泄漏检查使用不受全局时间偏移影响的系统时钟。
    const auto now = atfw::util::time::time_utility::sys_now();
    index_access::set_last_valid_time(*retiring, now - std::chrono::seconds{60});
    index_access::check_leaks(manager);
    CASE_EXPECT_TRUE(manager.get_product_distribution(kOrderType, key) == retiring);
    const auto& indexes = index_access::indexes(manager, key);
    CASE_EXPECT_EQ(2U, indexes.hot_sale.size());
    CASE_EXPECT_EQ(2U, indexes.search_index.size());
    CASE_EXPECT_EQ(2U, indexes.custom_index.at({10, 1}).size());

    index_access::set_last_valid_time(*retiring, now - std::chrono::minutes{12});
    retiring.reset();
    index_access::check_leaks(manager);
    CASE_EXPECT_TRUE(watcher.expired());
    CASE_EXPECT_TRUE(!manager.get_product_distribution(kOrderType, key));
    CASE_EXPECT_TRUE(manager.get_product_distribution(kOrderType, live.get_product_key()).get() == &live);
    CASE_EXPECT_EQ(1U, indexes.hot_sale.size());
    CASE_EXPECT_EQ(1U, indexes.search_index.size());
    CASE_EXPECT_EQ(0U, indexes.custom_index.count({10, 2}));
    const auto& shared = indexes.custom_index.at({10, 1});
    CASE_EXPECT_EQ(1U, shared.size());
    CASE_EXPECT_TRUE(!shared.empty() && shared.begin()->second.get() == &live);
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, removing_from_previous_group_keeps_new_group_indexes) {
  with_primary_product([](atfw::testing::runtime&, global_index_manager& manager, product_distribution& previous) {
    const auto& key = previous.get_product_key();
    const auto previous_group = atfw::trade_api::get_index_slot_group_id(key);
    index_access::update(previous, 2, 100, {{10, {1}}});
    auto& old_indexes = index_access::indexes(manager, key);
    logic_config::me()->mutable_logic_cfg()->mutable_trade()->set_index_group_count(16);
    const auto current_group = atfw::trade_api::get_index_slot_group_id(key);
    CASE_EXPECT_NE(previous_group, current_group);
    if (previous_group == current_group) {
      return;
    }

    auto current = index_access::install(manager, key, true);
    index_access::update(*current, 2, 100, {{10, {1}}});
    auto& new_indexes = index_access::indexes(manager, key);
    index_access::remove(manager, previous, previous_group);
    CASE_EXPECT_TRUE(old_indexes.custom_index.empty());
    CASE_EXPECT_TRUE(old_indexes.search_index.empty());
    CASE_EXPECT_TRUE(old_indexes.hot_sale.empty());
    CASE_EXPECT_EQ(1U, new_indexes.custom_index.count({10, 1}));
    CASE_EXPECT_EQ(1U, new_indexes.search_index.size());
    CASE_EXPECT_EQ(1U, new_indexes.hot_sale.size());
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, lookup_actions_return_manager_payload_and_errors) {
  atfw::testing::runtime test;
  const bool started = start_runtime(test);
  CASE_EXPECT_TRUE(started);
  auto cleanup = gsl::finally([&test] {
    logic_config::me()->set_server_instance_config_loader(nullptr);
    if (test.is_running()) {
      CASE_EXPECT_EQ(0, test.stop());
    }
  });
  if (!started) {
    return;
  }

  const auto key = make_product_key();
  const auto slot = atfw::trade_api::get_index_main_slot(key);
  atfw::trade::SSTradeConditionIndexReq condition;
  condition.set_slot_id(slot);
  condition.set_ttl(kMaxTtl);
  condition.mutable_query()->set_area_code(kArea);
  condition.mutable_query()->set_trade_market_id(kMarket);
  const auto condition_result =
      request<actions::task_action_condition_index>(test, packer::get_full_name_of_condition_index(), condition, 1);
  CASE_EXPECT_EQ(0, condition_result.result_code());
  CASE_EXPECT_EQ(kArea, condition_result.search_result().area_code());
  CASE_EXPECT_EQ(slot, condition_result.slot_id());
  CASE_EXPECT_EQ(kMaxTtl, condition_result.ttl());

  atfw::trade::SSTradeIndexQueryStandardPriceReq query;
  query.set_slot_id(slot);
  query.set_ttl(kMaxTtl);
  query.mutable_query()->set_area_code(kArea);
  query.mutable_query()->set_trade_market_id(kMarket);
  auto* rule = query.mutable_query()->add_batch_query_standard_price_rule();
  rule->set_order_type(kOrderType);
  rule->set_count(1);
  rule->set_callback_sequence(6);
  const auto query_result = request<actions::task_action_query_standard_price>(
      test, packer::get_full_name_of_query_standard_price(), query, 2);
  CASE_EXPECT_EQ(0, query_result.result_code());
  CASE_EXPECT_EQ(kMarket, query_result.result().trade_market_id());
  CASE_EXPECT_EQ(1, query_result.result().query_standard_price_result_size());
  if (query_result.result().query_standard_price_result_size() == 1) {
    CASE_EXPECT_EQ(6, query_result.result().query_standard_price_result(0).callback_sequence());
  }

  const auto busy = PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SYSTEM_BUSY;
  atfw::trade::SSTradeIndexGetReq histogram;
  *histogram.mutable_trade_product_key() = key;
  histogram.set_ttl(kMaxTtl + 1);
  CASE_EXPECT_EQ(busy, request<actions::task_action_fetch_product_histogram_distribution>(
                           test, packer::get_full_name_of_fetch_product_histogram_distribution(), histogram, 3)
                           .result_code());

  atfw::trade::SSTradeProductHistogramPullReq pull_histogram;
  *pull_histogram.mutable_trade_product_key() = key;
  pull_histogram.set_ttl(kMaxTtl + 1);
  CASE_EXPECT_EQ(busy, request<actions::task_action_product_histogram_replicated_pull_main>(
                           test, packer::get_full_name_of_product_histogram_replicated_pull_main(), pull_histogram, 4)
                           .result_code());

  atfw::trade::SSTradeGetProductPermilleReq permille;
  *permille.mutable_trade_product_key() = key;
  permille.set_ttl(kMaxTtl + 1);
  CASE_EXPECT_EQ(busy, request<actions::task_action_fetch_product_price_permille>(
                           test, packer::get_full_name_of_fetch_product_price_permille(), permille, 5)
                           .result_code());
  permille.set_slot_id(slot);
  permille.set_ttl(kMaxTtl);
  const auto missing = request<actions::task_action_fetch_product_price_permille>(
      test, packer::get_full_name_of_fetch_product_price_permille(), permille, 7);
  CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY, missing.result_code());
  CASE_EXPECT_EQ(slot, missing.slot_id());
  CASE_EXPECT_EQ(kMaxTtl + 1, missing.ttl());
  CASE_EXPECT_EQ(0, missing.info().permille_size());

  atfw::trade::SSTradeBatchGetBasicIndexReq batch;
  *batch.add_trade_product_key() = key;
  batch.set_slot_id(slot);
  batch.set_ttl(kMaxTtl + 1);
  const auto batch_result = request<actions::task_action_batch_fetch_product_distribution>(
      test, packer::get_full_name_of_batch_fetch_product_distribution(), batch, 6);
  CASE_EXPECT_EQ(busy, batch_result.result_code());
  CASE_EXPECT_EQ(slot, batch_result.slot_id());
  CASE_EXPECT_EQ(batch.ttl(), batch_result.ttl());
}

static auto bind_price_config(atfw::testing::runtime& test) {
  test.resource().bind();
  return gsl::finally([&test] {
    test.resource().unbind();
    CASE_EXPECT_EQ(0, excel::config_manager::me()->reload());
  });
}

static void load_price_config(atfw::testing::runtime& test, const std::string& version,
                              std::initializer_list<excel::valid_price_segment> rows,
                              std::initializer_list<excel::valid_price_segment> other_rows = {},
                              int32_t pool = kMarket) {
  auto& resource = test.resource();
  resource.set_version(version);
  PROJECT_NAMESPACE_ID::config::ExcelTradeMarket market;
  market.set_id(kMarket);
  market.set_market_type(PROJECT_NAMESPACE_ID::config::EN_TRADE_MARKET_TYPE_HOMOGENEOUS);
  market.set_calculate_pool_id(pool);
  market.set_valid_price_id(1);
  org::xresloader::pb::xresloader_datablocks markets;
  markets.mutable_header()->set_hash_code(other_rows.size() == 0 ? "index-price-market" : "index-shared-markets");
  if (pool != kMarket) {
    markets.mutable_header()->set_hash_code(version);
  }
  markets.add_data_block(market.SerializeAsString());

  org::xresloader::pb::xresloader_datablocks prices;
  prices.mutable_header()->set_hash_code(version);
  auto add_price = [&](const excel::valid_price_segment& segment) {
    PROJECT_NAMESPACE_ID::config::ExcelTradeValidPrice row;
    row.set_id(market.valid_price_id());
    row.set_min_price(segment.min_price);
    row.set_max_price(segment.max_price);
    row.set_range(segment.step);
    prices.add_data_block(row.SerializeAsString());
  };
  for (const auto& segment : rows) {
    add_price(segment);
  }
  if (other_rows.size() != 0) {
    market.set_id(kMarket + 1);
    markets.add_data_block(market.SerializeAsString());
    market.set_id(kMarket + 2);
    market.set_valid_price_id(2);
    markets.add_data_block(market.SerializeAsString());
    for (const auto& segment : other_rows) {
      add_price(segment);
    }
  }
  resource.set_file("trade_market.bytes", markets.SerializeAsString());
  resource.set_file("trade_valid_price.bytes", prices.SerializeAsString());
  CASE_EXPECT_EQ(0, excel::config_manager::me()->reload());
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, reload_reuses_unchanged_market_price_rules) {
  with_primary_product([](atfw::testing::runtime& test, global_index_manager&, product_distribution&) {
    auto restore = bind_price_config(test);
    excel::valid_price_cache cache;
    load_price_config(test, "price-base", {{120, 139, 10}, {101, 119, 0}});
    CASE_EXPECT_EQ(2U, excel::get_valid_price_rules(cache, kMarket).size());
    const auto original = cache.at(kMarket);
    auto group = excel::config_manager::me()->get_current_config_group();
    CASE_EXPECT_TRUE(group != nullptr);
    if (!group) {
      return;
    }
    excel::setup_trade_market_index(*group);
    CASE_EXPECT_TRUE(original == group->trade_market_index.market_config_.at(kMarket));
    // 配置组由不同线程依次构建时，也应复用相同的规则。
    std::thread rebuild([&group] { excel::setup_trade_market_index(*group); });
    rebuild.join();
    CASE_EXPECT_TRUE(original == group->trade_market_index.market_config_.at(kMarket));

    // 换配置组后，调序、去重和零步长归一化不应改变已有市场的规则对象。
    load_price_config(test, "price-shared", {{101, 119, 19}, {120, 139, 10}, {120, 139, 10}}, {{200, 249, 10}});
    CASE_EXPECT_TRUE(group != excel::config_manager::me()->get_current_config_group());
    CASE_EXPECT_TRUE(excel::reload_valid_price_rules(cache).empty());
    CASE_EXPECT_TRUE(original == cache.at(kMarket));
    CASE_EXPECT_TRUE(original.get() == &excel::get_valid_price_rules(cache, kMarket + 1));
    CASE_EXPECT_EQ(1U, excel::get_valid_price_rules(cache, kMarket + 2).size());
    const auto other = cache.at(kMarket + 2);
    auto delayed = cache;

    const std::initializer_list<excel::valid_price_segment> base_rows = {{101, 119, 0}, {120, 139, 10}};
    load_price_config(test, "price-changed", base_rows, {{200, 249, 5}});
    const auto changed = excel::reload_valid_price_rules(cache);
    CASE_EXPECT_EQ(1U, changed.size());
    CASE_EXPECT_EQ(1U, changed.count(kMarket + 2));
    CASE_EXPECT_TRUE(original == cache.at(kMarket));
    CASE_EXPECT_TRUE(original == cache.at(kMarket + 1));
    CASE_EXPECT_TRUE(other != cache.at(kMarket + 2));

    // A -> B -> A 相邻两次都发生了调价。延迟刷新的索引服也应重新拉取该市场。
    load_price_config(test, "price-restored", base_rows, {{200, 249, 10}});
    const auto restored = excel::reload_valid_price_rules(cache);
    CASE_EXPECT_EQ(1U, restored.size());
    CASE_EXPECT_EQ(1U, restored.count(kMarket + 2));
    CASE_EXPECT_TRUE(other != cache.at(kMarket + 2));
    CASE_EXPECT_TRUE(restored == excel::reload_valid_price_rules(delayed));
    CASE_EXPECT_TRUE(cache.at(kMarket + 2) == delayed.at(kMarket + 2));

    load_price_config(test, "price-unchanged", base_rows, {{200, 249, 10}});
    CASE_EXPECT_TRUE(excel::reload_valid_price_rules(cache).empty());
    CASE_EXPECT_TRUE(cache.at(kMarket + 2) == delayed.at(kMarket + 2));

    load_price_config(test, "price-removed", base_rows);
    const auto removed = excel::reload_valid_price_rules(cache);
    CASE_EXPECT_EQ(2U, removed.size());
    CASE_EXPECT_EQ(1U, removed.count(kMarket + 1));
    CASE_EXPECT_EQ(1U, removed.count(kMarket + 2));
    CASE_EXPECT_EQ(1U, cache.size());
    CASE_EXPECT_TRUE(original == cache.at(kMarket));
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, market_price_index_preserves_large_prices_and_quantities) {
  with_primary_product([](atfw::testing::runtime& test, global_index_manager& manager, product_distribution&) {
    auto& resource = test.resource();
    auto restore = bind_price_config(test);
    constexpr int64_t step = 1ULL << 33U;
    constexpr int64_t limit = std::numeric_limits<int64_t>::max();
    PROJECT_NAMESPACE_ID::config::ExcelTradeCommodity commodity;
    commodity.set_id(kProduct);
    commodity.set_market_id(kMarket);
    commodity.set_price_def(step);
    commodity.set_price_lower_limit(1);
    commodity.set_price_upper_limit(200);
    org::xresloader::pb::xresloader_datablocks commodities;
    commodities.mutable_header()->set_hash_code("large-price-commodity");
    commodities.add_data_block(commodity.SerializeAsString());
    resource.set_file("trade_commodity.bytes", commodities.SerializeAsString());

    org::xresloader::pb::xresloader_datablocks amounts;
    amounts.mutable_header()->set_hash_code("large-amounts");
    PROJECT_NAMESPACE_ID::config::ExcelTradeAmountCoefficient amount;
    amount.set_id_group(1);
    amount.set_trade_amount(1);
    amount.set_trade_amount_cofficient(100);
    amounts.add_data_block(amount.SerializeAsString());
    amount.set_trade_amount(step);
    amount.set_trade_amount_cofficient(200);
    amounts.add_data_block(amount.SerializeAsString());
    resource.set_file("trade_amount_coefficient.bytes", amounts.SerializeAsString());

    // 乱序输入。前段有数十亿个报价，末段不足一步，均只占一个索引项。
    load_price_config(test, "index-large-prices", {{limit - 7, limit, step}, {step + 2, 3 * step, step}, {1, step, 1}});
    const auto& rules = manager.get_onsale_price_rules(kMarket);
    CASE_EXPECT_EQ(3U, rules.size());
    CASE_EXPECT_EQ(step, excel::find_valid_price_range(kMarket, step).low);
    CASE_EXPECT_EQ(0, excel::find_valid_price_range(kMarket, step + 1).low);
    CASE_EXPECT_EQ(step + 2, excel::find_valid_price_range(kMarket, 2 * step).low);
    CASE_EXPECT_EQ((2 * step) + 1, excel::find_valid_price_range(kMarket, 2 * step).high);
    CASE_EXPECT_EQ(limit - 7, excel::find_valid_price_range(kMarket, limit).low);
    CASE_EXPECT_EQ(limit, excel::find_valid_price_range(kMarket, limit).high);
    CASE_EXPECT_EQ(0, excel::find_valid_price_range(kMarket + 1, step).low);
    CASE_EXPECT_EQ(100, excel::trade_market_index_get_trade_amount_coefficient(1, step - 1));
    CASE_EXPECT_EQ(200, excel::trade_market_index_get_trade_amount_coefficient(1, step));

    int64_t min_price = 0;
    int64_t max_price = 0;
    CASE_EXPECT_TRUE(
        excel::trade_market_index_sales_is_valid_price(kMarket, kProduct, step, step + 2, false, min_price, max_price));
    CASE_EXPECT_FALSE(
        excel::trade_market_index_sales_is_valid_price(kMarket, kProduct, step, step + 3, false, min_price, max_price));
    CASE_EXPECT_TRUE(
        excel::trade_market_index_sales_is_valid_price(kMarket, kProduct, limit, limit, true, min_price, max_price));
    CASE_EXPECT_EQ(limit, max_price);
    CASE_EXPECT_EQ(limit / 100, min_price);

    // 零步长覆盖整个闭区间，只有档位起点可用于普通挂单。
    load_price_config(test, "index-zero-step", {{101, 130, 0}, {131, 140, 5}});
    CASE_EXPECT_EQ(130, excel::find_valid_price_range(kMarket, 101).high);
    CASE_EXPECT_EQ(101, excel::find_valid_price_range(kMarket, 130).low);
    CASE_EXPECT_EQ(131, excel::find_valid_price_range(kMarket, 131).low);
    CASE_EXPECT_FALSE(
        excel::trade_market_index_sales_is_valid_price(kMarket, kProduct, 150, 130, false, min_price, max_price));
    CASE_EXPECT_TRUE(
        excel::trade_market_index_sales_is_valid_price(kMarket, kProduct, 150, 131, false, min_price, max_price));
    CASE_EXPECT_EQ(2, min_price);
    CASE_EXPECT_EQ(300, max_price);
  });
}

template <class Run>
static void with_price_runtime(bool enable_db, Run run) {
  atfw::testing::runtime test;
  const bool started = start_runtime(test, enable_db);
  CASE_EXPECT_TRUE(started);
  auto& manager = *global_index_manager::me();
  auto cleanup = gsl::finally([&] {
    index_access::clear(manager, kArea);
    test.resource().unbind();
    logic_config::me()->set_server_instance_config_loader(nullptr);
    if (test.is_running()) {
      CASE_EXPECT_EQ(0, test.stop());
    }
  });
  if (!started) {
    return;
  }

  test.resource().bind();
  run(test, manager);
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, reload_and_discovery_share_the_cooldown_and_stop_preserves_its_deadline) {
  with_price_runtime(false, [](atfw::testing::runtime& test, global_index_manager&) {
    logic_config::me()->set_server_instance_config_loader(
        [](atfw::atapp::app&, logic_config&, logic_config::server_instance_config_ptr& config) {
          auto settings = atfw::util::memory::make_strong_rc<atfw::trade::config::tradesvr_index_cfg>();
          settings->mutable_index_reload_delay_window()->set_seconds(60);
          settings->mutable_hpa_append_delay_window()->set_seconds(120);
          config = atfw::util::memory::static_pointer_cast<google::protobuf::Message>(settings);
        });
    CASE_EXPECT_EQ(0, logic_config::me()->reload(*test.get_app()));
    index_access::check_distribution_windows();
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, initial_slot_assignment_loads_products_and_syncs_only_to_current_peers) {
  with_price_runtime(false, [](atfw::testing::runtime& test, global_index_manager& manager) {
    constexpr uint64_t peer_id = 0x11000902;
    atfw::testing::mock_node peer;
    peer.set_id(peer_id)
        .set_name("index-sync-peer")
        .set_type_id(PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrIndexFieldNumber)
        .set_type_name("tradesvr-index")
        .add_label("hpa_scaling_target", "1");
    CASE_EXPECT_TRUE(test.discovery().add_node(peer) != nullptr);
    add_local_index_node(test);
    auto& config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
    config.set_index_group_count(2);
    org::xresloader::pb::xresloader_datablocks commodities;
    commodities.mutable_header()->set_hash_code("index-initial-commodities");
    for (int32_t id = kProduct; id < kProduct + 8; ++id) {
      PROJECT_NAMESPACE_ID::config::ExcelTradeCommodity commodity;
      commodity.set_market_id(kMarket);
      commodity.set_id(id);
      commodity.set_item_id(100001);
      commodities.add_data_block(commodity.SerializeAsString());
    }
    test.resource().set_file("trade_commodity.bytes", commodities.SerializeAsString());
    load_price_config(test, "index-initial-prices", {{80, 149, 10}});
    CASE_EXPECT_EQ(0, manager.init());
    index_access::reload(manager, false);
    auto key = make_product_key();
    for (int32_t id = kProduct; id < kProduct + 8; ++id) {
      key.set_trade_product_id(id);
      auto found = manager.get_product_distribution(kOrderType, key);
      CASE_EXPECT_TRUE(found && found->with_main_index_slot());
    }
    auto product = manager.get_product_distribution(kOrderType, key);
    if (!product) {
      return;
    }
    index_access::sync(manager, *product);
    const auto sync_method = packer::get_full_name_of_sync_product_distribution_replicate();
    auto match = [sync_method](const atfw::SSMsgHead& head) {
      return head.has_rpc_stream() && head.rpc_stream().rpc_name() == sync_method;
    };
    atfw::trade::SSTradeProductDistributionReplicateChangeSync sync;
    CASE_EXPECT_EQ(1U, read_messages(test, sync, match, peer_id));
    CASE_EXPECT_EQ(1, sync.product_summary_size());
    if (sync.product_summary_size() == 1) {
      CASE_EXPECT_EQ(key.trade_product_id(), sync.product_summary(0).product_key().trade_product_id());
    }
    test.discovery().remove_node(peer_id);
    const auto previous_config = config;
    CASE_EXPECT_EQ(0, logic_server_last_common_module()->reload());
    *logic_config::me()->mutable_logic_cfg()->mutable_trade() = previous_config;
    CASE_EXPECT_TRUE(!atfw::trade_api::get_server_node_of_index_slot(kArea, atfw::trade_api::get_index_main_slot(key),
                                                                     logic_hpa_discovery_select_mode::kTarget));
    index_access::reload(manager, false);
    CASE_EXPECT_TRUE(product->with_main_index_slot());
    index_access::sync(manager, *product);
    CASE_EXPECT_EQ(1U, read_messages(test, sync, match, peer_id));

    // Remove just this commodity. Delayed cleanup must drop its pending sends, history and price pool.
    auto histogram = index_access::histogram(manager, key);
    CASE_EXPECT_TRUE(histogram && product->get_price_pool());
    if (!histogram || !product->get_price_pool()) {
      return;
    }
    index_access::check_leaks(manager);
    CASE_EXPECT_TRUE(manager.get_product_distribution(kOrderType, key) == product);
    CASE_EXPECT_TRUE(manager.get_product_histogram(key) == histogram);
    atfw::trade::DTradeStandardPriceKey pool_key;
    pool_key.set_area_code(kArea);
    pool_key.set_price_pool_id(kMarket);
    pool_key.set_trade_product_id(key.trade_product_id());
    const auto group_id = atfw::trade_api::get_index_slot_group_id(key);
    CASE_EXPECT_TRUE(manager.get_price_pool(pool_key, group_id) == product->get_price_pool());
    CASE_EXPECT_TRUE(!manager.get_price_pool(pool_key, 0));
    auto old_product = product->weak_from_this();
    auto old_history = histogram->weak_from_this();
    atfw::util::memory::weak_rc_ptr<product_price_pool> old_pool = product->get_price_pool();
    manager.schedule_product_distribution_heartbeat(old_product);
    manager.schedule_product_distribution_sync(old_product, true);
    product.reset();
    histogram.reset();
    commodities.mutable_header()->set_hash_code("index-removed-commodity");
    commodities.mutable_data_block()->RemoveLast();
    test.resource().set_file("trade_commodity.bytes", commodities.SerializeAsString());
    load_price_config(test, "index-removed-prices", {{80, 149, 10}});
    // 配置刷新和订单分片变化在同一次 tick 到期，保留的商品也要跟上当前路由版本。
    auto retained = manager.get_product_distribution(kOrderType, make_product_key());
    CASE_EXPECT_TRUE(!!retained);
    if (!retained) {
      return;
    }
    retained->on_order_slot_update(-1);
    manager.ready();
    manager.schedule_order_distribution_change();
    using clock = atfw::util::time::time_utility;
    const auto offset = clock::get_global_now_offset();
    auto restore = gsl::finally([offset] { clock::set_global_now_offset(offset); });
    clock::set_global_now_offset(offset + std::chrono::seconds{1});
    manager.tick();
    const auto version = logic_server_last_common_module()->get_service_discovery_version(
        PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber);
    CASE_EXPECT_EQ(version, manager.get_loaded_order_etcd_revision());
    CASE_EXPECT_EQ(version, index_access::order_version(*retained));
    index_access::cleanup(manager);
    CASE_EXPECT_TRUE(!manager.get_price_pool(pool_key, group_id));
    CASE_EXPECT_TRUE(!manager.get_product_distribution(kOrderType, key));
    CASE_EXPECT_TRUE(!index_access::histogram(manager, key));
    CASE_EXPECT_TRUE(old_product.expired() && old_history.expired() && old_pool.expired());
    CASE_EXPECT_TRUE(!!manager.get_product_distribution(kOrderType, make_product_key()));
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, distribution_pull_cannot_write_an_old_price_into_a_rebound_pool) {
  for (bool primary : {true, false}) {
    with_price_runtime(false, [primary](atfw::testing::runtime& test, global_index_manager& manager) {
      using selector = PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg;
      constexpr uint64_t remote = 0x11000902;
      atfw::testing::mock_node source;
      source.set_id(remote)
          .set_name("distribution-source")
          .set_type_id(primary ? selector::kTradesvrOrderFieldNumber : selector::kTradesvrIndexFieldNumber)
          .set_type_name(primary ? "tradesvr-order" : "tradesvr-index")
          .add_label("hpa_scaling_ready", "1");
      CASE_EXPECT_TRUE(test.discovery().add_node(source) != nullptr);
      CASE_EXPECT_EQ(0, logic_server_last_common_module()->reload());
      auto& config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
      config.clear_available_area_code();
      config.add_available_area_code(kArea);
      config.set_sales_order_slot_count(1);
      load_price_config(test, "distribution-old-pool", {{80, 149, 10}});
      CASE_EXPECT_EQ(0, manager.init());
      const auto key = make_product_key();
      auto product = index_access::install(manager, key, primary);
      const auto cycle = atfw::util::time::time_utility::get_now();
      int calls = 0;
      auto fill = [&](auto& data, atfw::trade::trade_product_standard_price_info& price) {
        ++calls;
        *data.mutable_product_key() = key;
        data.set_order_type(kOrderType);
        data.set_cycle_id(cycle);
        data.mutable_cycle_begin_time()->set_seconds(cycle);
        data.mutable_cycle_end_time()->set_seconds(cycle + 3600);
        price.mutable_timestamp()->set_seconds(cycle);
        price.set_standard_price(calls < 3 ? 140 : 90);
        if (calls == 1) {
          const auto previous = product->get_price_pool();
          load_price_config(test, "distribution-new-pool", {{80, 149, 10}}, {}, kMarket + 1);
          product->reload();
          CASE_EXPECT_TRUE(product->get_price_pool() && previous != product->get_price_pool());
        } else if (calls == 2) {
          // 同一商品下架后重新注册，仍复用同一结算池，前一个实例的回包不能再写入。
          const auto shared_pool = product->get_price_pool();
          index_access::remove(manager, *product, atfw::trade_api::get_index_slot_group_id(key));
          product = index_access::add_product(manager, key);
          if (primary) {
            product->on_index_slot_move_inout({atfw::trade_api::get_index_main_slot(key)}, false);
          } else {
            product->on_index_slot_move_inout({}, true);
          }
          CASE_EXPECT_TRUE(shared_pool == product->get_price_pool());
        }
      };
      auto orders = rpc::trade_order::mock::load_product_from_order(
          [&](rpc::context&, const atfw::trade::SSTradeOrderProductLoadReq& request,
              atfw::trade::SSTradeOrderProductLoadRsp& response) -> rpc::result_code_type {
            CASE_EXPECT_TRUE(primary);
            CASE_EXPECT_EQ(1, request.product_order_key_size());
            for (const auto& query : request.product_order_key()) {
              CASE_EXPECT_TRUE(query.need_price_pool());
              auto* data = response.add_product_detail();
              fill(*data, *data->mutable_price_pool()->mutable_total_standard_price());
              data->set_order_slot_id(query.order_slot_id());
              data->set_order_slot_data_version(calls);
              data->mutable_price_pool()->set_version(calls < 3 ? 9 : 1);
            }
            RPC_RETURN_CODE(0);
          });
      auto index = rpc::trade_index::mock::load_product_distribution(
          [&](rpc::context&, const atfw::trade::SSTradeProductDistributionLoadReq& request,
              atfw::trade::SSTradeProductDistributionLoadRsp& response) -> rpc::result_code_type {
            CASE_EXPECT_FALSE(primary);
            CASE_EXPECT_EQ(1, request.product_index_key_size());
            auto* data = response.add_product_summary();
            fill(*data, *data->mutable_price_pool());
            data->set_summary_version(calls);
            data->set_summary_ready(true);
            RPC_RETURN_CODE(0);
          });
      for (int step = 1; step <= 3; ++step) {
        const auto loading = product;
        loading->process("refresh");
        auto task = test.run_task("wait_distribution", std::chrono::seconds{3},
                                  [&](rpc::context& ctx) { return loading->await_io_task(ctx); });
        const auto done = test.wait(task, std::chrono::seconds{5});
        CASE_EXPECT_TRUE(done.task_exited);
        CASE_EXPECT_EQ(0, done.result_code);
        CASE_EXPECT_EQ(step, calls);
        CASE_EXPECT_TRUE(!!product->get_price_pool());
        if (!product->get_price_pool()) {
          return;
        }
        const auto* price = product->get_price_pool()->get_standard_price_info(cycle);
        if (step < 3) {
          CASE_EXPECT_TRUE(price == nullptr);
        } else {
          CASE_EXPECT_TRUE(price && price->standard_price() == 90);
        }
      }
      if (!primary) {
        const auto method = packer::get_full_name_of_heartbeat_product_distribution();
        auto match = [method](const atfw::SSMsgHead& head) {
          return head.has_rpc_stream() && head.rpc_stream().rpc_name() == method;
        };
        auto check_heartbeat = [&](size_t count, int64_t version) {
          rpc::context ctx{rpc::context::create_without_task()};
          manager.schedule_product_distribution_heartbeat(product->weak_from_this());
          manager.schedule_product_distribution_heartbeat(product->weak_from_this());
          manager.do_product_distribution_heartbeat(ctx);
          atfw::trade::SSTradeProductDistributionHeartbeatSync sent;
          CASE_EXPECT_EQ(count, read_messages(test, sent, match, remote));
          CASE_EXPECT_EQ(1, sent.product_hearteat_size());
          if (sent.product_hearteat_size() == 1) {
            const auto& entry = sent.product_hearteat(0);
            CASE_EXPECT_EQ(kProduct, entry.product_index_key().product_key().trade_product_id());
            CASE_EXPECT_EQ(cycle, entry.product_index_key().cycle_id());
            CASE_EXPECT_EQ(version, entry.summary_version());
            CASE_EXPECT_EQ(cycle, entry.price_pool_cycle_id());
          }
        };
        check_heartbeat(1, 3);
        product->reload(reload_mode::kSlotsOnly, true);
        check_heartbeat(2, 0);
      }
    });
  }
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, order_handoff_during_partial_pull_reloads_every_slot_before_heartbeat) {
  with_price_runtime(false, [](atfw::testing::runtime& test, global_index_manager& manager) {
    constexpr uint64_t orders = 0x11000903;
    atfw::testing::mock_node node;
    node.set_id(orders)
        .set_name("index-order-source")
        .set_type_id(PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber)
        .set_type_name("tradesvr-order")
        .add_label("hpa_scaling_ready", "1");
    CASE_EXPECT_TRUE(test.discovery().add_node(node) != nullptr);
    add_local_index_node(test);
    logic_config::me()->mutable_logic_cfg()->mutable_trade()->set_sales_order_slot_count(2);
    load_price_config(test, "index-order-handoff", {{80, 149, 10}});
    CASE_EXPECT_EQ(0, manager.init());
    const auto key = make_product_key();
    const auto first = atfw::trade_api::get_sales_slot_id(key, 0);
    const auto second = atfw::trade_api::get_sales_slot_id(key, 1);
    CASE_EXPECT_NE(first, second);
    auto primary = index_access::install(manager, key, true);
    using clock = atfw::util::time::time_utility;
    const auto offset = clock::get_global_now_offset();
    auto restore = gsl::finally([offset] { clock::set_global_now_offset(offset); });
    const auto cycle = clock::get_now();
    int pulls = 0;
    auto load = rpc::trade_order::mock::load_product_from_order(
        [&](rpc::context&, const atfw::trade::SSTradeOrderProductLoadReq& request,
            atfw::trade::SSTradeOrderProductLoadRsp& response) -> rpc::result_code_type {
          ++pulls;
          CASE_EXPECT_EQ(pulls == 3 ? 1 : 2, request.product_order_key_size());
          // Change routing during the initial load, then again while fetching the missing slot.
          if (pulls == 1 || pulls == 3) {
            primary->on_order_slot_update(pulls);
          }
          for (const auto& query : request.product_order_key()) {
            CASE_EXPECT_EQ(kOrderType, query.order_type());
            CASE_EXPECT_EQ(kProduct, query.product_key().trade_product_id());
            CASE_EXPECT_EQ(pulls <= 2 ? 0 : cycle, query.cycle_id());
            if (pulls == 2 && query.order_slot_id() == second) {
              response.set_result_code(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_ORDER_SERVICE_NOT_READY);
              continue;
            }
            if (pulls == 3) {
              CASE_EXPECT_EQ(second, query.order_slot_id());
            }
            auto* detail = response.add_product_detail();
            *detail->mutable_product_key() = query.product_key();
            detail->set_order_type(query.order_type());
            detail->set_order_slot_id(query.order_slot_id());
            detail->set_cycle_id(cycle);
            detail->mutable_cycle_begin_time()->set_seconds(cycle);
            detail->mutable_cycle_end_time()->set_seconds(cycle + 3600);
            detail->set_order_slot_data_version(pulls < 4 ? 10 : 1);
            const int64_t current_deals = query.order_slot_id() == first ? 2 : 3;
            detail->mutable_order_deal_statistics()->set_deal_count(pulls < 4 ? 10 : current_deals);
            if (query.need_price_pool()) {
              auto* price = detail->mutable_price_pool()->mutable_total_standard_price();
              price->mutable_timestamp()->set_seconds(cycle);
              price->set_standard_price(100);
            }
          }
          RPC_RETURN_CODE(0);
        });
    const int64_t expected_deals[] = {0, 10, 10, 5};
    for (int step = 1; step <= 4; ++step) {
      primary->process("refresh");
      auto task = test.run_task("wait_order_slot_pull", std::chrono::seconds{3},
                                [&](rpc::context& ctx) { return primary->await_io_task(ctx); });
      auto done = test.wait(task, std::chrono::seconds{5});
      CASE_EXPECT_TRUE(done.task_exited);
      CASE_EXPECT_EQ(0, done.result_code);
      CASE_EXPECT_EQ(step, pulls);
      atfw::trade::trade_product_distribution_summary snapshot;
      primary->dump(snapshot, true, true, cycle);
      CASE_EXPECT_EQ(step == 4, snapshot.summary_ready());
      CASE_EXPECT_EQ(expected_deals[step - 1], snapshot.summary_deal_stat().deal_count());
      clock::set_global_now_offset(offset + std::chrono::seconds{step * 150});
    }

    primary->process("heartbeat");
    rpc::context ctx{rpc::context::create_without_task()};
    manager.do_product_distribution_heartbeat(ctx);
    manager.do_product_distribution_heartbeat(ctx);
    const auto method = rpc::trade_order::packer::get_full_name_of_heartbeat_product_to_order();
    atfw::trade::SSTradeOrderProductHeartbeatSync sent;
    auto match = [method](const atfw::SSMsgHead& head) {
      return head.has_rpc_stream() && head.rpc_stream().rpc_name() == method;
    };
    CASE_EXPECT_EQ(1U, read_messages(test, sent, match, orders));
    CASE_EXPECT_EQ(2, sent.product_hearteat_size());
    for (const auto& entry : sent.product_hearteat()) {
      CASE_EXPECT_EQ(1, entry.order_slot_data_version());
      CASE_EXPECT_EQ(cycle, entry.product_order_key().cycle_id());
      CASE_EXPECT_EQ(cycle, entry.price_pool_cycle_id());
    }
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, failed_histogram_pull_keeps_last_snapshot_until_successful_replacement) {
  with_price_runtime(true, [](atfw::testing::runtime& test, global_index_manager& manager) {
    // 副本向远端主节点拉取，发往本机的调用会直接进入本地分发器。
    constexpr uint64_t primary_id = 0x11000902;
    atfw::testing::mock_node primary;
    primary.set_id(primary_id)
        .set_name("index-histogram-primary")
        .set_type_id(PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrIndexFieldNumber)
        .set_type_name("tradesvr-index")
        .add_label("hpa_scaling_ready", "1");
    CASE_EXPECT_TRUE(test.discovery().add_node(primary) != nullptr);
    CASE_EXPECT_EQ(0, logic_server_last_common_module()->reload());
    auto& config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
    config.clear_available_area_code();
    config.add_available_area_code(kArea);
    const auto node = atfw::trade_api::get_server_node_of_index_slot(
        kArea, atfw::trade_api::get_index_main_slot(make_product_key()), logic_hpa_discovery_select_mode::kReady);
    CASE_EXPECT_TRUE(node && node->get_discovery_info().id() == primary_id);
    load_price_config(test, "index-histogram-replica", {{80, 149, 10}});
    CASE_EXPECT_EQ(0, manager.init());
    const auto key = make_product_key();
    auto replica = index_access::install(manager, key, false);
    auto histogram = index_access::histogram(manager, key);
    CASE_EXPECT_TRUE(!!histogram);
    if (!histogram) {
      return;
    }
    atfw::trade::trade_product_distribution_summary snapshot;
    *snapshot.mutable_product_key() = key;
    snapshot.set_order_type(kOrderType);
    snapshot.set_cycle_id(400);
    snapshot.set_summary_version(5);
    snapshot.set_summary_ready(true);
    snapshot.mutable_summary_deal_stat()->set_deal_count(7);
    replica->merge_order_slot(snapshot);
    int calls = 0;
    task_type_trait::id_type old_primary = 0;
    rpc::unit_test::ss_mock_rule_options route;
    route.match_node_id = primary_id;
    auto pull = rpc::trade_index::mock::product_histogram_replicated_pull_main(
        [&](rpc::context& ctx, const atfw::trade::SSTradeProductHistogramPullReq& request,
            atfw::trade::SSTradeProductHistogramPullRsp& response) -> rpc::result_code_type {
          CASE_EXPECT_EQ(kProduct, request.trade_product_key().trade_product_id());
          ++calls;
          if (calls == 2) {
            RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT);
          }
          if (calls == 7) {
            old_primary = ctx.get_task_context().task_id;
            auto options = dispatcher_make_default<dispatcher_await_options>();
            options.sequence = old_primary;
            CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::custom_wait(ctx, &old_primary, options)));
          }
          if (calls == 5) {
            load_price_config(test, "index-histogram-new-pool", {{80, 149, 10}}, {}, kMarket + 1);
            histogram->reload();
          }
          if (calls != 4) {
            auto* price = response.add_product_standard_price_infos()->mutable_total_standard_price();
            price->mutable_timestamp()->set_seconds(calls == 6 ? atfw::util::time::time_utility::get_now()
                                                               : 100LL * calls);
            price->set_standard_price(90 + calls);
            price->set_total_count(10LL * calls);
          }
          RPC_RETURN_CODE(0);
        },
        route);
    auto task =
        test.run_task("pull_price_history", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
          for (int step = 1; step <= 4; ++step) {
            atfw::trade::SSTradeProductHistogramPullRsp response;
            auto status = RPC_AWAIT_CODE_RESULT(histogram->pull_from_main_internal(ctx, response, 0));
            CASE_EXPECT_EQ(step == 2 ? PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT : 0, status);
            CASE_EXPECT_EQ(step, calls);
            const auto* latest = histogram->get_standard_price_info();
            if (step == 4) {
              CASE_EXPECT_TRUE(latest == nullptr);
            } else {
              CASE_EXPECT_TRUE(latest != nullptr);
              if (latest) {
                CASE_EXPECT_EQ(step < 3 ? 91 : 93, latest->total_standard_price().standard_price());
              }
            }
            CASE_EXPECT_EQ(step < 3, histogram->get_standard_price_info(100) != nullptr);
            index_access::flush_index(*replica);
            const int64_t counts[] = {10, 10, 30, 7};
            CASE_EXPECT_EQ(counts[step - 1], replica->get_stored_index_hot_sale().deal_count);
          }
          // A reply for the previous pool must not reach the new pool or a forwarding caller.
          atfw::trade::SSTradeProductHistogramPullRsp stale;
          CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY,
                         RPC_AWAIT_CODE_RESULT(histogram->pull_from_main_internal(ctx, stale, 1)));
          CASE_EXPECT_EQ(5, calls);
          CASE_EXPECT_EQ(0, stale.product_standard_price_infos_size());
          CASE_EXPECT_TRUE(histogram->get_standard_price_info() == nullptr);
          CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(histogram->pull(ctx)));
          const auto* current = histogram->get_standard_price_info();
          CASE_EXPECT_TRUE(current != nullptr);
          if (current) {
            CASE_EXPECT_EQ(96, current->total_standard_price().standard_price());
            index_access::flush_index(*replica);
            CASE_EXPECT_EQ(60, replica->get_stored_index_hot_sale().deal_count);
          }
          RPC_RETURN_CODE(0);
        });
    const auto result = test.wait(task, std::chrono::seconds{5});
    CASE_EXPECT_TRUE(result.task_exited);
    CASE_EXPECT_FALSE(result.hard_timed_out);
    CASE_EXPECT_EQ(0, result.result_code);

    using clock = atfw::util::time::time_utility;
    const auto offset = clock::get_global_now_offset();
    auto restore = gsl::finally([offset] { clock::set_global_now_offset(offset); });
    clock::set_global_now_offset(offset + std::chrono::seconds{6});
    const auto delayed =
        test.run_task("pull_before_takeover", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
          atfw::trade::SSTradeProductHistogramPullRsp response;
          RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(histogram->pull_from_main_internal(ctx, response, 0)));
        });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
    while (old_primary == 0 && std::chrono::steady_clock::now() < deadline && test.pump_once() >= 0) {
    }
    CASE_EXPECT_NE(0U, old_primary);

    // 副本刚升主就收到新结算，历史仍在有效期内，也必须从数据库更新。
    primary.add_label("hpa_scaling_ready", "0");
    CASE_EXPECT_TRUE(test.discovery().add_node(primary) != nullptr);
    add_local_index_node(test);
    index_access::reload(manager, false);
    CASE_EXPECT_TRUE(replica->with_main_index_slot());
    CASE_EXPECT_TRUE(histogram == manager.get_product_histogram(key));
    manager.mark_product_histogram_db_new_data(key);
    test.db().register_message_type<PROJECT_NAMESPACE_ID::table_trade_product_histogram>();
    using record = PROJECT_NAMESPACE_ID::table_trade_product_price_pool;
    int reads = 0;
    auto read = rpc::db::table_trade_product_price_pool::mock::get_all(
        [&](rpc::context&, const record&, std::vector<std::pair<uint64_t, record>>&,
            rpc::unit_test::db_mock_meta&) -> rpc::result_code_type {
          ++reads;
          RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND);
        });
    atfw::trade::SSTradeProductHistogramPullReq body;
    *body.mutable_trade_product_key() = key;
    const auto reply = request<actions::task_action_product_histogram_replicated_pull_main>(
        test, packer::get_full_name_of_product_histogram_replicated_pull_main(), body, 7);
    CASE_EXPECT_EQ(0, reply.result_code());
    CASE_EXPECT_EQ(1, reads);
    CASE_EXPECT_EQ(0, reply.product_standard_price_infos_size());

    // 旧主的迟到回包不能恢复新主已确认清空的快照。
    auto resume = dispatcher_make_default<dispatcher_resume_data_type>();
    resume.sequence = old_primary;
    resume.message.message_type = reinterpret_cast<uintptr_t>(&old_primary);
    CASE_EXPECT_EQ(0, rpc::custom_resume(old_primary, resume));
    CASE_EXPECT_EQ(0, test.wait(delayed, std::chrono::seconds{3}).result_code);
    CASE_EXPECT_EQ(7, calls);
    CASE_EXPECT_TRUE(histogram->get_standard_price_info() == nullptr);
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, hot_sale_reindexes_corrected_and_cleared_histograms) {
  with_price_runtime(true, [](atfw::testing::runtime& test, global_index_manager& manager) {
    using record = PROJECT_NAMESPACE_ID::table_trade_product_price_pool;
    add_local_index_node(test);
    logic_config::me()->mutable_logic_cfg()->mutable_trade()->set_sales_order_slot_count(1);
    load_price_config(test, "index-hot-sale-history", {{80, 149, 10}});
    CASE_EXPECT_EQ(0, manager.init());
    const auto key = make_product_key();
    auto product = index_access::install(manager, key, true);
    auto histogram = index_access::histogram(manager, key);
    CASE_EXPECT_TRUE(!!histogram);
    if (!histogram) {
      return;
    }

    const auto cycle = std::chrono::system_clock::to_time_t(atfw::util::time::time_utility::now());
    atfw::trade::trade_product_distribution_order_detail detail;
    *detail.mutable_product_key() = key;
    detail.set_order_type(kOrderType);
    detail.set_order_slot_id(atfw::trade_api::get_sales_slot_id(key, 0));
    detail.set_order_slot_data_version(1);
    detail.set_cycle_id(cycle);
    detail.mutable_cycle_begin_time()->set_seconds(cycle);
    detail.mutable_cycle_end_time()->set_seconds(cycle + 60);
    detail.mutable_order_deal_statistics()->set_deal_count(3);
    auto* price = detail.mutable_price_pool()->mutable_total_standard_price();
    price->mutable_timestamp()->set_seconds(cycle);
    price->set_standard_price(100);
    product->merge_order_slot(detail);

    atfw::trade::SSTradeConditionIndexReq body;
    body.set_slot_id(atfw::trade_api::get_index_main_slot(key));
    body.mutable_query()->set_area_code(kArea);
    body.mutable_query()->set_trade_market_id(kMarket);
    body.mutable_query()->set_order_type(kOrderType);
    body.mutable_query()->mutable_hot_sale_rule()->set_count(2);
    uint64_t sequence = 0;
    auto check = [&](int64_t expected) {
      index_access::flush_index(*product);
      const auto response = request<actions::task_action_condition_index>(
          test, packer::get_full_name_of_condition_index(), body, ++sequence);
      CASE_EXPECT_EQ(0, response.result_code());
      const auto& result = response.search_result().hot_sale_result();
      CASE_EXPECT_EQ(1, result.info_size());
      if (result.info_size() == 1) {
        CASE_EXPECT_EQ(expected, result.info(0).extra_info().sale_count());
      }
    };
    check(3);

    int reads = 0;
    auto read = rpc::db::table_trade_product_price_pool::mock::get_all(
        [&](rpc::context&, const record& db_key, std::vector<std::pair<uint64_t, record>>& records,
            rpc::unit_test::db_mock_meta&) -> rpc::result_code_type {
          CASE_EXPECT_EQ(kProduct, db_key.product_id());
          ++reads;
          if (reads == 3) {
            RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT);
          }
          if (reads == 4) {
            RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND);
          }
          records.emplace_back(0, db_key);
          auto& entry = records.back().second;
          entry.set_timestamp(cycle - 60);
          auto* summary = entry.mutable_product_metric_blob_data()->mutable_product_standard_price_summary();
          summary->set_version(reads);
          summary->mutable_total_standard_price()->mutable_timestamp()->set_seconds(entry.timestamp());
          summary->mutable_total_standard_price()->set_total_count(10LL * reads);
          RPC_RETURN_CODE(0);
        });
    for (int count : {10, 20, 20, 3, 50}) {
      auto task = test.run_task("hot_sale_histogram", std::chrono::seconds{3},
                                [&](rpc::context& ctx) { return histogram->pull(ctx); });
      const auto done = test.wait(task, std::chrono::seconds{5});
      CASE_EXPECT_TRUE(done.task_exited);
      CASE_EXPECT_EQ(reads == 3 ? PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT : 0, done.result_code);
      check(count);
    }
    CASE_EXPECT_EQ(5, reads);
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, settlement_during_history_read_survives_the_reply_and_a_failed_refresh) {
  with_price_runtime(true, [](atfw::testing::runtime& test, global_index_manager& manager) {
    using record = PROJECT_NAMESPACE_ID::table_trade_product_price_pool;
    using clock = atfw::util::time::time_utility;
    const auto offset = clock::get_global_now_offset();
    auto restore = gsl::finally([offset] { clock::set_global_now_offset(offset); });
    add_local_index_node(test);
    load_price_config(test, "index-history-notify", {{80, 149, 10}});
    CASE_EXPECT_EQ(0, manager.init());
    const auto key = make_product_key();
    index_access::install(manager, key, true);
    test.db().register_message_type<PROJECT_NAMESPACE_ID::table_trade_product_histogram>();
    const auto cycle = clock::get_now();
    int reads = 0;
    auto read = rpc::db::table_trade_product_price_pool::mock::get_all(
        [&](rpc::context&, const record& db_key, std::vector<std::pair<uint64_t, record>>& records,
            rpc::unit_test::db_mock_meta&) -> rpc::result_code_type {
          ++reads;
          if (reads == 2) {
            RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT);
          }
          records.emplace_back(0, db_key);
          auto& entry = records.back().second;
          entry.set_timestamp(reads == 1 ? cycle - 60 : cycle);
          auto* summary = entry.mutable_product_metric_blob_data()->mutable_product_standard_price_summary();
          summary->set_version(reads);
          auto* price = summary->mutable_total_standard_price();
          price->mutable_timestamp()->set_seconds(entry.timestamp());
          price->set_standard_price(reads == 1 ? 100 : 120);
          if (reads == 1) {
            // 旧快照已生成、读库还未返回时，订单服通知了下一期结算。
            manager.mark_product_histogram_db_new_data(key);
          }
          RPC_RETURN_CODE(0);
        });

    atfw::trade::SSTradeProductHistogramPullReq body;
    *body.mutable_trade_product_key() = key;
    for (int step = 1; step <= 4; ++step) {
      clock::set_global_now_offset(offset + std::chrono::seconds{step * 6});
      const auto reply = request<actions::task_action_product_histogram_replicated_pull_main>(
          test, packer::get_full_name_of_product_histogram_replicated_pull_main(), body, step);
      CASE_EXPECT_EQ(step == 2 ? PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT : 0, reply.result_code());
      CASE_EXPECT_EQ(1, reply.product_standard_price_infos_size());
      if (reply.product_standard_price_infos_size() == 1) {
        const auto& price = reply.product_standard_price_infos(0).total_standard_price();
        CASE_EXPECT_EQ(step < 3 ? 100 : 120, price.standard_price());
      }
      CASE_EXPECT_EQ(step < 4 ? step : 3, reads);
    }
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, late_history_read_cannot_replace_a_newer_settlement) {
  with_price_runtime(true, [](atfw::testing::runtime& test, global_index_manager& manager) {
    using record = PROJECT_NAMESPACE_ID::table_trade_product_price_pool;
    using clock = atfw::util::time::time_utility;
    const auto offset = clock::get_global_now_offset();
    auto restore = gsl::finally([offset] { clock::set_global_now_offset(offset); });
    add_local_index_node(test);
    load_price_config(test, "index-history-reordered", {{80, 149, 10}});
    CASE_EXPECT_EQ(0, manager.init());
    const auto key = make_product_key();
    index_access::install(manager, key, true);
    auto histogram = index_access::histogram(manager, key);
    CASE_EXPECT_TRUE(!!histogram);
    if (!histogram) {
      return;
    }
    const auto cycle = clock::get_now();
    task_type_trait::id_type reader = 0;
    int reads = 0;
    auto read = rpc::db::table_trade_product_price_pool::mock::get_all(
        [&](rpc::context& ctx, const record& db_key, std::vector<std::pair<uint64_t, record>>& records,
            rpc::unit_test::db_mock_meta&) -> rpc::result_code_type {
          const auto version = ++reads;
          if (version == 6) {
            RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT);
          }
          if (version % 2 == 1) {
            reader = ctx.get_task_context().task_id;
            auto options = dispatcher_make_default<dispatcher_await_options>();
            options.sequence = reader;
            CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(rpc::custom_wait(ctx, &reader, options)));
            if (version == 1) {
              RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND);
            }
          }
          records.emplace_back(0, db_key);
          auto& entry = records.back().second;
          entry.set_timestamp(cycle);
          auto* summary = entry.mutable_product_metric_blob_data()->mutable_product_standard_price_summary();
          summary->set_version(version);
          summary->mutable_total_standard_price()->mutable_timestamp()->set_seconds(cycle);
          RPC_RETURN_CODE(0);
        });
    auto pull = [&] {
      clock::set_global_now_offset(offset + std::chrono::seconds{(reads + 1) * 6});
      return test.run_task("read_price_history", std::chrono::seconds{3},
                           [&](rpc::context& ctx) { return histogram->pull(ctx); });
    };
    // 旧空结果和旧版本都不能覆盖先返回的同周期修正。
    // 最后一组后发请求超时，先发请求的有效结果仍然可以使用。
    for (int expected : {2, 4, 6}) {
      reader = 0;
      const auto first = pull();
      CASE_EXPECT_NE(0U, reader);
      const auto second = pull();
      CASE_EXPECT_EQ(expected == 6 ? PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT : 0,
                     test.wait(second, std::chrono::seconds{3}).result_code);
      auto resume = dispatcher_make_default<dispatcher_resume_data_type>();
      resume.sequence = reader;
      resume.message.message_type = reinterpret_cast<uintptr_t>(&reader);
      CASE_EXPECT_EQ(0, rpc::custom_resume(reader, resume));
      CASE_EXPECT_EQ(0, test.wait(first, std::chrono::seconds{3}).result_code);
      CASE_EXPECT_EQ(expected, reads);
      const auto* latest = histogram->get_standard_price_info();
      CASE_EXPECT_TRUE(latest != nullptr);
      if (latest) {
        CASE_EXPECT_EQ(expected == 6 ? 5 : expected, latest->version());
      }
    }
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, histogram_cleanup_retries_a_failed_read_and_removes_only_expired_list_entries) {
  with_price_runtime(true, [](atfw::testing::runtime& test, global_index_manager&) {
    using clock = atfw::util::time::time_utility;
    using record = PROJECT_NAMESPACE_ID::table_trade_product_histogram;
    const auto offset = clock::get_global_now_offset();
    auto restore = gsl::finally([offset] { clock::set_global_now_offset(offset); });
    load_price_config(test, "index-histogram-cleanup", {{80, 149, 10}});
    test.db().register_message_type<PROJECT_NAMESPACE_ID::table_trade_product_price_pool>();
    auto histogram = atfw::util::memory::make_strong_rc<product_histogram>(make_product_key(), true);
    int reads = 0;
    std::vector<uint64_t> removed;
    auto read = rpc::db::table_trade_product_histogram::mock::get_all(
        [&](rpc::context&, const record& key, std::vector<std::pair<uint64_t, record>>& records,
            rpc::unit_test::db_mock_meta&) -> rpc::result_code_type {
          CASE_EXPECT_EQ(kArea, key.area_code());
          CASE_EXPECT_EQ(kMarket, key.trade_market_id());
          CASE_EXPECT_EQ(kProduct, key.trade_product_id());
          if (++reads == 1) {
            RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_TIMEOUT);
          }
          // Keep the latest five distinct cycles, regardless of their storage order.
          for (int cycle : {70, 10, 30, 20, 60, 50, 10, 40}) {
            records.emplace_back(100 + records.size(), key);
            records.back().second.set_timestamp(cycle);
          }
          RPC_RETURN_CODE(0);
        });
    auto erase = rpc::db::table_trade_product_histogram::mock::remove_by_index(
        [&](rpc::context&, const record&, gsl::span<const uint64_t> indexes,
            rpc::unit_test::db_mock_meta&) -> rpc::result_code_type {
          removed.insert(removed.end(), indexes.begin(), indexes.end());
          RPC_RETURN_CODE(0);
        });
    auto refresh = [&] {
      auto task = test.run_task("histogram_refresh", std::chrono::seconds{3},
                                [&](rpc::context& ctx) { return histogram->maybe_update(ctx, true); });
      auto done = test.wait(task, std::chrono::seconds{5});
      CASE_EXPECT_TRUE(done.task_exited);
      CASE_EXPECT_EQ(0, done.result_code);
    };
    refresh();
    refresh();
    CASE_EXPECT_EQ(1, reads);
    CASE_EXPECT_TRUE(removed.empty());
    clock::set_global_now_offset(offset + std::chrono::seconds{11});
    refresh();
    CASE_EXPECT_EQ(2, reads);
    std::sort(removed.begin(), removed.end());
    CASE_EXPECT_TRUE((removed == std::vector<uint64_t>{101, 103, 106}));
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, histogram_prunes_expired_and_repeated_cycles_with_one_read_per_pull) {
  with_price_runtime(true, [](atfw::testing::runtime& test, global_index_manager&) {
    load_price_config(test, "index-histogram", {{80, 149, 10}});
    using table = PROJECT_NAMESPACE_ID::table_trade_product_price_pool;
    test.db().register_message_type<table>();
    auto histogram = atfw::util::memory::make_strong_rc<product_histogram>(make_product_key(), true);
    int reads = 0;
    std::vector<size_t> batches;
    auto storage = test.db().mock_table("table_trade_product_price_pool");
    storage.on(atfw::testing::mock_db::op_type::kl_get_all, [&](atfw::testing::db_table_context&) {
      ++reads;
      return false;
    });
    storage.on(atfw::testing::mock_db::op_type::kl_remove_by_index, [&](atfw::testing::db_table_context& call) {
      batches.push_back(call.list_index.size());
      return false;
    });
    auto task = test.run_task(
        "index_histogram_cleanup", std::chrono::seconds{3}, [&](rpc::context& ctx) -> rpc::result_code_type {
          auto append = [&](int64_t cycle, int64_t price, int64_t version = 1) -> rpc::result_code_type {
            rpc::shared_message<table> record{ctx};
            const auto environment = logic_config::me()->get_deployment_environment_name();
            record->set_deployment_environment(environment.data(), environment.size());
            record->set_area_code(kArea);
            record->set_pool_id(kMarket);
            record->set_product_id(kProduct);
            record->set_timestamp(cycle);
            auto* summary = record->mutable_product_metric_blob_data()->mutable_product_standard_price_summary();
            summary->set_version(version);
            auto* total = summary->mutable_total_standard_price();
            total->mutable_timestamp()->set_seconds(cycle);
            total->set_standard_price(price);
            RPC_RETURN_CODE(
                RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_product_price_pool::add(ctx, std::move(record))));
          };
          // 140 - 60 = 80，窗口起点保留 70。周期 10 有两条记录，第一批最多删除六条。
          for (int cycle : {10, 20, 30, 40, 50, 60, 70, 140, 150, 10}) {
            CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(append(cycle, 100)));
          }
          for (int pass = 1; pass <= 3; ++pass) {
            CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(histogram->pull(ctx)));
            CASE_EXPECT_EQ(pass, reads);
            CASE_EXPECT_EQ(pass == 1 ? 1U : 2U, batches.size());
            atfw::trade::SSTradeProductHistogramPullRsp response;
            histogram->get_product_calculate_pool_by_cycle(0, true, response);
            CASE_EXPECT_EQ(3, response.product_standard_price_infos_size());
            CASE_EXPECT_TRUE(histogram->get_standard_price_info(70) != nullptr);
            CASE_EXPECT_TRUE(histogram->get_standard_price_info(140) != nullptr);
            CASE_EXPECT_TRUE(histogram->get_standard_price_info(150) != nullptr);
          }
          const auto query = [&](int64_t cycle, int count, int64_t expected) {
            atfw::trade::SSTradeProductHistogramPullRsp response;
            histogram->get_product_calculate_pool_by_cycle(cycle, true, response);
            CASE_EXPECT_EQ(count, response.product_standard_price_infos_size());
            if (count == 1 && response.product_standard_price_infos_size() == 1) {
              CASE_EXPECT_EQ(expected,
                             response.product_standard_price_infos(0).total_standard_price().timestamp().seconds());
            }
          };
          query(69, 0, 0);
          query(70, 1, 70);
          query(100, 1, 70);
          query(140, 1, 140);
          query(149, 1, 140);
          query(150, 3, 0);
          query(151, 3, 0);
          CASE_EXPECT_TRUE((batches == std::vector<size_t>{6, 1}));
          CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(append(90, 100)));
          CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(append(110, 120)));
          CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(append(120, 120)));
          CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(histogram->pull(ctx)));
          CASE_EXPECT_EQ(4, reads);
          CASE_EXPECT_TRUE((batches == std::vector<size_t>{6, 1, 2}));
          std::vector<rpc::db::table_trade_product_price_pool::table_trade_product_price_pool_list_message> saved;
          CASE_EXPECT_EQ(
              0, RPC_AWAIT_CODE_RESULT(rpc::db::table_trade_product_price_pool::get_all(
                     ctx, logic_config::me()->get_deployment_environment_name(), kArea, kMarket, kProduct, saved)));
          std::vector<int64_t> retained;
          for (const auto& entry : saved) {
            if (entry.message) {
              retained.push_back((**entry.message).timestamp());
            }
          }
          std::sort(retained.begin(), retained.end());
          CASE_EXPECT_TRUE((retained == std::vector<int64_t>{70, 110, 140, 150}));

          // A repeated cycle can be returned in either version order.
          CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(append(160, 130, 5)));
          CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(append(160, 90, 4)));
          CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(append(170, 95, 6)));
          CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(append(170, 135, 7)));
          CASE_EXPECT_EQ(0, RPC_AWAIT_CODE_RESULT(histogram->pull(ctx)));
          for (int64_t cycle : {160, 170}) {
            const auto* price = histogram->get_standard_price_info(cycle);
            CASE_EXPECT_TRUE(price != nullptr);
            if (price) {
              CASE_EXPECT_EQ(cycle == 160 ? 130 : 135, price->total_standard_price().standard_price());
            }
          }
          RPC_RETURN_CODE(0);
        });
    const auto result = test.wait(task, std::chrono::seconds{5});
    CASE_EXPECT_TRUE(result.task_exited);
    CASE_EXPECT_FALSE(result.hard_timed_out);
    CASE_EXPECT_EQ(0, result.result_code);
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, last_slot_move_out_drops_query_indexes_until_product_returns) {
  with_primary_product([](atfw::testing::runtime& test, global_index_manager& manager, product_distribution& product) {
    const auto& key = product.get_product_key();
    atfw::trade::SSTradeConditionIndexReq body;
    body.set_slot_id(atfw::trade_api::get_index_main_slot(key));
    auto& query = *body.mutable_query();
    query.set_area_code(key.area_code());
    query.set_trade_market_id(key.trade_market_id());
    query.set_order_type(kOrderType);
    query.mutable_hot_sale_rule()->set_count(2);
    query.add_custom_search_rule()->set_count(2);
    auto& custom = *query.add_custom_search_rule();
    custom.set_count(2);
    custom.set_sequence(1);
    add_condition(*custom.mutable_filter_rule()->mutable_product_rule(), 10, {1});

    uint64_t sequence = 0;
    auto check_queries = [&](int expected) {
      const auto response = request<actions::task_action_condition_index>(
          test, packer::get_full_name_of_condition_index(), body, ++sequence);
      CASE_EXPECT_EQ(0, response.result_code());
      const auto& result = response.search_result();
      CASE_EXPECT_EQ(expected, result.hot_sale_result().info_size());
      CASE_EXPECT_EQ(2, result.custom_search_result_size());
      for (const auto& search : result.custom_search_result()) {
        CASE_EXPECT_EQ(expected, search.info_size());
      }
    };

    index_access::update(product, 2, 100, {{10, {1}}});
    check_queries(1);
    product.on_index_slot_move_inout({}, true);
    check_queries(1);

    auto& config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
    const auto previous = config.available_area_code();
    auto restore = gsl::finally([&] { *config.mutable_available_area_code() = previous; });
    config.clear_available_area_code();
    index_access::reload(manager, false);
    check_queries(0);

    // 在延迟清理前迁回，排序键完全相同的商品也要重新入索引。
    add_local_index_node(test);
    index_access::reload(manager, false);
    CASE_EXPECT_TRUE(manager.get_product_distribution(kOrderType, key).get() == &product);
    CASE_EXPECT_TRUE(product.with_main_index_slot());
    check_queries(0);
    index_access::update(product, 2, 100, {{10, {1}}});
    check_queries(1);
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, histogram_cache_requires_registered_product_and_releases_empty_group) {
  with_primary_product([](atfw::testing::runtime&, global_index_manager& manager, product_distribution& primary) {
    const auto key = primary.get_product_key();
    auto missing = key;
    missing.set_trade_product_id(kProduct + 1);
    CASE_EXPECT_TRUE(!index_access::histogram(manager, missing));
    CASE_EXPECT_TRUE(!manager.get_product_histogram(missing));
    auto histogram = index_access::histogram(manager, key);
    CASE_EXPECT_TRUE(!!histogram);
    if (!histogram) {
      return;
    }
    auto watcher = histogram->weak_from_this();
    histogram.reset();

    // 主槽接管副本时会暂存上个周期，整组迁出后备份和迟到的同步都不能重建缓存。
    primary.on_index_slot_move_inout({}, true);
    atfw::trade::trade_product_distribution_summary late;
    late.set_order_type(kOrderType);
    *late.mutable_product_key() = key;
    late.set_cycle_id(123);
    late.set_summary_version(1);
    late.set_summary_ready(true);
    primary.merge_order_slot(late);
    CASE_EXPECT_EQ(123, primary.get_cycle_id(kCurrent));
    primary.on_index_slot_move_inout({atfw::trade_api::get_index_main_slot(key)}, false);
    auto& config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
    const auto previous = config.available_area_code();
    auto restore = gsl::finally([&] { *config.mutable_available_area_code() = previous; });
    config.clear_available_area_code();
    index_access::reload(manager, false);
    CASE_EXPECT_FALSE(primary.with_main_index_slot());
    CASE_EXPECT_FALSE(primary.with_replicate_index_slot());
    CASE_EXPECT_EQ(0, primary.get_cycle_id(kCurrent));
    primary.merge_order_slot(late);
    CASE_EXPECT_EQ(0, primary.get_cycle_id(kCurrent));
    CASE_EXPECT_TRUE(!index_access::histogram(manager, key));
    // 正常迁移窗口内保留分组，延迟任务丢失时由周期检查补清理。
    index_access::check_leaks(manager);
    CASE_EXPECT_TRUE(!!watcher.lock());
    index_access::cancel_cleanup(manager);
    index_access::check_leaks(manager);
    CASE_EXPECT_TRUE(!watcher.lock());
    CASE_EXPECT_TRUE(!manager.get_product_distribution(kOrderType, key));
  });
}

static void add_range(atfw::trade::trade_product_distribution_order_detail& detail, int64_t low, int64_t high,
                      int64_t tickets, int64_t items) {
  auto& range = *detail.add_price_ranges();
  range.set_lowest_price(low);
  range.set_highest_price(high);
  range.set_order_ticket_count(tickets);
  range.set_item_count(items);
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, auction_minimum_drives_product_search_and_recommendations_without_ranges) {
  with_primary_product<atfw::trade::DTradeOrderTicketMeta::kAuctionOrder>(
      [](atfw::testing::runtime& test, global_index_manager& manager, product_distribution& primary) {
        const auto key = primary.get_product_key();
        const auto type = primary.get_order_type();
        const auto cycle = std::chrono::system_clock::to_time_t(atfw::util::time::time_utility::now());
        atfw::trade::trade_product_standard_price_info price;
        price.mutable_timestamp()->set_seconds(cycle);
        price.set_standard_price(kStandardPrice);
        auto pool = primary.get_price_pool();
        CASE_EXPECT_TRUE(pool->merge(price));
        const auto count = atfw::trade_api::get_auction_slot_count(key);
        CASE_EXPECT_TRUE(count >= 2);
        if (count < 2) {
          return;
        }
        std::vector<atfw::trade::trade_product_distribution_order_detail> slots(count);
        auto apply = [&](size_t index, int64_t minimum) {
          auto& detail = slots[index];
          detail.set_order_type(type);
          *detail.mutable_product_key() = key;
          detail.set_order_slot_id(atfw::trade_api::get_auction_slot_id(key, index));
          detail.set_order_slot_data_version(detail.order_slot_data_version() + 1);
          detail.set_cycle_id(cycle);
          detail.mutable_cycle_begin_time()->set_seconds(cycle);
          detail.mutable_cycle_end_time()->set_seconds(
              cycle + std::chrono::duration_cast<std::chrono::seconds>(kCycleDuration).count());
          detail.mutable_product_single_price_statistics()->set_min_price(minimum);
          primary.merge_order_slot(detail);
        };
        auto check = [&](int64_t minimum) {
          CASE_EXPECT_TRUE(index_access::flush_index(primary));
          atfw::trade::trade_product_distribution_summary summary;
          primary.dump(summary, true, true, cycle);
          CASE_EXPECT_TRUE(summary.summary_ready());
          CASE_EXPECT_EQ(0, summary.summary_price_ranges_size());
          CASE_EXPECT_EQ(0, summary.summary_price_percentage_size());
          CASE_EXPECT_EQ(minimum, summary.product_single_price_statistics().min_price());
          CASE_EXPECT_EQ(minimum, primary.get_stored_index_search().lowest_price);
          CASE_EXPECT_EQ(minimum > 0, primary.get_stored_index_hot_sale().has_order);
          CASE_EXPECT_EQ(minimum, primary.get_stored_index_custom_index().index.lowest_price);
          return summary;
        };
        apply(0, 130);
        apply(1, 180);
        for (size_t i = 2; i < count; ++i) {
          apply(i, 0);
        }
        const auto initial = check(130);
        atfw::trade::SSTradeConditionIndexReq request_body;
        request_body.set_slot_id(atfw::trade_api::get_index_main_slot(key));
        request_body.set_ttl(kMaxTtl);
        auto& query = *request_body.mutable_query();
        query.set_area_code(kArea);
        query.set_trade_market_id(kMarket);
        query.set_order_type(type);
        query.mutable_hot_sale_rule()->set_count(2);
        auto& search = *query.add_custom_search_rule();
        search.set_count(2);
        auto& rule = *search.mutable_filter_rule()->mutable_product_rule();
        rule.set_min_price(130);
        rule.set_max_price(130);
        uint64_t sequence = 0;
        auto verify_query = [&](int64_t minimum, int matches) {
          const auto response = request<actions::task_action_condition_index>(
              test, packer::get_full_name_of_condition_index(), request_body, ++sequence);
          CASE_EXPECT_EQ(0, response.result_code());
          const auto& result = response.search_result();
          CASE_EXPECT_EQ(1, result.hot_sale_result().info_size());
          if (result.hot_sale_result().info_size() == 1) {
            const auto& info = result.hot_sale_result().info(0);
            CASE_EXPECT_EQ(minimum, info.basic_info().lowest_price());
            CASE_EXPECT_EQ(kStandardPrice, info.basic_info().standard_price());
            CASE_EXPECT_EQ(minimum, info.extra_info().lowest_price());
            CASE_EXPECT_EQ(minimum > 0, info.extra_info().has_order());
            CASE_EXPECT_EQ(minimum * PROJECT_NAMESPACE_ID::config::EN_GCC_PERCENT_BASE / kStandardPrice,
                           info.extra_info().recommend_score());
          }
          CASE_EXPECT_EQ(1, result.custom_search_result_size());
          if (result.custom_search_result_size() == 1) {
            CASE_EXPECT_EQ(matches, result.custom_search_result(0).info_size());
          }

          atfw::trade::SSTradeBatchGetBasicIndexReq batch;
          *batch.add_trade_product_key() = key;
          batch.set_slot_id(request_body.slot_id());
          batch.set_order_type(type);
          const auto basic = request<actions::task_action_batch_fetch_product_distribution>(
              test, packer::get_full_name_of_batch_fetch_product_distribution(), batch, ++sequence);
          CASE_EXPECT_EQ(0, basic.result_code());
          CASE_EXPECT_EQ(1, basic.info_size());
          if (basic.info_size() == 1) {
            CASE_EXPECT_EQ(minimum > 0 ? minimum : -1, basic.info(0).lowest_price());
            CASE_EXPECT_EQ(kStandardPrice, basic.info(0).standard_price());
          }
        };
        verify_query(130, 1);
        apply(0, 200);
        check(180);
        verify_query(180, 0);
        apply(1, 120);
        check(120);
        verify_query(120, 0);

        // 先处理 reload 重新绑定价格池产生的刷新，再单独验证移除最低价槽位。
        auto& config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
        const auto previous_count = config.auction_order_slot_count();
        auto restore = gsl::finally([&] { config.set_auction_order_slot_count(previous_count); });
        primary.reload(reload_mode::kSlotsOnly);
        index_access::flush_index(primary);
        config.set_auction_order_slot_count(1);
        primary.reload(reload_mode::kSlotsOnly);
        check(200);
        product_price_pool_access::bind(primary, pool);
        index_access::flush_index(primary);
        verify_query(200, 0);
        apply(0, 0);
        const auto empty = check(0);
        verify_query(0, 0);

        // 拍卖最低价不受 ValidPrice 表的整型范围限制。
        constexpr auto limit = std::numeric_limits<int64_t>::max();
        apply(0, limit - 1);
        price.set_standard_price(limit);
        CASE_EXPECT_TRUE(pool->merge(price));
        CASE_EXPECT_TRUE(index_access::flush_index(primary));
        CASE_EXPECT_EQ(999, primary.get_stored_index_search().recommend_score);
        price.set_standard_price(kStandardPrice);
        CASE_EXPECT_TRUE(pool->merge(price));
        CASE_EXPECT_TRUE(index_access::flush_index(primary));
        CASE_EXPECT_EQ(limit, primary.get_stored_index_search().recommend_score);

        auto replica = index_access::install(manager, key, false, type);
        replica->merge_order_slot(initial);
        CASE_EXPECT_TRUE(index_access::flush_index(*replica));
        verify_query(130, 1);
        replica->merge_order_slot(empty);
        CASE_EXPECT_TRUE(index_access::flush_index(*replica));
        verify_query(0, 0);
      });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, price_pool_orders_wide_timestamps_and_evicts_the_oldest) {
  atfw::trade::DTradeStandardPriceKey key;
  key.set_area_code(kArea);
  key.set_trade_product_id(kProduct);
  key.set_price_pool_id(kMarket);
  product_price_pool pool(key);
  atfw::trade::trade_product_standard_price_info price;
  price.set_standard_price(97);
  constexpr int64_t latest = 253402300799;  // 9999-12-31 23:59:59 UTC
  CASE_EXPECT_FALSE(pool.merge(price));
  CASE_EXPECT_TRUE(pool.get_standard_price_info(0) == nullptr);
  for (const auto cycle : {latest, int64_t{1}, latest - 1, latest - 2}) {
    price.mutable_timestamp()->set_seconds(cycle);
    CASE_EXPECT_TRUE(pool.merge(price));
  }
  CASE_EXPECT_EQ(latest, pool.get_latest_cycle_id());
  CASE_EXPECT_TRUE(pool.is_cycle_ready(latest - 2));
  CASE_EXPECT_FALSE(pool.is_cycle_ready(1));
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, delayed_order_slot_cannot_roll_back_a_corrected_price) {
  with_primary_product([](atfw::testing::runtime&, global_index_manager&, product_distribution& primary) {
    const auto& key = primary.get_product_key();
    CASE_EXPECT_TRUE(atfw::trade_api::get_sales_slot_count(key) >= 2);
    const auto cycle = std::chrono::system_clock::to_time_t(atfw::util::time::time_utility::now());
    const auto duration = std::chrono::duration_cast<std::chrono::seconds>(kCycleDuration).count();
    auto apply = [&](int64_t start, size_t slot, int64_t version, int64_t value) {
      atfw::trade::trade_product_distribution_order_detail detail;
      *detail.mutable_product_key() = key;
      detail.set_order_type(primary.get_order_type());
      detail.set_order_slot_id(atfw::trade_api::get_sales_slot_id(key, slot));
      detail.set_order_slot_data_version(1);
      detail.set_cycle_id(start);
      detail.mutable_cycle_begin_time()->set_seconds(start);
      detail.mutable_cycle_end_time()->set_seconds(start + duration);
      detail.mutable_order_deal_statistics()->set_deal_count(1);
      auto& summary = *detail.mutable_price_pool();
      summary.set_version(version);
      summary.mutable_total_standard_price()->mutable_timestamp()->set_seconds(start);
      summary.mutable_total_standard_price()->set_standard_price(value);
      primary.merge_order_slot(detail);
    };
    // 首次结算前，其他分片可能仍在使用配置默认价。
    apply(cycle, 0, 0, 80);
    apply(cycle, 0, 1, 97);
    apply(cycle, 1, 0, 80);
    atfw::trade::trade_product_distribution_summary first;
    primary.dump(first, true, true, cycle);
    CASE_EXPECT_EQ(97, first.price_pool().standard_price());
    CASE_EXPECT_EQ(2, first.summary_deal_stat().deal_count());

    apply(cycle, 0, 11, 97);
    apply(cycle, 0, 13, 103);
    // 同价也要记录新版本。另一分片的新成交仍需合并，但不能回退价格。
    apply(cycle, 0, 15, 103);
    apply(cycle, 1, 14, 99);
    atfw::trade::trade_product_distribution_summary snapshot;
    primary.dump(snapshot, true, true, cycle);
    CASE_EXPECT_EQ(2, snapshot.summary_deal_stat().deal_count());
    CASE_EXPECT_EQ(103, snapshot.price_pool().standard_price());

    apply(cycle - duration, 0, 10, 81);
    snapshot.Clear();
    primary.dump(snapshot, true, true, cycle - duration);
    CASE_EXPECT_EQ(81, snapshot.price_pool().standard_price());
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, late_auction_minimum_updates_the_cycle_still_serving_queries) {
  with_primary_product<atfw::trade::DTradeOrderTicketMeta::kAuctionOrder>(
      [](atfw::testing::runtime&, global_index_manager&, product_distribution& primary) {
        const auto& key = primary.get_product_key();
        const auto count = atfw::trade_api::get_auction_slot_count(key);
        CASE_EXPECT_GT(count, 0U);
        const auto duration = std::chrono::duration_cast<std::chrono::seconds>(kCycleDuration).count();
        const auto current = std::chrono::system_clock::to_time_t(atfw::util::time::time_utility::now());
        const auto previous = current - duration;
        atfw::trade::trade_product_standard_price_info price;
        price.set_standard_price(kStandardPrice);
        price.mutable_timestamp()->set_seconds(previous);
        CASE_EXPECT_TRUE(primary.get_price_pool()->merge(price));

        auto apply = [&](int64_t cycle, size_t slot, int64_t version, int64_t minimum) {
          atfw::trade::trade_product_distribution_order_detail detail;
          *detail.mutable_product_key() = key;
          detail.set_order_type(primary.get_order_type());
          detail.set_order_slot_id(atfw::trade_api::get_auction_slot_id(key, slot));
          detail.set_order_slot_data_version(version);
          detail.set_cycle_id(cycle);
          detail.mutable_cycle_begin_time()->set_seconds(cycle);
          detail.mutable_cycle_end_time()->set_seconds(cycle + duration);
          detail.mutable_product_single_price_statistics()->set_min_price(minimum);
          primary.merge_order_slot(detail);
        };
        for (size_t i = 0; i < count; ++i) {
          apply(previous, i, 1, 150);
        }
        CASE_EXPECT_TRUE(index_access::flush_index(primary));
        CASE_EXPECT_EQ(150, primary.get_stored_index_search().lowest_price);

        // 新周期仍在等基准价，上一周期迟到的最低价仍影响对外查询。
        for (size_t i = 0; i < count; ++i) {
          apply(current, i, 1, 200);
        }
        index_access::flush_index(primary);
        CASE_EXPECT_EQ(previous, primary.get_cycle_id(kCurrent));
        apply(previous, 0, 2, 120);
        CASE_EXPECT_TRUE(index_access::flush_index(primary));
        CASE_EXPECT_EQ(120, primary.get_stored_index_search().lowest_price);
        CASE_EXPECT_EQ(120, primary.get_stored_index_hot_sale().lowest_price);
        CASE_EXPECT_EQ(120, primary.get_stored_index_custom_index().index.lowest_price);

        price.mutable_timestamp()->set_seconds(current);
        CASE_EXPECT_TRUE(primary.get_price_pool()->merge(price));
        CASE_EXPECT_TRUE(index_access::flush_index(primary));
        CASE_EXPECT_EQ(current, primary.get_cycle_id(kCurrent));
        apply(previous, 0, 3, 100);
        CASE_EXPECT_FALSE(index_access::flush_index(primary));
        CASE_EXPECT_EQ(200, primary.get_stored_index_search().lowest_price);
      });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, standard_price_query_waits_for_matching_order_cycle) {
  with_primary_product([](atfw::testing::runtime& test, global_index_manager&, product_distribution& primary) {
    const auto& key = primary.get_product_key();
    const auto cycle = std::chrono::system_clock::to_time_t(atfw::util::time::time_utility::now());
    atfw::trade::trade_product_standard_price_info price;
    price.mutable_timestamp()->set_seconds(cycle);
    price.set_standard_price(kStandardPrice);
    CASE_EXPECT_TRUE(primary.get_price_pool()->merge(price));

    atfw::trade::SSTradeIndexQueryStandardPriceReq query;
    query.set_slot_id(atfw::trade_api::get_index_main_slot(key));
    query.mutable_query()->set_area_code(key.area_code());
    query.mutable_query()->set_trade_market_id(key.trade_market_id());
    auto& rule = *query.mutable_query()->add_batch_query_standard_price_rule();
    rule.set_order_type(kOrderType);
    rule.set_count(1);
    rule.set_callback_sequence(6);
    auto check = [&](uint64_t sequence, int expected_count) {
      const auto response = request<actions::task_action_query_standard_price>(
          test, packer::get_full_name_of_query_standard_price(), query, sequence);
      CASE_EXPECT_EQ(0, response.result_code());
      CASE_EXPECT_EQ(1, response.result().query_standard_price_result_size());
      if (response.result().query_standard_price_result_size() == 1) {
        const auto& page = response.result().query_standard_price_result(0);
        CASE_EXPECT_EQ(6, page.callback_sequence());
        CASE_EXPECT_EQ(expected_count, page.basic_info_size());
        CASE_EXPECT_FALSE(page.has_more());
        if (page.basic_info_size() == 1) {
          CASE_EXPECT_EQ(key.trade_product_id(), page.basic_info(0).trade_product_key().trade_product_id());
          CASE_EXPECT_EQ(kStandardPrice, page.basic_info(0).standard_price());
          CASE_EXPECT_EQ(cycle, page.basic_info(0).timestamp().seconds());
        }
      }
    };

    // 冷启动时基础信息可读，批量查询仍需对应周期的挂单快照。
    atfw::trade::DTradeMarketProductBasicIndexInfo basic;
    primary.dump(basic);
    CASE_EXPECT_EQ(kStandardPrice, basic.standard_price());
    check(1, 0);
    atfw::trade::trade_product_distribution_order_detail detail;
    detail.set_order_type(kOrderType);
    *detail.mutable_product_key() = key;
    detail.set_order_slot_data_version(1);
    detail.set_cycle_id(cycle);
    detail.mutable_cycle_begin_time()->set_seconds(cycle);
    detail.mutable_cycle_end_time()->set_seconds(
        cycle + std::chrono::duration_cast<std::chrono::seconds>(kCycleDuration).count());
    for (size_t slot = 0; slot < atfw::trade_api::get_sales_slot_count(key); ++slot) {
      detail.set_order_slot_id(atfw::trade_api::get_sales_slot_id(key, slot));
      primary.merge_order_slot(detail);
    }
    check(2, 1);
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, deal_count_recovers_after_slot_totals_exceed_int64) {
  with_primary_product([](atfw::testing::runtime& test, global_index_manager&, product_distribution& primary) {
    auto unbind = bind_price_config(test);
    load_price_config(test, "index-deal-totals", {{80, 149, 10}});
    const auto& key = primary.get_product_key();
    const auto slots = atfw::trade_api::get_sales_slot_count(key);
    CASE_EXPECT_TRUE(slots >= 2);
    if (slots < 2) {
      return;
    }
    const auto cycle = std::chrono::system_clock::to_time_t(atfw::util::time::time_utility::now());
    atfw::trade::trade_product_standard_price_info price;
    price.mutable_timestamp()->set_seconds(cycle);
    price.set_standard_price(kStandardPrice);
    CASE_EXPECT_TRUE(primary.get_price_pool()->merge(price));
    auto update = [&](size_t slot, int64_t version, int64_t count, int32_t premium) {
      atfw::trade::trade_product_distribution_order_detail detail;
      detail.set_order_type(kOrderType);
      *detail.mutable_product_key() = key;
      detail.set_order_slot_id(atfw::trade_api::get_sales_slot_id(key, slot));
      detail.set_order_slot_data_version(version);
      detail.set_cycle_id(cycle);
      detail.mutable_cycle_begin_time()->set_seconds(cycle);
      detail.mutable_cycle_end_time()->set_seconds(
          cycle + std::chrono::duration_cast<std::chrono::seconds>(kCycleDuration).count());
      detail.mutable_order_deal_statistics()->set_deal_count(count);
      detail.mutable_order_deal_statistics()->set_max_premium_price_rate(premium);
      primary.merge_order_slot(detail);
    };
    auto check = [&](int64_t count, int32_t premium) {
      atfw::trade::trade_product_distribution_summary summary;
      primary.dump(summary, true, false, cycle);
      CASE_EXPECT_TRUE(summary.summary_ready());
      CASE_EXPECT_EQ(count, summary.summary_deal_stat().deal_count());
      CASE_EXPECT_EQ(premium, summary.summary_deal_stat().max_premium_price_rate());
    };
    for (size_t index = 0; index < slots; ++index) {
      update(index, 1, 0, 0);
    }
    constexpr auto limit = std::numeric_limits<int64_t>::max();
    update(0, 2, limit - 2, 30);
    update(1, 2, 2, 10);
    check(limit, 30);
    update(1, 3, 9, 10);
    check(limit, 30);
    // 最大溢价下降时会重新汇总所有分片，仍要保留饱和值。
    update(0, 3, limit - 2, 5);
    check(limit, 10);
    update(0, 4, 3, 5);
    check(12, 10);
    update(0, 5, limit - 1, 5);
    check(limit, 10);
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, price_ranges_follow_slot_changes_and_removals) {
  with_primary_product([](atfw::testing::runtime& test, global_index_manager& manager, product_distribution& primary) {
    auto unbind = bind_price_config(test);
    load_price_config(test, "index-overlapping-prices", {{80, 149, 10}, {105, 125, 21}});
    const auto& key = primary.get_product_key();
    const auto cycle = std::chrono::system_clock::to_time_t(atfw::util::time::time_utility::now());
    atfw::trade::trade_product_standard_price_info price;
    price.mutable_timestamp()->set_seconds(cycle);
    price.set_standard_price(kStandardPrice);
    CASE_EXPECT_TRUE(primary.get_price_pool()->merge(price));

    const auto slots = atfw::trade_api::get_sales_slot_count(key);
    CASE_EXPECT_TRUE(slots >= 2);
    if (slots < 2) {
      return;
    }
    std::vector<atfw::trade::trade_product_distribution_order_detail> data(slots);
    for (size_t index = 0; index < slots; ++index) {
      auto& detail = data[index];
      detail.set_order_type(kOrderType);
      *detail.mutable_product_key() = key;
      detail.set_order_slot_id(atfw::trade_api::get_sales_slot_id(key, index));
      detail.set_order_slot_data_version(1);
      detail.set_cycle_id(cycle);
      detail.mutable_cycle_begin_time()->set_seconds(cycle);
      detail.mutable_cycle_end_time()->set_seconds(
          cycle + std::chrono::duration_cast<std::chrono::seconds>(kCycleDuration).count());
    }
    add_range(data[0], 100, 109, 1, 4);
    add_range(data[0], 120, 129, 1, 5);
    add_range(data[1], 100, 109, 2, 8);
    for (const auto& detail : data) {
      primary.merge_order_slot(detail);
    }
    CASE_EXPECT_EQ(cycle, primary.get_cycle_id(kCurrent));

    auto snapshot = [&] {
      atfw::trade::trade_product_distribution_summary summary;
      primary.dump(summary, true, false, cycle);
      return summary;
    };
    const auto initial = snapshot();
    CASE_EXPECT_TRUE(initial.summary_ready());
    CASE_EXPECT_EQ(2, initial.summary_price_ranges_size());
    CASE_EXPECT_EQ(2, initial.summary_price_percentage_size());
    if (initial.summary_price_ranges_size() != 2 || initial.summary_price_percentage_size() != 2) {
      return;
    }
    CASE_EXPECT_EQ(100, initial.summary_price_ranges(0).lowest_price());
    CASE_EXPECT_EQ(109, initial.summary_price_ranges(0).highest_price());
    CASE_EXPECT_EQ(3, initial.summary_price_ranges(0).order_ticket_count());
    CASE_EXPECT_EQ(12, initial.summary_price_ranges(0).item_count());
    CASE_EXPECT_EQ(750, initial.summary_price_percentage(0).percentage());
    CASE_EXPECT_EQ(4, initial.summary_price_percentage(1).accmulate_count());
    CASE_EXPECT_EQ(1000, initial.summary_price_percentage(1).percentage());

    atfw::trade::SSTradeIndexGetReq query;
    *query.mutable_trade_product_key() = key;
    query.set_slot_id(atfw::trade_api::get_index_main_slot(key));
    query.set_order_type(kOrderType);
    const auto response = request<actions::task_action_fetch_product_histogram_distribution>(
        test, packer::get_full_name_of_fetch_product_histogram_distribution(), query, 20);
    CASE_EXPECT_EQ(0, response.result_code());
    CASE_EXPECT_EQ(100, response.info().basic_info().lowest_price());
    CASE_EXPECT_EQ(2, response.info().on_sale_size());
    if (response.info().on_sale_size() == 2) {
      CASE_EXPECT_EQ(109, response.info().on_sale(0).highest_price());
      CASE_EXPECT_EQ(12, response.info().on_sale(0).item_count());
      CASE_EXPECT_EQ(120, response.info().on_sale(1).lowest_price());
    }

    auto& changed = data[1];
    auto apply = [&] {
      changed.set_order_slot_data_version(changed.order_slot_data_version() + 1);
      primary.merge_order_slot(changed);
      return snapshot();
    };
    changed.mutable_price_ranges(0)->set_highest_price(114);
    const auto rejected = apply();
    CASE_EXPECT_TRUE(rejected.summary_version() > initial.summary_version());
    CASE_EXPECT_EQ(2, rejected.summary_price_ranges_size());
    if (rejected.summary_price_ranges_size() != 2) {
      return;
    }
    CASE_EXPECT_EQ(109, rejected.summary_price_ranges(0).highest_price());
    CASE_EXPECT_EQ(1, rejected.summary_price_ranges(0).order_ticket_count());
    const auto unchanged = apply();
    CASE_EXPECT_EQ(rejected.summary_version(), unchanged.summary_version());

    // 配置行相交时，保持各自的完整档位。
    changed.clear_price_ranges();
    add_range(changed, 105, 125, 2, 3);
    const auto overlapping = apply();
    CASE_EXPECT_EQ(3, overlapping.summary_price_ranges_size());
    if (overlapping.summary_price_ranges_size() != 3) {
      return;
    }
    CASE_EXPECT_EQ(100, overlapping.summary_price_ranges(0).lowest_price());
    CASE_EXPECT_EQ(109, overlapping.summary_price_ranges(0).highest_price());
    CASE_EXPECT_EQ(105, overlapping.summary_price_ranges(1).lowest_price());
    CASE_EXPECT_EQ(125, overlapping.summary_price_ranges(1).highest_price());
    CASE_EXPECT_EQ(2, overlapping.summary_price_ranges(1).order_ticket_count());
    CASE_EXPECT_EQ(120, overlapping.summary_price_ranges(2).lowest_price());
    CASE_EXPECT_EQ(129, overlapping.summary_price_ranges(2).highest_price());

    // 同档跨 Slot 累加饱和后，减少数量要恢复另一 Slot 的贡献。
    changed.clear_price_ranges();
    add_range(changed, 100, 109, 2, std::numeric_limits<int64_t>::max());
    const auto saturated = apply();
    CASE_EXPECT_EQ(2, saturated.summary_price_ranges_size());
    if (saturated.summary_price_ranges_size() != 2) {
      return;
    }
    CASE_EXPECT_EQ(std::numeric_limits<int64_t>::max(), saturated.summary_price_ranges(0).item_count());
    changed.mutable_price_ranges(0)->set_item_count(3);
    const auto reduced = apply();
    CASE_EXPECT_EQ(2, reduced.summary_price_ranges_size());
    if (reduced.summary_price_ranges_size() == 2) {
      CASE_EXPECT_EQ(7, reduced.summary_price_ranges(0).item_count());
      CASE_EXPECT_EQ(3, reduced.summary_price_ranges(0).order_ticket_count());
    }

    changed.clear_price_ranges();
    const auto remaining = apply();
    CASE_EXPECT_EQ(2, remaining.summary_price_ranges_size());
    if (remaining.summary_price_ranges_size() != 2) {
      return;
    }
    CASE_EXPECT_EQ(109, remaining.summary_price_ranges(0).highest_price());
    CASE_EXPECT_EQ(4, remaining.summary_price_ranges(0).item_count());
    CASE_EXPECT_EQ(5, remaining.summary_price_ranges(1).item_count());

    data[0].set_order_slot_data_version(2);
    data[0].clear_price_ranges();
    primary.merge_order_slot(data[0]);
    const auto empty = snapshot();
    CASE_EXPECT_EQ(0, empty.summary_price_ranges_size());
    CASE_EXPECT_EQ(0, empty.summary_price_percentage_size());
    atfw::trade::DTradeMarketProductBasicIndexInfo basic;
    primary.dump(basic);
    CASE_EXPECT_EQ(0, basic.lowest_price());

    // 乱序的重复档位先归并，之后按正常顺序同步相同数据不应再增加版本。
    add_range(changed, 120, 129, 1, 3);
    add_range(changed, 80, 89, 2, 2);
    add_range(changed, 120, 129, 2, 4);
    const auto combined = apply();
    CASE_EXPECT_EQ(2, combined.summary_price_ranges_size());
    if (combined.summary_price_ranges_size() == 2) {
      CASE_EXPECT_EQ(3, combined.summary_price_ranges(1).order_ticket_count());
      CASE_EXPECT_EQ(7, combined.summary_price_ranges(1).item_count());
    }
    changed.clear_price_ranges();
    add_range(changed, 80, 89, 2, 2);
    add_range(changed, 120, 129, 3, 7);
    CASE_EXPECT_EQ(combined.summary_version(), apply().summary_version());
    changed.clear_price_ranges();

    // 两个中间档位之间移动一单，总单数不变，累计值要包含未修改的前缀。
    add_range(changed, 80, 89, 2, 2);
    add_range(changed, 100, 109, 3, 4);
    add_range(changed, 120, 129, 1, 2);
    add_range(changed, 140, 149, 4, 5);
    apply();
    changed.mutable_price_ranges(1)->set_order_ticket_count(2);
    changed.mutable_price_ranges(2)->set_order_ticket_count(2);
    const auto moved = apply();
    CASE_EXPECT_EQ(4, moved.summary_price_percentage_size());
    if (moved.summary_price_percentage_size() == 4) {
      CASE_EXPECT_EQ(200, moved.summary_price_percentage(0).percentage());
      CASE_EXPECT_EQ(4, moved.summary_price_percentage(1).accmulate_count());
      CASE_EXPECT_EQ(400, moved.summary_price_percentage(1).percentage());
      CASE_EXPECT_EQ(600, moved.summary_price_percentage(2).percentage());
      CASE_EXPECT_EQ(1000, moved.summary_price_percentage(3).percentage());
    }
    changed.mutable_price_ranges(1)->set_item_count(7);
    const auto items = apply();
    CASE_EXPECT_TRUE(items.summary_version() > moved.summary_version());
    CASE_EXPECT_EQ(4, items.summary_price_ranges_size());
    if (items.summary_price_ranges_size() == 4) {
      CASE_EXPECT_EQ(7, items.summary_price_ranges(1).item_count());
    }

    // 无效的扩展区间和已撤销的档位均不参与累计。
    changed.mutable_price_ranges(1)->set_highest_price(149);
    changed.mutable_price_ranges()->DeleteSubrange(2, 2);
    const auto expanded = apply();
    CASE_EXPECT_EQ(1, expanded.summary_price_ranges_size());
    CASE_EXPECT_EQ(1, expanded.summary_price_percentage_size());
    if (expanded.summary_price_ranges_size() == 1 && expanded.summary_price_percentage_size() == 1) {
      CASE_EXPECT_EQ(89, expanded.summary_price_ranges(0).highest_price());
      CASE_EXPECT_EQ(2, expanded.summary_price_ranges(0).order_ticket_count());
      CASE_EXPECT_EQ(1000, expanded.summary_price_percentage(0).percentage());
      CASE_EXPECT_EQ(2, expanded.summary_price_percentage(0).accmulate_count());
    }

    // 累计单数超过协议上限时，占比仍按实际单数计算。两个档位相差一单，不能舍入为 500。
    constexpr auto limit = std::numeric_limits<int64_t>::max();
    changed.clear_price_ranges();
    add_range(changed, 100, 109, limit - 1, limit - 1);
    add_range(changed, 120, 129, limit, limit);
    const auto large = apply();
    CASE_EXPECT_EQ(2, large.summary_price_percentage_size());
    if (large.summary_price_percentage_size() == 2) {
      CASE_EXPECT_EQ(499, large.summary_price_percentage(0).percentage());
      CASE_EXPECT_EQ(limit, large.summary_price_percentage(1).accmulate_count());
      CASE_EXPECT_EQ(1000, large.summary_price_percentage(1).percentage());
    }

    // 三档合计超出 uint64_t 时仍按比例分布，不能让前两档提前占满全部份额。
    add_range(changed, 140, 149, limit, limit);
    const auto overflow = apply();
    CASE_EXPECT_EQ(3, overflow.summary_price_percentage_size());
    if (overflow.summary_price_percentage_size() == 3) {
      CASE_EXPECT_EQ(333, overflow.summary_price_percentage(0).percentage());
      CASE_EXPECT_EQ(666, overflow.summary_price_percentage(1).percentage());
      CASE_EXPECT_EQ(1000, overflow.summary_price_percentage(2).percentage());
    }
    changed.mutable_price_ranges()->RemoveLast();

    // 撤单后累计值恢复到正常范围，后续增量更新不能受之前的饱和值影响。
    changed.mutable_price_ranges(0)->set_order_ticket_count(1);
    changed.mutable_price_ranges(0)->set_item_count(1);
    changed.mutable_price_ranges(1)->set_order_ticket_count(2);
    changed.mutable_price_ranges(1)->set_item_count(2);
    const auto small = apply();
    CASE_EXPECT_EQ(2, small.summary_price_percentage_size());
    if (small.summary_price_percentage_size() == 2) {
      CASE_EXPECT_EQ(333, small.summary_price_percentage(0).percentage());
      CASE_EXPECT_EQ(3, small.summary_price_percentage(1).accmulate_count());
    }

    // 首个 Slot 为空，移除仍有挂单的第二个 Slot 后，汇总和累计占比也应清空。
    changed.clear_price_ranges();
    add_range(changed, 90, 99, 1, 2);
    const auto before_removal = apply();
    CASE_EXPECT_EQ(1, before_removal.summary_price_ranges_size());
    primary.reload(reload_mode::kSlotsOnly);
    CASE_EXPECT_EQ(before_removal.summary_version(), snapshot().summary_version());
    auto& config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
    const auto previous_count = config.sales_order_slot_count();
    auto restore = gsl::finally([&] { config.set_sales_order_slot_count(previous_count); });
    config.set_sales_order_slot_count(1);
    primary.reload(reload_mode::kSlotsOnly);
    const auto removed = snapshot();
    CASE_EXPECT_TRUE(removed.summary_version() > before_removal.summary_version());
    CASE_EXPECT_EQ(0, removed.summary_price_ranges_size());
    CASE_EXPECT_EQ(0, removed.summary_price_percentage_size());

    // 只有价格配置变化才需要重新拉取，不能从旧汇总推断新档位。
    data[0].set_order_slot_data_version(3);
    add_range(data[0], 100, 109, 1, 4);
    primary.merge_order_slot(data[0]);
    CASE_EXPECT_EQ(1, snapshot().summary_price_ranges_size());
    // 重载会从服务发现重算归属。保持本节点负责此商品的主 Slot。
    const auto previous_areas = config.available_area_code();
    auto restore_areas = gsl::finally([&] { *config.mutable_available_area_code() = previous_areas; });
    add_local_index_node(test);
    load_price_config(test, "index-new-prices", {{80, 149, 20}});
    index_access::reload(manager, true);
    CASE_EXPECT_EQ(cycle, primary.get_cycle_id(kCurrent));
    const auto reloading = snapshot();
    CASE_EXPECT_EQ(0, reloading.summary_price_ranges_size());
    CASE_EXPECT_EQ(0, reloading.summary_price_percentage_size());
    data[0].mutable_price_ranges(0)->set_highest_price(119);
    data[0].set_order_slot_data_version(2);
    primary.merge_order_slot(data[0]);
    CASE_EXPECT_EQ(0, snapshot().summary_price_ranges_size());
    data[0].set_order_slot_data_version(3);
    primary.merge_order_slot(data[0]);
    const auto refreshed = snapshot();
    CASE_EXPECT_EQ(1, refreshed.summary_price_ranges_size());
    if (refreshed.summary_price_ranges_size() == 1) {
      CASE_EXPECT_EQ(119, refreshed.summary_price_ranges(0).highest_price());
      CASE_EXPECT_EQ(4, refreshed.summary_price_ranges(0).item_count());
    }
    index_access::reload(manager, true);
    CASE_EXPECT_EQ(refreshed.summary_version(), snapshot().summary_version());
    CASE_EXPECT_EQ(1, snapshot().summary_price_ranges_size());
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, cycle_rollover_inherits_ranges_and_freezes_only_ready_history) {
  with_primary_product([](atfw::testing::runtime& test, global_index_manager&, product_distribution& primary) {
    auto unbind = bind_price_config(test);
    load_price_config(test, "cycle-rollover", {{80, 159, 10}});
    const auto& key = primary.get_product_key();
    const auto slots = atfw::trade_api::get_sales_slot_count(key);
    CASE_EXPECT_TRUE(slots >= 2);
    if (slots < 2) {
      return;
    }
    auto replica = atfw::util::memory::make_strong_rc<product_distribution>(kOrderType, key);
    replica->reload();
    replica->on_index_slot_move_inout({}, true);
    const auto now = std::chrono::system_clock::to_time_t(atfw::util::time::time_utility::now());
    const auto duration = std::chrono::duration_cast<std::chrono::seconds>(kCycleDuration).count();
    const auto middle = now - duration;
    const auto first = middle - duration;
    auto supply_price = [&](int64_t cycle) {
      atfw::trade::trade_product_standard_price_info price;
      price.mutable_timestamp()->set_seconds(cycle);
      price.set_standard_price(kStandardPrice);
      CASE_EXPECT_TRUE(primary.get_price_pool()->merge(price));
    };
    auto merge_slot = [&](int64_t cycle, size_t index, int64_t version, int64_t low) {
      atfw::trade::trade_product_distribution_order_detail detail;
      detail.set_order_type(kOrderType);
      *detail.mutable_product_key() = key;
      detail.set_cycle_id(cycle);
      detail.mutable_cycle_begin_time()->set_seconds(cycle);
      detail.mutable_cycle_end_time()->set_seconds(cycle + duration);
      detail.set_order_slot_id(atfw::trade_api::get_sales_slot_id(key, index));
      detail.set_order_slot_data_version(version);
      if (low > 0) {
        add_range(detail, low, low + 9, 1, 2);
      }
      if (version > 1) {
        detail.mutable_order_deal_statistics()->set_deal_count(7);
      }
      primary.merge_order_slot(detail);
    };
    auto sync_cycle = [&](int64_t cycle, bool ready) {
      atfw::trade::trade_product_distribution_summary summary;
      primary.dump(summary, true, false, cycle);
      CASE_EXPECT_EQ(ready, summary.summary_ready());
      replica->merge_order_slot(summary);
    };
    auto start_cycle = [&](int64_t cycle) {
      for (size_t index = 1; index < slots; ++index) {
        merge_slot(cycle, index, 1, 0);
      }
      sync_cycle(cycle, false);
    };
    auto check_frozen = [&](int64_t cycle, int64_t low) {
      // 迟到的高版本快照撤空在售档位，成交统计仍需更新。
      merge_slot(cycle, 0, 2, 0);
      atfw::trade::trade_product_distribution_summary delayed;
      primary.dump(delayed, true, false, cycle);
      delayed.clear_summary_price_ranges();
      delayed.clear_summary_price_percentage();
      replica->merge_order_slot(delayed);
      for (auto* product : {&primary, replica.get()}) {
        CASE_EXPECT_EQ(cycle, product->get_cycle_id(kCurrent));
        CASE_EXPECT_EQ(low, product->get_lowest_price(kCurrent));
        const auto* deal = product->get_summary_deal_stat(kCurrent);
        CASE_EXPECT_TRUE(deal && deal->deal_count() == 7);
      }
    };

    supply_price(first);
    start_cycle(first);
    merge_slot(first, 0, 1, 100);
    sync_cycle(first, true);
    start_cycle(middle);
    // 槽 0 还没同步，新周期必须先继承上一周期的档位。
    CASE_EXPECT_EQ(100, primary.get_lowest_price(product_distribution::cycle_mode::kLatest));
    check_frozen(first, 100);

    supply_price(now);
    start_cycle(now);
    merge_slot(middle, 0, 1, 110);
    sync_cycle(middle, false);
    supply_price(middle);
    sync_cycle(middle, true);
    check_frozen(middle, 110);

    merge_slot(now, 0, 1, 120);
    sync_cycle(now, true);
    merge_slot(now, 0, 2, 130);
    sync_cycle(now, true);
    CASE_EXPECT_EQ(130, primary.get_lowest_price(kCurrent));
    CASE_EXPECT_EQ(130, replica->get_lowest_price(kCurrent));
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, price_reload_preserves_history_across_delayed_snapshots) {
  with_primary_product([](atfw::testing::runtime& test, global_index_manager& manager, product_distribution& primary) {
    auto unbind = bind_price_config(test);
    load_price_config(test, "cycle-original", {{80, 159, 10}});
    auto& config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
    const auto previous = config;
    auto restore = gsl::finally([&] { config = previous; });
    add_local_index_node(test);
    config.set_sales_order_slot_count(1);
    index_access::reload(manager, true);
    const auto& key = primary.get_product_key();
    const auto now = std::chrono::system_clock::to_time_t(atfw::util::time::time_utility::now());
    const auto duration = std::chrono::duration_cast<std::chrono::seconds>(kCycleDuration).count();
    const auto history = now - duration;
    const auto latest = product_distribution::cycle_mode::kLatest;
    auto replica = atfw::util::memory::make_strong_rc<product_distribution>(kOrderType, key);
    replica->reload();
    replica->on_index_slot_move_inout({}, true);
    auto snapshot = [&](int64_t cycle) {
      atfw::trade::trade_product_distribution_summary summary;
      primary.dump(summary, true, false, cycle);
      return summary;
    };
    atfw::trade::trade_product_distribution_order_detail detail;
    detail.set_order_type(kOrderType);
    *detail.mutable_product_key() = key;
    detail.set_order_slot_data_version(1);
    add_range(detail, 100, 109, 2, 4);
    auto set_cycle = [&](int64_t cycle) {
      detail.set_cycle_id(cycle);
      detail.mutable_cycle_begin_time()->set_seconds(cycle);
      detail.mutable_cycle_end_time()->set_seconds(cycle + duration);
    };
    set_cycle(history);
    // 已经迁走的槽位不能仅凭一条迟到消息创建周期。
    const auto slot = atfw::trade_api::get_sales_slot_id(key, 0);
    detail.set_order_slot_id(slot == 1 ? 2 : 1);
    primary.merge_order_slot(detail);
    CASE_EXPECT_EQ(0, primary.get_cycle_id(latest));
    detail.set_order_slot_id(slot);
    for (auto cycle : {history, now}) {
      set_cycle(cycle);
      atfw::trade::trade_product_standard_price_info price;
      price.mutable_timestamp()->set_seconds(cycle);
      price.set_standard_price(kStandardPrice);
      CASE_EXPECT_TRUE(primary.get_price_pool()->merge(price));
      primary.merge_order_slot(detail);
      const auto summary = snapshot(cycle);
      CASE_EXPECT_TRUE(summary.summary_ready());
      replica->merge_order_slot(summary);
      CASE_EXPECT_EQ(cycle, primary.get_cycle_id(latest));
      CASE_EXPECT_EQ(cycle, replica->get_cycle_id(latest));
    }

    // 另一个副本跨周期前只收到价格池，完整的历史快照在换表后才送达。
    auto pending = atfw::util::memory::make_strong_rc<product_distribution>(kOrderType, key);
    pending->reload();
    pending->on_index_slot_move_inout({}, true);
    atfw::trade::trade_product_distribution_summary pool_only;
    primary.dump(pool_only, false, true, history);
    pending->merge_order_slot(pool_only);
    pending->merge_order_slot(snapshot(now));

    load_price_config(test, "cycle-changed", {{80, 159, 20}});
    index_access::reload(manager, true);
    replica->reload(reload_mode::kSlotsOnly, true);
    pending->reload(reload_mode::kSlotsOnly, true);
    auto check_history = [&] {
      for (auto* product : {&primary, replica.get()}) {
        CASE_EXPECT_EQ(history, product->get_cycle_id(kCurrent));
        CASE_EXPECT_EQ(100, product->get_lowest_price(kCurrent));
        CASE_EXPECT_EQ(0, product->get_lowest_price(latest));
        const auto* percentage = product->get_summary_price_percentage(kCurrent);
        CASE_EXPECT_TRUE(percentage && percentage->size() == 1 && percentage->begin()->second.accmulate_count() == 2);
      }
    };
    check_history();
    set_cycle(history);
    detail.set_order_slot_data_version(2);
    detail.mutable_order_deal_statistics()->set_deal_count(7);
    primary.merge_order_slot(detail);
    const auto delayed = snapshot(history);
    CASE_EXPECT_EQ(7, delayed.summary_deal_stat().deal_count());
    replica->merge_order_slot(delayed);
    pending->merge_order_slot(delayed);
    CASE_EXPECT_EQ(history, pending->get_cycle_id(kCurrent));
    CASE_EXPECT_EQ(100, pending->get_lowest_price(kCurrent));
    check_history();

    set_cycle(now);
    detail.mutable_price_ranges(0)->set_highest_price(119);
    primary.merge_order_slot(detail);
    replica->merge_order_slot(snapshot(now));
    for (auto* product : {&primary, replica.get()}) {
      CASE_EXPECT_EQ(now, product->get_cycle_id(kCurrent));
      const auto* prices = product->get_summary_price_stat_by_price(kCurrent);
      CASE_EXPECT_TRUE(prices && prices->size() == 1 && prices->begin()->second.highest_price() == 119);
    }
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, first_history_snapshot_after_price_reload_uses_previous_ranges) {
  with_primary_product([](atfw::testing::runtime& test, global_index_manager& manager, product_distribution& primary) {
    auto unbind = bind_price_config(test);
    load_price_config(test, "late-original", {{80, 159, 10}});
    auto& config = *logic_config::me()->mutable_logic_cfg()->mutable_trade();
    const auto previous = config;
    auto restore = gsl::finally([&] { config = previous; });
    add_local_index_node(test);
    config.set_sales_order_slot_count(2);
    index_access::reload(manager, true);
    const auto& key = primary.get_product_key();
    const auto now = std::chrono::system_clock::to_time_t(atfw::util::time::time_utility::now());
    const auto duration = std::chrono::duration_cast<std::chrono::seconds>(kCycleDuration).count();
    const auto history = now - duration;
    atfw::trade::trade_product_distribution_order_detail detail;
    detail.set_order_type(kOrderType);
    *detail.mutable_product_key() = key;
    detail.set_order_slot_data_version(1);
    auto merge_slots = [&](int64_t cycle) {
      detail.set_cycle_id(cycle);
      detail.mutable_cycle_begin_time()->set_seconds(cycle);
      detail.mutable_cycle_end_time()->set_seconds(cycle + duration);
      for (size_t index = 0; index < atfw::trade_api::get_sales_slot_count(key); ++index) {
        detail.set_order_slot_id(atfw::trade_api::get_sales_slot_id(key, index));
        primary.merge_order_slot(detail);
      }
      atfw::trade::trade_product_distribution_summary result;
      primary.dump(result, true, false, cycle);
      return result;
    };
    for (auto cycle : {history, now}) {
      atfw::trade::trade_product_standard_price_info price;
      price.mutable_timestamp()->set_seconds(cycle);
      price.set_standard_price(kStandardPrice);
      CASE_EXPECT_TRUE(primary.get_price_pool()->merge(price));
    }
    // 市场尚未收到任何在售快照。相同规则再次加载也不应覆盖上次实际变更。
    load_price_config(test, "late-changed", {{80, 159, 20}});
    index_access::reload(manager, true);
    load_price_config(test, "late-unchanged", {{80, 159, 20}});
    index_access::reload(manager, true);

    // 旧周期首次出现，两槽都要补齐。只符合新表的档位不能混入历史。
    add_range(detail, 100, 109, 1, 2);
    add_range(detail, 120, 139, 3, 6);
    auto delayed = merge_slots(history);
    CASE_EXPECT_TRUE(delayed.summary_ready());
    auto replica = atfw::util::memory::make_strong_rc<product_distribution>(kOrderType, key);
    replica->reload();
    replica->on_index_slot_move_inout({}, true);
    replica->merge_order_slot(delayed);
    auto check_history = [&] {
      for (auto* product : {&primary, replica.get()}) {
        CASE_EXPECT_EQ(history, product->get_cycle_id(kCurrent));
        const auto* prices = product->get_summary_price_stat_by_price(kCurrent);
        CASE_EXPECT_TRUE(prices && prices->size() == 1 && prices->begin()->first == 100 &&
                         prices->begin()->second.highest_price() == 109 &&
                         prices->begin()->second.order_ticket_count() == 2);
      }
    };
    check_history();
    detail.set_order_slot_data_version(2);
    detail.mutable_price_ranges(0)->set_order_ticket_count(2);
    detail.mutable_order_deal_statistics()->set_deal_count(1);
    delayed = merge_slots(history);
    CASE_EXPECT_EQ(2, delayed.summary_deal_stat().deal_count());
    replica->merge_order_slot(delayed);
    check_history();

    // 跨越换表时刻的在统计周期仍使用新表。
    const auto current = merge_slots(now);
    CASE_EXPECT_TRUE(current.summary_ready());
    replica->merge_order_slot(current);
    CASE_EXPECT_EQ(120, primary.get_lowest_price(kCurrent));
    CASE_EXPECT_EQ(120, replica->get_lowest_price(kCurrent));
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, replica_prefers_ready_cycles_and_compares_versions_within_each_cycle) {
  with_primary_product([](atfw::testing::runtime& test, global_index_manager&, product_distribution& product) {
    auto unbind = bind_price_config(test);
    load_price_config(test, "replica-history", {{80, 159, 10}});
    const auto latest = product_distribution::cycle_mode::kLatest;
    const auto now = std::chrono::system_clock::to_time_t(atfw::util::time::time_utility::now());
    const auto duration = std::chrono::duration_cast<std::chrono::seconds>(kCycleDuration).count();
    auto summary = [&](int64_t cycle, int64_t version, bool ready) {
      atfw::trade::trade_product_distribution_summary data;
      *data.mutable_product_key() = product.get_product_key();
      data.set_order_type(kOrderType);
      data.set_cycle_id(cycle);
      data.mutable_cycle_begin_time()->set_seconds(cycle);
      data.mutable_cycle_end_time()->set_seconds(cycle + duration);
      data.set_summary_version(version);
      data.set_summary_ready(ready);
      if (ready) {
        auto* range = data.add_summary_price_ranges();
        range->set_lowest_price(100);
        range->set_highest_price(109);
        range->set_order_ticket_count(1);
        range->set_item_count(1);
      }
      return data;
    };
    product.on_index_slot_move_inout({}, true);
    product.merge_order_slot(summary(now, 100, true));
    product.on_index_slot_move_inout({atfw::trade_api::get_index_main_slot(product.get_product_key())}, false);
    CASE_EXPECT_EQ(100, product.get_lowest_price(kCurrent));
    CASE_EXPECT_EQ(0, product.get_lowest_price(latest));
    product.reload(reload_mode::kSlotsOnly, true);
    CASE_EXPECT_EQ(100, product.get_lowest_price(kCurrent));

    // 订单槽位尚未补齐就再次切主，仍应返回最后一次就绪的副本快照。
    product.on_index_slot_move_inout({}, true);
    product.on_index_slot_move_inout({atfw::trade_api::get_index_main_slot(product.get_product_key())}, false);
    CASE_EXPECT_EQ(100, product.get_lowest_price(kCurrent));
    CASE_EXPECT_EQ(100, product.get_summary_version(kCurrent));
    CASE_EXPECT_EQ(0, product.get_lowest_price(latest));

    product.on_index_slot_move_inout({}, false);
    product.on_index_slot_move_inout({}, true);
    const auto oldest = now - (2 * duration);
    product.merge_order_slot(summary(oldest, 100, true));
    product.reload(reload_mode::kSlotsOnly, true);
    CASE_EXPECT_EQ(100, product.get_lowest_price(kCurrent));
    auto pending = summary(now, 2, false);
    pending.mutable_price_pool()->mutable_timestamp()->set_seconds(now);
    pending.mutable_price_pool()->set_standard_price(kStandardPrice + 1);
    product.merge_order_slot(pending);
    product.merge_order_slot(summary(now - duration, 99, false));
    CASE_EXPECT_EQ(now, product.get_cycle_id(latest));
    CASE_EXPECT_EQ(oldest, product.get_cycle_id(kCurrent));
    // 基准价使用最新价格，挂单统计与时间仍取最近就绪的周期。
    atfw::trade::DTradeMarketProductBasicIndexInfo basic;
    product.dump(basic);
    CASE_EXPECT_EQ(kStandardPrice + 1, basic.standard_price());
    CASE_EXPECT_EQ(100, basic.lowest_price());
    CASE_EXPECT_EQ(oldest, basic.timestamp().seconds());
    CASE_EXPECT_EQ(oldest + duration, basic.next_update_standard_price_time().seconds());
    CASE_EXPECT_EQ(100, basic.summary_version());
    product.merge_order_slot(summary(now, 2, true));
    CASE_EXPECT_EQ(2, product.get_summary_version(latest));
    CASE_EXPECT_EQ(now, product.get_cycle_id(kCurrent));
    product.merge_order_slot(summary(now, 1, false));
    CASE_EXPECT_EQ(2, product.get_summary_version(latest));
    product.merge_order_slot(summary(oldest - duration, 101, true));
    CASE_EXPECT_EQ(now, product.get_cycle_id(latest));

    // 同版本重发仍可更新价格池，之后的完整快照可以撤掉全部档位。
    auto repeated = summary(now, 2, true);
    repeated.mutable_price_pool()->mutable_timestamp()->set_seconds(now);
    repeated.mutable_price_pool()->set_standard_price(kStandardPrice);
    product.merge_order_slot(repeated);
    const auto* pool = product.get_price_pool_standard_price_info(kCurrent);
    CASE_EXPECT_TRUE(pool && pool->standard_price() == kStandardPrice);
    auto stale = summary(now, 1, true);
    stale.mutable_price_pool()->mutable_timestamp()->set_seconds(now);
    stale.mutable_price_pool()->set_standard_price(kStandardPrice + 2);
    product.merge_order_slot(stale);
    product.dump(basic);
    CASE_EXPECT_EQ(kStandardPrice, basic.standard_price());
    CASE_EXPECT_EQ(2, basic.summary_version());
    repeated.set_summary_version(3);
    repeated.clear_summary_price_ranges();
    product.merge_order_slot(repeated);
    CASE_EXPECT_EQ(0, product.get_lowest_price(kCurrent));
    const auto* percentage = product.get_summary_price_percentage(kCurrent);
    CASE_EXPECT_TRUE(percentage && percentage->empty());
  });
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization)
CASE_TEST(trade_index, order_sync_load_and_heartbeat_repair_the_replica) {
  atfw::testing::runtime test;
  const bool started = start_runtime(test);
  CASE_EXPECT_TRUE(started);
  auto& manager = *global_index_manager::me();
  auto cleanup = gsl::finally([&test, &manager] {
    trade_index_action_test_access::clear(manager, kArea);
    logic_config::me()->set_server_instance_config_loader(nullptr);
    if (test.is_running()) {
      CASE_EXPECT_EQ(0, test.stop());
    }
  });
  if (!started) {
    return;
  }
  CASE_EXPECT_EQ(0, manager.init());
  const auto key = make_product_key();
  auto unbind = bind_price_config(test);
  load_price_config(test, "index-replica-prices", {{200, 319, 20}});
  auto primary = trade_index_action_test_access::install(manager, key, true);
  const auto cycle = std::chrono::system_clock::to_time_t(atfw::util::time::time_utility::now());
  atfw::trade::trade_product_standard_price_info price;
  price.mutable_timestamp()->set_seconds(cycle);
  price.set_standard_price(kStandardPrice);
  CASE_EXPECT_TRUE(primary->get_price_pool()->merge(price));

  atfw::trade::SSTradeProductDistributionOrderSlotChangeSync order_sync;
  CASE_EXPECT_TRUE(invoke<actions::task_action_sync_product_distribution_order_slot>(
      test, packer::get_full_name_of_sync_product_distribution_order_slot(), order_sync, 1));
  CASE_EXPECT_EQ(0, primary->get_cycle_id(kCurrent));
  CASE_EXPECT_EQ(0U, test.transport().outbound_count());
  for (size_t index = 0; index < atfw::trade_api::get_sales_slot_count(key); ++index) {
    auto* detail = order_sync.add_product_order_slot();
    detail->set_order_type(kOrderType);
    *detail->mutable_product_key() = key;
    detail->set_order_slot_id(atfw::trade_api::get_sales_slot_id(key, index));
    detail->set_order_slot_data_version(1);
    detail->set_cycle_id(cycle);
    detail->mutable_cycle_begin_time()->set_seconds(cycle);
    detail->mutable_cycle_end_time()->set_seconds(
        cycle + std::chrono::duration_cast<std::chrono::seconds>(kCycleDuration).count());
    if (index == 0) {
      detail->mutable_order_deal_statistics()->set_deal_count(7);
      add_range(*detail, 200, 219, 3, 7);
    }
  }
  CASE_EXPECT_TRUE(invoke<actions::task_action_sync_product_distribution_order_slot>(
      test, packer::get_full_name_of_sync_product_distribution_order_slot(), order_sync, 2));
  CASE_EXPECT_EQ(0U, test.transport().outbound_count());
  CASE_EXPECT_EQ(cycle, primary->get_cycle_id(kCurrent));

  atfw::trade::SSTradeProductDistributionLoadReq load;
  auto* requested = load.add_product_index_key();
  requested->set_order_type(kOrderType);
  *requested->mutable_product_key() = key;
  requested->set_cycle_id(cycle);
  requested->set_need_summary(true);
  auto* missing = load.add_product_index_key();
  *missing = *requested;
  missing->set_cycle_id(cycle - 1);
  const auto load_result = request<actions::task_action_load_product_distribution>(
      test, packer::get_full_name_of_load_product_distribution(), load, 3);
  CASE_EXPECT_EQ(PROJECT_NAMESPACE_ID::EN_ERR_TRADE_INDEX_SERVICE_SLOT_NOT_READY, load_result.result_code());
  CASE_EXPECT_EQ(1, load_result.product_summary_size());
  if (load_result.product_summary_size() != 1) {
    return;
  }
  const auto& full_summary = load_result.product_summary(0);
  CASE_EXPECT_TRUE(full_summary.summary_ready());
  CASE_EXPECT_EQ(7, full_summary.summary_deal_stat().deal_count());
  CASE_EXPECT_EQ(1, full_summary.summary_price_ranges_size());
  if (full_summary.summary_price_ranges_size() == 1) {
    CASE_EXPECT_EQ(219, full_summary.summary_price_ranges(0).highest_price());
  }

  atfw::trade::SSTradeProductDistributionHeartbeatSync heartbeat;
  auto* version = heartbeat.add_product_hearteat();
  *version->mutable_product_index_key() = *requested;
  version->set_summary_version(full_summary.summary_version());
  version->set_price_pool_cycle_id(cycle);
  const auto heartbeat_method = packer::get_full_name_of_heartbeat_product_distribution();
  const auto sync_method = packer::get_full_name_of_sync_product_distribution_replicate();
  auto match_sync = [sync_method](const atfw::SSMsgHead& head) {
    return head.has_rpc_stream() && head.rpc_stream().rpc_name() == sync_method;
  };
  auto sent_count = test.transport().outbound_count();
  CASE_EXPECT_TRUE(invoke<actions::task_action_heartbeat_product_distribution>(test, heartbeat_method, heartbeat, 4));
  CASE_EXPECT_EQ(sent_count, test.transport().outbound_count());

  version->set_summary_version(full_summary.summary_version() - 1);
  CASE_EXPECT_TRUE(invoke<actions::task_action_heartbeat_product_distribution>(test, heartbeat_method, heartbeat, 5));
  atfw::trade::SSTradeProductDistributionReplicateChangeSync full_sync;
  CASE_EXPECT_EQ(1U, read_messages(test, full_sync, match_sync));
  CASE_EXPECT_EQ(1, full_sync.product_summary_size());
  if (full_sync.product_summary_size() != 1) {
    return;
  }
  CASE_EXPECT_FALSE(full_sync.product_summary(0).has_price_pool());
  CASE_EXPECT_EQ(7, full_sync.product_summary(0).summary_deal_stat().deal_count());

  version->set_summary_version(full_summary.summary_version());
  version->set_price_pool_cycle_id(0);
  CASE_EXPECT_TRUE(invoke<actions::task_action_heartbeat_product_distribution>(test, heartbeat_method, heartbeat, 6));
  atfw::trade::SSTradeProductDistributionReplicateChangeSync price_sync;
  CASE_EXPECT_EQ(2U, read_messages(test, price_sync, match_sync));
  CASE_EXPECT_EQ(sent_count + 2, test.transport().outbound_count());
  CASE_EXPECT_EQ(1, price_sync.product_summary_size());
  if (price_sync.product_summary_size() != 1) {
    return;
  }
  CASE_EXPECT_EQ(0, price_sync.product_summary(0).summary_version());
  CASE_EXPECT_TRUE(price_sync.product_summary(0).has_price_pool());

  version->set_price_pool_cycle_id(cycle);
  CASE_EXPECT_TRUE(invoke<actions::task_action_heartbeat_product_distribution>(test, heartbeat_method, heartbeat, 7));
  CASE_EXPECT_EQ(sent_count + 2, test.transport().outbound_count());

  auto replica = trade_index_action_test_access::install(manager, key, false);
  // 空价格档的累计占比不能在副本上单独留下。
  auto* summary = full_sync.mutable_product_summary(0);
  auto* invalid = summary->add_summary_price_ranges();
  invalid->set_lowest_price(220);
  invalid->set_highest_price(259);
  invalid->set_order_ticket_count(5);
  invalid->set_item_count(9);
  summary->mutable_summary_price_percentage(0)->set_percentage(375);
  auto* empty_range = summary->add_summary_price_ranges();
  empty_range->set_lowest_price(300);
  empty_range->set_highest_price(319);
  auto* empty_percentage = summary->add_summary_price_percentage();
  empty_percentage->set_min_price(300);
  empty_percentage->set_accmulate_count(3);
  CASE_EXPECT_TRUE(invoke<actions::task_action_sync_product_distribution_replicate>(test, sync_method, full_sync, 8));
  CASE_EXPECT_TRUE(invoke<actions::task_action_sync_product_distribution_replicate>(test, sync_method, price_sync, 9));
  auto* stale = full_sync.mutable_product_summary(0);
  stale->set_summary_version(stale->summary_version() - 1);
  stale->set_summary_ready(false);
  stale->clear_summary_price_ranges();
  stale->clear_summary_price_percentage();
  stale->mutable_summary_deal_stat()->set_deal_count(11);
  CASE_EXPECT_TRUE(invoke<actions::task_action_sync_product_distribution_replicate>(test, sync_method, full_sync, 10));
  const auto* prices = replica->get_summary_price_stat_by_price(kCurrent);
  CASE_EXPECT_TRUE(prices && prices->size() == 1);
  const auto* percentages = replica->get_summary_price_percentage(kCurrent);
  CASE_EXPECT_TRUE(percentages && percentages->size() == 1 && percentages->count(200) == 1);
  if (percentages != nullptr && percentages->size() == 1) {
    CASE_EXPECT_EQ(1000, percentages->begin()->second.percentage());
    CASE_EXPECT_EQ(3, percentages->begin()->second.accmulate_count());
  }
  if (prices != nullptr && prices->size() == 1) {
    CASE_EXPECT_EQ(200, prices->begin()->first);
    CASE_EXPECT_EQ(219, prices->begin()->second.highest_price());
    CASE_EXPECT_EQ(3, prices->begin()->second.order_ticket_count());
    CASE_EXPECT_EQ(7, prices->begin()->second.item_count());
  }
  const auto* deal = replica->get_summary_deal_stat(kCurrent);
  const auto* pool = replica->get_price_pool_standard_price_info(kCurrent);
  CASE_EXPECT_NE(nullptr, deal);
  CASE_EXPECT_NE(nullptr, pool);
  if (deal != nullptr && pool != nullptr) {
    CASE_EXPECT_EQ(7, deal->deal_count());
    CASE_EXPECT_EQ(kStandardPrice, pool->standard_price());
  }

  // 换表后请求重发相同版本，同时拒绝迟到的旧成交统计。
  replica->reload(reload_mode::kSlotsOnly, true);
  CASE_EXPECT_EQ(0, replica->get_summary_version(product_distribution::cycle_mode::kLatest));
  replica->merge_order_slot(*stale);
  deal = replica->get_summary_deal_stat(kCurrent);
  CASE_EXPECT_TRUE(deal && deal->deal_count() == 7);
  prices = replica->get_summary_price_stat_by_price(kCurrent);
  CASE_EXPECT_TRUE(prices && prices->empty());
  replica->merge_order_slot(full_summary);
  CASE_EXPECT_EQ(full_summary.summary_version(),
                 replica->get_summary_version(product_distribution::cycle_mode::kLatest));
  prices = replica->get_summary_price_stat_by_price(kCurrent);
  CASE_EXPECT_TRUE(prices && prices->size() == 1 && prices->count(200) == 1);

  stale->set_summary_version(full_summary.summary_version() + 1);
  stale->set_summary_ready(true);
  stale->clear_summary_deal_stat();
  CASE_EXPECT_TRUE(invoke<actions::task_action_sync_product_distribution_replicate>(test, sync_method, full_sync, 11));
  prices = replica->get_summary_price_stat_by_price(kCurrent);
  CASE_EXPECT_TRUE(prices && prices->empty());
  deal = replica->get_summary_deal_stat(kCurrent);
  CASE_EXPECT_NE(nullptr, deal);
  if (deal != nullptr) {
    CASE_EXPECT_EQ(0, deal->deal_count());
  }
  CASE_EXPECT_EQ(sent_count + 2, test.transport().outbound_count());

  atfw::trade::SSTradeGetProductPermilleReq permille;
  const auto replica_slots = atfw::trade_api::get_index_slot_id_range_of_group(
      atfw::trade_api::get_index_slot_group_id(key), atfw::trade_api::EnIndexSlotType::kReplicate);
  permille.set_slot_id(replica_slots.first);
  *permille.mutable_trade_product_key() = key;
  const auto empty_distribution = request<actions::task_action_fetch_product_price_permille>(
      test, packer::get_full_name_of_fetch_product_price_permille(), permille, 12);
  CASE_EXPECT_EQ(0, empty_distribution.result_code());
  CASE_EXPECT_TRUE(empty_distribution.has_info());
  CASE_EXPECT_EQ(key.trade_product_id(), empty_distribution.info().trade_product_key().trade_product_id());
  CASE_EXPECT_EQ(0, empty_distribution.info().permille_size());

  // 更新版本恢复价格档后，查询应返回新分布，不能沿用之前的空结果。
  *stale = full_summary;
  stale->set_summary_version(full_summary.summary_version() + 2);
  CASE_EXPECT_TRUE(invoke<actions::task_action_sync_product_distribution_replicate>(test, sync_method, full_sync, 13));
  const auto restored = request<actions::task_action_fetch_product_price_permille>(
      test, packer::get_full_name_of_fetch_product_price_permille(), permille, 14);
  CASE_EXPECT_EQ(0, restored.result_code());
  CASE_EXPECT_EQ(1, restored.info().permille_size());
  if (restored.info().permille_size() == 1) {
    CASE_EXPECT_EQ(200, restored.info().permille(0).min_price());
    CASE_EXPECT_EQ(1000, restored.info().permille(0).permille());
  }
}
}  // namespace
