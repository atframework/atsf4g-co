// Copyright 2026 atframework

#include <trade_service_main.h>

#include <logic/logic_server_macro.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/config/trade_order.config.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <logic/logic_server_setup.h>
#include <rpc/rpc_context.h>
#include <trade/sharding.h>

#include <utility/random_engine.h>

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>
#include <vector>

#include "app/handle_ss_rpc_tradeorderservice.atfw.gen.h"

#include "logic/global_order_manager.h"

namespace {
class main_module final : public atfw::atapp::module_impl {
 public:
  ~main_module() override {
    logic_server_common_module *logic_module = logic_server_last_common_module();
    if (logic_module != nullptr && suspend_common_module_stop_setuped_) {
      logic_module->remove_suspend_stop_callback(suspend_common_module_stop_handle_);
    }
  }

  const char *name() const override { return "trade_order_main_module"; }

  int init() override {
    INIT_CALL_FN(handle::trade_order::register_handles_for_tradeorderservice, /* no arguments */);

    INIT_CALL(global_order_manager, /* no arguments */);

    logic_server_common_module *logic_module = logic_server_last_common_module();
    if (logic_module != nullptr) {
      suspend_common_module_stop_handle_ = logic_module->add_suspend_stop_callback(
          logic_server_common_module::suspend_stop_callback([] { return !::global_order_manager::me()->is_closed(); }));
      suspend_common_module_stop_setuped_ = true;
    }

    is_inited_ = true;
    return 0;
  }

  int tick() override {
    int ret = 0;
    if (!is_inited_) {
      return ret;
    }

    {
      int res = global_order_manager::me()->tick();
      if (res < 0) {
        ret = res;
      } else {
        ret += res;
      }
    }

    return ret;
  }

  int reload() override {
    int ret = 0;
    if (is_inited_) {
      ret = global_order_manager::me()->reload();
    }

    return ret;
  }

  void ready() override { global_order_manager::me()->ready(); }

  int stop() override {
    global_order_manager::me()->stop();
    if (!global_order_manager::me()->is_closed()) {
      return 1;
    }
    return 0;
  }

  void cleanup() override { global_order_manager::me()->cleanup(); }

