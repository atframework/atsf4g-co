// Copyright 2021 atframework
// Created by owent on 2022-03-17.
//

#include "rpc/db/hash_table.h"

#include <config/compiler/protobuf_prefix.h>

#include <protocol/pbdesc/svr.const.err.pb.h>
#include <protocol/pbdesc/svr.const.pb.h>

#include <config/compiler/protobuf_suffix.h>

#include <opentelemetry/semconv/incubating/db_attributes.h>
#include <opentelemetry/semconv/incubating/rpc_attributes.h>

#include <log/log_wrapper.h>

#include <hiredis_happ.h>

#include <config/extern_log_categorize.h>
#include <config/logic_config.h>
#include <dispatcher/db_msg_dispatcher.h>
#include <dispatcher/task_manager.h>

#include <memory/object_allocator.h>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "rpc/db/db_utils.h"
#include "rpc/rpc_async_invoke.h"
#include "rpc/rpc_common_types.h"
#include "rpc/rpc_utils.h"

namespace rpc {
namespace db {
namespace hash_table {
namespace {
static int32_t unpack_nothing(rpc::context *, db_message_t &, const redisReply *) {
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}
}  // namespace

#if defined(PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS) && PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS
namespace {
unit_test_hook_t &mutable_hash_table_hook_for_unit_test() noexcept {
  static unit_test_hook_t hook;
  return hook;
}
}  // namespace

SERVER_FRAME_API void set_hash_table_hook_for_unit_test(unit_test_hook_t hook) {
  mutable_hash_table_hook_for_unit_test() = std::move(hook);
}

SERVER_FRAME_API const unit_test_hook_t &get_hash_table_hook_for_unit_test() noexcept {
  return mutable_hash_table_hook_for_unit_test();
}

#  define RPC_DB_UNIT_TEST_HOOK_CALL(OP, ...)                                                   \
    {                                                                                           \
      if (const auto &__ut_hook = ::rpc::db::hash_table::get_hash_table_hook_for_unit_test()) { \
        ::rpc::db::hash_table::unit_test_request __ut_req;                                      \
        __ut_req.op = OP;                                                                       \
        __ut_req.ctx = &ctx;                                                                    \
        __ut_req.channel = channel;                                                             \
        __ut_req.key = key;                                                                     \
        __VA_ARGS__                                                                             \
        int32_t __ut_result = 0;                                                                \
        if (__ut_hook(__ut_req, __ut_result)) {                                                 \
          RPC_DB_RETURN_CODE(__tracer.finish({__ut_result, __trace_attributes}));               \
        }                                                                                       \
      }                                                                                         \
    }
#else
#  define RPC_DB_UNIT_TEST_HOOK_CALL(OP, ...)
#endif

namespace {
// Every argument of one command is packed into the shared thread-local buffer, so a push that returns false means the
// command does not fit and must not be sent (see rpc::db::get_pack_buffer_capacity). Callers report EN_SYS_BUFF_EXTEND.

// Push the command name and the record key shared by almost every command.
bool push_command_and_key(redis_args &args, const char *command, gsl::string_view key) {
  return args.push(command) && args.push(key.data(), key.size());
}

// Push the CAS script prelude: EVALSHA + sha1 + numkeys + key.
bool push_cas_command(redis_args &args, db_msg_dispatcher::script_type script, gsl::string_view key) {
  return args.push("EVALSHA") && args.push(db_msg_dispatcher::me()->get_db_script_sha1(script)) && args.push(1) &&
         args.push(key.data(), key.size());
}
}  // namespace

namespace key_value {
SERVER_FRAME_API result_type get_all(rpc::context &ctx, uint32_t channel, gsl::string_view key,
                                     atfw::util::memory::strong_rc_ptr<db_key_value_message_result_t> output,
                                     db_msg_dispatcher::unpack_fn_t unpack_fn) {
  rpc::context __child_ctx(ctx);
  rpc::telemetry::trace_attribute_pair_type __trace_attributes[] = {
      {opentelemetry::semconv::rpc::kRpcSystemName, "atrpc.db"},
      {opentelemetry::semconv::rpc::kRpcMethod, "rpc.db.hash_table/get_all"},
      {opentelemetry::semconv::db::kDbSystemName, opentelemetry::semconv::db::DbSystemNameValues::kRedis}};

  rpc::telemetry::trace_start_option __trace_option;
  __trace_option.dispatcher = std::static_pointer_cast<dispatcher_implement>(db_msg_dispatcher::me());
  __trace_option.is_remote = true;
  __trace_option.kind = atframework::RpcTraceSpan::SPAN_KIND_CLIENT;
  __trace_option.attributes = __trace_attributes;

  rpc::telemetry::tracer __tracer = __child_ctx.make_tracer("rpc.db.hash_table/get_all", std::move(__trace_option));

  if (ctx.get_task_context().task_id == 0) {
    FWLOGERROR("current not in a task");
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_NO_TASK, __trace_attributes}));
  }

  RPC_DB_UNIT_TEST_HOOK_CALL(unit_test_request::op_type::kv_get_all, { __ut_req.kv_output = output.get(); })

  redis_args args(2);
  if (!push_command_and_key(args, "HGETALL", key)) {
    FWLOGERROR("get_all [key={}] failed, arguments do not fit the DB pack buffer", key);
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND, __trace_attributes}));
  }

  FWCLOGINFO(log_categorize_t::DB, "table [key={}] start to get all data", key);
  uint64_t rpc_sequence = 0;
  int res = db_msg_dispatcher::me()->send_msg(
      static_cast<db_msg_dispatcher::channel_t::type>(channel), key.data(), key.size(), ctx.get_task_context().task_id,
      logic_config::me()->get_local_server_id(), unpack_fn, rpc_sequence, static_cast<int>(args.size()),
      args.get_args_values(), args.get_args_lengths());

  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  dispatcher_await_options await_options = dispatcher_make_default<dispatcher_await_options>();
  await_options.sequence = rpc_sequence;
  await_options.timeout = rpc::make_duration_or_default(logic_config::me()->get_logic_cfg().task().csmsg().timeout(),
                                                        std::chrono::seconds{6});

  // 协程操作
  db_message_t db_message;
  res = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, db_message, await_options));
  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  if (!db_message.body_message) {
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND, __trace_attributes}));
  }
  output->message.swap(db_message.body_message);
  output->version = db_message.head_message.response_int();

  if (output->version != 0) {
    FWCLOGINFO(log_categorize_t::DB, "table [key={}] get all cas_version: {}", key, output->version);
  } else {
    FWCLOGINFO(log_categorize_t::DB, "table [key={}] get all", key);
  }
  FWCLOGDEBUG(log_categorize_t::DB, "table [key={}] get all result:\n{}", key,
              protobuf_mini_dumper_get_readable(*output->message->get()));

  RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SUCCESS, __trace_attributes}));
}

SERVER_FRAME_API result_type partly_get(rpc::context &ctx, uint32_t channel, gsl::string_view key,
                                        gsl::string_view *partly_get_fields, int32_t partly_get_field_count,
                                        atfw::util::memory::strong_rc_ptr<db_key_value_message_result_t> output,
                                        db_msg_dispatcher::unpack_fn_t unpack_fn) {
  rpc::context __child_ctx(ctx);
  rpc::telemetry::trace_attribute_pair_type __trace_attributes[] = {
      {opentelemetry::semconv::rpc::kRpcSystemName, "atrpc.db"},
      {opentelemetry::semconv::rpc::kRpcMethod, "rpc.db.hash_table/partly_get"},
      {opentelemetry::semconv::db::kDbSystemName, opentelemetry::semconv::db::DbSystemValues::kRedis}};
  rpc::telemetry::trace_start_option __trace_option;
  __trace_option.dispatcher = std::static_pointer_cast<dispatcher_implement>(db_msg_dispatcher::me());
  __trace_option.is_remote = true;
  __trace_option.kind = atframework::RpcTraceSpan::SPAN_KIND_CLIENT;
  __trace_option.attributes = __trace_attributes;

  rpc::telemetry::tracer __tracer = __child_ctx.make_tracer("rpc.db.hash_table/partly_get", std::move(__trace_option));

  if (ctx.get_task_context().task_id == 0) {
    FWLOGERROR("current not in a task");
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_NO_TASK, __trace_attributes}));
  }

  RPC_DB_UNIT_TEST_HOOK_CALL(unit_test_request::op_type::kv_partly_get, {
    __ut_req.partly_get_fields = partly_get_fields;
    __ut_req.partly_get_field_count = partly_get_field_count;
    __ut_req.kv_output = output.get();
  })

  size_t args_size = 2 + size_t(partly_get_field_count);
  redis_args args(args_size);
  if (!push_command_and_key(args, "HMGet", key)) {
    FWLOGERROR("partly_get [key={}] failed, arguments do not fit the DB pack buffer", key);
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND, __trace_attributes}));
  }

  for (int32_t index = 0; index < partly_get_field_count; ++index) {
    if (!args.push(partly_get_fields[index].data(), partly_get_fields[index].size())) {
      FWLOGERROR("partly_get [key={}] failed, arguments do not fit the DB pack buffer", key);
      RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND, __trace_attributes}));
    }
  }

  FWCLOGINFO(log_categorize_t::DB, "table [key={}] start to partly get data, field count: {}", key,
             partly_get_field_count);
  uint64_t rpc_sequence = 0;
  int res = db_msg_dispatcher::me()->send_msg(
      static_cast<db_msg_dispatcher::channel_t::type>(channel), key.data(), key.size(), ctx.get_task_context().task_id,
      logic_config::me()->get_local_server_id(), unpack_fn, rpc_sequence, static_cast<int>(args.size()),
      args.get_args_values(), args.get_args_lengths());

  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  dispatcher_await_options await_options = dispatcher_make_default<dispatcher_await_options>();
  await_options.sequence = rpc_sequence;
  await_options.timeout = rpc::make_duration_or_default(logic_config::me()->get_logic_cfg().task().csmsg().timeout(),
                                                        std::chrono::seconds{6});

  // 协程操作
  db_message_t db_message;
  res = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, db_message, await_options));
  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  if (!db_message.body_message) {
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND, __trace_attributes}));
  }
  output->version = db_message.head_message.response_int();
  output->message.swap(db_message.body_message);

  if (output->version != 0) {
    FWCLOGINFO(log_categorize_t::DB, "table [key={}] partly_get cas_version: {}", key, output->version);
  } else {
    FWCLOGINFO(log_categorize_t::DB, "table [key={}] partly_get", key);
  }
  FWCLOGDEBUG(log_categorize_t::DB, "table [key={}] partly_get result: \n{}", key,
              protobuf_mini_dumper_get_readable(*output->message->get()));
  RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SUCCESS, __trace_attributes}));
}

