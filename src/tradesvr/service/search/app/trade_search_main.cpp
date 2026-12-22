// Copyright 2026 atframework

#include <trade_service_main.h>

#include <logic/logic_server_macro.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/config/trade_search.config.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include "app/handle_ss_rpc_tradesearchservice.atfw.gen.h"

#include "logic/global_search_cache_manager.h"

namespace {
class main_module final : public atfw::atapp::module_impl {
 public:
  const char* name() const override { return "trade_search_main_module"; }

  int init() override {
    INIT_CALL_FN(handle::trade_search::register_handles_for_tradesearchservice, /* no arguments */);

    is_inited_ = true;
    return 0;
  }

  int tick() override {
    int ret = 0;
    if (!is_inited_) {
      return ret;
    }

    {
      int res = global_search_cache_manager::me()->tick();
      if (res > 0) {
        ret += res;
      }
    }

    return ret;
  }

  void ready() override { global_search_cache_manager::me()->ready(); }

  int reload() override { return global_search_cache_manager::me()->reload(); }

 private:
  bool is_inited_ = false;
};
}  // namespace

int main(int argc, char* argv[]) {
  return trade_service::run<main_module>(
      argc, argv, __FILE__, [](atfw::atapp::app& app, logic_config&, logic_config::server_instance_config_ptr& config) {
        auto settings = atfw::component::memory::stl::make_strong_rc<atfw::trade::config::tradesvr_search_cfg>();
        app.parse_configures_into(*settings, "tradesvr_search", "ATAPP_TRADESVR_SEARCH");
        config = atfw::util::memory::static_pointer_cast<google::protobuf::Message>(settings);
      });
}
