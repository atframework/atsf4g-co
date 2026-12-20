// Copyright 2026 atframework

#include "logic/action/task_action_matchmaking_main_notify_replicated.h"

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/pbdesc/svr.const.err.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include "logic/global_matchmaking_manager.h"

template class task_action_ss_rpc_base<atframework::trade::SSMatchMakingNotifyProductReplicatedProcessReq,
                                       atframework::trade::SSMatchMakingNotifyProductReplicatedProcessRsp>;

namespace handle {
namespace trade_matchmaking {
const char* task_action_matchmaking_main_notify_replicated::name() const {
  return "task_action_matchmaking_main_notify_replicated";
}

task_action_matchmaking_main_notify_replicated::result_type
task_action_matchmaking_main_notify_replicated::operator()() {
  if (is_stream_rpc()) {
    disable_response_message();
  }
  auto& response = get_response_body();
  const auto result = RPC_AWAIT_CODE_RESULT(
      global_matchmaking_manager::me()->matchmaking_main_notify_replicated(get_shared_context(), get_request_body()));
  response.set_result_code(result);
  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}
}  // namespace trade_matchmaking
}  // namespace handle