 private:
  logic_server_common_module::suspend_stop_handle suspend_common_module_stop_handle_;
  bool suspend_common_module_stop_setuped_ = false;
  bool is_inited_ = false;
};

static int show_order_discovery_handle(atfw::util::cli::callback_param params) {
  logic_server_common_module *logic_module = logic_server_last_common_module();
  if (logic_module == nullptr) {
    ::atapp::app::add_custom_command_rsp(params, "logic_server_common_module module is null");
    return 0;
  }

  auto discovery_set = logic_module->get_discovery_index_by_type(
      PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber);
  if (!discovery_set) {
    ::atapp::app::add_custom_command_rsp(params, "discovery_set is null");
    return 0;
  }

  const atapp::protocol::atapp_metadata *metadata =
      logic_hpa_discovery_select(PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrOrderFieldNumber,
                                 logic_hpa_discovery_select_mode::kReady);

  ::atapp::app::add_custom_command_rsp(params, "order-discovery:");
  for (const auto &node : discovery_set->get_sorted_nodes(metadata)) {
    if (!node) {
      continue;
    }

    ::atapp::app::add_custom_command_rsp(params, "  " + node->get_discovery_info().ShortDebugString());
  }

  return 0;
}

static int show_index_discovery_handle(atfw::util::cli::callback_param params) {
  logic_server_common_module *logic_module = logic_server_last_common_module();
  if (logic_module == nullptr) {
    ::atapp::app::add_custom_command_rsp(params, "logic_server_common_module module is null");
    return 0;
  }

  auto discovery_set = logic_module->get_discovery_index_by_type(
      PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrIndexFieldNumber);
  if (!discovery_set) {
    ::atapp::app::add_custom_command_rsp(params, "discovery_set is null");
    return 0;
  }

  const atapp::protocol::atapp_metadata *metadata =
      logic_hpa_discovery_select(PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrIndexFieldNumber,
                                 logic_hpa_discovery_select_mode::kReady);

  ::atapp::app::add_custom_command_rsp(params, "index-discovery:");
  for (const auto &node : discovery_set->get_sorted_nodes(metadata)) {
    if (!node) {
      continue;
    }

    ::atapp::app::add_custom_command_rsp(params, "  " + node->get_discovery_info().ShortDebugString());
  }

  return 0;
}

static int show_matchmaking_discovery_handle(atfw::util::cli::callback_param params) {
  logic_server_common_module *logic_module = logic_server_last_common_module();
  if (logic_module == nullptr) {
    ::atapp::app::add_custom_command_rsp(params, "logic_server_common_module module is null");
    return 0;
  }

  auto discovery_set = logic_module->get_discovery_index_by_type(
      PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrMatchmakingFieldNumber);
  if (!discovery_set) {
    ::atapp::app::add_custom_command_rsp(params, "discovery_set is null");
    return 0;
  }

  const atapp::protocol::atapp_metadata *metadata = logic_hpa_discovery_select(
      PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrMatchmakingFieldNumber,
      logic_hpa_discovery_select_mode::kReady);

  ::atapp::app::add_custom_command_rsp(params, "matchmaking-discovery:");
  for (const auto &node : discovery_set->get_sorted_nodes(metadata)) {
    if (!node) {
      continue;
    }

    ::atapp::app::add_custom_command_rsp(params, "  " + node->get_discovery_info().ShortDebugString());
  }

  return 0;
}

static int show_search_discovery_handle(atfw::util::cli::callback_param params) {
  logic_server_common_module *logic_module = logic_server_last_common_module();
  if (logic_module == nullptr) {
    ::atapp::app::add_custom_command_rsp(params, "logic_server_common_module module is null");
    return 0;
  }

  auto discovery_set = logic_module->get_discovery_index_by_type(
      PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrSearchFieldNumber);
  if (!discovery_set) {
    ::atapp::app::add_custom_command_rsp(params, "discovery_set is null");
    return 0;
  }

  const atapp::protocol::atapp_metadata *metadata =
      logic_hpa_discovery_select(PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrSearchFieldNumber,
                                 logic_hpa_discovery_select_mode::kReady);

  ::atapp::app::add_custom_command_rsp(params, "search-discovery:");
  for (const auto &node : discovery_set->get_sorted_nodes(metadata)) {
    if (!node) {
      continue;
    }

    ::atapp::app::add_custom_command_rsp(params, "  " + node->get_discovery_info().ShortDebugString());
  }

  return 0;
}

static int show_price_discovery_handle(atfw::util::cli::callback_param params) {
  logic_server_common_module *logic_module = logic_server_last_common_module();
  if (logic_module == nullptr) {
    ::atapp::app::add_custom_command_rsp(params, "logic_server_common_module module is null");
    return 0;
  }

  auto discovery_set = logic_module->get_discovery_index_by_type(
      PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrPriceFieldNumber);
  if (!discovery_set) {
    ::atapp::app::add_custom_command_rsp(params, "discovery_set is null");
    return 0;
  }

  const atapp::protocol::atapp_metadata *metadata =
      logic_hpa_discovery_select(PROJECT_NAMESPACE_ID::config::logic_discovery_selector_cfg::kTradesvrPriceFieldNumber,
                                 logic_hpa_discovery_select_mode::kReady);

  ::atapp::app::add_custom_command_rsp(params, "price-discovery:");
  for (const auto &node : discovery_set->get_sorted_nodes(metadata)) {
    if (!node) {
      continue;
    }

    ::atapp::app::add_custom_command_rsp(params, "  " + node->get_discovery_info().ShortDebugString());
  }

  return 0;
}

static int mark_order_slot_dirty(atfw::util::cli::callback_param params) {
  if (global_order_manager::is_instance_destroyed()) {
    ::atapp::app::add_custom_command_rsp(params, "global_order_manager already stopped");
    return 0;
  }

  if (params.get_params_number() < 3) {
    ::atapp::app::add_custom_command_rsp(params,
                                         "bad parameters: mark-order-slot-dirty <area_code> <slot_id> <order_type(11: "
                                         "sales,12: purchase,13:auction)> [mark order DB dirty]");
    return 0;
  }

  bool debug_order_ticket_dirty = false;
  if (params.get_params_number() > 3) {
    debug_order_ticket_dirty = params[3]->to_logic_bool();
  }

  atfw::trade::DTradeOrderTicketMeta::TypeCase order_type =
      static_cast<atfw::trade::DTradeOrderTicketMeta::TypeCase>(params[2]->to_int32());
  if (0 == ATFW_UTIL_STRFUNC_STRCASE_CMP("sales", params[2]->to_string())) {
    order_type = atfw::trade::DTradeOrderTicketMeta::kSalesOrder;
  } else if (0 == ATFW_UTIL_STRFUNC_STRCASE_CMP("purchase", params[2]->to_string())) {
    order_type = atfw::trade::DTradeOrderTicketMeta::kPurchaseOrder;
  } else if (0 == ATFW_UTIL_STRFUNC_STRCASE_CMP("auction", params[2]->to_string())) {
    order_type = atfw::trade::DTradeOrderTicketMeta::kAuctionOrder;
  }

  rpc::context ctx{rpc::context::create_without_task()};
  ::atapp::app::add_custom_command_rsp(
      params, static_cast<std::string>(global_order_manager::me()->mark_order_ticket_slot_order_type_dirty(
                  ctx, params[0]->to_int32(), params[1]->to_int32(), order_type, debug_order_ticket_dirty)));

  return 0;
}

static int test_sales_random_distribution(atfw::util::cli::callback_param params) {
  // sh runcmd.sh_21.0.82.1 test_sales_random_distribution 0 1 1850240000
  if (global_order_manager::is_instance_destroyed()) {
    ::atapp::app::add_custom_command_rsp(params, "global_order_manager already stopped");
    return 0;
  }

  if (params.get_params_number() < 3) {
    ::atapp::app::add_custom_command_rsp(
        params, "bad parameters: test_sales_random_distribution <area_code> <market_id> <product_id> [<count>]");
    return 0;
  }

  atfw::trade::DTradeMarketProductKey product_key;
  product_key.set_area_code(params[0]->to_int32());
  product_key.set_trade_market_id(params[1]->to_int32());
  product_key.set_trade_product_id(params[2]->to_int32());

  std::string product_key_str = atfw::util::log::format("{}:{}:{}", product_key.area_code(),
                                                        product_key.trade_market_id(), product_key.trade_product_id());

  uint32_t param_count = 1000000;
  if (params.get_params_number() > 3) {
    param_count = params[3]->to_uint32();
  }

  std::string info = product_key_str;
  info += atfw::util::log::format(" count {}", param_count);
  size_t slot_count = atfw::trade_api::get_sales_slot_count(product_key);
  info += atfw::util::log::format(" slot_count {}", slot_count);
  absl::btree_map<std::pair<uint64_t, int32_t>, int32_t> server_slot_count_map;
  for (uint32_t i = 0; i < param_count; i++) {
    int32_t slot_id = atfw::trade_api::get_sales_slot_id(
        product_key, atfw::component::random_engine::random_between<size_t>(0, slot_count));
    if (slot_id <= 0) {
      info += " fail to get sales slot_id";
      break;
    }
    auto node = atfw::trade_api::get_server_node_of_sales_slot(product_key.area_code(), slot_id);
    if (node == nullptr) {
      info += atfw::util::log::format(" fail to get sales node for slot_id {}", slot_id);
      break;
    }
    uint64_t dst_node_id = node->get_discovery_info().id();
    if (dst_node_id == 0) {
      info += atfw::util::log::format(" fail to get sales node for slot_id {}", slot_id);
      break;
    }

    server_slot_count_map[{dst_node_id, slot_id}] += 1;
  }

  for (const auto &server_slot_count : server_slot_count_map) {
    uint64_t dst_node_id = server_slot_count.first.first;
    int32_t slot_id = server_slot_count.first.second;
    int32_t count = server_slot_count.second;
    info += atfw::util::log::format("\n node_id {} slot_id {}  count {}", dst_node_id, slot_id, count);
  }

  ::atapp::app::add_custom_command_rsp(params, "test_sales_random_distribution");
  ::atapp::app::add_custom_command_rsp(params, "  " + info);

  return 0;
}

static int show_order_lock_status(atfw::util::cli::callback_param params) {
  // sh runcmd.sh_21.0.82.1 show_order_lock_status 1850240000 12
  if (global_order_manager::is_instance_destroyed()) {
    ::atapp::app::add_custom_command_rsp(params, "global_order_manager already stopped");
    return 0;
  }

  if (params.get_params_number() < 2) {
    ::atapp::app::add_custom_command_rsp(
        params, "bad parameters: show_order_lock_status <product_id> <order_type(11: sales,12: purchase)>");
    return 0;
  }
  std::string info =
      global_order_manager::me()->cmd_show_order_lock_status(params[0]->to_int32(), params[1]->to_int32());
  ::atapp::app::add_custom_command_rsp(params, "show_order_lock_status");
  ::atapp::app::add_custom_command_rsp(params, "  " + info);

  return 0;
}

static int force_trigger_leak_checking(atfw::util::cli::callback_param params) {
  if (global_order_manager::is_instance_destroyed()) {
    ::atapp::app::add_custom_command_rsp(params, "global_order_manager is already destroyed");
    return 0;
  }

  global_order_manager::me()->force_trigger_leak_checking();
  ::atapp::app::add_custom_command_rsp(params, "success");
  return 0;
}

static int show_non_ticket_memory_count_info(atfw::util::cli::callback_param params) {
  if (global_order_manager::is_instance_destroyed()) {
    ::atapp::app::add_custom_command_rsp(params, "global_order_manager is already destroyed");
    return 0;
  }

  std::string info = global_order_manager::me()->show_non_ticket_memory_count_info();
  ::atapp::app::add_custom_command_rsp(params, "show_non_ticket_memory_count_info\n");
  ::atapp::app::add_custom_command_rsp(params, "  " + info);
  return 0;
}

static int debug_cancel_order_tickets(atfw::util::cli::callback_param params) {
  if (global_order_manager::is_instance_destroyed()) {
    ::atapp::app::add_custom_command_rsp(params, "global_order_manager is already destroyed");
    return 0;
  }

  if (params.get_params_number() < 3) {
    ::atapp::app::add_custom_command_rsp(params,
                                         "bad parameters: debug-cancel-order-tickets <area_code> <order_type> <count>");
    return 0;
  }

  if (params[2]->to_int32() <= 0) {
    ::atapp::app::add_custom_command_rsp(params,
                                         "bad parameters: debug-cancel-order-tickets <area_code> <order_type> <count>");
    return 0;
  }

  size_t count = static_cast<size_t>(params[2]->to_int32());
  std::vector<order_ticket::ptr_type> cancel_orders;

  if (count > 20000) {
    cancel_orders.reserve(20000);
  } else {
    cancel_orders.reserve(count);
  }

  const auto *id_map = global_order_manager::me()->get_order_ticket_id_index_by_area_order_type(params[0]->to_int32(),
                                                                                                params[1]->to_int32());

  if (id_map == nullptr) {
    ::atapp::app::add_custom_command_rsp(
        params, atfw::util::log::format("no index for area_code {}, order_type {} found", params[0]->to_int32(),
                                        params[1]->to_int32()));
    return 0;
  }

  rpc::context ctx{rpc::context::create_without_task()};
  for (auto iter = id_map->begin(); iter != id_map->end() && cancel_orders.size() < count; ++iter) {
    if (!iter->second) {
      continue;
    }

    if (!iter->second->lockable(ctx) || !iter->second->fetch_lockable(ctx) || iter->second->is_finished() ||
        !iter->second->is_writeable()) {
      continue;
    }

    cancel_orders.push_back(iter->second);
  }

  auto total_size = id_map->size();

  for (auto &order_ptr : cancel_orders) {
    order_ptr->close_trading(ctx, atfw::trade::EN_TRADE_ORDER_TICKET_STATE_CANCEL);

    order_ptr->broadcast_event_logs(ctx);
  }

  ::atapp::app::add_custom_command_rsp(
      params, atfw::util::log::format("{} orders found in area_code {}, order_type {} and we have canceled {} orders",
                                      total_size, params[0]->to_int32(), params[1]->to_int32(), cancel_orders.size()));
  return 0;
}

}  // namespace

