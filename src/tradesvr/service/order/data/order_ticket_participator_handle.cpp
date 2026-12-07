// Copyright 2026 atframework
// Created by owent on 2026-11-30

#include "data/order_ticket_participator_handle.h"

#include <config/compiler/protobuf_prefix.h>

#include <protocol/pbdesc/svr.const.err.pb.h>

#include <config/compiler/protobuf_suffix.h>

#include <common/string_oprs.h>
#include <gsl/select-gsl.h>
#include <log/log_wrapper.h>
#include <time/time_utility.h>

#include <config/logic_config.h>

#include <memory/object_allocator.h>

#include <functional>
#include <memory>

#include "data/order_ticket.h"
#include "data/order_ticket_wal_handle.h"
#include "rpc/rpc_common_types.h"
#include "trade/trade_algorithm.h"

namespace {
static atfw::util::memory::strong_rc_ptr<order_transaction_participator_handle::vtable_type>
create_trade_transaction_vtable() {
  static atfw::util::memory::strong_rc_ptr<order_transaction_participator_handle::vtable_type> ret;
  if (ret) {
    return ret;
  }

  ret = atfw::memory::object_allocator::make_strong_rc<order_transaction_participator_handle::vtable_type>();
  if (!ret) {
    return ret;
  }

  ret->do_event = [](rpc::context& ctx, atframework::distributed_system::transaction_participator_handle& handle,
                     const atframework::distributed_system::transaction_participator_handle::storage_type& storage)
      -> rpc::result_code_type {
    order_ticket* order_ticket_ptr = reinterpret_cast<order_ticket*>(handle.get_private_data());
    if (nullptr == order_ticket_ptr) {
      FWLOGERROR("transaction_participator_handle {} should not has no private data", handle.get_participator_key());
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_UNKNOWN);
    }

    if (order_ticket_ptr->has_finished_transaction(ctx, storage.metadata().transaction_uuid())) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
    }

    auto event_data = order_ticket_ptr->mutable_transaction_participator_data(storage.metadata().transaction_uuid(),
                                                                              storage.participator_data());
    if (!event_data) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK);
    }

    RPC_RETURN_CODE(
        RPC_AWAIT_CODE_RESULT(order_ticket_ptr->do_transcation_event(ctx, *event_data, storage.metadata())));
  };

  ret->check_prepare = [](rpc::context& ctx, atframework::distributed_system::transaction_participator_handle& handle,
                          atframework::distributed_system::transaction_participator_handle::storage_type& storage,
                          atframework::distributed_system::transaction_participator_failure_reason&
                          /*failure_reason*/) -> rpc::result_code_type {
    order_ticket* order_ticket_ptr = reinterpret_cast<order_ticket*>(handle.get_private_data());
    if (nullptr == order_ticket_ptr) {
      FWLOGERROR("transaction_participator_handle {} should not has no private data", handle.get_participator_key());
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_UNKNOWN);
    }

    auto event_data = order_ticket_ptr->mutable_transaction_participator_data(storage.metadata().transaction_uuid(),
                                                                              storage.participator_data());
    if (!event_data) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK);
    }

    RPC_RETURN_CODE(RPC_AWAIT_CODE_RESULT(order_ticket_ptr->try_transcation(ctx, *event_data)));
  };

  ret->check_writable = [](rpc::context&, atframework::distributed_system::transaction_participator_handle& handle,
                           bool& writable) -> int32_t {
    writable = false;
    order_ticket* order_ticket_ptr = reinterpret_cast<order_ticket*>(handle.get_private_data());
    if (nullptr == order_ticket_ptr) {
      FWLOGERROR("transaction_participator_handle {} should not has no private data", handle.get_participator_key());
      return PROJECT_NAMESPACE_ID::err::EN_SYS_UNKNOWN;
    }

    writable = order_ticket_ptr->is_writeable();
    return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
  };

  ret->on_finish_running =
      [](rpc::context& ctx, atframework::distributed_system::transaction_participator_handle& handle,
         const atframework::distributed_system::transaction_participator_handle::storage_type& storage)
      -> rpc::result_code_type {
    order_ticket* order_ticket_ptr = reinterpret_cast<order_ticket*>(handle.get_private_data());
    if (nullptr == order_ticket_ptr) {
      FWLOGERROR("transaction_participator_handle {} should not has no private data", handle.get_participator_key());
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_UNKNOWN);
    }

    order_ticket_ptr->remove_transaction_data(ctx, storage.metadata().transaction_uuid(), storage.participator_data());
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
  };

  ret->on_rejected = [](rpc::context& ctx, order_transaction_participator_handle& handle,
                        const order_transaction_participator_handle::storage_type& storage) -> rpc::result_code_type {
    auto* ticket = static_cast<order_ticket*>(handle.get_private_data());
    if (nullptr == ticket) {
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_UNKNOWN);
    }
    ticket->remember_finished_transaction(ctx, storage.metadata());
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
  };

  ret->on_resolve_task_finished =
      [](rpc::context& ctx,
         atframework::distributed_system::transaction_participator_handle& handle) -> rpc::result_code_type {
    order_ticket* order_ticket_ptr = reinterpret_cast<order_ticket*>(handle.get_private_data());
    if (nullptr == order_ticket_ptr) {
      FWLOGERROR("transaction_participator_handle {} should not has no private data", handle.get_participator_key());
      RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SYS_UNKNOWN);
    }

    order_ticket_ptr->broadcast_event_logs(ctx);
    RPC_RETURN_CODE(PROJECT_NAMESPACE_ID::err::EN_SUCCESS);
  };

  return ret;
}
}  // namespace

atfw::util::memory::strong_rc_ptr<order_transaction_participator_handle> create_transaction_handle(
    order_ticket& ticket) {
  auto key = atfw::trade_api::trade_ticket_to_transaction_participator_key(
      ticket.get_area_code(), ticket.get_order_ticket_id(), ticket.get_slot_id(), ticket.get_order_type());
  auto ret = atfw::memory::object_allocator::make_strong_rc<order_transaction_participator_handle>(
      create_trade_transaction_vtable(), key);
  ret->set_private_data(reinterpret_cast<void*>(&ticket));
  return ret;
}