SERVER_FRAME_API result_type
batch_get_all(rpc::context &ctx, uint32_t channel, gsl::span<std::string> key,
              std::vector<atfw::util::memory::strong_rc_ptr<db_key_value_message_result_t>> &output,
              db_msg_dispatcher::unpack_fn_t unpack_fn) {
  rpc::context __child_ctx(ctx);
  rpc::telemetry::trace_attribute_pair_type __trace_attributes[] = {
      {opentelemetry::semconv::rpc::kRpcSystemName, "atrpc.db"},
      {opentelemetry::semconv::rpc::kRpcMethod, "rpc.db.hash_table/batch_get_all"},
      {opentelemetry::semconv::db::kDbSystemName, opentelemetry::semconv::db::DbSystemNameValues::kRedis}};

  rpc::telemetry::trace_start_option __trace_option;
  __trace_option.dispatcher = std::static_pointer_cast<dispatcher_implement>(db_msg_dispatcher::me());
  __trace_option.is_remote = true;
  __trace_option.kind = atframework::RpcTraceSpan::SPAN_KIND_CLIENT;
  __trace_option.attributes = __trace_attributes;

  rpc::telemetry::tracer __tracer =
      __child_ctx.make_tracer("rpc.db.hash_table/batch_get_all", std::move(__trace_option));

  if (ctx.get_task_context().task_id == 0) {
    FWLOGERROR("current not in a task");
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_NO_TASK, __trace_attributes}));
  }

  std::vector<task_type_trait::task_type> pending_action_batch_tasks;
  const size_t pending_action_batch_count = 20;
  pending_action_batch_tasks.reserve(pending_action_batch_count);

  for (size_t index = 0; index < key.size(); ++index) {
    atfw::util::time::time_utility::update();

    TASK_COMPAT_ASSIGN_CURRENT_STATUS(current_status);
    int32_t ret = task_manager::convert_task_status_to_error_code(current_status);
    if (ret < 0) {
      break;
    }

    auto current_key = key[index];
    auto output_ptr = atfw::component::memory::stl::make_strong_rc<db_key_value_message_result_t>();
    output_ptr->result = PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_CALL_NOT_READY;
    output[index] = output_ptr;
    auto invoke_task = rpc::async_invoke(
        __child_ctx, "batch_get_all get_all sub task",
        [current_key, output_ptr, channel, unpack_fn](rpc::context &sub_ctx) -> rpc::result_code_type {
          auto result = RPC_AWAIT_CODE_RESULT(get_all(sub_ctx, channel, current_key, output_ptr, unpack_fn));
          output_ptr->result = result;
          RPC_RETURN_CODE(0);
        });
    bool need_wait = false;
    if (invoke_task.is_success()) {
      if (!task_type_trait::is_exiting(*invoke_task.get_success())) {
        pending_action_batch_tasks.emplace_back(std::move(*invoke_task.get_success()));
      }
    } else {
      need_wait = true;
    }
    if (pending_action_batch_tasks.size() >= pending_action_batch_count) {
      need_wait = true;
    }

    if (need_wait) {
      auto wait_result = RPC_AWAIT_CODE_RESULT(rpc::wait_tasks(__child_ctx, pending_action_batch_tasks));
      pending_action_batch_tasks.clear();
      if (wait_result < 0) {
        FWLOGERROR("Wait sub tasks to failed, result: {}({})", wait_result,
                   protobuf_mini_dumper_get_error_msg(wait_result));
      }
    }
  }

  if (!pending_action_batch_tasks.empty()) {
    auto wait_result = RPC_AWAIT_CODE_RESULT(rpc::wait_tasks(__child_ctx, pending_action_batch_tasks));
    pending_action_batch_tasks.clear();
    if (wait_result < 0) {
      FWLOGERROR("Wait sub tasks to remove_object failed, result: {}({})", wait_result,
                 protobuf_mini_dumper_get_error_msg(wait_result));
    }
  }

  RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SUCCESS, __trace_attributes}));
}

SERVER_FRAME_API result_type
batch_partly_get(rpc::context &ctx, uint32_t channel, gsl::span<std::string> key, gsl::string_view *partly_get_fields,
                 int32_t partly_get_field_count,
                 std::vector<atfw::util::memory::strong_rc_ptr<db_key_value_message_result_t>> &output,
                 db_msg_dispatcher::unpack_fn_t unpack_fn) {
  rpc::context __child_ctx(ctx);
  rpc::telemetry::trace_attribute_pair_type __trace_attributes[] = {
      {opentelemetry::semconv::rpc::kRpcSystemName, "atrpc.db"},
      {opentelemetry::semconv::rpc::kRpcMethod, "rpc.db.hash_table/batch_partly_get"},
      {opentelemetry::semconv::db::kDbSystemName, opentelemetry::semconv::db::DbSystemValues::kRedis}};
  rpc::telemetry::trace_start_option __trace_option;
  __trace_option.dispatcher = std::static_pointer_cast<dispatcher_implement>(db_msg_dispatcher::me());
  __trace_option.is_remote = true;
  __trace_option.kind = atframework::RpcTraceSpan::SPAN_KIND_CLIENT;
  __trace_option.attributes = __trace_attributes;

  rpc::telemetry::tracer __tracer =
      __child_ctx.make_tracer("rpc.db.hash_table/batch_partly_get", std::move(__trace_option));

  if (ctx.get_task_context().task_id == 0) {
    FWLOGERROR("current not in a task");
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_NO_TASK, __trace_attributes}));
  }

  std::vector<task_type_trait::task_type> pending_action_batch_tasks;
  const size_t pending_action_batch_count = 20;
  pending_action_batch_tasks.reserve(pending_action_batch_count);

  for (size_t index = 0; index < key.size(); ++index) {
    atfw::util::time::time_utility::update();

    TASK_COMPAT_ASSIGN_CURRENT_STATUS(current_status);
    int32_t ret = task_manager::convert_task_status_to_error_code(current_status);
    if (ret < 0) {
      break;
    }

    auto current_key = key[index];
    auto output_ptr = atfw::component::memory::stl::make_strong_rc<db_key_value_message_result_t>();
    output_ptr->result = PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_CALL_NOT_READY;
    output[index] = output_ptr;
    auto invoke_task = rpc::async_invoke(
        __child_ctx, "batch_get_all get_all sub task",
        [current_key, output_ptr, channel, unpack_fn, partly_get_fields,
         partly_get_field_count](rpc::context &sub_ctx) -> rpc::result_code_type {
          auto result = RPC_AWAIT_CODE_RESULT(partly_get(sub_ctx, channel, current_key, partly_get_fields,
                                                         partly_get_field_count, output_ptr, unpack_fn));
          output_ptr->result = result;
          RPC_RETURN_CODE(0);
        });
    bool need_wait = false;
    if (invoke_task.is_success()) {
      if (!task_type_trait::is_exiting(*invoke_task.get_success())) {
        pending_action_batch_tasks.emplace_back(std::move(*invoke_task.get_success()));
      }
    } else {
      need_wait = true;
    }
    if (pending_action_batch_tasks.size() >= pending_action_batch_count) {
      need_wait = true;
    }

    if (need_wait) {
      auto wait_result = RPC_AWAIT_CODE_RESULT(rpc::wait_tasks(__child_ctx, pending_action_batch_tasks));
      pending_action_batch_tasks.clear();
      if (wait_result < 0) {
        FWLOGERROR("Wait sub tasks to failed, result: {}({})", wait_result,
                   protobuf_mini_dumper_get_error_msg(wait_result));
      }
    }
  }

  if (!pending_action_batch_tasks.empty()) {
    auto wait_result = RPC_AWAIT_CODE_RESULT(rpc::wait_tasks(__child_ctx, pending_action_batch_tasks));
    pending_action_batch_tasks.clear();
    if (wait_result < 0) {
      FWLOGERROR("Wait sub tasks to remove_object failed, result: {}({})", wait_result,
                 protobuf_mini_dumper_get_error_msg(wait_result));
    }
  }

  RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SUCCESS, __trace_attributes}));
}

SERVER_FRAME_API result_type set(rpc::context &ctx, uint32_t channel, gsl::string_view key,
                                 shared_abstract_message<google::protobuf::Message> &&store, uint64_t *version) {
  rpc::context __child_ctx(ctx);
  rpc::telemetry::trace_attribute_pair_type __trace_attributes[] = {
      {opentelemetry::semconv::rpc::kRpcSystemName, "atrpc.db"},
      {opentelemetry::semconv::rpc::kRpcMethod, "rpc.db.hash_table/key_value.set"},
      {opentelemetry::semconv::db::kDbSystemName, opentelemetry::semconv::db::DbSystemValues::kRedis}};
  rpc::telemetry::trace_start_option __trace_option;
  __trace_option.dispatcher = std::static_pointer_cast<dispatcher_implement>(db_msg_dispatcher::me());
  __trace_option.is_remote = true;
  __trace_option.kind = atframework::RpcTraceSpan::SPAN_KIND_CLIENT;
  __trace_option.attributes = __trace_attributes;

  rpc::telemetry::tracer __tracer =
      __child_ctx.make_tracer("rpc.db.hash_table/key_value.set", std::move(__trace_option));

  if (ctx.get_task_context().task_id == 0) {
    FWLOGERROR("current not in a task");
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_NO_TASK, __trace_attributes}));
  }

  std::stringstream segs_debug_info;

  std::vector<const ::google::protobuf::FieldDescriptor *> fds;
  const google::protobuf::Descriptor *descriptor = store->GetDescriptor();
  if (nullptr == descriptor) {
    FWLOGERROR("pack message {} failed, get descriptor failed", store->GetDescriptor()->full_name());
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_PACK, __trace_attributes}));
  }
  fds.reserve(static_cast<size_t>(descriptor->field_count()));
  int field_count = descriptor->field_count();
  // 2. 循环遍历每一个 FieldDescriptor
  for (int i = 0; i < field_count; ++i) {
    // 通过索引获取 FieldDescriptor
    const google::protobuf::FieldDescriptor *field_desc = descriptor->field(i);
    if (nullptr == field_desc) {
      continue;
    }
    fds.push_back(field_desc);
  }

  RPC_DB_UNIT_TEST_HOOK_CALL(unit_test_request::op_type::kv_set, {
    __ut_req.store = store.get();
    __ut_req.version = version;
  })

  size_t args_size = fds.size() * 2;
  if (version != nullptr) {
    // EVALSHA
    // sha1
    // numkeys
    // key
    // version field name + version field value
    args_size += 6;
  } else {
    // HSET
    args_size += 2;
  }
  redis_args args(args_size);
  bool pushed = false;
  if (version != nullptr) {
    pushed = push_cas_command(args, db_msg_dispatcher::script_type::kCompareAndSetHashTable, key);
  } else {
    pushed = push_command_and_key(args, "HSET", key);
  }
  if (!pushed) {
    FWLOGERROR("set [key={}] failed, arguments do not fit the DB pack buffer", key);
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND, __trace_attributes}));
  }

  int res = rpc::db::pack_message(*store, args, fds, version, &segs_debug_info);
  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  FWCLOGDEBUG(log_categorize_t::DB, "table [key={}] start to save data content: \n{}", key,
              protobuf_mini_dumper_get_readable(*store));
  if (version != nullptr) {
    FWCLOGDEBUG(log_categorize_t::DB, "table [key={}] start to save data, expect version: {}, detail: {}", key,
                *version, segs_debug_info.str());
  } else {
    FWCLOGDEBUG(log_categorize_t::DB, "table [key={}] start to save data, detail: {}", key, segs_debug_info.str());
  }

  uint64_t rpc_sequence = 0;
  res = db_msg_dispatcher::me()->send_msg(
      static_cast<db_msg_dispatcher::channel_t::type>(channel), key.data(), key.size(), ctx.get_task_context().task_id,
      logic_config::me()->get_local_server_id(), &unpack_nothing, rpc_sequence, static_cast<int>(args.size()),
      args.get_args_values(), args.get_args_lengths());

  // args unavailable now

  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  dispatcher_await_options await_options = dispatcher_make_default<dispatcher_await_options>();
  await_options.sequence = rpc_sequence;
  await_options.timeout = rpc::make_duration_or_default(logic_config::me()->get_logic_cfg().task().csmsg().timeout(),
                                                        std::chrono::seconds{6});

  // 协程操作
  db_message_t db_message;
  res = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, db_message, await_options));
  if (res < 0) {
    if (PROJECT_NAMESPACE_ID::err::EN_DB_OLD_VERSION == res && db_message.head_message.response_int() != 0 &&
        version != nullptr) {
      *version = db_message.head_message.response_int();
    }
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  if (version != nullptr) {
    *version = db_message.head_message.response_int();
    FWCLOGINFO(log_categorize_t::DB, "table [key={}] data saved, new cas_version: {}", key,
               db_message.head_message.response_int());
    FWCLOGDEBUG(log_categorize_t::DB, "detail: {}", key, db_message.head_message.response_int(), segs_debug_info.str());
  } else {
    FWCLOGINFO(log_categorize_t::DB, "table [key={}] data saved, detail: {}", key, segs_debug_info.str());
  }
  RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SUCCESS, __trace_attributes}));
}

