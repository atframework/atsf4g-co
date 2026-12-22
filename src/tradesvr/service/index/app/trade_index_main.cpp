// Copyright 2026 atframework

#include <trade_service_main.h>

#include <logic/logic_server_macro.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/config/trade_index.config.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <logic/hpa/logic_hpa_controller.h>
#include <logic/logic_server_setup.h>

#include <cstdio>
#include <cstdlib>
#include <exception>

#include "app/handle_ss_rpc_tradeindexservice.atfw.gen.h"

#include "logic/global_index_manager.h"

namespace {
class main_module final : public atfw::atapp::module_impl {
 public:
  ~main_module() override {
    logic_server_common_module* logic_module = logic_server_last_common_module();
    if (logic_module != nullptr && suspend_common_module_stop_setuped_) {
      logic_module->remove_suspend_stop_callback(suspend_common_module_stop_handle_);
    }
  }

  const char* name() const override { return "trade_index_main_module"; }

  int init() override {
    INIT_CALL_FN(handle::trade_index::register_handles_for_tradeindexservice, /* no arguments */);

    INIT_CALL(global_index_manager, /* no arguments */);

    logic_server_common_module* logic_module = logic_server_last_common_module();
    if (logic_module != nullptr) {
      suspend_common_module_stop_handle_ =
          logic_module->add_suspend_stop_callback(::logic_server_common_module::suspend_stop_callback(
              [] { return !::global_index_manager::me()->is_stopped(); }));
      suspend_common_module_stop_setuped_ = true;

      auto hpa_controller = logic_module->get_hpa_controller();
      if (!hpa_controller) {
        return -1;
      }
      hpa_controller->set_on_ready_checking(
          [](logic_hpa_controller&) -> bool { return global_index_manager::me()->is_hpa_ready(); });
      hpa_controller->set_on_stateful_checking(
          [](logic_hpa_controller&) -> bool { return global_index_manager::me()->is_hpa_stateful(); });
    }

    is_inited_ = true;
    return 0;
  }

  int tick() override {
    int ret = 0;
    if (!is_inited_) {
      return ret;
    }

    global_index_manager::me()->tick();

    return ret;
  }

  void ready() override { global_index_manager::me()->ready(); }

  int reload() override {
    if (is_inited_) {
      global_index_manager::me()->reload();
    }

    return 0;
  }

  int stop() override {
    global_index_manager::me()->stop();
    if (!global_index_manager::me()->is_stopped()) {
      return 1;
    }

    return 0;
  }

 private:
  logic_server_common_module::suspend_stop_handle suspend_common_module_stop_handle_;
  bool suspend_common_module_stop_setuped_ = false;
  bool is_inited_ = false;
};
}  // namespace

int main(int argc, char* argv[]) try {
  return trade_service::run<main_module>(
      argc, argv, __FILE__, [](atfw::atapp::app& app, logic_config&, logic_config::server_instance_config_ptr& config) {
        auto settings = atfw::component::memory::stl::make_strong_rc<atfw::trade::config::tradesvr_index_cfg>();
        app.parse_configures_into(*settings, "tradesvr_index", "ATAPP_TRADESVR_INDEX");
        config = atfw::util::memory::static_pointer_cast<google::protobuf::Message>(settings);
      });
} catch (const std::exception& error) {
  std::fprintf(stderr, "tradesvr-index: %s\n", error.what());
  return EXIT_FAILURE;
} catch (...) {
  std::fputs("tradesvr-index: unexpected exception\n", stderr);
  return EXIT_FAILURE;
}
