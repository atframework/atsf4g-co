// Copyright 2026 atframework
// Created by owent on 2026-11-30

#include "data/order_ticket_wal_handle.h"

#include <log/log_wrapper.h>

#include <config/logic_config.h>
#include <dispatcher/ss_msg_dispatcher.h>

#include <utility/protobuf_mini_dumper.h>

#include <rpc/lobby/lobbysvrservice.atfw.gen.h>
#include <rpc/rpc_utils.h>

#include <list>
#include <unordered_map>

#include "data/order_ticket.h"
#include "data/order_ticket_subscriber.h"
#include "logic/global_order_manager.h"

order_ticket_wal_publisher_context::order_ticket_wal_publisher_context(
    rpc::context& ctx, int32_t& output_result, uint64_t source_server_id,
    const PROJECT_NAMESPACE_ID::DUserIDKey* operator_user)
    : context(std::ref(ctx)), result_code(std::ref(output_result)), operator_server_id(source_server_id) {
  if (nullptr != operator_user) {
    operator_user_key = *operator_user;
  }
}

namespace {
struct ATFW_UTIL_SYMBOL_LOCAL order_ticket_wal_delegate_helper {
  using wal_object_type = order_ticket_wal_publisher_type::object_type;
  using wal_publisher_type = order_ticket_wal_publisher_type;
  using wal_result_code = atfw::util::distributed_system::wal_result_code;
  using log_const_iterator = wal_object_type::log_const_iterator;
  using log_iterator = wal_object_type::log_iterator;
  using log_key_type = wal_object_type::log_key_type;
  using log_type = wal_object_type::log_type;

  static wal_result_code do_nothing(wal_object_type&, const wal_object_type::log_type&,
                                    const wal_object_type::callback_param_type&) {
    return wal_result_code::kOk;
  }

  static wal_result_code do_confirmation(wal_object_type&, const wal_object_type::log_type&,
                                         const wal_object_type::callback_param_type&) {
    // 事务层已处理，这里忽略即可
    return wal_result_code::kOk;
  }

