// Copyright 2021 atframework
// Created by owent on 2016/10/5.
//

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#endif

#include "rpc/db/db_utils.h"

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/pbdesc/svr.const.err.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <config/server_frame_build_feature.h>

#include <std/thread.h>

#include <common/string_oprs.h>
#include <log/log_wrapper.h>

#include <hiredis_happ.h>

#include <cassert>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(GetMessage)
#  undef GetMessage
#endif

#if defined(_REENTRANT)
#  define ATFRAMEWORK_RPC_DB_UTILS_TLS_BUFFER_USE_PTHREAD 1
#elif defined(THREAD_TLS_ENABLED) && THREAD_TLS_ENABLED
#  define ATFRAMEWORK_RPC_DB_UTILS_TLS_BUFFER_USE_THREAD_LOCAL 1
#else
#  define ATFRAMEWORK_RPC_DB_UTILS_TLS_BUFFER_USE_PTHREAD 1
#endif

#ifndef PROJECT_RPC_DB_BUFFER_LENGTH
#  define PROJECT_RPC_DB_BUFFER_LENGTH 131072
#endif

#if defined(ATFRAMEWORK_RPC_DB_UTILS_TLS_BUFFER_USE_PTHREAD) && ATFRAMEWORK_RPC_DB_UTILS_TLS_BUFFER_USE_PTHREAD
#  include <pthread.h>
namespace rpc {
namespace db {
namespace {
static pthread_once_t gt_get_pack_tls_once = PTHREAD_ONCE_INIT;
static pthread_key_t gt_get_pack_tls_key;

static void dtor_pthread_get_log_tls(void *p) {
  char *buffer_block = reinterpret_cast<char *>(p);
  if (nullptr != buffer_block) {
    delete[] buffer_block;
  }
}

static void init_pthread_get_log_tls() { (void)pthread_key_create(&gt_get_pack_tls_key, dtor_pthread_get_log_tls); }

char *get_pack_tls_buffer() {
  (void)pthread_once(&gt_get_pack_tls_once, init_pthread_get_log_tls);
  char *buffer_block = reinterpret_cast<char *>(pthread_getspecific(gt_get_pack_tls_key));
  if (nullptr == buffer_block) {
    buffer_block = new char[PROJECT_RPC_DB_BUFFER_LENGTH];
    pthread_setspecific(gt_get_pack_tls_key, buffer_block);
  }
  return buffer_block;
}
}  // namespace
}  // namespace db
}  // namespace rpc
#else
namespace rpc {
namespace db {
namespace {
char *get_pack_tls_buffer() {
  static THREAD_TLS char ret[PROJECT_RPC_DB_BUFFER_LENGTH];
  return ret;
}
}  // namespace
}  // namespace db
}  // namespace rpc
#endif

