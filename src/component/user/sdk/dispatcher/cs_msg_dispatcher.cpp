// Copyright 2026 atframework
// Created by owent on 2016/9/27.
//

#include "dispatcher/cs_msg_dispatcher.h"

#if defined(_WIN32) || defined(__WIN32__) || defined(WIN32)
#  include <WinSock2.h>
#endif

#include <log/log_wrapper.h>

#include <atframe/atapp.h>
#include <atgateway/protocol/libatgw_protocol_api.h>
#include <atgateway/protocol/libatgw_server_protocol.h>
#include <config/atframe_service_types.h>
#include <libatbus_protocol.h>

#include <opentelemetry/semconv/incubating/rpc_attributes.h>

#include <config/compiler/protobuf_prefix.h>

#include <protocol/pbdesc/com.const.pb.h>
#include <protocol/pbdesc/com.protocol.pb.h>
#include <protocol/pbdesc/svr.const.err.pb.h>

#include <config/compiler/protobuf_suffix.h>

#include <config/logic_config.h>
#include <logic/action/task_action_user_logout.h>
#include <logic/logic_server_setup.h>
#include <logic/session_manager.h>

#include <rpc/rpc_context.h>

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "dispatcher/task_manager.h"

#if defined(USER_SDK_DLL) && USER_SDK_DLL
#  if defined(USER_SDK_NATIVE) && USER_SDK_NATIVE
ATFW_UTIL_DESIGN_PATTERN_SINGLETON_EXPORT_DATA_DEFINITION(cs_msg_dispatcher);
#  else
ATFW_UTIL_DESIGN_PATTERN_SINGLETON_IMPORT_DATA_DEFINITION(cs_msg_dispatcher);
#  endif
#else
ATFW_UTIL_DESIGN_PATTERN_SINGLETON_VISIBLE_DATA_DEFINITION(cs_msg_dispatcher);
#endif

#if defined(PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS) && PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS
namespace {
cs_msg_dispatcher::unit_test_gateway_send_hook_t &mutable_cs_gateway_send_hook_for_unit_test() noexcept {
  static cs_msg_dispatcher::unit_test_gateway_send_hook_t hook;
  return hook;
}
}  // namespace

USER_SDK_API void cs_msg_dispatcher::set_gateway_send_hook_for_unit_test(unit_test_gateway_send_hook_t hook) {
  mutable_cs_gateway_send_hook_for_unit_test() = std::move(hook);
}

USER_SDK_API const cs_msg_dispatcher::unit_test_gateway_send_hook_t &
cs_msg_dispatcher::get_gateway_send_hook_for_unit_test() noexcept {
  return mutable_cs_gateway_send_hook_for_unit_test();
}
#endif

USER_SDK_API cs_msg_dispatcher::cs_msg_dispatcher() : is_closing_(false) {}

USER_SDK_API cs_msg_dispatcher::~cs_msg_dispatcher() {}

USER_SDK_API int32_t cs_msg_dispatcher::init() {
  is_closing_ = false;
  // 设置依赖，阻止模块在 logic_server_common 前退出
  auto suspend_timeout = protobuf_to_chrono_duration<std::chrono::system_clock::duration>(
      get_app()->get_origin_configure().timer().stop_timeout());
  suspend_stop(suspend_timeout, &logic_server_common_module::suspend_stop_callback_for_depend_module);
  return 0;
}

USER_SDK_API const char *cs_msg_dispatcher::name() const { return "cs_msg_dispatcher"; }

USER_SDK_API int cs_msg_dispatcher::stop() {
  if (is_closing_) {
    return dispatcher_implement::stop();
  }

  rpc::context ctx{rpc::context::create_without_task()};
  session_manager::me()->remove_all(ctx, static_cast<int32_t>(atframework::gateway::close_reason_t::kServerClosed),
                                    "service shutdown");
  is_closing_ = true;
  return dispatcher_implement::stop();
}

USER_SDK_API uint64_t cs_msg_dispatcher::pick_msg_task_id(msg_raw_t &) {
  // cs msg not allow resume task
  return 0;
}