  static void setup_delegate_actions(order_ticket_wal_publisher_type::object_type::callback_log_group_map_t& actions) {
    actions[atfw::trade::DTradeOrderTicketEventLog::kConfirmation].action =
        order_ticket_wal_delegate_helper::do_confirmation;
  }
};

static order_ticket_wal_publisher_type::vtable_pointer create_order_ticket_publisher_vtable() {
  using wal_object_type = order_ticket_wal_publisher_type::object_type;
  using wal_publisher_type = order_ticket_wal_publisher_type;
  using atfw::util::distributed_system::wal_result_code;

  static wal_publisher_type::vtable_pointer ret;
  if (ret) {
    return ret;
  }

  ret = order_ticket_wal_publisher_log_operator::make_strong<wal_publisher_type::vtable_type>();
  if (!ret) {
    return ret;
  }
  // callbacks
  ret->get_meta = [](const wal_object_type&,
                     const wal_object_type::log_type& log) -> wal_object_type::meta_result_type {
    auto timepoint = protobuf_to_system_clock(log.create_timepoint());
    return wal_object_type::meta_result_type::make_success(timepoint, log.event_id(), log.event_case());
  };
  ret->set_meta = [](const wal_object_type&, wal_object_type::log_type& log, const wal_object_type::meta_type& meta) {
    // log.event_case = meta.action_case; // event_case will be created by mutable_*
    *log.mutable_create_timepoint() = protobuf_from_system_clock(meta.timepoint);
    log.set_event_id(meta.log_key);
  };
  ret->merge_log = [](const wal_object_type&, const wal_object_type::callback_param_type&,
                      wal_object_type::log_type& to, const wal_object_type::log_type& from) {
    FWLOGERROR("Merge order_ticket WAL failed(should not happen) from\n{}to\n{}", from.DebugString(), to.DebugString());
  };

  ret->get_log_key = [](const wal_object_type&, const wal_object_type::log_type& log) -> wal_object_type::log_key_type {
    return log.event_id();
  };

  ret->allocate_log_key = [](wal_object_type& wal, const wal_object_type::log_type& log,
                             const wal_object_type::callback_param_type&) -> wal_object_type::log_key_result_type {
    if (log.event_id() > 0) {
      return wal_object_type::log_key_result_type::make_success(log.event_id());
    }
    if (nullptr != wal.get_private_data()) {
      return wal_object_type::log_key_result_type::make_success(wal.get_private_data()->alloc_event_id());
    }

    return wal_object_type::log_key_result_type::make_error(wal_result_code::kInitlization);
  };

  order_ticket_wal_delegate_helper::setup_delegate_actions(ret->log_action_delegate);
  // Allow default delegate to allow sync package
  ret->default_delegate.action = &order_ticket_wal_delegate_helper::do_nothing;

  // ============ callbacks for wal_publisher ============
  ret->send_snapshot = [](wal_publisher_type& publisher, wal_publisher_type::subscriber_iterator subscriber_begin,
                          const wal_publisher_type::subscriber_iterator& subscriber_end,
                          const wal_publisher_type::callback_param_type& param) -> wal_result_code {
    order_ticket* obj = publisher.get_private_data();
    if (nullptr == obj) {
      return wal_result_code::kOk;
    }

    rpc::context::message_holder<PROJECT_NAMESPACE_ID::SSTradeOrderTicketEventSync> notify_msg(param.context);
    protobuf_copy_message(*notify_msg->mutable_data()->mutable_ticket_key(), obj->get_ticket_key());
    notify_msg->mutable_data()->set_ticket_martet_id(obj->get_trade_market_id());
    notify_msg->mutable_data()->set_data_version(obj->get_current_data_version());

    // Collect subscribers by server id
    std::unordered_map<uint64_t, std::list<PROJECT_NAMESPACE_ID::DUserIDKey>> svrs;
    for (; subscriber_begin != subscriber_end; ++subscriber_begin) {
      if (!subscriber_begin->second) {
        continue;
      }

      if (subscriber_begin->second->is_offline(param.context.get().logical_now())) {
        continue;
      }

      order_ticket_wal_publisher_log_operator::strong_ptr<order_ticket_subscriber> sub =
          subscriber_begin->second->get_private_data().data;
      if (!sub) {
        continue;
      }

      uint64_t svr_id = sub->get_server_instance_id();
      if (0 != svr_id) {
        svrs[svr_id].push_back(sub->get_key());
      }
    }

    if (svrs.empty()) {
      return wal_result_code::kOk;
    }

    if (!global_order_manager::is_instance_destroyed()) {
      global_order_manager::me()->global_metrics_increase_order_ticket_dump_wal_snapshot_counter(1);
    }

    // Pack snapshot sync message
    int32_t res = obj->dump_snapshot(param.context, *notify_msg->mutable_data()->mutable_snapshot());
    if (res < 0) {
      FWLOGERROR("{} dump snapshot failed, res: {}({})", *obj, res, protobuf_mini_dumper_get_error_msg(res));
      param.result_code.get() = res;
      return wal_result_code::kOk;
    }

    // Send
    for (auto& target : svrs) {
      notify_msg->clear_user_keys();
      notify_msg->mutable_user_keys()->Reserve(static_cast<int>(target.second.size()));
      for (auto& key : target.second) {
        protobuf_copy_message(*notify_msg->add_user_keys(), key);
      }

      res = send_order_ticket_event_to_lobby(param.context, target.first, *notify_msg);
      if (0 != res) {
        FWLOGERROR("{} send trade_order_ticket_event_sync to server {:#x} failed, res: {}({})", *obj, target.first, res,
                   protobuf_mini_dumper_get_error_msg(res));
        param.result_code.get() = res;
      }
    }

    return wal_result_code::kOk;
  };

  ret->send_logs = [](wal_publisher_type& publisher, wal_publisher_type::log_const_iterator log_begin,
                      const wal_publisher_type::log_const_iterator& log_end,
                      wal_publisher_type::subscriber_iterator subscriber_begin,
                      const wal_publisher_type::subscriber_iterator& subscriber_end,
                      const wal_publisher_type::callback_param_type& param) -> wal_result_code {
    order_ticket* obj = publisher.get_private_data();
    if (nullptr == obj) {
      return wal_result_code::kOk;
    }
    if (log_begin == log_end || subscriber_begin == subscriber_end) {
      return wal_result_code::kOk;
    }

    rpc::context::message_holder<PROJECT_NAMESPACE_ID::SSTradeOrderTicketEventSync> notify_msg(param.context);
    protobuf_copy_message(*notify_msg->mutable_data()->mutable_ticket_key(), obj->get_ticket_key());
    notify_msg->mutable_data()->set_ticket_martet_id(obj->get_trade_market_id());
    notify_msg->mutable_data()->set_data_version(obj->get_current_data_version());

    // Collect subscribers by server id
    std::unordered_map<uint64_t, std::list<PROJECT_NAMESPACE_ID::DUserIDKey>> svrs;
    for (; subscriber_begin != subscriber_end; ++subscriber_begin) {
      if (!subscriber_begin->second) {
        continue;
      }

      if (subscriber_begin->second->is_offline(param.context.get().logical_now())) {
        continue;
      }

      order_ticket_wal_publisher_log_operator::strong_ptr<order_ticket_subscriber> sub =
          subscriber_begin->second->get_private_data().data;
      if (!sub) {
        continue;
      }

      uint64_t svr_id = sub->get_server_instance_id();
      if (0 != svr_id) {
        svrs[svr_id].push_back(sub->get_key());
      }
    }

    if (svrs.empty()) {
      return wal_result_code::kOk;
    }

    // Pack log sync message
    for (; log_begin != log_end; ++log_begin) {
      if (!(*log_begin)) {
        continue;
      }
      protobuf_copy_message(*notify_msg->mutable_data()->add_event_data(), **log_begin);
    }

    if (0 == notify_msg->data().event_data_size()) {
      return wal_result_code::kOk;
    }

    // Send
    for (auto& target : svrs) {
      notify_msg->clear_user_keys();
      notify_msg->mutable_user_keys()->Reserve(static_cast<int>(target.second.size()));
      for (auto& key : target.second) {
        protobuf_copy_message(*notify_msg->add_user_keys(), key);
      }

      int32_t res = send_order_ticket_event_to_lobby(param.context, target.first, *notify_msg);
      if (0 != res) {
        FWLOGERROR("{} send trade_order_ticket_event_sync to server {:#x} failed, res: {}({})", *obj, target.first, res,
                   protobuf_mini_dumper_get_error_msg(res));
        param.result_code.get() = res;
      }
    }

    return wal_result_code::kOk;
  };

  ret->check_subscriber = [](wal_publisher_type&, const wal_publisher_type::subscriber_pointer& subscriber,
                             const wal_publisher_type::callback_param_type&) -> bool {
    if (!subscriber) {
      return false;
    }

    if (!subscriber->get_private_data().data) {
      return false;
    }

    return 0 != subscriber->get_private_data().data->get_server_instance_id();
  };

  ret->on_subscriber_added = [](wal_publisher_type&, const wal_publisher_type::subscriber_pointer& /*subscriber*/,
                                const wal_publisher_type::callback_param_type&) {
    // Do nothing here
    return wal_result_code::kOk;
  };

  ret->on_subscriber_removed =
      [](wal_publisher_type& publisher, const wal_publisher_type::subscriber_pointer& subscriber,
         atfw::util::distributed_system::wal_unsubscribe_reason, const wal_publisher_type::callback_param_type& param) {
        // Remove guild_subscriber from guild_object
        if (nullptr != publisher.get_private_data() && subscriber) {
          publisher.get_private_data()->unsubscribe(param.context, subscriber->get_key());
        }

        return wal_result_code::kOk;
      };
  return ret;
}

static order_ticket_wal_publisher_type::configure_pointer create_order_ticket_publisher_congigure() {
  order_ticket_wal_publisher_type::configure_pointer ret = order_ticket_wal_publisher_type::make_configure();
  if (!ret) {
    return ret;
  }

  time_t conf_timeout = logic_config::me()->get_logic_cfg().trade().order_ticket_log_expire_timeout().seconds();
  if (conf_timeout < 30) {
    ret->gc_expire_duration = std::chrono::seconds{86400};
  } else {
    ret->gc_expire_duration = std::chrono::seconds{conf_timeout};
  }

  auto log_keep_count = logic_config::me()->get_logic_cfg().trade().order_ticket_log_keep_count();
  ret->gc_log_size = static_cast<size_t>(log_keep_count);

  auto log_max_count = logic_config::me()->get_logic_cfg().trade().order_ticket_log_max_count();
  if (log_max_count <= 0) {
    ret->max_log_size = 16;
  } else {
    ret->max_log_size = static_cast<size_t>(log_max_count);
  }

  time_t conf_interval =
      logic_config::me()->get_logic_cfg().trade().order_ticket_subscribe_heartbeat_interval().seconds();
  ret->subscriber_timeout = std::chrono::seconds{((conf_interval * 25) / 10) + 60};

  return ret;
}
}  // namespace

order_ticket_wal_publisher_log_operator::strong_ptr<order_ticket_wal_publisher_type> create_order_ticket_publisher(
    order_ticket& order_ticket_obj) {
  return order_ticket_wal_publisher_type::create(create_order_ticket_publisher_vtable(),
                                                 create_order_ticket_publisher_congigure(), &order_ticket_obj);
}

int32_t send_order_ticket_event_to_lobby(rpc::context& ctx, uint64_t server_id,
                                         PROJECT_NAMESPACE_ID::SSTradeOrderTicketEventSync& message) {
  auto node = ss_msg_dispatcher::me()->get_target_server_node(server_id);
  if (node && !node->get_discovery_info().name().empty()) {
    return rpc::lobby::oneway::trade_order_ticket_event_sync(ctx, *node, message);
  }

  // Sending by ID can still use a cached endpoint or the atbus fallback.
  return rpc::lobby::trade_order_ticket_event_sync(ctx, server_id, message).unwrap();
}