namespace rpc {
namespace db {

#if !(defined(PROJECT_SERVER_FRAME_USE_STD_COROUTINE) && PROJECT_SERVER_FRAME_USE_STD_COROUTINE)
result_type::result_type()
#  if defined(PROJECT_SERVER_FRAME_LEGACY_COROUTINE_CHECK_AWAIT) && PROJECT_SERVER_FRAME_LEGACY_COROUTINE_CHECK_AWAIT
    : awaited_(false)
#  endif
{
}

#  if defined(PROJECT_SERVER_FRAME_LEGACY_COROUTINE_CHECK_AWAIT) && PROJECT_SERVER_FRAME_LEGACY_COROUTINE_CHECK_AWAIT
SERVER_FRAME_API result_type::result_type(result_type &&other)
    : result_data_(std::move(other.result_data_)), awaited_(other.awaited_) {
  other.awaited_ = false;
}

SERVER_FRAME_API result_type &result_type::operator=(result_type &&other) {
  result_data_ = std::move(other.result_data_);
  awaited_ = other.awaited_;

  other.awaited_ = false;
  return *this;
}
#  endif

result_type::~result_type() {
#  if defined(PROJECT_SERVER_FRAME_LEGACY_COROUTINE_CHECK_AWAIT) && PROJECT_SERVER_FRAME_LEGACY_COROUTINE_CHECK_AWAIT
  // rpc::result_XXX must be awaited with RPC_AWAIT_IGNORE_RESULT(...), RPC_AWAIT_IGNORE_VOID(...) or
  // RPC_AWAIT_TYPE_RESULT(...)
  assert(awaited_ || !result_data_.is_ready());
#  endif
}

result_type::result_type(int32_t code)
    : result_data_(code)
#  if defined(PROJECT_SERVER_FRAME_LEGACY_COROUTINE_CHECK_AWAIT) && PROJECT_SERVER_FRAME_LEGACY_COROUTINE_CHECK_AWAIT
      ,
      awaited_(false)
#  endif
{
}

result_type::operator int32_t() const noexcept {
  if (!result_data_.is_ready()) {
    return 0;
  }

  const int32_t *ret = result_data_.data();
  if (nullptr == ret) {
    return 0;
  }

  return *ret;
}

bool result_type::is_success() const noexcept {
  if (!result_data_.is_ready()) {
    return false;
  }

  const int32_t *ret = result_data_.data();
  if (nullptr == ret) {
    return false;
  }

  return *ret >= 0;
}

bool result_type::is_error() const noexcept {
  if (!result_data_.is_ready()) {
    return false;
  }

  const int32_t *ret = result_data_.data();
  if (nullptr == ret) {
    return false;
  }

  return *ret < 0;
}
#endif

redis_args::redis_args(size_t argc) : used_(0), free_buffer_(rpc::db::get_pack_tls_buffer()) {
  segment_value_.resize(argc);
  segment_length_.resize(argc);
}

redis_args::~redis_args() {}

char *redis_args::alloc(size_t sz) {
  if (used_ >= segment_value_.size()) {
    // The caller reserved fewer argument slots than it pushes, so this is a programming error.
    FWLOGERROR("{}", "segment number extended");
    assert(false);
    return nullptr;
  }

  size_t used_buf_len = static_cast<size_t>(free_buffer_ - rpc::db::get_pack_tls_buffer());
  if (used_buf_len + sz > PROJECT_RPC_DB_BUFFER_LENGTH) {
    // Argument sizes are data-driven, so an exhausted buffer is reported to the caller (which turns it into
    // EN_SYS_BUFF_EXTEND) instead of aborting a debug build. Batch builders must keep their payload within
    // get_pack_buffer_capacity().
    FWLOGERROR("pack buffer exhausted before padding, used: {}, need: {}, capacity: {}", used_buf_len, sz,
               static_cast<size_t>(PROJECT_RPC_DB_BUFFER_LENGTH));
    return nullptr;
  }

  size_t free_buf_len = PROJECT_RPC_DB_BUFFER_LENGTH - used_buf_len;
  void *start_addr = reinterpret_cast<void *>(free_buffer_);
  if (nullptr == align_alloc<size_t>(start_addr, free_buf_len)) {
    FWLOGERROR("pack buffer exhausted when padding, used: {}, need: {}, capacity: {}", used_buf_len, sz,
               static_cast<size_t>(PROJECT_RPC_DB_BUFFER_LENGTH));
    return nullptr;
  }

  if (free_buf_len < sz) {
    FWLOGERROR("pack buffer exhausted after padding, used: {}, need: {}, capacity: {}", used_buf_len, sz,
               static_cast<size_t>(PROJECT_RPC_DB_BUFFER_LENGTH));
    return nullptr;
  }

  free_buffer_ = reinterpret_cast<char *>(start_addr) + sz;

  segment_value_[used_] = reinterpret_cast<char *>(start_addr);
  segment_length_[used_] = sz;
  ++used_;
  return reinterpret_cast<char *>(start_addr);
}

void redis_args::dealloc() {
  if (0 == used_) {
    return;
  }

  --used_;
  free_buffer_ -= segment_length_[used_];
}

bool redis_args::empty() const { return 0 == used_; }

size_t redis_args::size() const { return used_; }

const char **redis_args::get_args_values() { return segment_value_.data(); }

const size_t *redis_args::get_args_lengths() const { return segment_length_.data(); }

bool redis_args::push(const char *str, size_t len) {
  assert(str);
  if (0 == len) {
    len = strlen(str);
  }

  char *d = alloc(len);
  if (nullptr == d) {
    return false;
  }
  memcpy(d, str, len);
  return true;
}

bool redis_args::push(const std::string &str) { return push(str.c_str(), str.size()); }

bool redis_args::push(uint8_t v) {
  char td[12] = {0};
  int sz = UTIL_STRFUNC_SNPRINTF(td, sizeof(td), "%u", static_cast<unsigned int>(v));
  if (sz < 0) {
    FWLOGERROR("snprintf failed, res: {}", sz);
    return false;
  }

  char *d = alloc(static_cast<size_t>(sz));
  if (nullptr == d) {
    return false;
  }
  memcpy(d, td, static_cast<size_t>(sz));
  return true;
}

bool redis_args::push(int8_t v) {
  char td[12] = {0};
  int sz = UTIL_STRFUNC_SNPRINTF(td, sizeof(td), "%d", static_cast<int>(v));
  if (sz < 0) {
    FWLOGERROR("snprintf failed, res: {}", sz);
    return false;
  }

  char *d = alloc(static_cast<size_t>(sz));
  if (nullptr == d) {
    return false;
  }
  memcpy(d, td, static_cast<size_t>(sz));
  return true;
}

bool redis_args::push(uint16_t v) {
  char td[12] = {0};
  int sz = UTIL_STRFUNC_SNPRINTF(td, sizeof(td), "%u", static_cast<unsigned int>(v));
  if (sz < 0) {
    FWLOGERROR("snprintf failed, res: {}", sz);
    return false;
  }

  char *d = alloc(static_cast<size_t>(sz));
  if (nullptr == d) {
    return false;
  }
  memcpy(d, td, static_cast<size_t>(sz));
  return true;
}

bool redis_args::push(int16_t v) {
  char td[12] = {0};
  int sz = UTIL_STRFUNC_SNPRINTF(td, sizeof(td), "%d", static_cast<int>(v));
  if (sz < 0) {
    FWLOGERROR("snprintf failed, res: {}", sz);
    return false;
  }

  char *d = alloc(static_cast<size_t>(sz));
  if (nullptr == d) {
    return false;
  }
  memcpy(d, td, static_cast<size_t>(sz));
  return true;
}

bool redis_args::push(uint32_t v) {
  char td[12] = {0};
  int sz = UTIL_STRFUNC_SNPRINTF(td, sizeof(td), "%u", static_cast<unsigned int>(v));
  if (sz < 0) {
    FWLOGERROR("snprintf failed, res: {}", sz);
    return false;
  }

  char *d = alloc(static_cast<size_t>(sz));
  if (nullptr == d) {
    return false;
  }
  memcpy(d, td, static_cast<size_t>(sz));
  return true;
}

bool redis_args::push(int32_t v) {
  char td[12] = {0};
  int sz = UTIL_STRFUNC_SNPRINTF(td, sizeof(td), "%d", static_cast<int>(v));
  if (sz < 0) {
    FWLOGERROR("snprintf failed, res: {}", sz);
    return false;
  }

  char *d = alloc(static_cast<size_t>(sz));
  if (nullptr == d) {
    return false;
  }
  memcpy(d, td, static_cast<size_t>(sz));
  return true;
}

bool redis_args::push(uint64_t v) {
  char td[24] = {0};
  int sz = UTIL_STRFUNC_SNPRINTF(td, sizeof(td), "%llu", static_cast<unsigned long long>(v));  // NOLINT: runtime/int
  if (sz < 0) {
    FWLOGERROR("snprintf failed, res: {}", sz);
    return false;
  }

  char *d = alloc(static_cast<size_t>(sz));
  if (nullptr == d) {
    return false;
  }
  memcpy(d, td, static_cast<size_t>(sz));
  return true;
}

bool redis_args::push(int64_t v) {
  char td[24] = {0};
  int sz = UTIL_STRFUNC_SNPRINTF(td, sizeof(td), "%lld", static_cast<long long>(v));  // NOLINT: runtime/int
  if (sz < 0) {
    FWLOGERROR("snprintf failed, res: {}", sz);
    return false;
  }

  char *d = alloc(static_cast<size_t>(sz));
  if (nullptr == d) {
    return false;
  }
  memcpy(d, td, static_cast<size_t>(sz));
  return true;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
int unpack_message(::google::protobuf::Message &msg, const redisReply *reply, uint64_t &version, bool &record_existed) {
  if (nullptr == reply) {
    FWLOGDEBUG("unpack message {} failed, data mot found.", msg.GetDescriptor()->full_name());
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  bool has_failed = false;
  const ::google::protobuf::Reflection *reflect = msg.GetReflection();
  const google::protobuf::Descriptor *desc = msg.GetDescriptor();

  if (REDIS_REPLY_ARRAY != reply->type) {
    FWLOGDEBUG("unpack message {} failed, reply type {} is not a array.", msg.GetDescriptor()->full_name(),
               reply->type);
    return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
  }

  if (reply->elements <= 0) {
    return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
  }
  record_existed = true;
  bool version_found = false;

  for (size_t i = 0; i < reply->elements - 1; i += 2) {
    const redisReply *key = reply->element[i];
    const redisReply *value = reply->element[i + 1];

    if (REDIS_REPLY_STRING != key->type || nullptr == key->str) {
      if (nullptr != key->str) {
        FWLOGDEBUG("unpack message {} failed, key(replay[{}], {}) type {} is not a string.",
                   msg.GetDescriptor()->full_name(), i, key->str, key->type);
      } else {
        FWLOGDEBUG("unpack message {} failed, key(replay[{}]) type {} is not a string.",
                   msg.GetDescriptor()->full_name(), i, key->type);
      }
      continue;
    }

    if (!version_found && 0 == UTIL_STRFUNC_STRNCMP(RPC_DB_VERSION_NAME, key->str, RPC_DB_VERSION_LENGTH)) {
      if (REDIS_REPLY_INTEGER == value->type) {
        char intval[24] = {0};
        UTIL_STRFUNC_SNPRINTF(intval, sizeof(intval), "%lld", value->integer);
        version = static_cast<uint64_t>(value->integer);
      } else if (nullptr != value->str) {
        version = atfw::util::string::to_int<uint64_t>(value->str);
      } else {
        version = 0;
      }
      version_found = true;
      continue;
    }

    const ::google::protobuf::FieldDescriptor *fd = desc->FindFieldByName(key->str);
    // 老版本的服务器用新的数据
    if (nullptr == fd) {
      // has_failed = true;
      FWLOGERROR("unpack message {} failed, field name {} not found, maybe deleted", msg.GetDescriptor()->full_name(),
                 key->str);
      continue;
    }

#define CASE_REDIS_DATA_TO_PB_INT(pbtype, cpptype, func)                                                         \
  case pbtype: {                                                                                                 \
    if (REDIS_REPLY_NIL == value->type) {                                                                        \
      break;                                                                                                     \
    }                                                                                                            \
    if (REDIS_REPLY_INTEGER == value->type) {                                                                    \
      reflect->func(&msg, fd, static_cast<cpptype>(value->integer));                                             \
    } else if (REDIS_REPLY_STRING == value->type && nullptr != value->str) {                                     \
      cpptype v = 0;                                                                                             \
      if (value->len == 0) {                                                                                     \
        break;                                                                                                   \
      }                                                                                                          \
      atfw::util::string::str2int(v, value->str);                                                                \
      reflect->func(&msg, fd, v);                                                                                \
    } else {                                                                                                     \
      FWLOGERROR(                                                                                                \
          "unpack message {} failed, type of {} in pb is a message, but the redis reply type is not string nor " \
          "integer(reply type={}).",                                                                             \
          msg.GetDescriptor()->full_name(), key->str, value->type);                                              \
      has_failed = true;                                                                                         \
    }                                                                                                            \
    break;                                                                                                       \
  }

    switch (fd->cpp_type()) {
      case google::protobuf::FieldDescriptor::CPPTYPE_STRING: {
        if (REDIS_REPLY_NIL == value->type) {
          break;
        }

        if (REDIS_REPLY_STRING != value->type || nullptr == value->str) {
          FWLOGERROR(
              "unpack message {} failed, type of {} in pb is a string, but the redis reply type is not(reply type={}).",
              msg.GetDescriptor()->full_name(), key->str, value->type);
          has_failed = true;
        } else {
          if (value->len <= 1) {
            break;
          }
          if (value->str[0] != '&') {
            FWLOGERROR(
                "unpack message {} failed, type of {} in pb is a string, but the redis reply type is not start with "
                "'&'(reply "
                "type={}).",
                msg.GetDescriptor()->full_name(), key->str, value->type);
            has_failed = true;
            break;
          }
          reflect->SetString(&msg, fd, value->str + 1);
        }
        break;
      }
      case google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE: {
        if (REDIS_REPLY_NIL == value->type) {
          break;
        }

        if (REDIS_REPLY_STRING != value->type || nullptr == value->str) {
          FWLOGERROR(
              "unpack message {} failed, type of {} in pb is a message, but the redis reply type is not string(reply "
              "type={}).",
              msg.GetDescriptor()->full_name(), key->str, value->type);
          has_failed = true;
        } else {
          if (value->len <= 1) {
            break;
          }
          if (value->str[0] != '&') {
            FWLOGERROR(
                "unpack message {} failed, type of {} in pb is a message, but the redis reply type is not start with "
                "'&'(reply "
                "type={}).",
                msg.GetDescriptor()->full_name(), key->str, value->type);
            has_failed = true;
            break;
          }
          ::google::protobuf::Message *data_msg = reflect->MutableMessage(&msg, fd);
          if (nullptr == data_msg) {
            has_failed = true;
            FWLOGERROR("mutable message {}.{} failed", msg.GetDescriptor()->full_name(), key->str);
            continue;
          }

          if (false == data_msg->ParseFromArray(value->str + 1, static_cast<int>(value->len) - 1)) {
            has_failed = true;
            FWLOGERROR("message field [{}] unpack error failed", key->str);
            FWLOGDEBUG("{}", data_msg->InitializationErrorString());
          }
        }

        break;
      }

        CASE_REDIS_DATA_TO_PB_INT(google::protobuf::FieldDescriptor::CPPTYPE_INT32, google::protobuf::int32, SetInt32)
        CASE_REDIS_DATA_TO_PB_INT(google::protobuf::FieldDescriptor::CPPTYPE_INT64, google::protobuf::int64, SetInt64)
        CASE_REDIS_DATA_TO_PB_INT(google::protobuf::FieldDescriptor::CPPTYPE_UINT32, google::protobuf::uint32,
                                  SetUInt32)
        CASE_REDIS_DATA_TO_PB_INT(google::protobuf::FieldDescriptor::CPPTYPE_UINT64, google::protobuf::uint64,
                                  SetUInt64)
        CASE_REDIS_DATA_TO_PB_INT(google::protobuf::FieldDescriptor::CPPTYPE_ENUM, int, SetEnumValue)
        CASE_REDIS_DATA_TO_PB_INT(google::protobuf::FieldDescriptor::CPPTYPE_BOOL, bool, SetBool)

      default: {
        FWLOGERROR("message {} field {}(type={}) invalid", msg.GetDescriptor()->full_name(), fd->name(),
                   fd->cpp_type_name());
        break;
      }
    }
  }

#undef CASE_REDIS_DATA_TO_PB_INT

  if (has_failed) {
    FWLOGERROR("unpack message {} finished, but not all data fields success: {}", msg.GetDescriptor()->full_name(),
               msg.DebugString());
    return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
  }

  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
int unpack_message_with_field(::google::protobuf::Message &msg, const redisReply *reply, std::string_view *fields,
                              int32_t length, uint64_t &version, bool &record_existed) {
  if (nullptr == reply) {
    FWLOGDEBUG("unpack message {} failed, data mot found.", msg.GetDescriptor()->full_name());
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  bool has_failed = false;
  const ::google::protobuf::Reflection *reflect = msg.GetReflection();
  const google::protobuf::Descriptor *desc = msg.GetDescriptor();

  if (REDIS_REPLY_ARRAY != reply->type) {
    FWLOGDEBUG("unpack message {} failed, reply type {} is not a array.", msg.GetDescriptor()->full_name(),
               reply->type);
    return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
  }

  if (reply->elements != static_cast<size_t>(length)) {
    FWLOGDEBUG("unpack message {} failed, reply elements {} not match fields length {}.",
               msg.GetDescriptor()->full_name(), reply->elements, length);
    return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
  }

  record_existed = true;
  bool version_found = false;

  for (size_t i = 0; i < reply->elements; ++i) {
    const redisReply *value = reply->element[i];
    std::string_view key = fields[i];

    if (!version_found && key.size() >= RPC_DB_VERSION_LENGTH &&
        // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage)
        0 == UTIL_STRFUNC_STRNCMP(RPC_DB_VERSION_NAME, key.data(), RPC_DB_VERSION_LENGTH)) {
      if (REDIS_REPLY_INTEGER == value->type) {
        char intval[24] = {0};
        UTIL_STRFUNC_SNPRINTF(intval, sizeof(intval), "%lld", value->integer);
        version = static_cast<uint64_t>(value->integer);
      } else if (nullptr != value->str) {
        version = atfw::util::string::to_int<uint64_t>(value->str);
      } else {
        version = 0;
      }
      version_found = true;
      continue;
    }

    const ::google::protobuf::FieldDescriptor *fd = desc->FindFieldByName(key);
    // 老版本的服务器用新的数据
    if (nullptr == fd) {
      FWLOGERROR("unpack message {} failed, field name {} not found, maybe deleted", msg.GetDescriptor()->full_name(),
                 key);
      continue;
    }

#define CASE_REDIS_DATA_TO_PB_INT(pbtype, cpptype, func)                                                         \
  case pbtype: {                                                                                                 \
    if (REDIS_REPLY_NIL == value->type) {                                                                        \
      break;                                                                                                     \
    }                                                                                                            \
    if (REDIS_REPLY_INTEGER == value->type) {                                                                    \
      reflect->func(&msg, fd, static_cast<cpptype>(value->integer));                                             \
    } else if (REDIS_REPLY_STRING == value->type && nullptr != value->str) {                                     \
      cpptype v = 0;                                                                                             \
      if (value->len == 0) {                                                                                     \
        break;                                                                                                   \
      }                                                                                                          \
      atfw::util::string::str2int(v, value->str);                                                                \
      reflect->func(&msg, fd, v);                                                                                \
    } else {                                                                                                     \
      FWLOGERROR(                                                                                                \
          "unpack message {} failed, type of {} in pb is a message, but the redis reply type is not string nor " \
          "integer(reply type={}).",                                                                             \
          msg.GetDescriptor()->full_name(), key, value->type);                                                   \
      has_failed = true;                                                                                         \
    }                                                                                                            \
    break;                                                                                                       \
  }

    switch (fd->cpp_type()) {
      case google::protobuf::FieldDescriptor::CPPTYPE_STRING: {
        if (REDIS_REPLY_NIL == value->type) {
          break;
        }

        if (REDIS_REPLY_STRING != value->type || nullptr == value->str) {
          FWLOGERROR(
              "unpack message {} failed, type of {} in pb is a string, but the redis reply type is not(reply type={}).",
              msg.GetDescriptor()->full_name(), key, value->type);
          has_failed = true;
        } else {
          if (value->len <= 1) {
            break;
          }
          if (value->str[0] != '&') {
            FWLOGERROR(
                "unpack message {} failed, type of {} in pb is a string, but the redis reply type is not start with "
                "'&'(reply "
                "type={}).",
                msg.GetDescriptor()->full_name(), key, value->type);
            has_failed = true;
            break;
          }
          reflect->SetString(&msg, fd, value->str + 1);
        }
        break;
      }
      case google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE: {
        if (REDIS_REPLY_NIL == value->type) {
          break;
        }

        if (REDIS_REPLY_STRING != value->type || nullptr == value->str) {
          FWLOGERROR(
              "unpack message {} failed, type of {} in pb is a message, but the redis reply type is not string(reply "
              "type={}).",
              msg.GetDescriptor()->full_name(), key, value->type);
          has_failed = true;
        } else {
          if (value->len <= 1) {
            break;
          }
          if (value->str[0] != '&') {
            FWLOGERROR(
                "unpack message {} failed, type of {} in pb is a string, but the redis reply type is not start with "
                "'&'(reply "
                "type={}).",
                msg.GetDescriptor()->full_name(), key, value->type);
            has_failed = true;
            break;
          }
          ::google::protobuf::Message *data_msg = reflect->MutableMessage(&msg, fd);
          if (nullptr == data_msg) {
            has_failed = true;
            FWLOGERROR("mutable message {}.{} failed", msg.GetDescriptor()->full_name(), key);
            continue;
          }

          if (false == data_msg->ParseFromArray(value->str + 1, static_cast<int>(value->len) - 1)) {
            has_failed = true;
            FWLOGERROR("message field [{}] unpack error failed", key);
            FWLOGDEBUG("{}", data_msg->InitializationErrorString());
          }
        }

        break;
      }

        CASE_REDIS_DATA_TO_PB_INT(google::protobuf::FieldDescriptor::CPPTYPE_INT32, google::protobuf::int32, SetInt32)
        CASE_REDIS_DATA_TO_PB_INT(google::protobuf::FieldDescriptor::CPPTYPE_INT64, google::protobuf::int64, SetInt64)
        CASE_REDIS_DATA_TO_PB_INT(google::protobuf::FieldDescriptor::CPPTYPE_UINT32, google::protobuf::uint32,
                                  SetUInt32)
        CASE_REDIS_DATA_TO_PB_INT(google::protobuf::FieldDescriptor::CPPTYPE_UINT64, google::protobuf::uint64,
                                  SetUInt64)
        CASE_REDIS_DATA_TO_PB_INT(google::protobuf::FieldDescriptor::CPPTYPE_ENUM, int, SetEnumValue)
        CASE_REDIS_DATA_TO_PB_INT(google::protobuf::FieldDescriptor::CPPTYPE_BOOL, bool, SetBool)

      default: {
        FWLOGERROR("message {} field {}(type={}) invalid", msg.GetDescriptor()->full_name(), fd->name(),
                   fd->cpp_type_name());
        break;
      }
    }
  }

#undef CASE_REDIS_DATA_TO_PB_INT

  if (has_failed) {
    FWLOGERROR("unpack message {} finished, but not all data fields success: {}", msg.GetDescriptor()->full_name(),
               msg.DebugString());
    return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
  }

  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int pack_message(const ::google::protobuf::Message &msg, redis_args &args,
                 gsl::span<const ::google::protobuf::FieldDescriptor *> fds, uint64_t *version,
                 std::ostream *debug_message) {
  // 反射获取所有的字段
  const google::protobuf::Reflection *reflect = msg.GetReflection();
  if (nullptr == reflect) {
    FWLOGERROR("pack message {} failed, get reflection failed", msg.GetDescriptor()->full_name());
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
  }

  if (nullptr != version) {
    char *d = args.alloc(RPC_DB_VERSION_LENGTH);
    if (nullptr == d) {
      FWLOGERROR("pack message {} failed, alloc version key failed", msg.GetDescriptor()->full_name());
      return PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND;
    }
    // NOLINTNEXTLINE(bugprone-not-null-terminated-result)
    memcpy(d, RPC_DB_VERSION_NAME, RPC_DB_VERSION_LENGTH);

    //
    char version_buffer[32] = {0};
    size_t version_buffer_size = atfw::util::string::int2str(version_buffer, sizeof(version_buffer), *version);
    d = args.alloc(version_buffer_size);
    if (nullptr == d) {
      args.dealloc();
      FWLOGERROR("pack message {} failed, alloc version value failed", msg.GetDescriptor()->full_name());
      return PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND;
    }
    memcpy(d, version_buffer, version_buffer_size);
  }

  size_t stat_sum_len = 0;
  for (size_t i = 0; i < fds.size(); ++i) {
    if (nullptr == fds[i]) {
      continue;
    }

    char *data_allocated = args.alloc(fds[i]->name().size());
    if (nullptr == data_allocated) {
      FWLOGERROR("pack message {} failed, alloc {} key failed", msg.GetDescriptor()->full_name(), fds[i]->name());
      return PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND;
    }
    memcpy(data_allocated, fds[i]->name().data(), fds[i]->name().size());

#define CASE_PB_INT_TO_REDIS_DATA(pbtype, cpptype, cppformat, func)                                         \
  case pbtype: {                                                                                            \
    cpptype vint = static_cast<cpptype>(reflect->func(msg, fds[i]));                                        \
    char vstr[24] = {0};                                                                                    \
    int intlen = UTIL_STRFUNC_SNPRINTF(vstr, sizeof(vstr), cppformat, vint);                                \
    data_allocated = args.alloc(static_cast<size_t>(intlen));                                               \
    if (nullptr == data_allocated || intlen < 0) {                                                          \
      FWLOGERROR("pack message {} failed, alloc {}, len={} value failed", msg.GetDescriptor()->full_name(), \
                 fds[i]->name(), intlen);                                                                   \
      args.dealloc();                                                                                       \
      return PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND;                                                      \
    }                                                                                                       \
    memcpy(data_allocated, vstr, static_cast<size_t>(intlen));                                              \
    stat_sum_len += static_cast<size_t>(intlen);                                                            \
    if (nullptr != debug_message) {                                                                         \
      (*debug_message) << fds[i]->name() << "=" << vint << ",";                                             \
    }                                                                                                       \
    break;                                                                                                  \
  }

    switch (fds[i]->cpp_type()) {
      // 字符串直接保存
      case google::protobuf::FieldDescriptor::CPPTYPE_STRING: {
        const std::string *seg_val = nullptr;
        std::string empty;
        if (reflect->HasField(msg, fds[i])) {
          seg_val = &reflect->GetStringReference(msg, fds[i], nullptr);
        } else {
          seg_val = &empty;
        }

        // 再dump 字段内容
        data_allocated = args.alloc(seg_val->size() + 1);
        if (nullptr == data_allocated) {
          FWLOGERROR("pack message {} failed, alloc {} value failed", msg.GetDescriptor()->full_name(), fds[i]->name());

          args.dealloc();
          return PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND;
        }
        *data_allocated = '&';
        data_allocated += 1;
        // NOLINTNEXTLINE(bugprone-not-null-terminated-result)
        memcpy(data_allocated, seg_val->data(), seg_val->size());

        stat_sum_len += seg_val->size();
        if (nullptr != debug_message) {
          (*debug_message) << fds[i]->name() << "=" << *seg_val << ",";
        }
        break;
      }

      // message需要序列化
      case google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE: {
        const ::google::protobuf::Message &seg_val = reflect->GetMessage(msg, fds[i]);
        size_t dump_len = seg_val.ByteSizeLong();

        data_allocated = args.alloc(dump_len + 1);
        if (nullptr == data_allocated) {
          FWLOGERROR("pack message {} failed, alloc {} value failed", msg.GetDescriptor()->full_name(), fds[i]->name());

          args.dealloc();
          return PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND;
        }
        *data_allocated = '&';
        data_allocated += 1;
        // 再dump 字段内容
        auto *next_buffer =
            seg_val.SerializeWithCachedSizesToArray(reinterpret_cast<::google::protobuf::uint8 *>(data_allocated));
        if (next_buffer - reinterpret_cast<::google::protobuf::uint8 *>(data_allocated) !=
            static_cast<ptrdiff_t>(dump_len)) {
          FWLOGERROR("pack message {} failed, serialize {} value failed", msg.GetDescriptor()->full_name(),
                     fds[i]->name());
          args.dealloc();
          return PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
        }

        stat_sum_len += dump_len;
        if (nullptr != debug_message) {
          (*debug_message) << fds[i]->name() << "=" << dump_len << " bytes,";
        }
        break;
      };

        // 整数类型
        CASE_PB_INT_TO_REDIS_DATA(google::protobuf::FieldDescriptor::CPPTYPE_INT32, int, "%d", GetInt32)
        CASE_PB_INT_TO_REDIS_DATA(google::protobuf::FieldDescriptor::CPPTYPE_INT64, long long,  // NOLINT: runtime/int
                                  "%lld", GetInt64)
        CASE_PB_INT_TO_REDIS_DATA(google::protobuf::FieldDescriptor::CPPTYPE_UINT32, unsigned int, "%u", GetUInt32)
        CASE_PB_INT_TO_REDIS_DATA(google::protobuf::FieldDescriptor::CPPTYPE_UINT64,
                                  unsigned long long,  // NOLINT: runtime/int
                                  "%llu", GetUInt64)
        CASE_PB_INT_TO_REDIS_DATA(google::protobuf::FieldDescriptor::CPPTYPE_ENUM, int, "%d", GetEnumValue)
        CASE_PB_INT_TO_REDIS_DATA(google::protobuf::FieldDescriptor::CPPTYPE_BOOL, int, "%d", GetBool)

      default: {
        FWLOGERROR("message {} field {}(type={}) invalid", msg.GetDescriptor()->full_name(), fds[i]->name(),
                   fds[i]->cpp_type_name());
        args.dealloc();
        break;
      }
    }

#undef CASE_PB_INT_TO_REDIS_DATA
  }

  if (nullptr != debug_message) {
    (*debug_message) << ". total value length=" << stat_sum_len << " bytes";
  }

  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int pack_map_message(const ::google::protobuf::Message &msg, redis_args &args) {
  const google::protobuf::Descriptor *descriptor = msg.GetDescriptor();
  if (nullptr == descriptor) {
    FWLOGERROR("pack map message failed, get descriptor failed");
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
  }

  size_t dump_len = msg.ByteSizeLong();
  char *data_allocated = args.alloc(dump_len + 1);
  if (nullptr == data_allocated) {
    FWLOGERROR("pack map message {} failed, alloc value failed", descriptor->full_name());
    args.dealloc();
    return PROJECT_NAMESPACE_ID::err::EN_SYS_BUFF_EXTEND;
  }
  *data_allocated = '&';
  data_allocated += 1;
  auto *next_buffer =
      msg.SerializeWithCachedSizesToArray(reinterpret_cast<::google::protobuf::uint8 *>(data_allocated));
  if (next_buffer - reinterpret_cast<::google::protobuf::uint8 *>(data_allocated) != static_cast<ptrdiff_t>(dump_len)) {
    FWLOGERROR("pack map message {} failed, serialize value failed", descriptor->full_name());
    args.dealloc();
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PACK;
  }

  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t unpack_map_message(
    rpc::context *ctx, const redisReply *reply, std::vector<db_key_map_message_result_t> &results,
    atfw::util::nostd::function_ref<
        atfw::util::memory::strong_rc_ptr<rpc::shared_abstract_message<google::protobuf::Message>>(rpc::context *)>
        msg_factory,
    uint64_t *version) {
  if (nullptr == ctx || nullptr == reply) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  if (reply->type != REDIS_REPLY_ARRAY) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
  }

  // The field name is only used to skip the CAS version field and to report errors; the order of the reply is
  // kept as is, callers that need an order can sort by the fields carried in the record itself.
  results.reserve(reply->elements / 2);
  for (size_t i = 0; i + 1 < reply->elements; i += 2) {
    const redisReply *key_reply = reply->element[i];
    const redisReply *value_reply = reply->element[i + 1];

    if (REDIS_REPLY_STRING != key_reply->type || nullptr == key_reply->str) {
      FWLOGINFO("unpack map value failed, key(replay[{}]) type {} is not a string.", i, key_reply->type);
      return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
    }

    if (0 == UTIL_STRFUNC_STRNCMP(RPC_DB_VERSION_NAME, key_reply->str, RPC_DB_VERSION_LENGTH)) {
      if (nullptr != version) {
        if (REDIS_REPLY_INTEGER == value_reply->type) {
          *version = static_cast<uint64_t>(value_reply->integer);
        } else if (nullptr != value_reply->str) {
          *version = atfw::util::string::to_int<uint64_t>(value_reply->str);
        } else {
          *version = 0;
        }
      }
      continue;
    }

    if (REDIS_REPLY_STRING != value_reply->type || nullptr == value_reply->str) {
      FWLOGERROR("unpack map value failed, value of {} is not a string(reply type={}).", key_reply->str,
                 value_reply->type);
      return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
    }

    db_key_map_message_result_t result;
    auto ptr = msg_factory(ctx);
    if (value_reply->len > 1) {
      if (value_reply->str[0] != '&') {
        FWLOGERROR("unpack map value failed, value of {} is not start with '&'.", key_reply->str);
        return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
      }
      if (false == (*ptr)->ParseFromArray(value_reply->str + 1, static_cast<int>(value_reply->len) - 1)) {
        FWLOGERROR("map record {} unpack error failed", key_reply->str);
        return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
      }
    }
    result.message = ptr;
    results.push_back(std::move(result));
  }
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t unpack_map_message_with_keys(
    rpc::context *ctx, const redisReply *reply, std::vector<db_key_map_message_result_t> &results,
    atfw::util::nostd::function_ref<
        atfw::util::memory::strong_rc_ptr<rpc::shared_abstract_message<google::protobuf::Message>>(rpc::context *)>
        msg_factory,
    uint64_t *version) {
  if (nullptr == ctx || nullptr == reply) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  if (reply->type != REDIS_REPLY_ARRAY) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
  }

  // The caller appended the CAS version field after the requested map keys, so it comes back as the last
  // element and must be consumed before the records are read.
  size_t value_count = reply->elements;
  if (nullptr != version) {
    *version = 0;
    if (value_count > 0) {
      const redisReply *version_reply = reply->element[value_count - 1];
      if (REDIS_REPLY_INTEGER == version_reply->type) {
        *version = static_cast<uint64_t>(version_reply->integer);
      } else if (nullptr != version_reply->str) {
        *version = atfw::util::string::to_int<uint64_t>(version_reply->str);
      }
      --value_count;
    }
  }

  results.reserve(value_count);
  for (size_t i = 0; i < value_count; ++i) {
    const redisReply *value_reply = reply->element[i];
    // An absent map key is NIL: it is simply not part of the record set.
    if (REDIS_REPLY_NIL == value_reply->type) {
      continue;
    }

    if (REDIS_REPLY_STRING != value_reply->type || nullptr == value_reply->str) {
      FWLOGERROR("unpack map value failed, reply[{}] is not a string(reply type={}).", i, value_reply->type);
      return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
    }

    db_key_map_message_result_t result;
    auto ptr = msg_factory(ctx);
    if (value_reply->len > 1) {
      if (value_reply->str[0] != '&') {
        FWLOGERROR("unpack map value failed, reply[{}] is not start with '&'.", i);
        return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
      }
      if (false == (*ptr)->ParseFromArray(value_reply->str + 1, static_cast<int>(value_reply->len) - 1)) {
        FWLOGERROR("map record unpack error failed, reply[{}]", i);
        return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
      }
    }
    result.message = ptr;
    results.push_back(std::move(result));
  }

  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

constexpr const char *REDIS_LIST_INDEX_FIELD = "__index_number";

std::string get_list_value_field(uint64_t index) { return std::to_string(index); }

int32_t unpack_list_message(
    rpc::context *ctx, const redisReply *reply, std::vector<db_key_list_message_result_t> &results,
    atfw::util::nostd::function_ref<
        atfw::util::memory::strong_rc_ptr<rpc::shared_abstract_message<google::protobuf::Message>>(rpc::context *)>
        msg_factory) {
  if (nullptr == ctx || nullptr == reply) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  if (reply->type != REDIS_REPLY_ARRAY) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
  }

  // <index, <data, version>>
  std::unordered_map<uint64_t, const redisReply *> items;
  for (size_t i = 0; i < reply->elements; i += 2) {
    if (i + 1 >= reply->elements) {
      break;
    }
    const redisReply *key_reply = reply->element[i];
    const redisReply *value_reply = reply->element[i + 1];

    if (REDIS_REPLY_STRING != key_reply->type || nullptr == key_reply->str) {
      if (nullptr != key_reply->str) {
        FWLOGINFO("unpack value failed, key(replay[{}], {}) type {} is not a string.", i, key_reply->str,
                  key_reply->type);
      } else {
        FWLOGINFO("unpack value failed, key(replay[{}]) type {} is not a string.", i, key_reply->type);
      }
      return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
    }

    gsl::string_view key_str(key_reply->str, key_reply->len);
    if (key_str.empty()) {
      return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
    }

    uint64_t index = 0;

    if (key_str == REDIS_LIST_INDEX_FIELD) {
      continue;
    }

    atfw::util::string::str2int(index, key_str.data(), key_str.size());
    items[index] = value_reply;
  }

  results.reserve(items.size());
  for (auto &item : items) {
    results.emplace_back();
    db_key_list_message_result_t &modify_result = results.back();
    modify_result.list_index = item.first;

    auto &value = item.second;
    auto ptr = msg_factory(ctx);
    if (REDIS_REPLY_STRING != value->type || nullptr == value->str) {
      FWLOGERROR(
          "unpack failed, type in pb is a message, but the redis reply type is not string(reply "
          "type={}).",
          value->type);
      return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
    }

    if (value->len <= 1) {
      modify_result.message = ptr;
      continue;
    }
    if (value->str[0] != '&') {
      FWLOGERROR(
          "unpack failed, type in pb is a message, but the redis reply type is not start with '&'(reply "
          "type={}).",
          value->type);
      return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
    }
    if (false == (*ptr)->ParseFromArray(value->str + 1, static_cast<int>(value->len) - 1)) {
      FWLOGERROR("message unpack error failed");
      return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
    }
    modify_result.message = ptr;
  }

  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

int32_t unpack_list_message_with_index(
    rpc::context *ctx, const redisReply *reply, std::vector<db_key_list_message_result_t> &results,
    atfw::util::nostd::function_ref<
        atfw::util::memory::strong_rc_ptr<rpc::shared_abstract_message<google::protobuf::Message>>(rpc::context *)>
        msg_factory) {
  if (nullptr == ctx || nullptr == reply) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_PARAM;
  }

  if (reply->type != REDIS_REPLY_ARRAY) {
    return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
  }

  results.reserve(reply->elements);
  for (size_t i = 0; i < reply->elements; ++i) {
    results.emplace_back();
    db_key_list_message_result_t &modify_result = results.back();

    const redisReply *value = reply->element[i];
    if (value->type == REDIS_REPLY_NIL) {
      // 没有数据, 跳过
      continue;
    }

    auto ptr = msg_factory(ctx);
    if (REDIS_REPLY_STRING != value->type || nullptr == value->str) {
      FWLOGERROR(
          "unpack failed, type in pb is a message, but the redis reply type is not string(reply "
          "type={}).",
          value->type);
      return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
    }

    if (value->len <= 1) {
      modify_result.message = ptr;
      continue;
    }
    if (value->str[0] != '&') {
      FWLOGERROR(
          "unpack failed, type in pb is a message, but the redis reply type is not start with '&'(reply "
          "type={}).",
          value->type);
      return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
    }
    if (false == (*ptr)->ParseFromArray(value->str + 1, static_cast<int>(value->len) - 1)) {
      FWLOGERROR("message unpack error failed");
      return PROJECT_NAMESPACE_ID::err::EN_SYS_UNPACK;
    }
    modify_result.message = ptr;
  }
  return PROJECT_NAMESPACE_ID::err::EN_SUCCESS;
}

}  // namespace db
}  // namespace rpc
