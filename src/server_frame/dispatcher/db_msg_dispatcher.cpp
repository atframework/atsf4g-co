// Copyright 2021 atframework
// Created by owent on 2016/9/27.
//

#include "dispatcher/db_msg_dispatcher.h"

#include "config/compile_optimize.h"
#ifdef _MSC_VER
#  pragma warning(push)
#  pragma warning(disable : 4005)
#endif

#include <hiredis_happ.h>

#if defined(HOREDIS_HAPP_LIBHIREDIS_USING_SRC) && HOREDIS_HAPP_LIBHIREDIS_USING_SRC
#  include <adapters/libuv.h>
#else
#  include <hiredis/adapters/libuv.h>
#endif

#if defined(_MSC_VER)
#  pragma warning(pop)
#endif

#include <algorithm/sha.h>
#include <common/file_system.h>
#include <common/string_oprs.h>
#include <config/compiler_features.h>
#include <config/extern_log_categorize.h>
#include <log/log_wrapper.h>
#include <rpc/db/db_utils.h>
#include <rpc/rpc_utils.h>
#include <time/time_utility.h>

#include <utility/random_engine.h>

#include <config/logic_config.h>

#include <config/compiler/protobuf_prefix.h>

#include <protocol/pbdesc/svr.const.err.pb.h>
#include <protocol/pbdesc/svr.local.table.pb.h>

#include <config/compiler/protobuf_suffix.h>

#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#include <type_traits>  // IWYU pragma: keep

#if defined(SERVER_FRAME_API_DLL) && SERVER_FRAME_API_DLL
#  if defined(SERVER_FRAME_API_NATIVE) && SERVER_FRAME_API_NATIVE
ATFW_UTIL_DESIGN_PATTERN_SINGLETON_EXPORT_DATA_DEFINITION(db_msg_dispatcher);
#  else
ATFW_UTIL_DESIGN_PATTERN_SINGLETON_IMPORT_DATA_DEFINITION(db_msg_dispatcher);
#  endif
#else
ATFW_UTIL_DESIGN_PATTERN_SINGLETON_VISIBLE_DATA_DEFINITION(db_msg_dispatcher);
#endif

namespace {

struct ATFW_UTIL_SYMBOL_LOCAL db_async_data_t {
  uint64_t task_id;
  uint64_t node_id;
  uint64_t sequence;

  redisReply *response;
  db_msg_dispatcher::unpack_fn_t unpack_fn;
};

static void _uv_close_and_free_callback(uv_handle_t *handle) {
  delete (uv_timer_t *)handle;  // NOLINT: readability/casting
}

#if defined(UTIL_CONFIG_COMPILER_CXX_STATIC_ASSERT) && UTIL_CONFIG_COMPILER_CXX_STATIC_ASSERT
static_assert(std::is_trivial<db_async_data_t>::value,
              "db_async_data_t must be a trivial, because it will stored in a "
              "buffer and will not call dtor fn");
#endif

#define REDIS_DATA_VERSOIN 2
std::string get_first_mac_address() {
  std::string mac;
  uv_interface_address_t *interface_addrs = nullptr;
  int interface_sz = 0;
  if (0 != uv_interface_addresses(&interface_addrs, &interface_sz)) {
    return mac;
  }

  for (int i = 0; i < interface_sz; ++i) {
    uv_interface_address_t *inter_addr = interface_addrs + i;

    size_t dump_index = 0;
    while (dump_index < sizeof(inter_addr->phys_addr) && 0 == inter_addr->phys_addr[dump_index]) {
      ++dump_index;
    }
    if (dump_index >= sizeof(inter_addr->phys_addr)) {
      continue;
    }

    mac.resize((sizeof(inter_addr->phys_addr) - dump_index) * 2);
    atfw::util::string::dumphex(inter_addr->phys_addr + dump_index, sizeof(inter_addr->phys_addr) - dump_index,
                                mac.data());
    break;
  }

  if (nullptr != interface_addrs) {
    uv_free_interface_addresses(interface_addrs, interface_sz);
  }

  return mac;
}

std::string get_stable_host_id(int32_t version) {
  std::string base;
  std::string mac = get_first_mac_address();
  if (!mac.empty()) {
    base += mac;
  }

  base += "_";
  base += std::to_string(version);

  std::string hash = atfw::util::hash::sha::hash_to_hex(atfw::util::hash::sha::EN_ALGORITHM_SHA256,
                                                        reinterpret_cast<const void *>(base.data()), base.size());
  if (hash.size() > 8) {
    hash.resize(8);
  }

  return hash;
}

// Lua scripts injected into every DB connection (SCRIPT LOAD). They are the authoritative write
// contract of the hash-table backend: the unit tests execute them in an embedded Lua interpreter
// against a redis.call simulator (src/server_frame/test/server_frame_test_db_script_contract.cpp),
// and mock_db (the offline in-memory mirror) must follow any change here.
constexpr const char *kDbScriptCompareAndSetHashTable = R"(local real_version_str = redis.call('HGET', KEYS[1], ARGV[1])
local real_version = 0
if real_version_str ~= false and real_version_str ~= nil then
  real_version = tonumber(real_version_str)
end
local except_version = tonumber(ARGV[2])
local unpack_fn = table.unpack or unpack -- Lua 5.1 - 5.3
if real_version == 0 or except_version == real_version or except_version == 0 then
  ARGV[2] = real_version + 1;
  redis.call('HSET', KEYS[1], unpack_fn(ARGV))
  return  { ok = tostring(ARGV[2]) }
else
  return  { err = 'CAS_FAILED|' .. tostring(real_version) }
end)";

