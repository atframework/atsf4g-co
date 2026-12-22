// Copyright 2026 atframework

#include <trade_service_main.h>

#include <logic/hpa/logic_hpa_controller.h>
#include <logic/logic_server_macro.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/config/trade_matchmaking.config.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <cstdio>
#include <cstdlib>
#include <exception>

#include "app/handle_ss_rpc_tradematchmakingservice.atfw.gen.h"
#include "logic/global_matchmaking_manager.h"

namespace {
class main_module final : public atfw::atapp::module_impl {
 public:
  ~main_module() override {
    auto* module = logic_server_last_common_module();
    if (module != nullptr && initialized_) {
      module->remove_suspend_stop_callback(stop_handle_);
    }
  }

  const char* name() const override { return "trade_matchmaking_main_module"; }

  int init() override {
    INIT_CALL_FN(handle::trade_matchmaking::register_handles_for_tradematchmakingservice, /* no arguments */);
    INIT_CALL(global_matchmaking_manager, /* no arguments */);
    auto* module = logic_server_last_common_module();
    if (module == nullptr || !module->get_hpa_controller()) {
      return -1;
    }
    stop_handle_ = module->add_suspend_stop_callback(logic_server_common_module::suspend_stop_callback(
        [] { return !global_matchmaking_manager::me()->is_stopped(); }));
    module->get_hpa_controller()->set_on_ready_checking(
        [](logic_hpa_controller&) { return global_matchmaking_manager::me()->is_ready(); });
    module->get_hpa_controller()->set_on_stateful_checking(
        [](logic_hpa_controller&) { return !global_matchmaking_manager::me()->is_stopped(); });
    initialized_ = true;
    return 0;
  }

  void ready() override { global_matchmaking_manager::me()->ready(); }

  int tick() override {
    if (initialized_) {
      global_matchmaking_manager::me()->tick();
    }
    return 0;
  }

  int reload() override {
    if (initialized_) {
      global_matchmaking_manager::me()->reload();
    }
    return 0;
  }

  int stop() override {
    global_matchmaking_manager::me()->stop();
    return global_matchmaking_manager::me()->is_stopped() ? 0 : 1;
  }

 private:
  logic_server_common_module::suspend_stop_handle stop_handle_;
  bool initialized_ = false;
};
}  // namespace

int main(int argc, char* argv[]) {
  try {
    return trade_service::run<main_module>(
        argc, argv, __FILE__,
        [](atfw::atapp::app& app, logic_config&, logic_config::server_instance_config_ptr& config) {
          auto settings = atfw::component::memory::stl::make_strong_rc<atfw::trade::config::tradesvr_matchmaking_cfg>();
          app.parse_configures_into(*settings, "tradesvr_matchmaking", "ATAPP_TRADESVR_MATCHMAKING");
          config = atfw::util::memory::static_pointer_cast<google::protobuf::Message>(settings);
        });
  } catch (const std::exception& error) {
    std::fprintf(stderr, "tradesvr-matchmaking failed with %s\n", error.what());
    return EXIT_FAILURE;
  } catch (...) {
    std::fputs("tradesvr-matchmaking failed with an unknown exception\n", stderr);
    return EXIT_FAILURE;
  }
}