namespace {
static result_type partly_set_impl(rpc::context &ctx, uint32_t channel, gsl::string_view key,
                                   gsl::span<const ::google::protobuf::FieldDescriptor *> partly_set_fields,
                                   shared_abstract_message<google::protobuf::Message> &&store, uint64_t *version,
                                   bool require_existing) {
  rpc::context __child_ctx(ctx);
  rpc::telemetry::trace_attribute_pair_type __trace_attributes[] = {
      {opentelemetry::semconv::rpc::kRpcSystemName, "atrpc.db"},
      {opentelemetry::semconv::rpc::kRpcMethod, "rpc.db.hash_table/key_value.partly_set"},
      {opentelemetry::semconv::db::kDbSystemName, opentelemetry::semconv::db::DbSystemValues::kRedis}};
  rpc::telemetry::trace_start_option __trace_option;
  __trace_option.dispatcher = std::static_pointer_cast<dispatcher_implement>(db_msg_dispatcher::me());
  __trace_option.is_remote = true;
  __trace_option.kind = atframework::RpcTraceSpan::SPAN_KIND_CLIENT;
  __trace_option.attributes = __trace_attributes;

  rpc::telemetry::tracer __tracer =
      __child_ctx.make_tracer("rpc.db.hash_table/key_value.partly_set", std::move(__trace_option));

  if (ctx.get_task_context().task_id == 0) {
    FWLOGERROR("current not in a task");
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_NO_TASK, __trace_attributes}));
  }

  if (partly_set_fields.empty()) {
    FWLOGERROR("partly set [key={}] failed, field list is empty", key);
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM, __trace_attributes}));
  }

  if (nullptr == store->GetDescriptor()) {
    FWLOGERROR("partly set [key={}] failed, get descriptor failed", key);
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_PACK, __trace_attributes}));
  }

  std::stringstream segs_debug_info;

  RPC_DB_UNIT_TEST_HOOK_CALL(unit_test_request::op_type::kv_partly_set, {
    __ut_req.partly_set_fields = partly_set_fields.data();
    __ut_req.partly_set_field_count = partly_set_fields.size();
    __ut_req.partly_set_require_existing = require_existing;
    __ut_req.store = store.get();
    __ut_req.version = version;
  })

  size_t args_size = partly_set_fields.size() * 2;
  if (version != nullptr) {
    // EVALSHA
    // sha1
    // numkeys
    // key
    // version field name + version field value
    args_size += 6;
  } else {
    // HSET
    args_size += 2;
  }
  redis_args args(args_size);
  bool pushed = false;
  if (version != nullptr) {
    const auto script = require_existing ? db_msg_dispatcher::script_type::kCompareAndSetExistingHashTable
                                         : db_msg_dispatcher::script_type::kCompareAndSetHashTable;
    pushed = push_cas_command(args, script, key);
  } else {
    pushed = push_command_and_key(args, "HSET", key);
  }
  if (!pushed) {
    FWLOGERROR("partly_set [key={}] failed, arguments do not fit the DB pack buffer", key);
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND, __trace_attributes}));
  }

  int res = rpc::db::pack_message(*store, args, partly_set_fields, version, &segs_debug_info);
  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  FWCLOGDEBUG(log_categorize_t::DB, "table [key={}] start to save partly data content: \n{}", key,
              protobuf_mini_dumper_get_readable(*store));
  if (version != nullptr) {
    FWCLOGDEBUG(log_categorize_t::DB, "table [key={}] start to save partly data, expect version: {}, detail: {}", key,
                *version, segs_debug_info.str());
  } else {
    FWCLOGDEBUG(log_categorize_t::DB, "table [key={}] start to save partly data, detail: {}", key,
                segs_debug_info.str());
  }

  uint64_t rpc_sequence = 0;
  res = db_msg_dispatcher::me()->send_msg(
      static_cast<db_msg_dispatcher::channel_t::type>(channel), key.data(), key.size(), ctx.get_task_context().task_id,
      logic_config::me()->get_local_server_id(), &unpack_nothing, rpc_sequence, static_cast<int>(args.size()),
      args.get_args_values(), args.get_args_lengths());

  // args unavailable now

  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  dispatcher_await_options await_options = dispatcher_make_default<dispatcher_await_options>();
  await_options.sequence = rpc_sequence;
  await_options.timeout = rpc::make_duration_or_default(logic_config::me()->get_logic_cfg().task().csmsg().timeout(),
                                                        std::chrono::seconds{6});

  // 协程操作
  db_message_t db_message;
  res = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, db_message, await_options));
  if (res < 0) {
    if (PROJECT_NAMESPACE_ID::err::EN_DB_OLD_VERSION == res && db_message.head_message.response_int() != 0 &&
        version != nullptr) {
      *version = db_message.head_message.response_int();
    }
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  // A successful mutation returns a positive version. The existing-only script returns zero for a missing key.
  if (require_existing && db_message.head_message.response_int() == 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND, __trace_attributes}));
  }
  if (version != nullptr) {
    *version = db_message.head_message.response_int();
    FWCLOGINFO(log_categorize_t::DB, "table [key={}] partly data saved, new cas_version: {}", key,
               db_message.head_message.response_int());
    FWCLOGDEBUG(log_categorize_t::DB, "detail: {}", key, db_message.head_message.response_int(), segs_debug_info.str());
  } else {
    FWCLOGINFO(log_categorize_t::DB, "table [key={}] partly data saved, detail: {}", key, segs_debug_info.str());
  }
  RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SUCCESS, __trace_attributes}));
}
}  // namespace

SERVER_FRAME_API result_type partly_set(rpc::context &ctx, uint32_t channel, gsl::string_view key,
                                        gsl::span<const ::google::protobuf::FieldDescriptor *> partly_set_fields,
                                        shared_abstract_message<google::protobuf::Message> &&store, uint64_t *version) {
  return partly_set_impl(ctx, channel, key, partly_set_fields, std::move(store), version, false);
}

SERVER_FRAME_API result_type partly_set_existing(
    rpc::context &ctx, uint32_t channel, gsl::string_view key,
    gsl::span<const ::google::protobuf::FieldDescriptor *> partly_set_fields,
    shared_abstract_message<google::protobuf::Message> &&store, uint64_t &version) {
  return partly_set_impl(ctx, channel, key, partly_set_fields, std::move(store), &version, true);
}

