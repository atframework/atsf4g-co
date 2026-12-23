// Copyright 2026 atframework

#include <trade_service_main.h>

#include <logic/logic_server_macro.h>
#include <logic/logic_server_setup.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/config/trade_price.config.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include "app/handle_ss_rpc_tradepriceservice.atfw.gen.h"
#include "logic/global_price_manager.h"

namespace {
class main_module final : public atfw::atapp::module_impl {
 public:
  ~main_module() override {
    auto* module = logic_server_last_common_module();
    if (module != nullptr && initialized_) {
      module->remove_suspend_stop_callback(stop_handle_);
    }
  }

  const char* name() const override { return "trade_price_main_module"; }

  int init() override {
    INIT_CALL_FN(handle::trade_price::register_handles_for_tradepriceservice, /* no arguments */);
    auto* module = logic_server_last_common_module();
    if (module == nullptr) {
      return -1;
    }
    stop_handle_ = module->add_suspend_stop_callback(
        logic_server_common_module::suspend_stop_callback([] { return !global_price_manager::me()->is_stopped(); }));
    initialized_ = true;
    return 0;
  }

  void ready() override { global_price_manager::me()->ready(); }

  int reload() override {
    if (initialized_) {
      global_price_manager::me()->reload();
    }
    return 0;
  }

  int tick() override {
    if (initialized_) {
      global_price_manager::me()->tick();
    }
    return 0;
  }

  int stop() override {
    global_price_manager::me()->stop();
    return global_price_manager::me()->is_stopped() ? 0 : 1;
  }

 private:
  logic_server_common_module::suspend_stop_handle stop_handle_;
  bool initialized_ = false;
};
}  // namespace

int main(int argc, char* argv[]) {
  return trade_service::run<main_module>(
      argc, argv, __FILE__, [](atfw::atapp::app& app, logic_config&, logic_config::server_instance_config_ptr& config) {
        auto settings = atfw::component::memory::stl::make_strong_rc<atfw::trade::config::tradesvr_price_cfg>();
        if (!settings) {
          FWLOGERROR("Failed to allocate tradesvr_price configuration");
          return;
        }
        app.parse_configures_into(*settings, "tradesvr_price", "ATAPP_TRADESVR_PRICE");
        config = atfw::util::memory::static_pointer_cast<google::protobuf::Message>(settings);
      });
}