constexpr const char *kDbScriptInsertHashTable = R"(local real_version_str = redis.call('HGET', KEYS[1], ARGV[1])
local real_version = 0
if real_version_str ~= false and real_version_str ~= nil then
  real_version = tonumber(real_version_str)
end
local unpack_fn = table.unpack or unpack -- Lua 5.1 - 5.3
if real_version == 0 then
  ARGV[2] = real_version + 1;
  redis.call('HSET', KEYS[1], unpack_fn(ARGV))
  return  { ok = tostring(ARGV[2]) }
else
  return  { err = 'CAS_FAILED|' .. tostring(real_version) }
end)";

// The monotonic counter field must match REDIS_LIST_INDEX_FIELD in rpc/db/db_utils.cpp: the unpack
// path skips that field when reading the list back.
constexpr const char *kDbScriptAddListIndexHashTable = R"(local max_len = tonumber(ARGV[1])
local index_field = "__index_number"

local fields = redis.call('HKEYS', KEYS[1])
local current_len = #fields

if max_len > 0 and current_len >= max_len + 1 then
    local need_del_two = (current_len >= max_len + 2)
    local min1 = nil
    local min2 = nil

    for i = 1, #fields do
        local field = fields[i]
        if field ~= index_field then
            local num = tonumber(field)
            if num ~= nil then
                if min1 == nil or num < min1 then
                    min2 = min1
                    min1 = num
                elseif need_del_two and (min2 == nil or num < min2) then
                    min2 = num
                end
            end
        end
    end

    if min1 ~= nil then
        if need_del_two and min2 ~= nil then
            redis.call('HDEL', KEYS[1], tostring(min1), tostring(min2))
        else
            redis.call('HDEL', KEYS[1], tostring(min1))
        end
    end
end

local new_idx = redis.call('HINCRBY', KEYS[1], index_field, 1)
redis.call('HSET', KEYS[1], tostring(new_idx), ARGV[2])
return { ok = tostring(new_idx) })";
}  // namespace

SERVER_FRAME_API db_msg_dispatcher::db_msg_dispatcher()
    : sequence_allocator_(0), tick_timer_(nullptr), tick_msg_count_(0), db_channel_type_(channel_t::MAX) {}

SERVER_FRAME_API db_msg_dispatcher::~db_msg_dispatcher() {
  if (nullptr != tick_timer_) {
    uv_timer_stop(tick_timer_);
    uv_close((uv_handle_t *)tick_timer_, _uv_close_and_free_callback);  // NOLINT: readability/casting
    tick_timer_ = nullptr;
  }
}

