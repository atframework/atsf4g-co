// Copyright 2021 atframework
// Created by owent

#include <atframe/atapp.h>
#include <common/file_system.h>
#include <libatbus_protocol.h>
#include <time/time_utility.h>

#include <memory/object_allocator.h>

#include <config/atframe_service_types.h>
#include <config/extern_service_types.h>
#include <dispatcher/cs_msg_dispatcher.h>
#include <dispatcher/db_msg_dispatcher.h>
#include <dispatcher/ss_msg_dispatcher.h>
#include <dispatcher/task_action_cs_req_base.h>
#include <dispatcher/task_action_no_req_base.h>
#include <dispatcher/task_action_ss_req_base.h>

#include <config/excel_config_wrapper.h>
#include <config/server_frame_build_feature.h>

#include <logic/logic_server_macro.h>
#include <logic/logic_server_setup.h>
#include <logic/session_manager.h>

#include <router/router_friend_manager.h>
#include <router/router_user_manager.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/config/lobbysvr_config.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <rpc/dtmq/dtmq_client_subscriber.h>
#include <rpc/rpc_common_types.h>

#include <logic/mail/mail_utils.h>

#include <memory>
#include <string>

#include "app/handle_cs_rpc_lobbysvrclientservice.atfw.gen.h"
#include "app/handle_ss_rpc_dtmqproxysvrnotifyservice.atfw.gen.h"
#include "app/handle_ss_rpc_friendmanagementnotifyservice.atfw.gen.h"
#include "app/handle_ss_rpc_lobbysvrservice.atfw.gen.h"
#include "app/handle_ss_rpc_matchsvrnotifyservice.atfw.gen.h"

#include "data/user.h"
#include "logic/chat/user_chat_manager.h"
#include "logic/mail/global_mail_manager.h"
#include "logic/mail/task_action_mail_update_global_mails.h"
#include "logic/orbit/user_orbit_manager.h"
#include "logic/trade/global_trade_cache_manager.h"
#include "rpc/rpc_context.h"

namespace {
class main_service_module : public atfw::atapp::module_impl {
 private:
  static router_user_cache::object_ptr_t create_user_fn(uint64_t user_id, uint32_t zone_id, const std::string &openid) {
    return std::static_pointer_cast<user_cache>(user::create(user_id, zone_id, openid));
  }

  template <class TaskAction>
  static rpc::result_code_type task_action_prepare_for_user_initialization(rpc::context &ctx, TaskAction &action) {
    // Auto inject user
    do {
      if (action.get_user_id() == 0) {
        break;
      }
      if (nullptr == router_manager_set::me()->get_manager(PROJECT_NAMESPACE_ID::EN_ROT_USER)) {
        break;
      }
      auto user_cache = router_user_manager::me()->get_object(
          router_object_base::key_t{PROJECT_NAMESPACE_ID::EN_ROT_USER, action.get_zone_id(), action.get_user_id()});
      if (!user_cache) {
        break;
      }
      auto user_obj = user_cache->get_object();
      if (!user_obj) {
        break;
      }

      if (user_obj->has_initialization_task_id()) {
        auto res = RPC_AWAIT_CODE_RESULT(user_obj->await_initialization_task(ctx));
        if (res < 0) {
          RPC_RETURN_CODE(res);
        }
      }
    } while (false);

    RPC_RETURN_CODE(0);
  }

  static rpc::result_code_type task_cs_action_prepare_for_user_initialization(rpc::context &ctx,
                                                                              task_action_cs_req_base &action) {
    std::shared_ptr<user_cache> user_cache = action.get_user_cache();
    if (!user_cache) {
      RPC_RETURN_CODE(0);
    }

    if (user_cache->has_initialization_task_id()) {
      auto res = RPC_AWAIT_CODE_RESULT(user_cache->await_initialization_task(ctx));
      if (res < 0) {
        RPC_RETURN_CODE(res);
      }
    }

    RPC_RETURN_CODE(0);
  }

 public:
  int setup(atapp::app_conf &) override {
    excel_add_on_group_loaded_callback(
        [](excel::config_group_t &group) { atfw::mail::mail_setup_template_engine(group); });

    return 0;
  }