SERVER_FRAME_API result_type insert(rpc::context &ctx, uint32_t channel, gsl::string_view key,
                                    shared_abstract_message<google::protobuf::Message> &&store, uint64_t &version) {
  rpc::context __child_ctx(ctx);
  rpc::telemetry::trace_attribute_pair_type __trace_attributes[] = {
      {opentelemetry::semconv::rpc::kRpcSystemName, "atrpc.db"},
      {opentelemetry::semconv::rpc::kRpcMethod, "rpc.db.hash_table/key_value.insert"},
      {opentelemetry::semconv::db::kDbSystemName, opentelemetry::semconv::db::DbSystemValues::kRedis}};
  rpc::telemetry::trace_start_option __trace_option;
  __trace_option.dispatcher = std::static_pointer_cast<dispatcher_implement>(db_msg_dispatcher::me());
  __trace_option.is_remote = true;
  __trace_option.kind = atframework::RpcTraceSpan::SPAN_KIND_CLIENT;
  __trace_option.attributes = __trace_attributes;

  rpc::telemetry::tracer __tracer =
      __child_ctx.make_tracer("rpc.db.hash_table/key_value.insert", std::move(__trace_option));

  if (ctx.get_task_context().task_id == 0) {
    FWLOGERROR("current not in a task");
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_NO_TASK, __trace_attributes}));
  }

  std::stringstream segs_debug_info;

  std::vector<const ::google::protobuf::FieldDescriptor *> fds;
  const google::protobuf::Descriptor *descriptor = store->GetDescriptor();
  if (nullptr == descriptor) {
    FWLOGERROR("pack message {} failed, get descriptor failed", store->GetDescriptor()->full_name());
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_PACK, __trace_attributes}));
  }
  fds.reserve(static_cast<size_t>(descriptor->field_count()));
  int field_count = descriptor->field_count();
  // 2. 循环遍历每一个 FieldDescriptor
  for (int i = 0; i < field_count; ++i) {
    // 通过索引获取 FieldDescriptor
    const google::protobuf::FieldDescriptor *field_desc = descriptor->field(i);
    if (nullptr == field_desc) {
      continue;
    }
    fds.push_back(field_desc);
  }

  version = 0;
  RPC_DB_UNIT_TEST_HOOK_CALL(unit_test_request::op_type::kv_insert, {
    __ut_req.store = store.get();
    __ut_req.version = &version;
  })

  size_t args_size = fds.size() * 2;
  {
    // EVALSHA
    // sha1
    // numkeys
    // key
    // version field name + version field value
    args_size += 6;
  }
  redis_args args(args_size);
  if (!push_cas_command(args, db_msg_dispatcher::script_type::kInsertHashTable, key)) {
    FWLOGERROR("insert [key={}] failed, arguments do not fit the DB pack buffer", key);
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND, __trace_attributes}));
  }

  int res = rpc::db::pack_message(*store, args, fds, &version, &segs_debug_info);
  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  FWCLOGDEBUG(log_categorize_t::DB, "table [key={}] start to insert data content: \n{}", key,
              protobuf_mini_dumper_get_readable(*store));
  FWCLOGDEBUG(log_categorize_t::DB, "table [key={}] start to insert data, expect version: {}, detail: {}", key, version,
              segs_debug_info.str());
  uint64_t rpc_sequence = 0;
  res = db_msg_dispatcher::me()->send_msg(
      static_cast<db_msg_dispatcher::channel_t::type>(channel), key.data(), key.size(), ctx.get_task_context().task_id,
      logic_config::me()->get_local_server_id(), &unpack_nothing, rpc_sequence, static_cast<int>(args.size()),
      args.get_args_values(), args.get_args_lengths());

  // args unavailable now

  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  dispatcher_await_options await_options = dispatcher_make_default<dispatcher_await_options>();
  await_options.sequence = rpc_sequence;
  await_options.timeout = rpc::make_duration_or_default(logic_config::me()->get_logic_cfg().task().csmsg().timeout(),
                                                        std::chrono::seconds{6});

  // 协程操作
  db_message_t db_message;
  res = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, db_message, await_options));
  if (res < 0) {
    if (PROJECT_NAMESPACE_ID::err::EN_DB_OLD_VERSION == res && db_message.head_message.response_int() != 0) {
      res = PROJECT_NAMESPACE_ID::err::EN_DB_KEY_EXISTS;
      version = db_message.head_message.response_int();
    }
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  version = db_message.head_message.response_int();
  FWCLOGINFO(log_categorize_t::DB, "table [key={}] data insert, new cas_version: {}", key,
             db_message.head_message.response_int());
  FWCLOGDEBUG(log_categorize_t::DB, "detail: {}", key, db_message.head_message.response_int(), segs_debug_info.str());
  RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SUCCESS, __trace_attributes}));
}

SERVER_FRAME_API result_type inc_field(rpc::context &ctx, uint32_t channel, gsl::string_view key,
                                       gsl::string_view inc_field,
                                       shared_abstract_message<google::protobuf::Message> &message,
                                       db_msg_dispatcher::unpack_fn_t unpack_fn) {
  rpc::context __child_ctx(ctx);
  rpc::telemetry::trace_attribute_pair_type __trace_attributes[] = {
      {opentelemetry::semconv::rpc::kRpcSystemName, "atrpc.db"},
      {opentelemetry::semconv::rpc::kRpcMethod, "rpc.db.hash_table/inc_field"},
      {opentelemetry::semconv::db::kDbSystemName, opentelemetry::semconv::db::DbSystemValues::kRedis}};
  rpc::telemetry::trace_start_option __trace_option;
  __trace_option.dispatcher = std::static_pointer_cast<dispatcher_implement>(db_msg_dispatcher::me());
  __trace_option.is_remote = true;
  __trace_option.kind = atframework::RpcTraceSpan::SPAN_KIND_CLIENT;
  __trace_option.attributes = __trace_attributes;

  rpc::telemetry::tracer __tracer = __child_ctx.make_tracer("rpc.db.hash_table/inc_field", std::move(__trace_option));

  if (ctx.get_task_context().task_id == 0) {
    FWLOGERROR("current not in a task");
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_NO_TASK, __trace_attributes}));
  }

  std::stringstream segs_debug_info;

  std::vector<const ::google::protobuf::FieldDescriptor *> fds;
  const auto *fd = message->GetDescriptor()->FindFieldByName({inc_field.data(), inc_field.size()});
  if (nullptr == fd) {
    FWLOGERROR("field {} not found in message {}", inc_field, message->GetDescriptor()->full_name());
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_PACK, __trace_attributes}));
  }
  fds.push_back(fd);

  RPC_DB_UNIT_TEST_HOOK_CALL(unit_test_request::op_type::kv_inc_field, {
    __ut_req.inc_field = inc_field;
    __ut_req.inc_message = message.get();
  })

  // 命名名 + Key 两个参数 + 需要操作的字段两个参数
  redis_args args(2 + 2);

  if (!push_command_and_key(args, "HINCRBY", key)) {
    FWLOGERROR("inc_field [key={}] failed, arguments do not fit the DB pack buffer", key);
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND, __trace_attributes}));
  }

  int res = rpc::db::pack_message(*message, args, fds, nullptr, &segs_debug_info);
  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  FWCLOGINFO(log_categorize_t::DB, "table [key={}] start to inc data, detail: {}", key, segs_debug_info.str());

  uint64_t rpc_sequence = 0;
  res = db_msg_dispatcher::me()->send_msg(
      static_cast<db_msg_dispatcher::channel_t::type>(channel), key.data(), key.size(), ctx.get_task_context().task_id,
      logic_config::me()->get_local_server_id(), unpack_fn, rpc_sequence, static_cast<int>(args.size()),
      args.get_args_values(), args.get_args_lengths());

  // args unavailable now
  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  dispatcher_await_options await_options = dispatcher_make_default<dispatcher_await_options>();
  await_options.sequence = rpc_sequence;
  await_options.timeout = rpc::make_duration_or_default(logic_config::me()->get_logic_cfg().task().csmsg().timeout(),
                                                        std::chrono::seconds{6});

  // 协程操作
  db_message_t db_message;
  res = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, db_message, await_options));
  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }
  db_message.body_message->swap(message);

  FWCLOGDEBUG(log_categorize_t::DB, "table [key={}] inc_field result: \n{}", key,
              protobuf_mini_dumper_get_readable(*message));
  RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SUCCESS, __trace_attributes}));
}
}  // namespace key_value

namespace key_list {
SERVER_FRAME_API result_type get_all(rpc::context &ctx, uint32_t channel, gsl::string_view key,
                                     std::vector<db_key_list_message_result_t> &output,
                                     db_msg_dispatcher::unpack_fn_t unpack_fn) {
  rpc::context __child_ctx(ctx);
  rpc::telemetry::trace_attribute_pair_type __trace_attributes[] = {
      {opentelemetry::semconv::rpc::kRpcSystemName, "atrpc.db"},
      {opentelemetry::semconv::rpc::kRpcMethod, "rpc.db.hash_table/get_all"},
      {opentelemetry::semconv::db::kDbSystemName, opentelemetry::semconv::db::DbSystemValues::kRedis}};

  rpc::telemetry::trace_start_option __trace_option;
  __trace_option.dispatcher = std::static_pointer_cast<dispatcher_implement>(db_msg_dispatcher::me());
  __trace_option.is_remote = true;
  __trace_option.kind = atframework::RpcTraceSpan::SPAN_KIND_CLIENT;
  __trace_option.attributes = __trace_attributes;

  rpc::telemetry::tracer __tracer = __child_ctx.make_tracer("rpc.db.hash_table/get_all", std::move(__trace_option));

  if (ctx.get_task_context().task_id == 0) {
    FWLOGERROR("current not in a task");
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_NO_TASK, __trace_attributes}));
  }

  RPC_DB_UNIT_TEST_HOOK_CALL(unit_test_request::op_type::kl_get_all, { __ut_req.kl_output = &output; })

  redis_args args(2);
  if (!push_command_and_key(args, "HGETALL", key)) {
    FWLOGERROR("key_list get_all [key={}] failed, arguments do not fit the DB pack buffer", key);
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND, __trace_attributes}));
  }

  FWCLOGINFO(log_categorize_t::DB, "table [key={}] key_list start to get all data", key);
  uint64_t rpc_sequence = 0;
  int res = db_msg_dispatcher::me()->send_msg(
      static_cast<db_msg_dispatcher::channel_t::type>(channel), key.data(), key.size(), ctx.get_task_context().task_id,
      logic_config::me()->get_local_server_id(), unpack_fn, rpc_sequence, static_cast<int>(args.size()),
      args.get_args_values(), args.get_args_lengths());

  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  dispatcher_await_options await_options = dispatcher_make_default<dispatcher_await_options>();
  await_options.sequence = rpc_sequence;
  await_options.timeout = rpc::make_duration_or_default(logic_config::me()->get_logic_cfg().task().csmsg().timeout(),
                                                        std::chrono::seconds{6});

  db_message_t db_message;
  res = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, db_message, await_options));

  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }
  if (db_message.body_message_list.empty()) {
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND, __trace_attributes}));
  }
  output.swap(db_message.body_message_list);

  for (size_t i = 0; i < output.size(); ++i) {
    if (output[i].message) {
      FWCLOGDEBUG(log_categorize_t::DB, "table [key={}] key_list get all result[index={}]: \n{}", key,
                  output[i].list_index, protobuf_mini_dumper_get_readable(*output[i].message->get()));
    }
  }
  FWCLOGINFO(log_categorize_t::DB, "table [key={}] key_list get all, count: {}", key, output.size());

  RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SUCCESS, __trace_attributes}));
}