USER_SDK_API const std::string &cs_msg_dispatcher::pick_rpc_name(msg_raw_t &raw_msg) {
  atframework::CSMsg *real_msg = get_protobuf_msg<atframework::CSMsg>(raw_msg);
  if (nullptr == real_msg) {
    return get_empty_string();
  }

  if (!real_msg->has_head()) {
    return get_empty_string();
  }

  switch (real_msg->head().rpc_type_case()) {
    case atframework::CSMsgHead::kRpcRequest: {
      return real_msg->head().rpc_request().rpc_name();
    }
    case atframework::CSMsgHead::kRpcStream: {
      return real_msg->head().rpc_stream().rpc_name();
    }
    case atframework::CSMsgHead::kRpcResponse: {
      return real_msg->head().rpc_response().rpc_name();
    }
    default:
      break;
  }

  return get_empty_string();
}

USER_SDK_API void cs_msg_dispatcher::on_create_task_failed(dispatcher_start_data_type &start_data, int32_t error_code) {
  const std::string &rpc_name = pick_rpc_name(start_data.message);
  if (rpc_name.empty()) {
    return;
  }

  atframework::CSMsg *real_msg = get_protobuf_msg<atframework::CSMsg>(start_data.message);
  if (nullptr == real_msg) {
    return;
  }

  if (!real_msg->has_head()) {
    return;
  }

  if (!real_msg->head().has_rpc_request() || 0 == real_msg->head().session_id() ||
      (0 == real_msg->head().session_node_id() && real_msg->head().session_node_name().empty())) {
    return;
  }

  session::key_t session_key;
  session_key.node_id = real_msg->head().session_node_id();
  session_key.node_name = real_msg->head().session_node_name();
  session_key.session_id = real_msg->head().session_id();
  std::shared_ptr<session> sess = session_manager::me()->find(session_key);
  if (!sess) {
    FWLOGWARNING("session: [{}({}), {}] may already be closing or already closed when receive rpc {}",
                 real_msg->head().session_node_id(), real_msg->head().session_node_name(),
                 real_msg->head().session_id(), rpc_name);
    return;
  }

  rpc::telemetry::tracer tracer;
  std::unique_ptr<rpc::context> child_context;
  if (nullptr != start_data.context) {
    child_context.reset(new rpc::context(*start_data.context));
  } else {
    child_context.reset(new rpc::context(rpc::context::create_without_task()));
  }
  rpc::telemetry::trace_start_option trace_start_option;
  trace_start_option.kind = ::atfw::RpcTraceSpan::SPAN_KIND_SERVER;
  trace_start_option.is_remote = true;
  trace_start_option.dispatcher = std::static_pointer_cast<dispatcher_implement>(cs_msg_dispatcher::me());
  trace_start_option.parent_network_span = &real_msg->head().rpc_trace();
  child_context->setup_tracer(tracer, rpc_name, std::move(trace_start_option));

  rpc::context::message_holder<atframework::CSMsg> rsp{*child_context};
  atframework::CSMsgHead *head = rsp->mutable_head();
  if (nullptr == head) {
    FWLOGERROR("malloc header failed when pack response of {} (session: [{:#x}, {}])", rpc_name,
               real_msg->head().session_node_id(), real_msg->head().session_id());
    return;
  }

  head->set_client_sequence(real_msg->head().client_sequence());
  if (PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND == error_code) {
    head->set_error_code(PROJECT_NAMESPACE_ID::EN_ERR_INVALID_PARAM);
  } else if (error_code < 0) {
    head->set_error_code(error_code);
  } else {
    head->set_error_code(PROJECT_NAMESPACE_ID::err::EN_SYS_UNKNOWN);
  }
  head->set_session_id(real_msg->head().session_id());
  head->set_session_node_id(real_msg->head().session_node_id());
  head->set_session_node_name(real_msg->head().session_node_name());
  head->set_timestamp(util::time::time_utility::get_now());

  head->mutable_rpc_response()->set_version(logic_config::me()->get_atframework_settings().rpc_version());
  head->mutable_rpc_response()->set_rpc_name(rpc_name);
  const ::ATBUS_MACRO_PROTOBUF_NAMESPACE_ID::MethodDescriptor *method = get_registered_method(rpc_name);
  if (nullptr != method) {
    head->mutable_rpc_response()->set_type_url(method->output_type()->full_name());
  }

  int res = sess->send_msg_to_client(*child_context, *rsp);
  if (res < 0) {
    FWLOGERROR("Send rpc response failed of {} (session: [{:#x}, {}]) to [{:#x}: {}] failed, result_code: {}({})",
               rpc_name, real_msg->head().session_node_id(), real_msg->head().session_id(),
               real_msg->head().session_node_id(),
               get_app()->convert_app_id_to_string(real_msg->head().session_node_id()), res,
               protobuf_mini_dumper_get_error_msg(res));
  }
}