  int init() override {
    {
      // register all router managers
      router_user_manager::me();
      atfw::friend_api::router_friend_manager::me();
    }

    // register handles
    INIT_CALL_FN(handle::lobby::register_handles_for_lobbysvrservice);
    INIT_CALL_FN(handle::lobbysvrclientservice::register_handles_for_lobbysvrclientservice);
    INIT_CALL_FN(handle::dtmq::register_handles_for_dtmqproxysvrnotifyservice);
    INIT_CALL_FN(handle::matching::register_handles_for_matchsvrnotifyservice);
    INIT_CALL_FN(handle::friend_api::register_handles_for_friendmanagementnotifyservice);
    INIT_CALL(session_manager);
    INIT_CALL(global_trade_cache_manager);

    // reload will be triggered before init, so reload again here

    // setup how to create user
    router_user_manager::me()->set_create_object_fn(create_user_fn);
    task_action_cs_req_base::add_prepare_handle(task_cs_action_prepare_for_user_initialization);
    task_action_ss_req_base::add_prepare_handle(task_action_prepare_for_user_initialization<task_action_ss_req_base>);
    task_action_no_req_base::add_prepare_handle(task_action_prepare_for_user_initialization<task_action_no_req_base>);

    // register special handles
    task_action_mail_update_global_mails::set_callback([](rpc::context &ctx) -> rpc::result_code_type {
      if (!global_mail_manager::is_instance_destroyed()) {
        global_mail_manager::me()->reset_async_jobs_protect(ctx);
      }
      RPC_RETURN_CODE(0);
    });

    return 0;
  }

  int tick() override {
    // tick all router managers
    int ret = 0;

    ret += session_manager::me()->proc();

    auto &ctx = logic_server_get_current_tick_context();
    ret += rpc::dtmq::client_subscriber::global_tick(ctx);
    ret += user_chat_manager::global_tick(ctx);
    ret += global_mail_manager::me()->tick(ctx);
    global_trade_cache_manager::me()->tick();

    return ret;
  }

  const char *name() const override { return "main_service_module"; }
};

static int app_handle_on_receive_request(atfw::atapp::app &, const atfw::atapp::app::message_sender_t &source,
                                         const atfw::atapp::app::message_t &msg) {
  if (0 == source.id) {
    FWLOGERROR("receive a message from unknown source or invalid body case");
    return PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM;
  }

  int ret = 0;
  switch (msg.type) {
    case static_cast<int32_t>(::atfw::component::service_type::kAtGateway): {
      ret = cs_msg_dispatcher::me()->dispatch(source, msg);
      break;
    }

    case static_cast<int32_t>(::atfw::component::message_type::kInServerMessage): {
      ret = ss_msg_dispatcher::me()->dispatch(source, msg);
      break;
    }

    default: {
      FWLOGERROR("receive a message of invalid type: {}", msg.type);
      break;
    }
  }

  return ret;
}
}  // namespace

int main(int argc, char *argv[]) {
  atfw::atapp::app app;

  // project directory
  {
    std::string proj_dir;
    atfw::util::file_system::dirname(__FILE__, 0, proj_dir, 4);
    atfw::util::log::log_formatter::set_project_directory(proj_dir.c_str(), proj_dir.size());
  }

  logic_config::me()->set_server_instance_config_loader(
      [](atfw::atapp::app &app_, logic_config & /*cfg*/, logic_config::server_instance_config_ptr &to_) {
        auto config_ptr = atfw::component::memory::stl::make_strong_rc<PROJECT_NAMESPACE_ID::config::lobbysvr_cfg>();
        app_.parse_configures_into(*config_ptr, "lobbysvr", "ATAPP_LOBBYSVR");
        to_ = atfw::util::memory::static_pointer_cast<google::protobuf::Message>(config_ptr);
      });

  // Common logic
  logic_server_common_module_configure logic_mod_conf;
  if (logic_server_setup_common(app, logic_mod_conf) < 0) {
    return -1;
  }
  app.set_evt_on_forward_request(app_handle_on_receive_request);

  app.add_module(cs_msg_dispatcher::me());
  app.add_module(ss_msg_dispatcher::me());
  app.add_module(db_msg_dispatcher::me());
  app.add_module(atfw::memory::stl::make_shared<main_service_module>());

  // run
  return app.run(uv_default_loop(), argc, (const char **)argv, nullptr);
}