SERVER_FRAME_API result_type get_by_indexs(rpc::context &ctx, uint32_t channel, gsl::string_view key,
                                           gsl::span<uint64_t> list_index,
                                           std::vector<db_key_list_message_result_t> &output,
                                           db_msg_dispatcher::unpack_fn_t unpack_fn) {
  rpc::context __child_ctx(ctx);
  rpc::telemetry::trace_attribute_pair_type __trace_attributes[] = {
      {opentelemetry::semconv::rpc::kRpcSystemName, "atrpc.db"},
      {opentelemetry::semconv::rpc::kRpcMethod, "rpc.db.hash_table/get_by_index"},
      {opentelemetry::semconv::db::kDbSystemName, opentelemetry::semconv::db::DbSystemValues::kRedis}};

  rpc::telemetry::trace_start_option __trace_option;
  __trace_option.dispatcher = std::static_pointer_cast<dispatcher_implement>(db_msg_dispatcher::me());
  __trace_option.is_remote = true;
  __trace_option.kind = atframework::RpcTraceSpan::SPAN_KIND_CLIENT;
  __trace_option.attributes = __trace_attributes;

  rpc::telemetry::tracer __tracer =
      __child_ctx.make_tracer("rpc.db.hash_table/get_by_index", std::move(__trace_option));

  if (ctx.get_task_context().task_id == 0) {
    FWLOGERROR("current not in a task");
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_NO_TASK, __trace_attributes}));
  }

  if (list_index.empty()) {
    FWLOGERROR("list_index is empty");
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM, __trace_attributes}));
  }

  RPC_DB_UNIT_TEST_HOOK_CALL(unit_test_request::op_type::kl_get_by_indexs, {
    __ut_req.list_index = gsl::span<const uint64_t>{list_index.data(), list_index.size()};
    __ut_req.kl_output = &output;
  })

  size_t args_size = 2 + list_index.size();
  redis_args args(args_size);
  if (!push_command_and_key(args, "HMGET", key)) {
    FWLOGERROR("get_by_indexs [key={}] failed, arguments do not fit the DB pack buffer", key);
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND, __trace_attributes}));
  }
  for (auto index : list_index) {
    if (!args.push(::rpc::db::get_list_value_field(index))) {
      FWLOGERROR("get_by_indexs [key={}] failed, arguments do not fit the DB pack buffer", key);
      RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND, __trace_attributes}));
    }
  }

  FWCLOGINFO(log_categorize_t::DB, "table [key={}] key_list start to get by index, count: {}", key, list_index.size());
  uint64_t rpc_sequence = 0;
  int res = db_msg_dispatcher::me()->send_msg(
      static_cast<db_msg_dispatcher::channel_t::type>(channel), key.data(), key.size(), ctx.get_task_context().task_id,
      logic_config::me()->get_local_server_id(), unpack_fn, rpc_sequence, static_cast<int>(args.size()),
      args.get_args_values(), args.get_args_lengths());

  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  dispatcher_await_options await_options = dispatcher_make_default<dispatcher_await_options>();
  await_options.sequence = rpc_sequence;
  await_options.timeout = rpc::make_duration_or_default(logic_config::me()->get_logic_cfg().task().csmsg().timeout(),
                                                        std::chrono::seconds{6});

  db_message_t db_message;
  res = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, db_message, await_options));

  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  if (db_message.body_message_list.size() != list_index.size()) {
    FWLOGERROR("returned message count {} not match request count {}", db_message.body_message_list.size(),
               list_index.size());
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND, __trace_attributes}));
  }
  output.swap(db_message.body_message_list);
  for (size_t i = 0; i < list_index.size(); ++i) {
    output[i].list_index = list_index[i];
  }
  for (size_t i = 0; i < output.size(); ++i) {
    if (output[i].message) {
      FWCLOGDEBUG(log_categorize_t::DB, "table [key={}] key_list get_by_indexs result[index={}]: \n{}", key,
                  output[i].list_index, protobuf_mini_dumper_get_readable(*output[i].message->get()));
    }
  }
  FWCLOGINFO(log_categorize_t::DB, "table [key={}] key_list get_by_indexs, count: {}", key, list_index.size());

  RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SUCCESS, __trace_attributes}));
}

SERVER_FRAME_API result_type update_by_index(rpc::context &ctx, uint32_t channel, gsl::string_view key,
                                             uint64_t list_index,
                                             shared_abstract_message<google::protobuf::Message> &&store) {
  rpc::context __child_ctx(ctx);
  rpc::telemetry::trace_attribute_pair_type __trace_attributes[] = {
      {opentelemetry::semconv::rpc::kRpcSystemName, "atrpc.db"},
      {opentelemetry::semconv::rpc::kRpcMethod, "rpc.db.hash_table/update_by_index"},
      {opentelemetry::semconv::db::kDbSystemName, opentelemetry::semconv::db::DbSystemValues::kRedis}};

  rpc::telemetry::trace_start_option __trace_option;
  __trace_option.dispatcher = std::static_pointer_cast<dispatcher_implement>(db_msg_dispatcher::me());
  __trace_option.is_remote = true;
  __trace_option.kind = atframework::RpcTraceSpan::SPAN_KIND_CLIENT;
  __trace_option.attributes = __trace_attributes;

  rpc::telemetry::tracer __tracer =
      __child_ctx.make_tracer("rpc.db.hash_table/update_by_index", std::move(__trace_option));

  if (ctx.get_task_context().task_id == 0) {
    FWLOGERROR("current not in a task");
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_NO_TASK, __trace_attributes}));
  }

  RPC_DB_UNIT_TEST_HOOK_CALL(unit_test_request::op_type::kl_update_by_index, {
    __ut_req.list_index = gsl::span<const uint64_t>{&list_index, 1};
    __ut_req.store = store.get();
  })

  redis_args args(4);
  if (!push_command_and_key(args, "HSET", key) || !args.push(::rpc::db::get_list_value_field(list_index))) {
    FWLOGERROR("update_by_index [key={}] failed, arguments do not fit the DB pack buffer", key);
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND, __trace_attributes}));
  }

  size_t dump_len = store->ByteSizeLong();
  char *data_allocated = args.alloc(dump_len + 1);
  if (nullptr == data_allocated) {
    FWLOGERROR("pack message {} failed", store->GetDescriptor()->full_name());
    args.dealloc();
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND, __trace_attributes}));
  }
  *data_allocated = '&';
  data_allocated += 1;
  // 再dump 字段内容
  auto *next_buffer =
      store->SerializeWithCachedSizesToArray(reinterpret_cast<::google::protobuf::uint8 *>(data_allocated));
  if (next_buffer - reinterpret_cast<::google::protobuf::uint8 *>(data_allocated) != static_cast<ptrdiff_t>(dump_len)) {
    FWLOGERROR("pack message {} failed, serialize value failed", store->GetDescriptor()->full_name());
    args.dealloc();
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_PACK, __trace_attributes}));
  }

  FWCLOGINFO(log_categorize_t::DB, "table [key={}] key_list start to update data by index {}", key, list_index);
  FWCLOGDEBUG(log_categorize_t::DB, "table [key={}] start to update index content: \n{}", key,
              protobuf_mini_dumper_get_readable(*store));
  uint64_t rpc_sequence = 0;
  int res = db_msg_dispatcher::me()->send_msg(
      static_cast<db_msg_dispatcher::channel_t::type>(channel), key.data(), key.size(), ctx.get_task_context().task_id,
      logic_config::me()->get_local_server_id(), &unpack_nothing, rpc_sequence, static_cast<int>(args.size()),
      args.get_args_values(), args.get_args_lengths());

  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  dispatcher_await_options await_options = dispatcher_make_default<dispatcher_await_options>();
  await_options.sequence = rpc_sequence;
  await_options.timeout = rpc::make_duration_or_default(logic_config::me()->get_logic_cfg().task().csmsg().timeout(),
                                                        std::chrono::seconds{6});

  db_message_t db_message;
  res = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, db_message, await_options));

  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  FWCLOGINFO(log_categorize_t::DB, "table [key={}] key_list update_by_index {}", key, list_index);
  RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SUCCESS, __trace_attributes}));
}

SERVER_FRAME_API result_type add_index(rpc::context &ctx, uint32_t channel, gsl::string_view key,
                                       uint32_t max_list_length,
                                       shared_abstract_message<google::protobuf::Message> &&store) {
  rpc::context __child_ctx(ctx);
  rpc::telemetry::trace_attribute_pair_type __trace_attributes[] = {
      {opentelemetry::semconv::rpc::kRpcSystemName, "atrpc.db"},
      {opentelemetry::semconv::rpc::kRpcMethod, "rpc.db.hash_table/add_index"},
      {opentelemetry::semconv::db::kDbSystemName, opentelemetry::semconv::db::DbSystemValues::kRedis}};

  rpc::telemetry::trace_start_option __trace_option;
  __trace_option.dispatcher = std::static_pointer_cast<dispatcher_implement>(db_msg_dispatcher::me());
  __trace_option.is_remote = true;
  __trace_option.kind = atframework::RpcTraceSpan::SPAN_KIND_CLIENT;
  __trace_option.attributes = __trace_attributes;

  rpc::telemetry::tracer __tracer = __child_ctx.make_tracer("rpc.db.hash_table/add_index", std::move(__trace_option));

  if (ctx.get_task_context().task_id == 0) {
    FWLOGERROR("current not in a task");
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_NO_TASK, __trace_attributes}));
  }

  RPC_DB_UNIT_TEST_HOOK_CALL(unit_test_request::op_type::kl_add_index, {
    __ut_req.max_list_length = max_list_length;
    __ut_req.store = store.get();
  })

  redis_args args(6);
  if (!push_cas_command(args, db_msg_dispatcher::script_type::kAddListIndexHashTable, key) ||
      !args.push(std::to_string(max_list_length))) {
    FWLOGERROR("add_index [key={}] failed, arguments do not fit the DB pack buffer", key);
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND, __trace_attributes}));
  }

  size_t dump_len = store->ByteSizeLong();
  char *data_allocated = args.alloc(dump_len + 1);
  if (nullptr == data_allocated) {
    FWLOGERROR("pack message {} failed", store->GetDescriptor()->full_name());
    args.dealloc();
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND, __trace_attributes}));
  }
  *data_allocated = '&';
  data_allocated += 1;
  // 再dump 字段内容
  auto *next_buffer =
      store->SerializeWithCachedSizesToArray(reinterpret_cast<::google::protobuf::uint8 *>(data_allocated));
  if (next_buffer - reinterpret_cast<::google::protobuf::uint8 *>(data_allocated) != static_cast<ptrdiff_t>(dump_len)) {
    FWLOGERROR("pack message {} failed, serialize value failed", store->GetDescriptor()->full_name());
    args.dealloc();
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_PACK, __trace_attributes}));
  }

  FWCLOGINFO(log_categorize_t::DB, "table [key={}] key_list start to add index, max_list_length: {}", key,
             max_list_length);
  FWCLOGDEBUG(log_categorize_t::DB, "table [key={}] key_list start to add index content: \n{}", key,
              protobuf_mini_dumper_get_readable(*store));
  uint64_t rpc_sequence = 0;
  int res = db_msg_dispatcher::me()->send_msg(
      static_cast<db_msg_dispatcher::channel_t::type>(channel), key.data(), key.size(), ctx.get_task_context().task_id,
      logic_config::me()->get_local_server_id(), &unpack_nothing, rpc_sequence, static_cast<int>(args.size()),
      args.get_args_values(), args.get_args_lengths());

  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  dispatcher_await_options await_options = dispatcher_make_default<dispatcher_await_options>();
  await_options.sequence = rpc_sequence;
  await_options.timeout = rpc::make_duration_or_default(logic_config::me()->get_logic_cfg().task().csmsg().timeout(),
                                                        std::chrono::seconds{6});

  db_message_t db_message;
  res = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, db_message, await_options));

  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  FWCLOGINFO(log_categorize_t::DB, "table [key={}] key_list add_index", key);
  RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SUCCESS, __trace_attributes}));
}