SERVER_FRAME_API int32_t db_msg_dispatcher::init() {
  uv_loop_t *loop = uv_default_loop();

  if (nullptr == tick_timer_) {
    tick_timer_ = new (std::nothrow) uv_timer_t();
    if (nullptr == tick_timer_) {
      FWLOGERROR("malloc {} failed", "timer");
      return PROJECT_NAMESPACE_ID::err::EN_SYS_MALLOC;
    }
    tick_timer_->data = this;

    int res = 0;
    do {
      res = uv_timer_init(loop, tick_timer_);
      if (0 != res) {
        FWLOGERROR("init db dispatcher timer failed, res: {}({})", res, uv_strerror(res));
        break;
      }

      // load proc interval from configure
      uint64_t timer_tick_interval =
          static_cast<uint64_t>(logic_config::me()->get_cfg_db().timer().proc().seconds() * 1000 +
                                logic_config::me()->get_cfg_db().timer().proc().nanos() / 1000000);
      res = uv_timer_start(tick_timer_, db_msg_dispatcher::on_timer_proc, timer_tick_interval, timer_tick_interval);
      if (0 != res) {
        FWLOGERROR("start db dispatcher timer failed, res: {}({})", res, uv_strerror(res));
        break;
      }
    } while (false);

    if (0 != res) {
      delete tick_timer_;
      tick_timer_ = nullptr;
      return -1;
    }
  }

  // init
  int res = cluster_init(logic_config::me()->get_cfg_db().cluster(), logic_config::me()->get_cfg_db().password(),
                         channel_t::CLUSTER_DEFAULT);
  if (0 != res) {
    FWLOGERROR("init db cluster failed, res: {}", res);
    return res;
  }
  res = raw_init(logic_config::me()->get_cfg_db().raw(), channel_t::RAW_DEFAULT);
  if (0 != res) {
    FWLOGERROR("init db raw failed, res: {}", res);
    return res;
  }

  if (logic_config::me()->get_cfg_db().cluster().gateways().size() == 0 &&
      logic_config::me()->get_cfg_db().raw().gateways().size() == 0) {
    FWLOGERROR("db cluster and raw both empty, no db server to connect");
    return -10;
  }

  if (!logic_config::me()->get_cfg_db().record_prefix().empty()) {
    record_prefix_ = logic_config::me()->get_cfg_db().record_prefix();
  } else if (logic_config::me()->get_cfg_db().random_prefix()) {
    record_prefix_ = get_stable_host_id(REDIS_DATA_VERSOIN);
  } else {
    record_prefix_ = "default";
  }

  FWLOGINFO("db record prefix: {}", record_prefix_);

  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

SERVER_FRAME_API const char *db_msg_dispatcher::name() const { return "db_msg_dispatcher"; }

SERVER_FRAME_API int db_msg_dispatcher::tick() {
  tick_msg_count_ = 0;
  int prev_count = -1;

  // no more than 64 messages in one tick
  while (prev_count != tick_msg_count_ && prev_count < 64) {
    prev_count = tick_msg_count_;
    uv_run(uv_default_loop(), UV_RUN_NOWAIT);
  }

  return tick_msg_count_;
}

SERVER_FRAME_API int32_t db_msg_dispatcher::dispatch(const void *msg_buf, ATFW_EXPLICIT_UNUSED_ATTR size_t msg_buf_sz) {
  assert(msg_buf_sz == sizeof(db_async_data_t));
  const db_async_data_t *req = reinterpret_cast<const db_async_data_t *>(msg_buf);

  rpc::context ctx{rpc::context::create_without_task()};
  rpc::context *ctx_ptr = nullptr;

  if (0 != req->task_id) {
    // Try to reuse context in task
    task_type_trait::task_type task = task_manager::me()->get_task(req->task_id);
    if (!task_type_trait::empty(task)) {
      ctx_ptr = task_manager::get_shared_context(task);
    }
  }

  if (nullptr == ctx_ptr) {
    ctx_ptr = &ctx;
  }

  db_message_t db_msg;

  if (nullptr == req->response) {
    FWLOGERROR("task [{}] DB msg, no response found", req->task_id);
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  int ret = PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
  switch (req->response->type) {
    case REDIS_REPLY_STATUS: {
      // 脚本返回
      if (0 == UTIL_STRFUNC_STRNCASE_CMP("OK", req->response->str, 2)) {
        FWLOGINFO("db reply status: {}", req->response->str);
      } else if (0 == UTIL_STRFUNC_STRNCASE_CMP("CAS_FAILED", req->response->str, 10)) {
        FWLOGINFO("db reply status: {}", req->response->str);
        if (req->response->str[10] && req->response->str[11]) {
          db_msg.head_message.set_response_int(atfw::util::string::to_int<uint64_t>(&req->response->str[11]));
        }
        ret = PROJECT_NAMESPACE_ID::err::EN_DB_OLD_VERSION;
      } else {
        db_msg.head_message.set_response_int(atfw::util::string::to_int<uint64_t>(req->response->str));
        ret = PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
      }
      break;
    }
    case REDIS_REPLY_ERROR: {
      if (0 == UTIL_STRFUNC_STRNCASE_CMP("CAS_FAILED", req->response->str, 10)) {
        if (req->response->str[10] && req->response->str[11]) {
          db_msg.head_message.set_response_int(atfw::util::string::to_int<uint64_t>(&req->response->str[11]));
        }
        ret = PROJECT_NAMESPACE_ID::err::EN_DB_OLD_VERSION;
      } else {
        FWLOGERROR("db reply error: {}", req->response->str);
        ret = PROJECT_NAMESPACE_ID::err::EN_DB_REPLY_ERROR;
      }
      break;
    }
    default: {
      if (nullptr != req->unpack_fn) {
        ret = req->unpack_fn(ctx_ptr, db_msg, req->response);
        if (ret < 0) {
          FWLOGERROR("db unpack data error, res: {}", ret);
        }
      } else if (REDIS_REPLY_STRING == req->response->type) {
        FWLOGINFO("db reply msg: {}", req->response->str);
      }
      break;
    }
  }

  db_msg.head_message.set_node_id(req->node_id);
  db_msg.head_message.set_destination_task_id(req->task_id);
  db_msg.head_message.set_error_code(ret);

  dispatcher_raw_message callback_msg = dispatcher_make_default<dispatcher_raw_message>();
  callback_msg.msg_addr = &db_msg;
  callback_msg.message_type = get_instance_ident();

  dispatcher_result_t res = on_receive_message(*ctx_ptr, callback_msg, req->response, req->sequence);
  ret = res.result_code;
  return ret;
}

SERVER_FRAME_API uint64_t db_msg_dispatcher::pick_msg_task_id(msg_raw_t &raw_msg) {
  db_message_t *real_msg = get_protobuf_msg<db_message_t>(raw_msg);
  if (nullptr == real_msg) {
    return 0;
  }

  return real_msg->head_message.destination_task_id();
}

SERVER_FRAME_API const std::string &db_msg_dispatcher::pick_rpc_name(msg_raw_t &) { return get_empty_string(); }

int db_msg_dispatcher::send_msg(channel_t::type t, const char *ks, size_t kl, uint64_t task_id, uint64_t pd,
                                unpack_fn_t fn, uint64_t &sequence, int argc, const char **argv,
                                const size_t *argvlen) {
  if (t > channel_t::CLUSTER_BOUND && t < channel_t::SENTINEL_BOUND) {
    if (db_cluster_conns_[t]) {
      return cluster_send_msg(*db_cluster_conns_[t], ks, kl, task_id, pd, fn, sequence, argc, argv, argvlen);
    } else {
      FWLOGERROR("db cluster {} not inited", static_cast<int>(t));
      return PROJECT_NAMESPACE_ID::err::EN_SYS_INIT;
    }
  }

  if (t >= channel_t::RAW_DEFAULT && t < channel_t::RAW_BOUND) {
    if (db_raw_conns_[t - channel_t::RAW_DEFAULT]) {
      return raw_send_msg(*db_raw_conns_[t - channel_t::RAW_DEFAULT], task_id, pd, fn, sequence, argc, argv, argvlen);
    } else {
      FWLOGERROR("db single {} not inited", static_cast<int>(t));
      return PROJECT_NAMESPACE_ID::err::EN_SYS_INIT;
    }
  }

  FWLOGERROR("db channel {} invalid", static_cast<int>(t));
  return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
}

SERVER_FRAME_API void *db_msg_dispatcher::get_cache_buffer(size_t len) {
  if (pack_cache_.size() < len) {
    size_t sz = 1;
    while (sz < len) {
      sz <<= 1;
    }
    pack_cache_.resize(sz);
  }

  return &pack_cache_[0];
}

SERVER_FRAME_API bool db_msg_dispatcher::is_available(channel_t::type t) const {
  if (t >= channel_t::RAW_DEFAULT && t < channel_t::RAW_BOUND) {
    return !!db_raw_conns_[t - channel_t::RAW_DEFAULT];
  } else {
    return !!db_cluster_conns_[t];
  }
}

SERVER_FRAME_API const std::string &db_msg_dispatcher::get_db_script_sha1(script_type type) const {
  if (type >= script_type::kMax) {
    return db_script_sha1_[0];
  }

  return db_script_sha1_[static_cast<size_t>(type)];
}

SERVER_FRAME_API void db_msg_dispatcher::set_db_script_sha1(script_type type, const char *str, int len) {
  if (type >= script_type::kMax || type <= script_type::kInvalid || len <= 0) {
    return;
  }

  db_script_sha1_[static_cast<size_t>(type)].assign(str, static_cast<size_t>(len));
}

SERVER_FRAME_API const char *db_msg_dispatcher::get_db_script_source(script_type type) {
  switch (type) {
    case script_type::kCompareAndSetHashTable:
      return kDbScriptCompareAndSetHashTable;
    case script_type::kCompareAndSetExistingHashTable: {
      static const std::string script = std::string{R"(if redis.call('EXISTS', KEYS[1]) == 0 then
  return { ok = '0' }
end
)"} + kDbScriptCompareAndSetHashTable;
      return script.c_str();
    }
    case script_type::kInsertHashTable:
      return kDbScriptInsertHashTable;
    case script_type::kAddListIndexHashTable:
      return kDbScriptAddListIndexHashTable;
    default:
      return nullptr;
  }
}

SERVER_FRAME_API void db_msg_dispatcher::set_on_connected(channel_t::type t, user_callback_t fn) {
  if (t >= channel_t::MAX || t < 0) {
    return;
  }

  user_callback_onconnected_[t].push_back(fn);
}

void db_msg_dispatcher::log_debug_fn(const char *content) { WCLOGDEBUG(log_categorize_t::DB_INNER, "%s", content); }

void db_msg_dispatcher::log_info_fn(const char *content) { WCLOGINFO(log_categorize_t::DB_INNER, "%s", content); }

int db_msg_dispatcher::script_load(redisAsyncContext *c, script_type type) {
  const char *script = get_db_script_source(type);
  if (nullptr == script) {
    return 0;
  }

  int status = redisAsyncCommand(c, script_callback, reinterpret_cast<void *>(static_cast<intptr_t>(type)),
                                 "SCRIPT LOAD %s", script);
  if (REDIS_OK != status) {
    FWLOGERROR("send db msg failed, status: {}, msg: {}", status, c->errstr);
  }

  return status;
}

void db_msg_dispatcher::on_timer_proc(uv_timer_t *handle) {
  time_t sec = atfw::util::time::time_utility::get_now();
  time_t usec = atfw::util::time::time_utility::get_now_usec();

  db_msg_dispatcher *dispatcher = reinterpret_cast<db_msg_dispatcher *>(handle->data);
  assert(dispatcher);
  for (std::shared_ptr<hiredis::happ::cluster> &clu : dispatcher->db_cluster_conns_) {
    if (!clu) {
      continue;
    }

    clu->proc(sec, usec);
  }

  for (std::shared_ptr<hiredis::happ::raw> &raw_conn : dispatcher->db_raw_conns_) {
    if (!raw_conn) {
      continue;
    }

    raw_conn->proc(sec, usec);
  }
}

void db_msg_dispatcher::script_callback(redisAsyncContext *c, void *r, void *privdata) {
  redisReply *reply = reinterpret_cast<redisReply *>(r);

  if (reply && reply->type == REDIS_REPLY_STRING && reply->str) {
    FWLOGDEBUG("db script reply: {}", reply->str);
    (me()->set_db_script_sha1(static_cast<script_type>(reinterpret_cast<intptr_t>(privdata)), reply->str,
                              static_cast<int>(reply->len)));

  } else if (c->err) {
    FWLOGERROR("db got a error response, {}", c->errstr);
  }

  // 响应调度器
  ++me()->tick_msg_count_;
}

// cluster
int db_msg_dispatcher::cluster_init(const PROJECT_NAMESPACE_ID::config::db_group_cfg &conns,
                                    const std::string &password, int index) {
  if (db_channel_type_ != channel_t::MAX) {
    FWLOGINFO("db already inited, init type: {}, new init type: {}", static_cast<int>(db_channel_type_), index);
    return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
  }

  if (index >= channel_t::SENTINEL_BOUND || index < 0) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  std::shared_ptr<hiredis::happ::cluster> &conn = db_cluster_conns_[index];
  if (conn) {
    conn->reset();
  }
  conn.reset();

  if (0 == conns.gateways_size()) {
    return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
  }

  conn = atfw::memory::stl::make_shared<hiredis::happ::cluster>();
  int32_t conn_idx = atfw::component::random_engine::random_between<int32_t>(0, conns.gateways_size());

  // 初始化
  conn->set_auth_password(password);
  conn->init(conns.gateways(conn_idx).host(), static_cast<uint16_t>(conns.gateways(conn_idx).port()));

  // 设置日志handle
  {
    hiredis::happ::cluster::log_fn_t info_fn = db_msg_dispatcher::log_info_fn;
    hiredis::happ::cluster::log_fn_t debug_fn = db_msg_dispatcher::log_debug_fn;

    atfw::util::log::log_wrapper *wrapper = WLOG_GETCAT(log_categorize_t::DB);
    if (!wrapper->check_level(util::log::log_level::kDebug)) {
      debug_fn = nullptr;
    }

    if (!wrapper->check_level(util::log::log_level::kInfo)) {
      info_fn = nullptr;
    }

    conn->set_log_writer(info_fn, debug_fn);
  }

  // 设置连接成功注入login脚本和user脚本
  conn->set_on_connect(db_msg_dispatcher::cluster_on_connect);
  conn->set_on_connected(db_msg_dispatcher::cluster_on_connected);

  conn->set_timeout(logic_config::me()->get_cfg_db().timer().timeout().seconds());
  conn->set_timer_interval(logic_config::me()->get_cfg_db().timer().retry().seconds(),
                           logic_config::me()->get_cfg_db().timer().retry().nanos() / 1000);

  conn->set_cmd_buffer_size(sizeof(db_async_data_t));

  // 启动cluster
  if (conn->start() >= 0) {
    db_channel_type_ = static_cast<channel_t::type>(index);
    rpc::db::redis_args args(1);
    if (!args.push("PING")) {
      FWLOGERROR("start db cluster conn {} failed, PING does not fit the DB pack buffer", index);
      return PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND;
    }
    conn->exec(nullptr, 0, nullptr, nullptr, static_cast<int>(args.size()), args.get_args_values(),
               args.get_args_lengths());
    return 0;
  }

  return PROJECT_NAMESPACE_ID::err::EN_SYS_INIT;
}

void db_msg_dispatcher::cluster_request_callback(hiredis::happ::cmd_exec *, struct redisAsyncContext *c, void *r,
                                                 void *privdata) {
  redisReply *reply = reinterpret_cast<redisReply *>(r);
  db_async_data_t *req = reinterpret_cast<db_async_data_t *>(privdata);

  // 所有的请求都应该走标准流程，出错了
  if (nullptr == req) {
    FWLOGERROR("{}", "all cmd should has a req data");
    return;
  }

  do {
    // 无回包,可能是连接出现问题
    if (nullptr == reply) {
      if (nullptr == c) {
        FWLOGERROR("{}", "connect to db failed.");
      } else if (c->err) {
        FWLOGERROR("db got a error response, {}", c->errstr);
      }

      break;
    }

    // 响应调度器
    req->response = reply;
    me()->dispatch(req, sizeof(db_async_data_t));

    ++me()->tick_msg_count_;
  } while (false);
}

void db_msg_dispatcher::cluster_on_connect(hiredis::happ::cluster *, hiredis::happ::connection *conn) {
  assert(conn);

  // 加入事件池
  redisLibuvAttach(conn->get_context(), uv_default_loop());
}

void db_msg_dispatcher::cluster_on_connected(hiredis::happ::cluster *clu, hiredis::happ::connection *conn,
                                             const struct redisAsyncContext *, int status) {
  if (0 != status || nullptr == conn) {
    FWLOGERROR("connect to db host {} failed, status: {}", (nullptr == conn ? "Unknown" : conn->get_key().name.c_str()),
               status);
    return;
  }

  FWLOGINFO("connect to db host {} success", conn->get_key().name);
  // 注入redis的lua脚本
  me()->script_load(conn->get_context(), script_type::kCompareAndSetHashTable);
  me()->script_load(conn->get_context(), script_type::kCompareAndSetExistingHashTable);
  me()->script_load(conn->get_context(), script_type::kInsertHashTable);
  me()->script_load(conn->get_context(), script_type::kAddListIndexHashTable);

  for (int i = 0; i < channel_t::SENTINEL_BOUND; ++i) {
    std::shared_ptr<hiredis::happ::cluster> &clu_ptr = me()->db_cluster_conns_[i];
    if (clu_ptr && clu_ptr.get() == clu) {
      auto &ucbk = me()->user_callback_onconnected_[i];
      for (auto &cb : ucbk) {
        if (cb) cb();
      }
    }
  }
}

int db_msg_dispatcher::cluster_send_msg(hiredis::happ::cluster &clu, const char *ks, size_t kl, uint64_t task_id,
                                        uint64_t pd, unpack_fn_t fn, uint64_t &sequence, int argc, const char **argv,
                                        const size_t *argvlen) {
  hiredis::happ::cmd_exec *cmd;
  if (nullptr == fn) {
    cmd = clu.exec(ks, kl, nullptr, nullptr, argc, argv, argvlen);
  } else {
    // 异步数据
    db_async_data_t req{};
    req.node_id = pd;
    req.task_id = task_id;
    req.unpack_fn = fn;
    req.response = nullptr;
    req.sequence = allocate_sequence();
    sequence = req.sequence;

    // 防止异步调用转同步调用，预先使用栈上的DBAsyncData
    cmd = clu.exec(ks, kl, cluster_request_callback, &req, argc, argv, argvlen);

    // 这里之后异步数据不再保存在栈上，放到cmd里
    if (nullptr != cmd) {
      memcpy(cmd->buffer(), &req, sizeof(db_async_data_t));
      cmd->private_data(cmd->buffer());
    }
  }

  if (nullptr == cmd) {
    FWLOGERROR("{}", "send db msg failed");
    return PROJECT_NAMESPACE_ID::err::EN_DB_SEND_FAILED;
  }

  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

// raw
int db_msg_dispatcher::raw_init(const PROJECT_NAMESPACE_ID::config::db_group_cfg &conns, int index) {
  if (db_channel_type_ != channel_t::MAX) {
    FWLOGINFO("db already inited, init type: {}, new init type: {}", static_cast<int>(db_channel_type_), index);
    return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
  }

  if (index >= channel_t::RAW_BOUND || index < channel_t::RAW_DEFAULT) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  std::shared_ptr<hiredis::happ::raw> &conn = db_raw_conns_[index - channel_t::RAW_DEFAULT];
  if (conn) {
    conn->reset();
  }
  conn.reset();

  if (0 == conns.gateways_size()) {
    return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
  }

  conn = atfw::memory::stl::make_shared<hiredis::happ::raw>();

  // 初始化- raw入口唯一
  conn->init(conns.gateways(0).host(), static_cast<uint16_t>(conns.gateways(0).port()));

  // 设置日志handle
  {
    hiredis::happ::raw::log_fn_t info_fn = db_msg_dispatcher::log_info_fn;
    hiredis::happ::raw::log_fn_t debug_fn = db_msg_dispatcher::log_debug_fn;

    atfw::util::log::log_wrapper *wrapper = WLOG_GETCAT(log_categorize_t::DB);
    if (!wrapper->check_level(util::log::log_level::kDebug)) {
      debug_fn = nullptr;
    }

    if (!wrapper->check_level(util::log::log_level::kInfo)) {
      info_fn = nullptr;
    }

    conn->set_log_writer(info_fn, debug_fn);
  }

  // 设置连接成功
  conn->set_on_connect(db_msg_dispatcher::raw_on_connect);
  conn->set_on_connected(db_msg_dispatcher::raw_on_connected);

  conn->set_timeout(logic_config::me()->get_cfg_db().timer().timeout().seconds());
  conn->set_timer_interval(logic_config::me()->get_cfg_db().timer().retry().seconds(),
                           logic_config::me()->get_cfg_db().timer().retry().nanos() / 1000);

  conn->set_cmd_buffer_size(sizeof(db_async_data_t));

  // 启动raw
  if (conn->start() >= 0) {
    db_channel_type_ = static_cast<channel_t::type>(index);
    rpc::db::redis_args args(1);
    if (!args.push("PING")) {
      FWLOGERROR("start db raw conn {} failed, PING does not fit the DB pack buffer", index);
      return PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND;
    }
    conn->exec(nullptr, nullptr, static_cast<int>(args.size()), args.get_args_values(), args.get_args_lengths());
    return 0;
  }

  return PROJECT_NAMESPACE_ID::err::EN_SYS_INIT;
}
void db_msg_dispatcher::raw_request_callback(hiredis::happ::cmd_exec *, struct redisAsyncContext *c, void *r,
                                             void *privdata) {
  redisReply *reply = reinterpret_cast<redisReply *>(r);
  db_async_data_t *req = reinterpret_cast<db_async_data_t *>(privdata);

  // 所有的请求都应该走标准流程，出错了
  if (nullptr == req) {
    FWLOGERROR("{}", "all cmd should has a req data");
    return;
  }

  do {
    // 无回包,可能是连接出现问题
    if (nullptr == reply) {
      if (nullptr == c) {
        FWLOGERROR("{}", "connect to db failed.");
      } else if (c->err) {
        FWLOGERROR("db got a error response, {}", c->errstr);
      }

      break;
    }

    // 响应调度器
    req->response = reply;
    me()->dispatch(req, sizeof(db_async_data_t));

    ++me()->tick_msg_count_;
  } while (false);
}

void db_msg_dispatcher::raw_on_connect(hiredis::happ::raw *, hiredis::happ::connection *conn) {
  assert(conn);

  // 加入事件池
  redisLibuvAttach(conn->get_context(), uv_default_loop());
}

void db_msg_dispatcher::raw_on_connected(hiredis::happ::raw *raw_conn, hiredis::happ::connection *conn,
                                         const struct redisAsyncContext *, int status) {
  if (0 != status || nullptr == conn) {
    FWLOGERROR("connect to db host {} failed, status: {}", (nullptr == conn ? "Unknown" : conn->get_key().name.c_str()),
               status);
    return;
  }

  FWLOGINFO("connect to db host {} success", conn->get_key().name);
  // 注入redis的lua脚本
  me()->script_load(conn->get_context(), script_type::kCompareAndSetHashTable);
  me()->script_load(conn->get_context(), script_type::kCompareAndSetExistingHashTable);
  me()->script_load(conn->get_context(), script_type::kInsertHashTable);
  me()->script_load(conn->get_context(), script_type::kAddListIndexHashTable);

  for (int i = channel_t::RAW_DEFAULT; i < channel_t::RAW_BOUND; ++i) {
    std::shared_ptr<hiredis::happ::raw> &raw_ptr = me()->db_raw_conns_[i - channel_t::RAW_DEFAULT];
    if (raw_conn && raw_ptr.get() == raw_conn) {
      auto &ucbk = me()->user_callback_onconnected_[i];
      for (auto &cb : ucbk) {
        if (cb) cb();
      }
    }
  }
}

int db_msg_dispatcher::raw_send_msg(hiredis::happ::raw &raw_conn, uint64_t task_id, uint64_t pd, unpack_fn_t fn,
                                    uint64_t &sequence, int argc, const char **argv, const size_t *argvlen) {
  hiredis::happ::cmd_exec *cmd;
  if (nullptr == fn) {
    cmd = raw_conn.exec(nullptr, nullptr, argc, argv, argvlen);
  } else {
    // 异步数据
    db_async_data_t req{};
    req.node_id = pd;
    req.task_id = task_id;
    req.unpack_fn = fn;
    req.response = nullptr;
    req.sequence = allocate_sequence();
    sequence = req.sequence;

    // 防止异步调用转同步调用，预先使用栈上的DBAsyncData
    cmd = raw_conn.exec(raw_request_callback, &req, argc, argv, argvlen);

    // 这里之后异步数据不再保存在栈上，放到cmd里
    if (nullptr != cmd) {
      memcpy(cmd->buffer(), &req, sizeof(db_async_data_t));
      cmd->private_data(cmd->buffer());
    }
  }

  if (nullptr == cmd) {
    FWLOGERROR("send db msg failed");
    return PROJECT_NAMESPACE_ID::err::EN_DB_SEND_FAILED;
  }

  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

SERVER_FRAME_API uint64_t db_msg_dispatcher::allocate_sequence() { return ++sequence_allocator_; }

SERVER_FRAME_API const std::string &db_msg_dispatcher::get_record_prefix() { return record_prefix_; }

#if defined(PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS) && PROJECT_SERVER_FRAME_ENABLE_UNIT_TEST_HOOKS
SERVER_FRAME_API bool db_msg_dispatcher::set_record_info_for_unit_test(const std::string &record_prefix,
                                                                       channel_t::type channel_type) {
  for (const auto &conn : db_cluster_conns_) {
    if (conn) {
      FWLOGERROR("db_msg_dispatcher already initialized with live cluster connection");
      return false;
    }
  }
  for (const auto &conn : db_raw_conns_) {
    if (conn) {
      FWLOGERROR("db_msg_dispatcher already initialized with live raw connection");
      return false;
    }
  }
  if (!record_prefix_.empty() && record_prefix_ != record_prefix) {
    FWLOGERROR("db_msg_dispatcher already initialized with record prefix {}", record_prefix_);
    return false;
  }
  record_prefix_ = record_prefix;
  db_channel_type_ = channel_type;
  return true;
}
#endif