USER_SDK_API int32_t cs_msg_dispatcher::dispatch(const atfw::atapp::app::message_sender_t &source,
                                                 const atfw::atapp::app::message_t &msg) {
  if (static_cast<int32_t>(::atfw::component::service_type::kAtGateway) != msg.type) {
    FWLOGERROR("message type {} invalid", msg.type);
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  uint64_t from_server_id = source.id;

  if (msg.data.empty() || 0 == from_server_id) {
    FWLOGERROR("receive a message from unknown source");
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  ::atfw::gateway::server_message req_msg;
  if (false ==
      req_msg.ParseFromArray(reinterpret_cast<const void *>(msg.data.data()), static_cast<int>(msg.data.size()))) {
    FWLOGERROR("receive msg of {} bytes from [{:#x}: {}] parse failed: {}", msg.data.size(), from_server_id,
               get_app()->convert_app_id_to_string(from_server_id), req_msg.InitializationErrorString());
    return 0;
  }

  int ret = PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
  switch (req_msg.body().cmd_case()) {
    case ::atfw::gateway::server_message_body::kPost: {
      const ::atfw::gateway::server_message_body_post &post = req_msg.body().post();

      rpc::context ctx{rpc::context::create_without_task()};
      atframework::CSMsg *cs_msg = ctx.create<atframework::CSMsg>();
      if (nullptr == cs_msg) {
        FWLOGERROR("{} create message instance failed", name());
        ret = PROJECT_NAMESPACE_ID::err::EN_SYS_MALLOC;
        break;
      }

      session::key_t session_key;
      session_key.node_id = from_server_id;
      session_key.session_id = req_msg.head().session_id();

      std::shared_ptr<session> sess = session_manager::me()->find(session_key);
      if (!sess) {
        FWLOGERROR("session [{:#x}: {}, {}] not found, try to kickoff", session_key.node_id,
                   get_app()->convert_app_id_to_string(session_key.node_id), session_key.session_id);
        ret = PROJECT_NAMESPACE_ID::err::EN_SYS_NOTFOUND;

        send_kickoff(session_key.node_id, session_key.session_id, PROJECT_NAMESPACE_ID::EN_CRT_SESSION_NOT_FOUND,
                     "session not found");
        break;
      }

      dispatcher_raw_message callback_msg = dispatcher_make_default<dispatcher_raw_message>();
      ret = unpack_protobuf_msg(*cs_msg, callback_msg, reinterpret_cast<const void *>(post.content().data()),
                                post.content().size());
      if (ret != 0) {
        FWLOGERROR("{} unpack received message from [{:#x}: {}], session id: {} failed, result_code: %d", name(),
                   session_key.node_id, get_app()->convert_app_id_to_string(session_key.node_id),
                   session_key.session_id, ret);
        return ret;
      }

      cs_msg->mutable_head()->set_session_node_id(session_key.node_id);
      cs_msg->mutable_head()->set_session_node_name(session_key.node_name);
      cs_msg->mutable_head()->set_session_id(session_key.session_id);

      sess->write_actor_log_head(ctx, *cs_msg, post.content().size(), true);

      if (task_manager::me()->is_busy()) {
        cs_msg->mutable_head()->set_error_code(PROJECT_NAMESPACE_ID::EN_ERR_SYSTEM_BUSY);
        sess->send_msg_to_client(ctx, *cs_msg);
        FWLOGINFO("server busy and send msg back to session [{:#x}: {}, {}]", session_key.node_id,
                  get_app()->convert_app_id_to_string(session_key.node_id), session_key.session_id);
        break;
      }

      rpc::telemetry::tracer tracer;
      rpc::telemetry::trace_start_option trace_start_option;
      trace_start_option.kind = ::atfw::RpcTraceSpan::SPAN_KIND_SERVER;
      trace_start_option.is_remote = true;
      trace_start_option.dispatcher = std::static_pointer_cast<dispatcher_implement>(cs_msg_dispatcher::me());
      if (cs_msg->head().has_rpc_trace()) {
        trace_start_option.parent_network_span = &cs_msg->head().rpc_trace();
      } else {
        trace_start_option.parent_network_span = nullptr;
      }
      rpc::telemetry::trace_attribute_pair_type internal_rpc_trace_attributes[] = {
          {opentelemetry::semconv::rpc::kRpcSystemName, "internal"},
          {opentelemetry::semconv::rpc::kRpcMethod, "cs_msg_dispatcher/dispatch"}};
      trace_start_option.attributes = internal_rpc_trace_attributes;
      ctx.setup_tracer(tracer, "cs_msg_dispatcher", std::move(trace_start_option));

      dispatcher_result_t res = on_receive_message(ctx, callback_msg, nullptr, cs_msg->head().client_sequence());
      ret = res.result_code;
      if (ret < 0) {
        FWLOGERROR("{} on receive message callback from [{:#x}: {}, {}] failed, result_code: {}", name(),
                   session_key.node_id, get_app()->convert_app_id_to_string(session_key.node_id),
                   session_key.session_id, ret);
      }
      tracer.finish({ret, {}});
      break;
    }
    case ::atfw::gateway::server_message_body::kAddSession: {
      const ::atfw::gateway::server_message_body_session &sess_data = req_msg.body().add_session();

      session::key_t session_key;
      session_key.node_id = from_server_id;
      session_key.session_id = req_msg.head().session_id();

      // check closing ...
      if (is_closing_) {
        FWLOGWARNING("destroy session [{:#x}: {}, {}] because app is closing", session_key.node_id,
                     get_app()->convert_app_id_to_string(session_key.node_id), session_key.session_id);
        ret = PROJECT_NAMESPACE_ID::err::EN_SYS_SERVER_SHUTDOWN;
        send_kickoff(session_key.node_id, session_key.session_id,
                     static_cast<int32_t>(::atfw::gateway::close_reason_t::kServerClosed), "server is closing");
        break;
      }

      FWLOGINFO("create new session [{:#x}: {}, {}], address: {}:{}", session_key.node_id,
                get_app()->convert_app_id_to_string(session_key.node_id), session_key.session_id, sess_data.client_ip(),
                sess_data.client_port());

      session_manager::sess_ptr_t sess = session_manager::me()->find(session_key);
      if (sess) {
        if (sess->check_flag(session::flag_t::EN_SESSION_FLAG_CLOSING)) {
          rpc::context ctx{rpc::context::create_without_task()};
          session_manager::me()->remove(ctx, sess, static_cast<int32_t>(::atfw::gateway::close_reason_t::kKickoff),
                                        "session is closing");
        } else {
          FWLOGWARNING("session [{:#x}: {}, {}] already exists, address: {}:{}", session_key.node_id,
                       get_app()->convert_app_id_to_string(session_key.node_id), session_key.session_id,
                       sess_data.client_ip(), sess_data.client_port());
          ret = PROJECT_NAMESPACE_ID::err::EN_SYS_MALLOC;
          send_kickoff(session_key.node_id, session_key.session_id,
                       static_cast<int32_t>(::atfw::gateway::close_reason_t::kServerBusy), "session already exists");
          break;
        }
      }
      sess = session_manager::me()->create(session_key);
      if (!sess) {
        FWLOGERROR("malloc failed");
        ret = PROJECT_NAMESPACE_ID::err::EN_SYS_MALLOC;
        send_kickoff(session_key.node_id, session_key.session_id,
                     static_cast<int32_t>(::atfw::gateway::close_reason_t::kServerBusy), "malloc failed");
        break;
      }

      break;
    }
    case ::atfw::gateway::server_message_body::kRemoveSession: {
      session::key_t session_key;
      session_key.node_id = from_server_id;
      session_key.session_id = req_msg.head().session_id();
      std::shared_ptr<session> sess = session_manager::me()->find(session_key);
      if (sess) {
        sess->set_flag(session::flag_t::EN_SESSION_FLAG_GATEWAY_REMOVED, true);
        if (sess->check_flag(session::flag_t::EN_SESSION_FLAG_CLOSING)) {
          FWLOGINFO("session [{:#x}: {}, {}] is closing, skip to create new task", session_key.node_id,
                    get_app()->convert_app_id_to_string(session_key.node_id), session_key.session_id);
          break;
        }
      }

      // session 移除前强制update一次，用以处理debug调试断点导致task_action_user_logout被立刻认为超时
      atfw::util::time::time_utility::update();

      FWLOGINFO("remove session [{:#x}: {}, {}]", session_key.node_id,
                get_app()->convert_app_id_to_string(session_key.node_id), session_key.session_id);

      // logout task
      task_type_trait::task_type task_inst;
      task_action_user_logout::ctor_param_t task_param;
      task_param.atgateway_session_id = session_key.session_id;
      task_param.atgateway_node_id = session_key.node_id;

      ret = task_manager::me()->create_task<task_action_user_logout>(task_inst, std::move(task_param));
      if (0 == ret) {
        dispatcher_start_data_type start_data = dispatcher_make_default<dispatcher_start_data_type>();

        ret = task_manager::me()->start_task(task_inst, start_data);
        if (0 != ret) {
          FWLOGERROR("run logout task failed, result_code: {}", ret);
          rpc::context ctx{rpc::context::create_without_task()};
          session_manager::me()->remove(ctx, session_key);
        }
      } else {
        FWLOGERROR("create logout task failed, result_code: {}", ret);
        rpc::context ctx{rpc::context::create_without_task()};
        session_manager::me()->remove(ctx, session_key);
      }
      break;
    }
    case ::atfw::gateway::server_message_body::kSetRouterRsp: {
      session::key_t session_key;
      session_key.node_id = from_server_id;
      session_key.session_id = req_msg.head().session_id();

      const ::atfw::gateway::server_message_body_set_router &set_router_result = req_msg.body().set_router_rsp();
      if (req_msg.head().error_code() < 0) {
        FWLOGERROR(
            "session [{:#x}: {}, {}] set router(target_server_id={}, target_service_name={}), failed. result_code: {}",
            session_key.node_id, get_app()->convert_app_id_to_string(session_key.node_id), session_key.session_id,
            set_router_result.target_service_id(),
            atfw::util::nostd::string_view{set_router_result.target_service_name().data(),
                                           set_router_result.target_service_name().size()},
            req_msg.head().error_code());
      } else {
        FWLOGINFO("session [{:#x}: {}, {}] set router(target_server_id={}, target_service_name={}), succeeded",
                  session_key.node_id, get_app()->convert_app_id_to_string(session_key.node_id), session_key.session_id,
                  set_router_result.target_service_id(),
                  atfw::util::nostd::string_view{set_router_result.target_service_name().data(),
                                                 set_router_result.target_service_name().size()});
      }
      break;
    }
    default:
      FWLOGERROR("receive a unsupport atgateway message of invalid cmd: {}",
                 static_cast<int>(req_msg.body().cmd_case()));
      break;
  }

  return ret;
}

namespace {
// Pack a downstream post payload into a serialized atfw::gateway::server_message. session_id 0 means
// the message is a broadcast to the whole gateway node.
bool pack_gateway_post_message(uint64_t session_id, const void *buffer, size_t len, std::string &packed_buffer) {
  ::atfw::gateway::server_message msg;
  msg.mutable_head()->set_session_id(session_id);
  msg.mutable_body()->mutable_post()->set_content(buffer, len);
  return msg.SerializeToString(&packed_buffer);
}
}  // namespace

int32_t cs_msg_dispatcher::send_serialized_to_gateway(uint64_t node_id, int32_t service_type, uint64_t session_id,
                                                      const std::vector<uint64_t> *session_ids,
                                                      const std::string &packed_buffer) {
#if defined(PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS) && PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS
  if (const auto &hook = get_gateway_send_hook_for_unit_test()) {
    unit_test_gateway_send_request request;
    request.node_id = node_id;
    request.service_type = service_type;
    request.session_id = session_id;
    request.session_ids = session_ids;
    request.data = gsl::span<const unsigned char>{reinterpret_cast<const unsigned char *>(packed_buffer.data()),
                                                  packed_buffer.size()};
    int32_t hook_result = 0;
    if (hook(request, hook_result)) {
      return hook_result;
    }
  }
#else
  (void)session_id;
  (void)session_ids;
#endif

  int ret = get_app()->get_bus_node()->send_data(
      node_id, service_type,
      gsl::span<const unsigned char>{reinterpret_cast<const unsigned char *>(packed_buffer.data()),
                                     packed_buffer.size()});
  // Keep the pre-convergence logging scope: only the data/broadcast paths logged bus failures,
  // send_kickoff/send_set_router (service_type 0) returned the result silently.
  if (ret < 0 && 0 != service_type) {
    if (0 == session_id) {
      FWLOGERROR("broadcast data to atgateway [{:#x}: {}] failed, result_code: {}", node_id,
                 get_app()->convert_app_id_to_string(node_id), ret);
    } else {
      FWLOGERROR("send data to session [{:#x}: {}, {}] failed, result_code: {}", node_id,
                 get_app()->convert_app_id_to_string(node_id), session_id, ret);
    }
  }

  return ret;
}

USER_SDK_API int32_t cs_msg_dispatcher::send_kickoff(uint64_t node_id, uint64_t session_id, int32_t reason,
                                                     atfw::util::nostd::string_view message) {
  atfw::atapp::app *owner = get_app();
  if (nullptr == owner) {
    FWLOGERROR("not in a atapp");
    return PROJECT_NAMESPACE_ID::err::EN_SYS_INIT;
  }

  ::atfw::gateway::server_message msg;
  msg.mutable_head()->set_session_id(session_id);
  msg.mutable_head()->set_error_code(reason);

  ::atfw::gateway::server_message_body_close_reason *kickoff = msg.mutable_body()->mutable_kickoff_session();
  kickoff->set_reason(reason);
  kickoff->set_message(message.data(), message.size());

  std::string packed_buffer;
  if (false == msg.SerializeToString(&packed_buffer)) {
    FWLOGERROR("try to kickoff {} with serialize failed: {}", session_id, msg.InitializationErrorString());
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
  }

  return send_serialized_to_gateway(node_id, 0, session_id, nullptr, packed_buffer);
}

USER_SDK_API int32_t cs_msg_dispatcher::send_set_router(uint64_t node_id, uint64_t session_id,
                                                        uint64_t target_service_id,
                                                        atfw::util::nostd::string_view target_service_name) {
  atfw::atapp::app *owner = get_app();
  if (nullptr == owner) {
    FWLOGERROR("not in a atapp");
    return PROJECT_NAMESPACE_ID::err::EN_SYS_INIT;
  }

  ::atfw::gateway::server_message msg;
  msg.mutable_head()->set_session_id(session_id);

  ::atfw::gateway::server_message_body_set_router *set_router = msg.mutable_body()->mutable_set_router_req();
  set_router->set_target_service_id(target_service_id);
  set_router->set_target_service_name(target_service_name.data(), target_service_name.size());

  std::string packed_buffer;
  if (false == msg.SerializeToString(&packed_buffer)) {
    FWLOGERROR("try to set router {} with serialize failed: {}", session_id, msg.InitializationErrorString());
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
  }

  return send_serialized_to_gateway(node_id, 0, session_id, nullptr, packed_buffer);
}

USER_SDK_API int32_t cs_msg_dispatcher::send_data(uint64_t node_id, uint64_t session_id, const void *buffer,
                                                  size_t len) {
  atfw::atapp::app *owner = get_app();
  if (nullptr == owner) {
    FWLOGERROR("not in a atapp");
    return PROJECT_NAMESPACE_ID::err::EN_SYS_INIT;
  }

  if (nullptr == buffer || 0 == len) {
    return 0;
  }

  std::string packed_buffer;
  if (!pack_gateway_post_message(session_id, buffer, len, packed_buffer)) {
    FWLOGERROR("try to send {} bytes data to [{:#x}: {}] with serialize failed", len, session_id,
               get_app()->convert_app_id_to_string(session_id));
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
  }

  return send_serialized_to_gateway(node_id, static_cast<int32_t>(::atfw::component::service_type::kAtGateway),
                                    session_id, nullptr, packed_buffer);
}

USER_SDK_API int32_t cs_msg_dispatcher::broadcast_data(uint64_t node_id, const void *buffer, size_t len) {
  return send_data(node_id, 0, buffer, len);
}

USER_SDK_API int32_t cs_msg_dispatcher::broadcast_data(uint64_t node_id, const std::vector<uint64_t> &session_ids,
                                                       const void *buffer, size_t len) {
  atfw::atapp::app *owner = get_app();
  if (nullptr == owner) {
    FWLOGERROR("not in a atapp");
    return PROJECT_NAMESPACE_ID::err::EN_SYS_INIT;
  }

  if (nullptr == buffer || 0 == len) {
    return 0;
  }

  std::string packed_buffer;
  if (!pack_gateway_post_message(0, buffer, len, packed_buffer)) {
    FWLOGERROR("try to broadcast {} bytes data with serialize failed", len);
    // Preserve the pre-convergence quirk: this overload reports success on serialize failure.
    return 0;
  }

  return send_serialized_to_gateway(node_id, static_cast<int32_t>(::atfw::component::service_type::kAtGateway), 0,
                                    &session_ids, packed_buffer);
}