SERVER_FRAME_API result_type remove_by_index(rpc::context &ctx, uint32_t channel, gsl::string_view key,
                                             gsl::span<uint64_t> list_index) {
  rpc::context __child_ctx(ctx);
  rpc::telemetry::trace_attribute_pair_type __trace_attributes[] = {
      {opentelemetry::semconv::rpc::kRpcSystemName, "atrpc.db"},
      {opentelemetry::semconv::rpc::kRpcMethod, "rpc.db.hash_table/remove_by_index"},
      {opentelemetry::semconv::db::kDbSystemName, opentelemetry::semconv::db::DbSystemValues::kRedis}};

  rpc::telemetry::trace_start_option __trace_option;
  __trace_option.dispatcher = std::static_pointer_cast<dispatcher_implement>(db_msg_dispatcher::me());
  __trace_option.is_remote = true;
  __trace_option.kind = atframework::RpcTraceSpan::SPAN_KIND_CLIENT;
  __trace_option.attributes = __trace_attributes;

  rpc::telemetry::tracer __tracer =
      __child_ctx.make_tracer("rpc.db.hash_table/remove_by_index", std::move(__trace_option));

  if (ctx.get_task_context().task_id == 0) {
    FWLOGERROR("current not in a task");
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_NO_TASK, __trace_attributes}));
  }

  if (list_index.empty()) {
    FWCLOGINFO(log_categorize_t::DB, "list_index is empty");
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SUCCESS, __trace_attributes}));
  }

  RPC_DB_UNIT_TEST_HOOK_CALL(unit_test_request::op_type::kl_remove_by_index,
                             { __ut_req.list_index = gsl::span<const uint64_t>{list_index.data(), list_index.size()}; })

  size_t args_size = 2 + list_index.size();
  redis_args args(args_size);
  if (!push_command_and_key(args, "HDEL", key)) {
    FWLOGERROR("remove_by_index [key={}] failed, arguments do not fit the DB pack buffer", key);
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND, __trace_attributes}));
  }
  for (auto index : list_index) {
    if (!args.push(::rpc::db::get_list_value_field(index))) {
      FWLOGERROR("remove_by_index [key={}] failed, arguments do not fit the DB pack buffer", key);
      RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND, __trace_attributes}));
    }
  }

  FWCLOGINFO(log_categorize_t::DB, "table [key={}] key_list start to remove by index, count: {}", key,
             list_index.size());
  uint64_t rpc_sequence = 0;
  int res = db_msg_dispatcher::me()->send_msg(
      static_cast<db_msg_dispatcher::channel_t::type>(channel), key.data(), key.size(), ctx.get_task_context().task_id,
      logic_config::me()->get_local_server_id(), &unpack_nothing, rpc_sequence, static_cast<int>(args.size()),
      args.get_args_values(), args.get_args_lengths());

  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  dispatcher_await_options await_options = dispatcher_make_default<dispatcher_await_options>();
  await_options.sequence = rpc_sequence;
  await_options.timeout = rpc::make_duration_or_default(logic_config::me()->get_logic_cfg().task().csmsg().timeout(),
                                                        std::chrono::seconds{6});

  db_message_t db_message;
  res = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, db_message, await_options));
  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  FWCLOGINFO(log_categorize_t::DB, "table [key={}] key_list remove_by_index, count: {}", key, list_index.size());
  RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SUCCESS, __trace_attributes}));
}

SERVER_FRAME_API result_type remove_by_index(rpc::context &ctx, uint32_t channel, gsl::string_view key,
                                             gsl::span<const uint64_t> list_index) {
  rpc::context __child_ctx(ctx);
  rpc::telemetry::trace_attribute_pair_type __trace_attributes[] = {
      {opentelemetry::semconv::rpc::kRpcSystemName, "atrpc.db"},
      {opentelemetry::semconv::rpc::kRpcMethod, "rpc.db.hash_table/remove_by_index"},
      {opentelemetry::semconv::db::kDbSystemName, opentelemetry::semconv::db::DbSystemValues::kRedis}};

  rpc::telemetry::trace_start_option __trace_option;
  __trace_option.dispatcher = std::static_pointer_cast<dispatcher_implement>(db_msg_dispatcher::me());
  __trace_option.is_remote = true;
  __trace_option.kind = atframework::RpcTraceSpan::SPAN_KIND_CLIENT;
  __trace_option.attributes = __trace_attributes;

  rpc::telemetry::tracer __tracer =
      __child_ctx.make_tracer("rpc.db.hash_table/remove_by_index", std::move(__trace_option));

  if (ctx.get_task_context().task_id == 0) {
    FWLOGERROR("current not in a task");
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_NO_TASK, __trace_attributes}));
  }

  if (list_index.empty()) {
    FWCLOGINFO(log_categorize_t::DB, "list_index is empty");
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SUCCESS, __trace_attributes}));
  }

  RPC_DB_UNIT_TEST_HOOK_CALL(unit_test_request::op_type::kl_remove_by_index,
                             { __ut_req.list_index = gsl::span<const uint64_t>{list_index.data(), list_index.size()}; })

  size_t args_size = 2 + list_index.size();
  redis_args args(args_size);
  if (!push_command_and_key(args, "HDEL", key)) {
    FWLOGERROR("remove_by_index [key={}] failed, arguments do not fit the DB pack buffer", key);
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND, __trace_attributes}));
  }
  for (auto index : list_index) {
    if (!args.push(::rpc::db::get_list_value_field(index))) {
      FWLOGERROR("remove_by_index [key={}] failed, arguments do not fit the DB pack buffer", key);
      RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND, __trace_attributes}));
    }
  }

  FWCLOGINFO(log_categorize_t::DB, "table [key={}] key_list start to remove by index, count: {}", key,
             list_index.size());
  uint64_t rpc_sequence = 0;
  int res = db_msg_dispatcher::me()->send_msg(
      static_cast<db_msg_dispatcher::channel_t::type>(channel), key.data(), key.size(), ctx.get_task_context().task_id,
      logic_config::me()->get_local_server_id(), &unpack_nothing, rpc_sequence, static_cast<int>(args.size()),
      args.get_args_values(), args.get_args_lengths());

  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  dispatcher_await_options await_options = dispatcher_make_default<dispatcher_await_options>();
  await_options.sequence = rpc_sequence;
  await_options.timeout = rpc::make_duration_or_default(logic_config::me()->get_logic_cfg().task().csmsg().timeout(),
                                                        std::chrono::seconds{6});

  db_message_t db_message;
  res = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, db_message, await_options));
  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  FWCLOGINFO(log_categorize_t::DB, "table [key={}] key_list remove_by_index, count: {}", key, list_index.size());
  RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SUCCESS, __trace_attributes}));
}
}  // namespace key_list

namespace key_map {
namespace {
// Append the field/value pairs of one write: hash field name, then '&' + the serialized record.
int32_t append_write_entries(gsl::span<const write_entry> entries, redis_args &args) {
  for (size_t i = 0; i < entries.size(); ++i) {
    if (nullptr == entries[i].store) {
      FWLOGERROR("pack map message failed, entry {} has no store", i);
      return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
    }
    if (!args.push(entries[i].map_key)) {
      FWLOGERROR("pack map message failed, entry {} does not fit the DB pack buffer", i);
      return PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND;
    }
    int32_t res = rpc::db::pack_map_message(*entries[i].store, args);
    if (res < 0) {
      return res;
    }
  }
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

// Push the CAS prelude shared by the replace/insert paths: EVALSHA + sha1 + numkeys + key + version pair.
bool push_cas_prelude(redis_args &args, db_msg_dispatcher::script_type script, gsl::string_view key, uint64_t version) {
  return push_cas_command(args, script, key) && args.push(RPC_DB_VERSION_NAME) && args.push(version);
}
}  // namespace

SERVER_FRAME_API result_type get_all(rpc::context &ctx, uint32_t channel, gsl::string_view key,
                                     std::vector<db_key_map_message_result_t> &output,
                                     db_msg_dispatcher::unpack_fn_t unpack_fn, uint64_t *version) {
  rpc::context __child_ctx(ctx);
  rpc::telemetry::trace_attribute_pair_type __trace_attributes[] = {
      {opentelemetry::semconv::rpc::kRpcSystemName, "atrpc.db"},
      {opentelemetry::semconv::rpc::kRpcMethod, "rpc.db.hash_table/key_map.get_all"},
      {opentelemetry::semconv::db::kDbSystemName, opentelemetry::semconv::db::DbSystemValues::kRedis}};

  rpc::telemetry::trace_start_option __trace_option;
  __trace_option.dispatcher = std::static_pointer_cast<dispatcher_implement>(db_msg_dispatcher::me());
  __trace_option.is_remote = true;
  __trace_option.kind = atframework::RpcTraceSpan::SPAN_KIND_CLIENT;
  __trace_option.attributes = __trace_attributes;

  rpc::telemetry::tracer __tracer =
      __child_ctx.make_tracer("rpc.db.hash_table/key_map.get_all", std::move(__trace_option));

  if (ctx.get_task_context().task_id == 0) {
    FWLOGERROR("current not in a task");
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_NO_TASK, __trace_attributes}));
  }

  RPC_DB_UNIT_TEST_HOOK_CALL(unit_test_request::op_type::km_get_all, {
    __ut_req.km_output = &output;
    __ut_req.version = version;
  })

  redis_args args(2);
  if (!push_command_and_key(args, "HGETALL", key)) {
    FWLOGERROR("key_map get_all [key={}] failed, arguments do not fit the DB pack buffer", key);
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND, __trace_attributes}));
  }

  FWCLOGINFO(log_categorize_t::DB, "table [key={}] key_map start to get all data", key);
  uint64_t rpc_sequence = 0;
  int res = db_msg_dispatcher::me()->send_msg(
      static_cast<db_msg_dispatcher::channel_t::type>(channel), key.data(), key.size(), ctx.get_task_context().task_id,
      logic_config::me()->get_local_server_id(), unpack_fn, rpc_sequence, static_cast<int>(args.size()),
      args.get_args_values(), args.get_args_lengths());

  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  dispatcher_await_options await_options = dispatcher_make_default<dispatcher_await_options>();
  await_options.sequence = rpc_sequence;
  await_options.timeout = rpc::make_duration_or_default(logic_config::me()->get_logic_cfg().task().csmsg().timeout(),
                                                        std::chrono::seconds{6});

  db_message_t db_message;
  res = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, db_message, await_options));
  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  output.swap(db_message.body_message_map);
  if (nullptr != version) {
    *version = db_message.head_message.response_int();
  }
  if (output.empty()) {
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_DB_RECORD_NOT_FOUND, __trace_attributes}));
  }

  for (size_t i = 0; i < output.size(); ++i) {
    if (output[i].message) {
      FWCLOGDEBUG(log_categorize_t::DB, "table [key={}] key_map get_all result[{}]: \n{}", key, i,
                  protobuf_mini_dumper_get_readable(*output[i].message->get()));
    }
  }
  FWCLOGINFO(log_categorize_t::DB, "table [key={}] key_map get_all, count: {}", key, output.size());

  RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SUCCESS, __trace_attributes}));
}

