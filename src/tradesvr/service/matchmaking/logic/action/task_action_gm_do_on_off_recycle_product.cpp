// Copyright 2026 atframework

#include "logic/action/task_action_gm_do_on_off_recycle_product.h"

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/pbdesc/svr.const.err.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include "logic/global_matchmaking_manager.h"

template class task_action_ss_rpc_base<atframework::trade::SSMatchMakingDoOnOffRecycleProductReq,
                                       atframework::trade::SSMatchMakingDoOnOffRecycleProductRsp>;

namespace handle {
namespace trade_matchmaking {
const char* task_action_gm_do_on_off_recycle_product::name() const {
  return "task_action_gm_do_on_off_recycle_product";
}

task_action_gm_do_on_off_recycle_product::result_type task_action_gm_do_on_off_recycle_product::operator()() {
  auto& response = get_response_body();
  const auto result = RPC_AWAIT_CODE_RESULT(
      global_matchmaking_manager::me()->gm_do_on_off_recycle_product(get_shared_context(), get_request_body()));
  response.set_result_code(result);
  TASK_ACTION_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
}
}  // namespace trade_matchmaking
}  // namespace handle