int main(int argc, char *argv[]) try {
  return trade_service::run<main_module>(
      argc, argv, __FILE__,
      [](atfw::atapp::app &app, logic_config &, logic_config::server_instance_config_ptr &config) {
        auto settings = atfw::component::memory::stl::make_strong_rc<atfw::trade::config::tradesvr_order_cfg>();
        app.parse_configures_into(*settings, "tradesvr_order", "ATAPP_TRADESVR_ORDER");
        config = atfw::util::memory::static_pointer_cast<google::protobuf::Message>(settings);
      },
      [](atfw::atapp::app &app, main_module &) {
        atfw::util::cli::cmd_option_ci::ptr_type cmd_mgr = app.get_command_manager();
        cmd_mgr->bind_cmd("show-order-discovery", show_order_discovery_handle)
            ->set_help_msg("show-order-discovery                   show order discovery");
        cmd_mgr->bind_cmd("show-index-discovery", show_index_discovery_handle)
            ->set_help_msg("show-index-discovery                   show index discovery");
        cmd_mgr->bind_cmd("show-matchmaking-discovery", show_matchmaking_discovery_handle)
            ->set_help_msg("show-matchmaking-discovery             show matchmaking discovery");
        cmd_mgr->bind_cmd("show-search-discovery", show_search_discovery_handle)
            ->set_help_msg("show-search-discovery                  show search discovery");
        cmd_mgr->bind_cmd("show-price-discovery", show_price_discovery_handle)
            ->set_help_msg("show-price-discovery                   show search discovery");
        cmd_mgr->bind_cmd("mark-order-slot-dirty", mark_order_slot_dirty)
            ->set_help_msg(
                "mark-order-slot-dirty                  <area_code> <slot_id> <order_type(11: sales,12: "
                "purchase,13:auction)> [mark order DB dirty] mark slot dirty");

        // sh runcmd.sh_21.0.82.1 test_sales_random_distribution 0 1 1850240000
        cmd_mgr->bind_cmd("test_sales_random_distribution", test_sales_random_distribution)
            ->set_help_msg("test_sales_random_distribution <area_code> <market_id> <product_id> <count>");

        cmd_mgr->bind_cmd("show_order_lock_status", show_order_lock_status)
            ->set_help_msg("show_order_lock_status <product_id> <order_type(11: sales,12: purchase)>");

        cmd_mgr->bind_cmd("force-trigger-leak-checking", force_trigger_leak_checking)
            ->set_help_msg("force-trigger-leak-checking            force trigger leak checking");

        cmd_mgr->bind_cmd("show-non-ticket-memory-count-info", show_non_ticket_memory_count_info)
            ->set_help_msg("show-non-ticket-memory-count-info      show non ticket memory count info");

        cmd_mgr->bind_cmd("debug-cancel-order-tickets", debug_cancel_order_tickets)
            ->set_help_msg("debug-cancel-order-tickets <area_code> <order_type> <count> batch cancel orders for debug");
      });
} catch (const std::exception &error) {
  std::fprintf(stderr, "tradesvr-order: %s\n", error.what());
  return EXIT_FAILURE;
} catch (...) {
  std::fputs("tradesvr-order: unexpected exception\n", stderr);
  return EXIT_FAILURE;
}