SERVER_FRAME_API result_type get_by_map_keys(rpc::context &ctx, uint32_t channel, gsl::string_view key,
                                             gsl::span<const std::string> map_keys,
                                             std::vector<db_key_map_message_result_t> &output,
                                             db_msg_dispatcher::unpack_fn_t unpack_fn, uint64_t *version) {
  rpc::context __child_ctx(ctx);
  rpc::telemetry::trace_attribute_pair_type __trace_attributes[] = {
      {opentelemetry::semconv::rpc::kRpcSystemName, "atrpc.db"},
      {opentelemetry::semconv::rpc::kRpcMethod, "rpc.db.hash_table/key_map.get_by_map_keys"},
      {opentelemetry::semconv::db::kDbSystemName, opentelemetry::semconv::db::DbSystemValues::kRedis}};

  rpc::telemetry::trace_start_option __trace_option;
  __trace_option.dispatcher = std::static_pointer_cast<dispatcher_implement>(db_msg_dispatcher::me());
  __trace_option.is_remote = true;
  __trace_option.kind = atframework::RpcTraceSpan::SPAN_KIND_CLIENT;
  __trace_option.attributes = __trace_attributes;

  rpc::telemetry::tracer __tracer =
      __child_ctx.make_tracer("rpc.db.hash_table/key_map.get_by_map_keys", std::move(__trace_option));

  if (ctx.get_task_context().task_id == 0) {
    FWLOGERROR("current not in a task");
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_NO_TASK, __trace_attributes}));
  }

  if (map_keys.empty()) {
    FWLOGERROR("get by map keys [key={}] failed, map key list is empty", key);
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM, __trace_attributes}));
  }

  RPC_DB_UNIT_TEST_HOOK_CALL(unit_test_request::op_type::km_get_by_map_keys, {
    __ut_req.map_keys = map_keys.data();
    __ut_req.map_key_count = map_keys.size();
    __ut_req.km_output = &output;
    __ut_req.version = version;
  })

  // HMGET echoes one value per requested field and no field names, so the CAS version is appended as the
  // last requested field and consumed by the unpacker before the positional alignment.
  redis_args args(2 + map_keys.size() + (nullptr == version ? 0 : 1));
  bool pushed = push_command_and_key(args, "HMGet", key);
  for (size_t i = 0; pushed && i < map_keys.size(); ++i) {
    pushed = args.push(map_keys[i].data(), map_keys[i].size());
  }
  if (pushed && nullptr != version) {
    pushed = args.push(RPC_DB_VERSION_NAME);
  }
  if (!pushed) {
    FWLOGERROR("key_map get_by_map_keys [key={}] failed, arguments do not fit the DB pack buffer", key);
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND, __trace_attributes}));
  }

  FWCLOGINFO(log_categorize_t::DB, "table [key={}] key_map start to get by map keys, count: {}", key, map_keys.size());
  uint64_t rpc_sequence = 0;
  int res = db_msg_dispatcher::me()->send_msg(
      static_cast<db_msg_dispatcher::channel_t::type>(channel), key.data(), key.size(), ctx.get_task_context().task_id,
      logic_config::me()->get_local_server_id(), unpack_fn, rpc_sequence, static_cast<int>(args.size()),
      args.get_args_values(), args.get_args_lengths());

  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  dispatcher_await_options await_options = dispatcher_make_default<dispatcher_await_options>();
  await_options.sequence = rpc_sequence;
  await_options.timeout = rpc::make_duration_or_default(logic_config::me()->get_logic_cfg().task().csmsg().timeout(),
                                                        std::chrono::seconds{6});

  db_message_t db_message;
  res = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, db_message, await_options));
  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  if (nullptr != version) {
    *version = db_message.head_message.response_int();
  }

  // Absent map keys are NIL in the reply and already dropped by the unpacker: an empty output means none of the
  // requested records exists, which is a normal read outcome.
  output.clear();
  output.swap(db_message.body_message_map);
  if (nullptr != version) {
    FWCLOGINFO(log_categorize_t::DB,
               "table [key={}] key_map get_by_map_keys, requested: {}, returned: {}, cas_version: {}", key,
               map_keys.size(), output.size(), *version);
  } else {
    FWCLOGINFO(log_categorize_t::DB, "table [key={}] key_map get_by_map_keys, requested: {}, returned: {}", key,
               map_keys.size(), output.size());
  }

  RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SUCCESS, __trace_attributes}));
}

SERVER_FRAME_API result_type replace(rpc::context &ctx, uint32_t channel, gsl::string_view key,
                                     gsl::span<const write_entry> entries, uint64_t *version) {
  rpc::context __child_ctx(ctx);
  rpc::telemetry::trace_attribute_pair_type __trace_attributes[] = {
      {opentelemetry::semconv::rpc::kRpcSystemName, "atrpc.db"},
      {opentelemetry::semconv::rpc::kRpcMethod, "rpc.db.hash_table/key_map.replace"},
      {opentelemetry::semconv::db::kDbSystemName, opentelemetry::semconv::db::DbSystemValues::kRedis}};

  rpc::telemetry::trace_start_option __trace_option;
  __trace_option.dispatcher = std::static_pointer_cast<dispatcher_implement>(db_msg_dispatcher::me());
  __trace_option.is_remote = true;
  __trace_option.kind = atframework::RpcTraceSpan::SPAN_KIND_CLIENT;
  __trace_option.attributes = __trace_attributes;

  rpc::telemetry::tracer __tracer =
      __child_ctx.make_tracer("rpc.db.hash_table/key_map.replace", std::move(__trace_option));

  if (ctx.get_task_context().task_id == 0) {
    FWLOGERROR("current not in a task");
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_NO_TASK, __trace_attributes}));
  }

  if (entries.empty()) {
    FWLOGERROR("replace [key={}] failed, entry list is empty", key);
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM, __trace_attributes}));
  }

  for (size_t i = 0; i < entries.size(); ++i) {
    if (nullptr == entries[i].store) {
      FWLOGERROR("replace [key={}] failed, entry {} has no store", key, i);
      RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM, __trace_attributes}));
    }
  }

  RPC_DB_UNIT_TEST_HOOK_CALL(unit_test_request::op_type::km_replace_by_map_keys, {
    __ut_req.map_entries = entries;
    __ut_req.version = version;
  })

  size_t args_size = entries.size() * 2;
  if (version != nullptr) {
    // EVALSHA + sha1 + numkeys + key + version field + version value
    args_size += 6;
  } else {
    // HSET + key
    args_size += 2;
  }
  // Every argument is packed into the shared thread-local buffer: the pushes below stop at the first one that does
  // not fit, and nothing has been sent yet, so the caller can split the batch and retry.
  redis_args args(args_size);
  bool pushed = version != nullptr
                    ? push_cas_prelude(args, db_msg_dispatcher::script_type::kCompareAndSetHashTable, key, *version)
                    : push_command_and_key(args, "HSET", key);
  if (!pushed) {
    FWLOGERROR("replace [key={}] failed, arguments do not fit the DB pack buffer", key);
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND, __trace_attributes}));
  }

  int res = append_write_entries(entries, args);
  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  if (version != nullptr) {
    FWCLOGDEBUG(log_categorize_t::DB, "table [key={}] key_map start to replace data, expect version: {}", key,
                *version);
  } else {
    FWCLOGDEBUG(log_categorize_t::DB, "table [key={}] key_map start to replace data", key);
  }

  uint64_t rpc_sequence = 0;
  res = db_msg_dispatcher::me()->send_msg(
      static_cast<db_msg_dispatcher::channel_t::type>(channel), key.data(), key.size(), ctx.get_task_context().task_id,
      logic_config::me()->get_local_server_id(), &unpack_nothing, rpc_sequence, static_cast<int>(args.size()),
      args.get_args_values(), args.get_args_lengths());

  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  dispatcher_await_options await_options = dispatcher_make_default<dispatcher_await_options>();
  await_options.sequence = rpc_sequence;
  await_options.timeout = rpc::make_duration_or_default(logic_config::me()->get_logic_cfg().task().csmsg().timeout(),
                                                        std::chrono::seconds{6});

  db_message_t db_message;
  res = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, db_message, await_options));
  if (res < 0) {
    if (PROJECT_NAMESPACE_ID::err::EN_DB_OLD_VERSION == res && db_message.head_message.response_int() != 0 &&
        version != nullptr) {
      *version = db_message.head_message.response_int();
    }
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  if (version != nullptr) {
    *version = db_message.head_message.response_int();
    FWCLOGINFO(log_categorize_t::DB, "table [key={}] key_map data replaced, count: {}, new cas_version: {}", key,
               entries.size(), *version);
  } else {
    FWCLOGINFO(log_categorize_t::DB, "table [key={}] key_map data replaced, count: {}", key, entries.size());
  }

  RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SUCCESS, __trace_attributes}));
}

SERVER_FRAME_API result_type remove_by_map_keys(rpc::context &ctx, uint32_t channel, gsl::string_view key,
                                                gsl::span<const std::string> map_keys) {
  rpc::context __child_ctx(ctx);
  rpc::telemetry::trace_attribute_pair_type __trace_attributes[] = {
      {opentelemetry::semconv::rpc::kRpcSystemName, "atrpc.db"},
      {opentelemetry::semconv::rpc::kRpcMethod, "rpc.db.hash_table/key_map.remove_by_map_keys"},
      {opentelemetry::semconv::db::kDbSystemName, opentelemetry::semconv::db::DbSystemValues::kRedis}};

  rpc::telemetry::trace_start_option __trace_option;
  __trace_option.dispatcher = std::static_pointer_cast<dispatcher_implement>(db_msg_dispatcher::me());
  __trace_option.is_remote = true;
  __trace_option.kind = atframework::RpcTraceSpan::SPAN_KIND_CLIENT;
  __trace_option.attributes = __trace_attributes;

  rpc::telemetry::tracer __tracer =
      __child_ctx.make_tracer("rpc.db.hash_table/key_map.remove_by_map_keys", std::move(__trace_option));

  if (ctx.get_task_context().task_id == 0) {
    FWLOGERROR("current not in a task");
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_NO_TASK, __trace_attributes}));
  }

  if (map_keys.empty()) {
    FWCLOGINFO(log_categorize_t::DB, "table [key={}] key_map remove_by_map_keys, map key list is empty", key);
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SUCCESS, __trace_attributes}));
  }

  RPC_DB_UNIT_TEST_HOOK_CALL(unit_test_request::op_type::km_remove_by_map_keys, {
    __ut_req.map_keys = map_keys.data();
    __ut_req.map_key_count = map_keys.size();
  })

  // Plain HDEL: the CAS version lives on the primary key and is not part of a map-field removal,
  // so deleting entries never advances it and no Lua script is involved.
  redis_args args(2 + map_keys.size());
  bool pushed = push_command_and_key(args, "HDEL", key);
  for (size_t i = 0; pushed && i < map_keys.size(); ++i) {
    pushed = args.push(map_keys[i].data(), map_keys[i].size());
  }
  if (!pushed) {
    FWLOGERROR("remove_by_map_keys [key={}] failed, arguments do not fit the DB pack buffer", key);
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND, __trace_attributes}));
  }

  FWCLOGINFO(log_categorize_t::DB, "table [key={}] key_map start to remove by map keys, count: {}", key,
             map_keys.size());
  uint64_t rpc_sequence = 0;
  int res = db_msg_dispatcher::me()->send_msg(
      static_cast<db_msg_dispatcher::channel_t::type>(channel), key.data(), key.size(), ctx.get_task_context().task_id,
      logic_config::me()->get_local_server_id(), &unpack_nothing, rpc_sequence, static_cast<int>(args.size()),
      args.get_args_values(), args.get_args_lengths());

  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  dispatcher_await_options await_options = dispatcher_make_default<dispatcher_await_options>();
  await_options.sequence = rpc_sequence;
  await_options.timeout = rpc::make_duration_or_default(logic_config::me()->get_logic_cfg().task().csmsg().timeout(),
                                                        std::chrono::seconds{6});

  db_message_t db_message;
  res = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, db_message, await_options));
  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  FWCLOGINFO(log_categorize_t::DB, "table [key={}] key_map removed, count: {}", key, map_keys.size());

  RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SUCCESS, __trace_attributes}));
}
}  // namespace key_map

SERVER_FRAME_API result_type remove_all(rpc::context &ctx, uint32_t channel, gsl::string_view key) {
  rpc::context __child_ctx(ctx);
  rpc::telemetry::trace_attribute_pair_type __trace_attributes[] = {
      {opentelemetry::semconv::rpc::kRpcSystemName, "atrpc.db"},
      {opentelemetry::semconv::rpc::kRpcMethod, "rpc.db.hash_table/remove_all"},
      {opentelemetry::semconv::db::kDbSystemName, opentelemetry::semconv::db::DbSystemValues::kRedis}};
  rpc::telemetry::trace_start_option __trace_option;
  __trace_option.dispatcher = std::static_pointer_cast<dispatcher_implement>(db_msg_dispatcher::me());
  __trace_option.is_remote = true;
  __trace_option.kind = atframework::RpcTraceSpan::SPAN_KIND_CLIENT;
  __trace_option.attributes = __trace_attributes;

  rpc::telemetry::tracer __tracer = __child_ctx.make_tracer("rpc.db.hash_table/remove_all", std::move(__trace_option));

  if (ctx.get_task_context().task_id == 0) {
    FWLOGERROR("current not in a task");
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_NO_TASK, __trace_attributes}));
  }

  RPC_DB_UNIT_TEST_HOOK_CALL(unit_test_request::op_type::remove_all, {})

  redis_args args(2);

  if (!push_command_and_key(args, "DEL", key)) {
    FWLOGERROR("remove_all [key={}] failed, arguments do not fit the DB pack buffer", key);
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND, __trace_attributes}));
  }

  FWCLOGINFO(log_categorize_t::DB, "table [key={}] start to remove all data", key);

  uint64_t rpc_sequence = 0;
  result_type::value_type res = db_msg_dispatcher::me()->send_msg(
      static_cast<db_msg_dispatcher::channel_t::type>(channel), key.data(), key.size(), ctx.get_task_context().task_id,
      logic_config::me()->get_local_server_id(), &unpack_nothing, rpc_sequence, static_cast<int>(args.size()),
      args.get_args_values(), args.get_args_lengths());

  // args unavailable now

  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  dispatcher_await_options await_options = dispatcher_make_default<dispatcher_await_options>();
  await_options.sequence = rpc_sequence;
  await_options.timeout = rpc::make_duration_or_default(logic_config::me()->get_logic_cfg().task().csmsg().timeout(),
                                                        std::chrono::seconds{6});

  // 协程操作
  db_message_t db_message;
  res = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, db_message, await_options));
  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }
  FWCLOGINFO(log_categorize_t::DB, "table [key={}] all data removed", key);

  RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SUCCESS, __trace_attributes}));
}

SERVER_FRAME_API result_type set_ttl(rpc::context &ctx, uint32_t channel, gsl::string_view key, uint64_t ttl_second) {
  rpc::context __child_ctx(ctx);
  rpc::telemetry::trace_attribute_pair_type __trace_attributes[] = {
      {opentelemetry::semconv::rpc::kRpcSystemName, "atrpc.db"},
      {opentelemetry::semconv::rpc::kRpcMethod, "rpc.db.hash_table/set_ttl"},
      {opentelemetry::semconv::db::kDbSystemName, opentelemetry::semconv::db::DbSystemValues::kRedis}};
  rpc::telemetry::trace_start_option __trace_option;
  __trace_option.dispatcher = std::static_pointer_cast<dispatcher_implement>(db_msg_dispatcher::me());
  __trace_option.is_remote = true;
  __trace_option.kind = atframework::RpcTraceSpan::SPAN_KIND_CLIENT;
  __trace_option.attributes = __trace_attributes;

  rpc::telemetry::tracer __tracer = __child_ctx.make_tracer("rpc.db.hash_table/set_ttl", std::move(__trace_option));

  if (ctx.get_task_context().task_id == 0) {
    FWLOGERROR("current not in a task");
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_NO_TASK, __trace_attributes}));
  }

  RPC_DB_UNIT_TEST_HOOK_CALL(unit_test_request::op_type::set_ttl, { __ut_req.ttl_second = ttl_second; })

  redis_args args(3);

  if (!push_command_and_key(args, "EXPIRE", key) || !args.push(std::to_string(ttl_second))) {
    FWLOGERROR("set_ttl [key={}] failed, arguments do not fit the DB pack buffer", key);
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND, __trace_attributes}));
  }

  FWCLOGINFO(log_categorize_t::DB, "table [key={}] start to set ttl_second: {}", key, ttl_second);

  uint64_t rpc_sequence = 0;
  result_type::value_type res = db_msg_dispatcher::me()->send_msg(
      static_cast<db_msg_dispatcher::channel_t::type>(channel), key.data(), key.size(), ctx.get_task_context().task_id,
      logic_config::me()->get_local_server_id(), &unpack_nothing, rpc_sequence, static_cast<int>(args.size()),
      args.get_args_values(), args.get_args_lengths());

  // args unavailable now

  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  dispatcher_await_options await_options = dispatcher_make_default<dispatcher_await_options>();
  await_options.sequence = rpc_sequence;
  await_options.timeout = rpc::make_duration_or_default(logic_config::me()->get_logic_cfg().task().csmsg().timeout(),
                                                        std::chrono::seconds{6});

  // 协程操作
  db_message_t db_message;
  res = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, db_message, await_options));
  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  FWCLOGINFO(log_categorize_t::DB, "table [key={}] ttl_second set to {}", key, ttl_second);

  RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SUCCESS, __trace_attributes}));
}

ATFW_EXPLICIT_NODISCARD_ATTR SERVER_FRAME_API result_type remove_ttl(rpc::context &ctx, uint32_t channel,
                                                                     gsl::string_view key) {
  rpc::context __child_ctx(ctx);
  rpc::telemetry::trace_attribute_pair_type __trace_attributes[] = {
      {opentelemetry::semconv::rpc::kRpcSystemName, "atrpc.db"},
      {opentelemetry::semconv::rpc::kRpcMethod, "rpc.db.hash_table/remove_ttl"},
      {opentelemetry::semconv::db::kDbSystemName, opentelemetry::semconv::db::DbSystemValues::kRedis}};
  rpc::telemetry::trace_start_option __trace_option;
  __trace_option.dispatcher = std::static_pointer_cast<dispatcher_implement>(db_msg_dispatcher::me());
  __trace_option.is_remote = true;
  __trace_option.kind = atframework::RpcTraceSpan::SPAN_KIND_CLIENT;
  __trace_option.attributes = __trace_attributes;

  rpc::telemetry::tracer __tracer = __child_ctx.make_tracer("rpc.db.hash_table/remove_ttl", std::move(__trace_option));

  if (ctx.get_task_context().task_id == 0) {
    FWLOGERROR("current not in a task");
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_RPC_NO_TASK, __trace_attributes}));
  }

  RPC_DB_UNIT_TEST_HOOK_CALL(unit_test_request::op_type::remove_ttl, {})

  redis_args args(3);

  if (!push_command_and_key(args, "PERSIST", key)) {
    FWLOGERROR("remove_ttl [key={}] failed, arguments do not fit the DB pack buffer", key);
    RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND, __trace_attributes}));
  }

  FWCLOGINFO(log_categorize_t::DB, "table [key={}] start to remove ttl", key);

  uint64_t rpc_sequence = 0;
  result_type::value_type res = db_msg_dispatcher::me()->send_msg(
      static_cast<db_msg_dispatcher::channel_t::type>(channel), key.data(), key.size(), ctx.get_task_context().task_id,
      logic_config::me()->get_local_server_id(), &unpack_nothing, rpc_sequence, static_cast<int>(args.size()),
      args.get_args_values(), args.get_args_lengths());

  // args unavailable now

  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  dispatcher_await_options await_options = dispatcher_make_default<dispatcher_await_options>();
  await_options.sequence = rpc_sequence;
  await_options.timeout = rpc::make_duration_or_default(logic_config::me()->get_logic_cfg().task().csmsg().timeout(),
                                                        std::chrono::seconds{6});

  // 协程操作
  db_message_t db_message;
  res = RPC_AWAIT_CODE_RESULT(rpc::wait(ctx, db_message, await_options));
  if (res < 0) {
    RPC_DB_RETURN_CODE(__tracer.finish({res, __trace_attributes}));
  }

  FWCLOGINFO(log_categorize_t::DB, "table [key={}] remove ttl done", key);

  RPC_DB_RETURN_CODE(__tracer.finish({PROJECT_NAMESPACE_ID::err::EN_SUCCESS, __trace_attributes}));
}

}  // namespace hash_table
}  // namespace db
}  // namespace rpc
