// Copyright 2021 atframework
// Created by owent on 2016/9/29.
//

#include <uv.h>

#include <libatbus_protocol.h>

#include <opentelemetry/semconv/incubating/deployment_attributes.h>

#include <algorithm/bit.h>
#include <common/file_system.h>
#include <common/string_oprs.h>
#include <log/log_wrapper.h>
#include <time/time_utility.h>

#include <atframe/atapp.h>
#include <libatbus.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>

#include "atframe/atapp_conf.h"
#include "atgateway/protocol/v2/libatgw_protocol_sdk.h"
#include "session_manager.h"  // NOLINT: build/include_subdir

namespace {
class gateway_module : public ::atfw::atapp::module_impl {
 public:
  gateway_module() {}
  virtual ~gateway_module() {}

 public:
  int init() override {
    gw_mgr_.get_conf().version = 1;

    int res = 0;
    if (0 == ATFW_UTIL_STRFUNC_STRCASE_CMP("inner", gw_mgr_.get_conf().origin_conf.listen().type().c_str()) ||
        0 == ATFW_UTIL_STRFUNC_STRCASE_CMP("atgateway v2", gw_mgr_.get_conf().origin_conf.listen().type().c_str()) ||
        0 == ATFW_UTIL_STRFUNC_STRCASE_CMP("atgateway_v2", gw_mgr_.get_conf().origin_conf.listen().type().c_str())) {
      gw_mgr_.init(get_app(), [this]() { return this->gateway_module::create_proto_inner(); });

      gw_mgr_.set_on_create_session([](::atframework::gateway::session *sess, uv_stream_t *handle) -> int {
        return gateway_module::proto_inner_callback_on_create_session(sess, handle);
      });

      // init callbacks
      proto_callbacks_.write_fn = [this](::atframework::gateway::libatgw_protocol_api *proto,
                                         gsl::span<unsigned char> data, bool *is_done) -> int {
        return this->proto_inner_callback_on_write(proto, data, is_done);
      };

      proto_callbacks_.message_fn = [this](::atframework::gateway::libatgw_protocol_api *proto,
                                           gsl::span<const unsigned char> buffer) -> int {
        return this->proto_inner_callback_on_message(proto, buffer);
      };
      proto_callbacks_.new_session_fn = [this](::atframework::gateway::libatgw_protocol_api *proto,
                                               uint64_t &sess_id) -> int {
        return this->proto_inner_callback_on_new_session(proto, sess_id);
      };
      proto_callbacks_.reconnect_fn = [this](::atframework::gateway::libatgw_protocol_api *proto,
                                             uint64_t sess_id) -> int {
        return this->proto_inner_callback_on_reconnect(proto, sess_id);
      };
      proto_callbacks_.close_fn = [](::atframework::gateway::libatgw_protocol_api *proto, int32_t reason,
                                     int32_t sub_reason, atfw::util::nostd::string_view message) -> int {
        return gateway_module::proto_inner_callback_on_close(proto, reason, sub_reason, message);
      };
      proto_callbacks_.on_handshake_done_fn = [this](::atframework::gateway::libatgw_protocol_api *proto,
                                                     int status) -> int {
        return this->proto_inner_callback_on_handshake_done(proto, status);
      };

      proto_callbacks_.on_handshake_update_fn = [](::atframework::gateway::libatgw_protocol_api *proto,
                                                   int status) -> int {
        return gateway_module::proto_inner_callback_on_update_done(proto, status);
      };

      proto_callbacks_.on_error_fn = [](::atframework::gateway::libatgw_protocol_api *proto, const char *filename,
                                        uint32_t line, int errcode, const char *errmsg) -> int {
        return gateway_module::proto_inner_callback_on_error(proto, filename, line, errcode, errmsg);
      };

    } else {
      FWLOGERROR("listen type {} not supported.", gw_mgr_.get_conf().origin_conf.listen().type());
      return -1;
    }

    // init limits
    res = gw_mgr_.listen_all();
    if (res <= 0) {
      FWLOGERROR("nothing listened for client, please see log for more details.");
      return -1;
    }

    return 0;
  }

  int reload() override {
    gw_mgr_.reload();

    get_app()->parse_configures_into(gw_mgr_.get_conf().origin_conf, "atgateway");

    // crypto
    ::atframework::gateway::session_manager::crypto_conf_t &crypto_conf = gw_mgr_.get_conf().crypto;

    // Access tokens
    crypto_conf.access_tokens.clear();
    for (const auto &token : gw_mgr_.get_conf().origin_conf.client().crypto().access_tokens()) {
      crypto_conf.access_tokens.emplace_back(reinterpret_cast<const unsigned char *>(token.data()),
                                             reinterpret_cast<const unsigned char *>(token.data()) + token.size());
    }

    atfw::atapp::protobuf_to_chrono_set_duration(crypto_conf.key_refresh_interval,
                                                 gw_mgr_.get_conf().origin_conf.client().crypto().update_interval());
    crypto_conf.client_mode = false;

    // Map protobuf key exchange type to flatbuffers key_exchange_t
    switch (gw_mgr_.get_conf().origin_conf.client().crypto().key_exchange()) {
      case ::atframework::gateway::EN_ATGW_KEY_EXCHANGE_X25519:
        crypto_conf.key_exchange_algorithm =
            ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(key_exchange_t, kX25519);
        break;
      case ::atframework::gateway::EN_ATGW_KEY_EXCHANGE_SECP256R1:
        crypto_conf.key_exchange_algorithm =
            ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(key_exchange_t, kSecp256r1);
        break;
      case ::atframework::gateway::EN_ATGW_KEY_EXCHANGE_SECP384R1:
        crypto_conf.key_exchange_algorithm =
            ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(key_exchange_t, kSecp384r1);
        break;
      case ::atframework::gateway::EN_ATGW_KEY_EXCHANGE_SECP521R1:
        crypto_conf.key_exchange_algorithm =
            ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(key_exchange_t, kSecp521r1);
        break;
      case ::atframework::gateway::EN_ATGW_KEY_EXCHANGE_ML_KEM_512:
        crypto_conf.key_exchange_algorithm =
            ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(key_exchange_t, kMlKem512);
        break;
      case ::atframework::gateway::EN_ATGW_KEY_EXCHANGE_ML_KEM_768:
        crypto_conf.key_exchange_algorithm =
            ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(key_exchange_t, kMlKem768);
        break;
      case ::atframework::gateway::EN_ATGW_KEY_EXCHANGE_ML_KEM_1024:
        crypto_conf.key_exchange_algorithm =
            ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(key_exchange_t, kMlKem1024);
        break;
      case ::atframework::gateway::EN_ATGW_KEY_EXCHANGE_X25519_ML_KEM_768:
        crypto_conf.key_exchange_algorithm =
            ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(key_exchange_t, kX25519MlKem768);
        break;
      case ::atframework::gateway::EN_ATGW_KEY_EXCHANGE_SECP256R1_ML_KEM_768:
        crypto_conf.key_exchange_algorithm =
            ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(key_exchange_t, kSecp256r1MlKem768);
        break;
      case ::atframework::gateway::EN_ATGW_KEY_EXCHANGE_SECP384R1_ML_KEM_1024:
        crypto_conf.key_exchange_algorithm =
            ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(key_exchange_t, kSecp384r1MlKem1024);
        break;
      default:
        crypto_conf.key_exchange_algorithm =
            ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(key_exchange_t, kNone);
        break;
    }

    // Map protobuf crypto algorithms to flatbuffers crypto_algorithm_t
    crypto_conf.supported_algorithms.clear();
    for (auto alg : gw_mgr_.get_conf().origin_conf.client().crypto().algorithms()) {
      switch (alg) {
        case ::atframework::gateway::EN_ATGW_CRYPTO_XXTEA:
          crypto_conf.supported_algorithms.push_back(
              ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(crypto_algorithm_t, kXxtea));
          break;
        case ::atframework::gateway::EN_ATGW_CRYPTO_AES_128_CBC:
          crypto_conf.supported_algorithms.push_back(
              ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(crypto_algorithm_t, kAes128Cbc));
          break;
        case ::atframework::gateway::EN_ATGW_CRYPTO_AES_192_CBC:
          crypto_conf.supported_algorithms.push_back(
              ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(crypto_algorithm_t, kAes192Cbc));
          break;
        case ::atframework::gateway::EN_ATGW_CRYPTO_AES_256_CBC:
          crypto_conf.supported_algorithms.push_back(
              ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(crypto_algorithm_t, kAes256Cbc));
          break;
        case ::atframework::gateway::EN_ATGW_CRYPTO_AES_128_GCM:
          crypto_conf.supported_algorithms.push_back(
              ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(crypto_algorithm_t, kAes128Gcm));
          break;
        case ::atframework::gateway::EN_ATGW_CRYPTO_AES_192_GCM:
          crypto_conf.supported_algorithms.push_back(
              ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(crypto_algorithm_t, kAes192Gcm));
          break;
        case ::atframework::gateway::EN_ATGW_CRYPTO_AES_256_GCM:
          crypto_conf.supported_algorithms.push_back(
              ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(crypto_algorithm_t, kAes256Gcm));
          break;
        case ::atframework::gateway::EN_ATGW_CRYPTO_CHACHA20:
          crypto_conf.supported_algorithms.push_back(
              ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(crypto_algorithm_t, kChacha20));
          break;
        case ::atframework::gateway::EN_ATGW_CRYPTO_CHACHA20_POLY1305:
          crypto_conf.supported_algorithms.push_back(::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(
              crypto_algorithm_t, kChacha20Poly1305Ietf));
          break;
        case ::atframework::gateway::EN_ATGW_CRYPTO_XCHACHA20_POLY1305:
          crypto_conf.supported_algorithms.push_back(::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(
              crypto_algorithm_t, kXchacha20Poly1305Ietf));
          break;
        default:
          break;
      }
    }

    // Map protobuf compression algorithms
    crypto_conf.compression_algorithms.clear();
    for (auto comp_alg : gw_mgr_.get_conf().origin_conf.client().crypto().compression_algorithms()) {
      switch (comp_alg) {
        case ::atframework::gateway::EN_ATGW_COMPRESSION_ZSTD:
          crypto_conf.compression_algorithms.push_back(
              ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(compression_algorithm_t, kZstd));
          break;
        case ::atframework::gateway::EN_ATGW_COMPRESSION_LZ4:
          crypto_conf.compression_algorithms.push_back(
              ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(compression_algorithm_t, kLz4));
          break;
        case ::atframework::gateway::EN_ATGW_COMPRESSION_SNAPPY:
          crypto_conf.compression_algorithms.push_back(
              ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(compression_algorithm_t, kSnappy));
          break;
        case ::atframework::gateway::EN_ATGW_COMPRESSION_ZLIB:
          crypto_conf.compression_algorithms.push_back(
              ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(compression_algorithm_t, kZlib));
          break;
        default:
          break;
      }
    }

    // Map protobuf compression level (values mirror compression_level_t in the fbs schema)
    switch (gw_mgr_.get_conf().origin_conf.client().crypto().compression_level()) {
      case ::atframework::gateway::EN_ATGW_COMPRESSION_LEVEL_STORAGE:
        crypto_conf.compression_level =
            ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(compression_level_t, kStorage);
        break;
      case ::atframework::gateway::EN_ATGW_COMPRESSION_LEVEL_FAST:
        crypto_conf.compression_level =
            ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(compression_level_t, kFast);
        break;
      case ::atframework::gateway::EN_ATGW_COMPRESSION_LEVEL_LOW_CPU:
        crypto_conf.compression_level =
            ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(compression_level_t, kLowCpu);
        break;
      case ::atframework::gateway::EN_ATGW_COMPRESSION_LEVEL_BALANCED:
        crypto_conf.compression_level =
            ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(compression_level_t, kBalanced);
        break;
      case ::atframework::gateway::EN_ATGW_COMPRESSION_LEVEL_HIGH_RATIO:
        crypto_conf.compression_level =
            ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(compression_level_t, kHighRatio);
        break;
      case ::atframework::gateway::EN_ATGW_COMPRESSION_LEVEL_MAX_RATIO:
        crypto_conf.compression_level =
            ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(compression_level_t, kMaxRatio);
        break;
      default:
        crypto_conf.compression_level =
            ::atframework::gateway::v2::ATFRAMEWORK_GATEWAY_MACRO_ENUM_VALUE(compression_level_t, kDefault);
        break;
    }

    // Max post message size
    if (gw_mgr_.get_conf().origin_conf.client().crypto().max_post_message_size() > 0) {
      crypto_conf.max_post_message_size = gw_mgr_.get_conf().origin_conf.client().crypto().max_post_message_size();
    } else {
      crypto_conf.max_post_message_size = 2 * 1024 * 1024;  // Default 2MB
    }

    // Log the effective crypto configuration for operations/verification
    FWLOGINFO(
        "atgateway crypto configured: key_exchange_type={}, algorithms_count={}, compression_count={}, "
        "compression_level={}",
        static_cast<int>(gw_mgr_.get_conf().origin_conf.client().crypto().key_exchange()),
        gw_mgr_.get_conf().origin_conf.client().crypto().algorithms().size(),
        gw_mgr_.get_conf().origin_conf.client().crypto().compression_algorithms().size(),
        static_cast<int>(gw_mgr_.get_conf().origin_conf.client().crypto().compression_level()));

    // protocol reload
    if (0 == ATFW_UTIL_STRFUNC_STRCASE_CMP("inner", gw_mgr_.get_conf().origin_conf.listen().type().c_str()) ||
        0 == ATFW_UTIL_STRFUNC_STRCASE_CMP("atgateway v2", gw_mgr_.get_conf().origin_conf.listen().type().c_str()) ||
        0 == ATFW_UTIL_STRFUNC_STRCASE_CMP("atgateway_v2", gw_mgr_.get_conf().origin_conf.listen().type().c_str())) {
      auto global_conf = ::atframework::gateway::libatgw_protocol_sdk::create_shared_context(crypto_conf);
      if (!global_conf) {
        FWLOGERROR("reload atgateway v2 protocol global configure failed");
        return -1;
      }
      shared_conf_ = global_conf;
    }

    return 0;
  }

  int stop() override {
    gw_mgr_.reset();
    return 0;
  }

  int timeout() override { return 0; }

  const char *name() const override { return "gateway_module"; }

  int tick() override { return gw_mgr_.tick(); }

  void cleanup() override { gw_mgr_.cleanup(); }

  inline ::atframework::gateway::session_manager &get_session_manager() { return gw_mgr_; }
  inline const ::atframework::gateway::session_manager &get_session_manager() const { return gw_mgr_; }

 private:
  std::unique_ptr<::atframework::gateway::libatgw_protocol_api> create_proto_inner() {
    ::atframework::gateway::libatgw_protocol_sdk *ret =
        new (std::nothrow)::atframework::gateway::libatgw_protocol_sdk(shared_conf_);
    if (nullptr != ret) {
      ret->set_callbacks(&proto_callbacks_);
      ret->set_write_header_offset(sizeof(uv_write_t));
      ret->set_logger(gw_mgr_.get_session_logger());
    }

    return std::unique_ptr<::atframework::gateway::libatgw_protocol_api>(ret);
  }

  static void proto_inner_callback_on_read_alloc(uv_handle_t *handle, size_t suggested_size, uv_buf_t *buf) {
    // alloc read buffer from session proto
    ::atframework::gateway::session *sess = reinterpret_cast<::atframework::gateway::session *>(handle->data);
    assert(sess);

    if (nullptr == sess) {
      if (nullptr != buf) {
        buf->base = nullptr;
        buf->len = 0;
      }
      return;
    }

#if _MSC_VER
    size_t len = 0;
    sess->on_alloc_read(suggested_size, buf->base, len);
    buf->len = static_cast<ULONG>(len);
#else
    size_t len = 0;
    sess->on_alloc_read(suggested_size, buf->base, len);
    buf->len = len;
#endif
  }

  static void proto_inner_callback_on_read_data(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf) {
    if (nullptr == stream) {
      return;
    }

    ::atframework::gateway::session *sess = reinterpret_cast<::atframework::gateway::session *>(stream->data);
    assert(sess);
    if (nullptr == sess) {
      FWLOGWARNING("{} receive a message but session is nullptr", reinterpret_cast<void *>(stream));
      return;
    }

    // 如果正处于关闭阶段，忽略所有数据
    if (sess->check_flag(::atframework::gateway::session::flag_t::kClosing)) {
      FWLOGDEBUG("{} receive a message with {} bytes while closing, ignored", *sess, nread);
      return;
    }

    if (nullptr == sess->get_manager()) {
      FWLOGWARNING("{} receive a message with {} bytes while not in a manager. Maybe removed.", *sess, nread);
      return;
    }
    ::atframework::gateway::session_manager *mgr = sess->get_manager();

    // if no more data or EAGAIN or break by signal, just ignore
    if (0 == nread || UV_EAGAIN == nread || UV_EAI_AGAIN == nread || UV_EINTR == nread) {
      FWLOGDEBUG("{} receive a busy error, code: {}({})", *sess, nread, uv_strerror(static_cast<int>(nread)));
      return;
    }

    // if network error or reset by peer, move session into reconnect queue
    if (nread < 0) {
      // notify to close fd
      FWLOGDEBUG("{} will close fd due to receive a error, code: {}({})", *sess, nread,
                 uv_strerror(static_cast<int>(nread)));
      mgr->close(sess->get_id(), static_cast<int>(::atframework::gateway::close_reason_t::kReset),
                 static_cast<int32_t>(nread), "network reset", true);
      return;
    }

    if (nullptr != buf) {
      // in case of deallocator session in read callback.
      ::atframework::gateway::session::ptr_t sess_holder = sess->shared_from_this();
      sess_holder->on_read(static_cast<int>(nread),
                           gsl::span<const unsigned char>{reinterpret_cast<const unsigned char *>(buf->base),
                                                          static_cast<size_t>(nread)});
    }
  }

  static int proto_inner_callback_on_create_session(::atframework::gateway::session *sess, uv_stream_t *handle) {
    if (nullptr == sess) {
      FWLOGERROR("{}", "create session with atgateway v2 proto without session object");
      return 0;
    }

    if (nullptr == handle) {
      FWLOGERROR("{}", "create session with atgateway v2 proto without handle");
      return 0;
    }

    // start read
    handle->data = sess;
    uv_read_start(handle, proto_inner_callback_on_read_alloc, proto_inner_callback_on_read_data);

    return 0;
  }

  static void proto_inner_callback_on_written_fn(uv_write_t *req, int status) {
    ::atframework::gateway::session *sess = reinterpret_cast<::atframework::gateway::session *>(req->data);
    assert(sess);

    if (nullptr != sess) {
      sess->set_flag(::atframework::gateway::session::flag_t::kWritingFd, false);
      sess->on_write_done(status);
    }
  }

  // NOLINTNEXTLINE(readability-convert-member-functions-to-static)
  int proto_inner_callback_on_write(::atframework::gateway::libatgw_protocol_api *proto, gsl::span<unsigned char> data,
                                    bool *is_done) {
    if (nullptr == proto || data.empty()) {
      if (nullptr != is_done) {
        *is_done = true;
      }
      return static_cast<int>(::atframework::gateway::error_code_t::kParam);
    }

    ::atframework::gateway::session *sess =
        reinterpret_cast<::atframework::gateway::session *>(proto->get_private_data());
    if (nullptr == sess) {
      if (nullptr != is_done) {
        *is_done = true;
      }
      return -1;
    }

    assert(data.size() >= proto->get_write_header_offset());
    int ret = 0;
    do {
      // uv_write_t
      void *real_buffer =
          ::atbus::detail::fn::buffer_next(reinterpret_cast<void *>(data.data()), proto->get_write_header_offset());
      size_t sz = data.size() - proto->get_write_header_offset();
      uv_write_t *req = reinterpret_cast<uv_write_t *>(data.data());
      req->data = proto->get_private_data();
      assert(sizeof(uv_write_t) <= proto->get_write_header_offset());

      uv_buf_t bufs[1] = {uv_buf_init(reinterpret_cast<char *>(real_buffer), static_cast<unsigned int>(sz))};
      sess->set_flag(::atframework::gateway::session::flag_t::kWritingFd, true);

      ret = uv_write(req, sess->get_uv_stream(), bufs, 1, proto_inner_callback_on_written_fn);
      if (0 != ret) {
        sess->set_flag(::atframework::gateway::session::flag_t::kWritingFd, false);
      } else {
        FWLOGDEBUG("{}(proto {}) send data to fd succeed", *sess, reinterpret_cast<const void *>(proto));
      }
    } while (false);

    if (nullptr != is_done) {
      // if not writting, notify write finished
      *is_done = !sess->check_flag(::atframework::gateway::session::flag_t::kWritingFd);
    }
    return ret;
  }

  int proto_inner_callback_on_message(::atframework::gateway::libatgw_protocol_api *proto,
                                      gsl::span<const unsigned char> buffer) {
    ::atframework::gateway::session *sess =
        reinterpret_cast<::atframework::gateway::session *>(proto->get_private_data());
    if (nullptr == sess) {
      FWLOGERROR("recv message from proto object {} length, but has no session", reinterpret_cast<const void *>(proto));
      return -1;
    }

    const auto &config = gw_mgr_.get_conf().origin_conf;
    if (config.echo_server()) {
      static constexpr unsigned char kAcknowledgment[] = {'g', 'o', 't'};
      auto response = config.echo_server_ack_only()
                          ? gsl::span<const unsigned char>{kAcknowledgment, sizeof(kAcknowledgment)}
                          : buffer;
      int ret = sess->send_to_client(response);
      if (ret < 0) {
        FWLOGERROR("{} send {} bytes data to client failed, error_code: {}(echo server)", *sess, response.size(), ret);
      } else {
        FWLOGDEBUG("{} send {} bytes data to client(echo server)", *sess, response.size());
      }
      return ret;
    }

    ::atframework::gateway::session::ptr_t sess_holder = sess->shared_from_this();

    ::atframework::gateway::server_message post_message;
    post_message.mutable_head()->set_session_id(sess_holder->get_id());

    ::atframework::gateway::server_message_body_post *post = post_message.mutable_body()->mutable_post();
    if (nullptr != post) {
      post->add_session_ids(sess_holder->get_id());
      post->set_content(reinterpret_cast<const void *>(buffer.data()), buffer.size());
    }

    // send to router
    if (0 != sess_holder->get_router_id()) {
      FWLOGDEBUG("{} send {} bytes data to server {}({})", *sess_holder, buffer.size(), sess_holder->get_router_id(),
                 sess_holder->get_router_name());

      return gw_mgr_.post_data(sess_holder->get_router_id(), post_message);
    }

    if (!sess_holder->get_router_name().empty()) {
      FWLOGDEBUG("{} send {} bytes data to server {}({})", *sess_holder, buffer.size(), sess_holder->get_router_id(),
                 sess_holder->get_router_name());

      return gw_mgr_.post_data(sess_holder->get_router_name(), post_message);
    }

    FWLOGERROR("{} send {} bytes data failed, no available router", *sess_holder, buffer.size());
    gw_mgr_.close(sess_holder->get_id(), static_cast<int32_t>(::atframework::gateway::error_code_t::kInvalidRouter), 0,
                  "no available router", false);
    return -1;
  }

  int proto_inner_callback_on_new_session(::atframework::gateway::libatgw_protocol_api *proto, uint64_t &sess_id) {
    ::atframework::gateway::session *sess =
        reinterpret_cast<::atframework::gateway::session *>(proto->get_private_data());
    if (nullptr == sess) {
      FWLOGERROR("recv new session message from proto object {} length, but has no session",
                 reinterpret_cast<const void *>(proto));
      return -1;
    }
    ::atframework::gateway::session::ptr_t sess_holder = sess->shared_from_this();

    int ret = sess_holder->init_new_session();
    sess_id = sess_holder->get_id();
    if (0 != ret) {
      FWLOGERROR("create new session failed, ret: {}", ret);
    }
    gw_mgr_.assign_default_router(*sess_holder);

    return ret;
  }

  int proto_inner_callback_on_reconnect(::atframework::gateway::libatgw_protocol_api *proto, uint64_t sess_id) {
    if (nullptr == proto) {
      FWLOGERROR("{}", "parameter error");
      return -1;
    }

    ::atframework::gateway::session *sess =
        reinterpret_cast<::atframework::gateway::session *>(proto->get_private_data());
    if (nullptr == sess) {
      FWLOGERROR("close session from proto object {} length, but has no session",
                 reinterpret_cast<const void *>(proto));
      return -1;
    }
    ::atframework::gateway::session::ptr_t sess_holder = sess->shared_from_this();

    // check proto reconnect access
    if (sess_holder->check_flag(::atframework::gateway::session::flag_t::kInited)) {
      FWLOGERROR("try to reconnect session {}({}) from {}, but already inited", sess_holder->get_id(),
                 reinterpret_cast<const void *>(sess), sess_id);
      return -1;
    }

    int res = gw_mgr_.reconnect(*sess_holder, sess_id);
    if (0 != res) {
      if (static_cast<int>(::atframework::gateway::error_code_t::kSessionNotFound) != res &&
          static_cast<int>(::atframework::gateway::error_code_t::kRefuseReconnect) != res) {
        FWLOGERROR("reconnect session {}({}) from {} failed, result code: {}", sess_holder->get_id(),
                   reinterpret_cast<const void *>(sess), sess_id, res);
      } else {
        FWLOGINFO("reconnect session {}({}) from {} failed, result code: {}", sess_holder->get_id(),
                  reinterpret_cast<const void *>(sess), sess_id, res);
      }
    } else {
      FWLOGINFO("reconnect session {}({}) success", sess_holder->get_id(), reinterpret_cast<const void *>(sess));
    }
    return res;
  }

  static int proto_inner_callback_on_close(::atframework::gateway::libatgw_protocol_api *proto, int32_t reason,
                                           int32_t sub_reason, atfw::util::nostd::string_view message) {
    if (nullptr == proto) {
      FWLOGERROR("{}", "parameter error");
      return -1;
    }

    ::atframework::gateway::session *sess =
        reinterpret_cast<::atframework::gateway::session *>(proto->get_private_data());
    if (nullptr == sess) {
      FWLOGERROR("close session from proto object {} length, but has no session",
                 reinterpret_cast<const void *>(proto));
      return -1;
    }
    ::atframework::gateway::session::ptr_t sess_holder = sess->shared_from_this();

    if (!sess_holder->check_flag(::atframework::gateway::session::flag_t::kClosing)) {
      // if network EOF or network error, do not close session, but wait for reconnect
      bool enable_reconnect = reason <= static_cast<int>(::atframework::gateway::close_reason_t::kReconnectBound);
      if (enable_reconnect) {
        FWLOGINFO("{} closed, reason: {},{},{}", *sess_holder, reason, sub_reason, message);
      } else {
        FWLOGINFO("{} closed disable reconnect, reason: {},{},{}", *sess_holder, reason, sub_reason, message);
      }
      if (nullptr != sess_holder->get_manager()) {
        if (sess_holder->get_manager()->close(sess_holder->get_id(), reason, sub_reason, message, enable_reconnect) <
            0) {
          sess_holder->close(reason, sub_reason, message);
        }
      } else {
        sess_holder->close(reason, sub_reason, message);
      }
    } else {
      if (sess_holder->check_flag(::atframework::gateway::session::flag_t::kReconnected)) {
        FWLOGINFO("{} reconnected and release old connection, reason: {},{},{}", *sess_holder, reason, sub_reason,
                  message);
      } else {
        FWLOGINFO("{} closed, reason: {},{},{}", *sess_holder, reason, sub_reason, message);
      }
    }

    // TODO(any): if it's closed manually, remove it from manager
    return 0;
  }

  int proto_inner_callback_on_handshake_done(::atframework::gateway::libatgw_protocol_api *proto, int status) {
    if (0 == status) {
      ::atframework::gateway::session *sess =
          reinterpret_cast<::atframework::gateway::session *>(proto->get_private_data());
      if (nullptr == sess) {
        FWLOGERROR("handshake done from proto object {} length, but has no session",
                   reinterpret_cast<const void *>(proto));
        return -1;
      }
      ::atframework::gateway::session::ptr_t sess_holder = sess->shared_from_this();

      FWLOGINFO("{} handshake done\n{}", *sess_holder, proto->get_info());

      int res = gw_mgr_.active_session(sess_holder);
      if (0 != res) {
        FWLOGERROR("{} send new session to router server failed, result code: {}", *sess_holder, res);
        return -1;
      }
    } else {
      ::atframework::gateway::session *sess =
          reinterpret_cast<::atframework::gateway::session *>(proto->get_private_data());
      if (nullptr == sess) {
        FWLOGERROR("session NONE handshake failed,result code: {}\n{}", status, proto->get_info());
      } else {
        FWLOGERROR("{} handshake failed,result code: {},\n{}", *sess, status, proto->get_info());
      }
    }
    return 0;
  }

  static int proto_inner_callback_on_update_done(::atframework::gateway::libatgw_protocol_api *proto, int status) {
    ::atframework::gateway::session *sess =
        reinterpret_cast<::atframework::gateway::session *>(proto->get_private_data());
    if (0 == status) {
      if (nullptr == sess) {
        FWLOGINFO("session NONE handshake update success\n{}", proto->get_info());
      } else {
        FWLOGINFO("{} handshake update success\n{}", *sess, proto->get_info());
      }
    } else {
      if (nullptr == sess) {
        FWLOGERROR("session NONE handshake update failed,result code: {}\n{}", status, proto->get_info());
      } else {
        FWLOGERROR("{} handshake update failed,result code: {},\n{}", *sess, status, proto->get_info());
      }
    }
    return 0;
  }

  static int proto_inner_callback_on_error(::atframework::gateway::libatgw_protocol_api *proto, const char *filename,
                                           uint32_t line, int errcode, const char *errmsg) {
    if (atfw::util::log::log_wrapper::check_level(WDTLOGGETCAT(atfw::util::log::log_wrapper::categorize_t::DEFAULT),
                                                  atfw::util::log::log_level::kError)) {
      WDTLOGGETCAT(atfw::util::log::log_wrapper::categorize_t::DEFAULT)
          ->format_log(atfw::util::log::log_wrapper::caller_info_t(atfw::util::log::log_level::kError, "Error",
                                                                   filename, line, "anonymous"),
                       "session {}(proto {}) error code: {}, message: {}", proto ? proto->get_session_id() : 0,
                       reinterpret_cast<const void *>(proto), errcode, errmsg);
    }
    return 0;
  }

 public:
  int cmd_on_kickoff(util::cli::callback_param params) {
    if (params.get_params_number() < 1) {
      FWLOGERROR("{}", "kickoff command require session id");
      return 0;
    }

    ::atframework::gateway::session::id_t sess_id = 0;
    atfw::util::string::str2int(sess_id, params[0]->to_string());

    int32_t reason = static_cast<int32_t>(::atframework::gateway::close_reason_t::kKickoff);
    if (params.get_params_number() > 1) {
      atfw::util::string::str2int(reason, params[1]->to_string());
    }

    int32_t sub_reason = 0;
    if (params.get_params_number() > 2) {
      atfw::util::string::str2int(sub_reason, params[2]->to_string());
    }

    atfw::util::nostd::string_view message;
    if (params.get_params_number() > 3) {
      message = params[3]->to_cpp_string();
    }

    // do not allow reconnect
    int res = gw_mgr_.close(sess_id, reason, sub_reason, message, false);
    if (0 != res) {
      FWLOGERROR("command kickoff session {} failed, result code: {}", sess_id, res);
    } else {
      FWLOGINFO("command kickoff session {} success", sess_id);
    }

    return 0;
  }

  int cmd_on_disconnect(util::cli::callback_param params) {
    if (params.get_params_number() < 1) {
      FWLOGERROR("{}", "disconnect command require session id");
      return 0;
    }

    ::atframework::gateway::session::id_t sess_id = 0;
    atfw::util::string::str2int(sess_id, params[0]->to_string());

    int32_t reason = static_cast<int32_t>(::atframework::gateway::close_reason_t::kReset);
    if (params.get_params_number() > 1) {
      atfw::util::string::str2int(reason, params[1]->to_string());
    }

    int32_t sub_reason = 0;
    if (params.get_params_number() > 2) {
      atfw::util::string::str2int(sub_reason, params[2]->to_string());
    }

    atfw::util::nostd::string_view message;
    if (params.get_params_number() > 3) {
      message = params[3]->to_cpp_string();
    }

    // do not allow reconnect
    int res = gw_mgr_.close(sess_id, reason, sub_reason, message, true);
    if (0 != res) {
      FWLOGERROR("command disconnect session {} failed, result code: {}", sess_id, res);
    } else {
      FWLOGINFO("command disconnect session {} success", sess_id);
    }

    return 0;
  }

 private:
  ::atframework::gateway::session_manager gw_mgr_;
  ::atframework::gateway::libatgw_protocol_api::proto_callbacks_t proto_callbacks_;
  std::shared_ptr<::atframework::gateway::v2::crypto_shared_context_t> shared_conf_;
};

struct app_handle_on_recv {
  std::reference_wrapper<gateway_module> mod_;
  explicit app_handle_on_recv(gateway_module &mod) : mod_(mod) {}

  int operator()(::atfw::atapp::app &, const atfw::atapp::app::message_sender_t &source,
                 const atfw::atapp::app::message_t &message) {
    if (message.data.empty()) {
      return 0;
    }

    ::google::protobuf::ArenaOptions arena_options;
    arena_options.initial_block_size = atfw::util::bit::bit_ceil(message.data.size() + 256);
    ::google::protobuf::Arena arena(arena_options);
#if defined(PROTOBUF_VERSION) && PROTOBUF_VERSION >= 5027000
    ::atframework::gateway::server_message *server_message =
        ::ATBUS_MACRO_PROTOBUF_NAMESPACE_ID::Arena::Create<::atframework::gateway::server_message>(&arena);
#else
    ::atframework::gateway::server_message *server_message =
        ::ATBUS_MACRO_PROTOBUF_NAMESPACE_ID::Arena::CreateMessage<::atframework::gateway::server_message>(&arena);
#endif
    assert(server_message);

    if (false == server_message->ParseFromArray(message.data.data(), static_cast<int>(message.data.size()))) {
      FWLOGDEBUG("from server {}: session {} parse {} bytes data failed: {}", source.id,
                 server_message->head().session_id(), message.data.size(), server_message->InitializationErrorString());
      return 0;
    }

    switch (server_message->body().cmd_case()) {
      case ::atframework::gateway::server_message_body::kPost: {
        // post to single client
        if (0 != server_message->head().session_id() && 0 == server_message->body().post().session_ids_size()) {
          FWLOGDEBUG("from server {}: session {} send {} bytes data to client", source.id,
                     server_message->head().session_id(), server_message->body().post().content().size());

          int res = mod_.get().get_session_manager().push_data(
              server_message->head().session_id(),
              gsl::span<const unsigned char>{
                  reinterpret_cast<const unsigned char *>(server_message->body().post().content().data()),
                  server_message->body().post().content().size()});
          if (0 != res) {
            if (res == static_cast<int>(::atframework::gateway::error_code_t::kSessionNotFound)) {
              FWLOGINFO("from server {}: session {} not found", source.id, server_message->head().session_id());
            } else {
              FWLOGERROR("from server {}: session {} push data failed, result code: {}", source.id,
                         server_message->head().session_id(), res);
            }

            // session not found, maybe gateway has restarted or server cache expired without remove
            // notify to remove the expired session
            if (static_cast<int>(::atframework::gateway::error_code_t::kSessionNotFound) == res) {
              ::atframework::gateway::server_message response_message;
              response_message.mutable_head()->set_session_id(server_message->head().session_id());
              response_message.mutable_body()->mutable_remove_session();
              res = mod_.get().get_session_manager().post_data(source.id, response_message);
              if (0 != res) {
                FWLOGERROR("send remove notify to server {} failed, result code: {}", source.id, res);
              }
            }
          }
        } else if (0 == server_message->body().post().session_ids_size()) {  // broadcast to all actived session
          int res = mod_.get().get_session_manager().broadcast_data(gsl::span<const unsigned char>{
              reinterpret_cast<const unsigned char *>(server_message->body().post().content().data()),
              server_message->body().post().content().size()});
          if (0 != res) {
            if (res == static_cast<int>(::atframework::gateway::error_code_t::kSessionNotFound)) {
              FWLOGINFO("from server {}: no active session found for broadcast", source.id);
            } else {
              FWLOGERROR("from server {}: broadcast data failed, result code: {}", source.id, res);
            }
          }
        } else {  // multicast to more than one client
          for (int i = 0; i < server_message->body().post().session_ids_size(); ++i) {
            int res = mod_.get().get_session_manager().push_data(
                server_message->body().post().session_ids(i),
                gsl::span<const unsigned char>{
                    reinterpret_cast<const unsigned char *>(server_message->body().post().content().data()),
                    server_message->body().post().content().size()});
            if (0 != res) {
              if (res == static_cast<int>(::atframework::gateway::error_code_t::kSessionNotFound)) {
                FWLOGINFO("from server {}: session {} not found", source.id,
                          server_message->body().post().session_ids(i));
              } else {
                FWLOGERROR("from server {}: session {} push data failed, result code: {}", source.id,
                           server_message->body().post().session_ids(i), res);
              }
            }
          }
        }
        break;
      }
      case ::atframework::gateway::server_message_body::kKickoffSession: {
        atfw::util::nostd::string_view kickoff_message{server_message->body().kickoff_session().message().data(),
                                                       server_message->body().kickoff_session().message().size()};
        int32_t reason = server_message->head().error_code();
        if (reason == 0) {
          reason = static_cast<int32_t>(::atframework::gateway::close_reason_t::kKickoff);
        }
        FWLOGWARNING("from server {}: session {} kickoff by server, reason: {}, {}, {}", source.id,
                     server_message->head().session_id(), reason, server_message->body().kickoff_session().reason(),
                     kickoff_message);
        bool allow_reconnect =
            reason > 0 && reason < static_cast<int32_t>(::atframework::gateway::close_reason_t::kReconnectBound);
        mod_.get().get_session_manager().close(server_message->head().session_id(), reason,
                                               server_message->body().kickoff_session().reason(), kickoff_message,
                                               allow_reconnect);
        break;
      }
      case ::atframework::gateway::server_message_body::kSetRouterReq: {
        int res = mod_.get().get_session_manager().set_session_router(
            server_message->head().session_id(), server_message->body().set_router_req().target_service_id(),
            server_message->body().set_router_req().target_service_name());
        FWLOGINFO("from server {}: session {} set router to {}({}) by server, result code: {}", source.id,
                  server_message->head().session_id(), server_message->body().set_router_req().target_service_id(),
                  server_message->body().set_router_req().target_service_name(), res);

        ::atframework::gateway::server_message response_message;
        response_message.mutable_head()->set_session_id(server_message->head().session_id());
        response_message.mutable_head()->set_error_code(res);
        *response_message.mutable_body()->mutable_set_router_rsp() = server_message->body().set_router_req();

        res = mod_.get().get_session_manager().post_data(source.id, response_message);
        if (0 != res) {
          FWLOGERROR("send set router response to server {} failed, result code: {}", source.id, res);
        }
        break;
      }
      default: {
        FWLOGERROR("from server {}: session {} recv invalid command {}", source.id, server_message->head().session_id(),
                   static_cast<int>(server_message->body().cmd_case()));
        break;
      }
    }
    return 0;
  }
};

class app_handle_on_forward_response {
 public:
  std::reference_wrapper<gateway_module> mod_;
  explicit app_handle_on_forward_response(gateway_module &mod) : mod_(mod) {}

  int operator()(atfw::atapp::app &app, const atfw::atapp::app::message_sender_t &source,
                 const atfw::atapp::app::message_t &m, int32_t error_code) {
    if (error_code >= 0) {
      return 0;
    }

    FWLOGERROR("send data from {:#x} to {:#x} failed, message sequence: {}, code: {}", app.get_id(), source.id,
               m.message_sequence, error_code);

    if (m.data.empty()) {
      return 0;
    }

    ::google::protobuf::ArenaOptions arena_options;
    arena_options.initial_block_size = atfw::util::bit::bit_ceil(m.data.size() + 256);
    ::google::protobuf::Arena arena(arena_options);
#if defined(PROTOBUF_VERSION) && PROTOBUF_VERSION >= 5027000
    ::atframework::gateway::server_message *server_msg =
        ::ATBUS_MACRO_PROTOBUF_NAMESPACE_ID::Arena::Create<::atframework::gateway::server_message>(&arena);
#else
    ::atframework::gateway::server_message *server_msg =
        ::ATBUS_MACRO_PROTOBUF_NAMESPACE_ID::Arena::CreateMessage<::atframework::gateway::server_message>(&arena);
#endif
    if (server_msg == nullptr) {
      return 0;
    }

    if (!server_msg->ParseFromArray(m.data.data(), static_cast<int>(m.data.size()))) {
      return 0;
    }

    ::atframework::gateway::session_manager &mgr = mod_.get().get_session_manager();
    uint64_t session_id = server_msg->head().session_id();
    if (0 == session_id) {
      return 0;
    }

    switch (server_msg->body().cmd_case()) {
      case ::atframework::gateway::server_message_body::kPost: {
        ::atframework::gateway::session::ptr_t sess = mgr.find_session(session_id);
        if (!sess || sess->get_router_id() != source.id) {
          break;
        }

        FWLOGWARNING("forward post data for session {} to server {:#x} failed (code: {}), closing session", session_id,
                     source.id, error_code);
        mgr.close(session_id, static_cast<int32_t>(::atframework::gateway::close_reason_t::kReset), error_code,
                  "forward post failed", false);
        break;
      }
      case ::atframework::gateway::server_message_body::kAddSession: {
        ::atframework::gateway::session::ptr_t sess = mgr.find_session(session_id);
        if (!sess || sess->get_router_id() != source.id) {
          break;
        }

        FWLOGWARNING("forward add_session for session {} to server {:#x} failed (code: {}), closing session",
                     session_id, source.id, error_code);
        mgr.close(session_id, static_cast<int32_t>(::atframework::gateway::close_reason_t::kServerBusy), error_code,
                  "register session failed", false);
        break;
      }
      case ::atframework::gateway::server_message_body::kRemoveSession: {
        FWLOGWARNING(
            "forward remove_session for session {} to server {:#x} failed (code: {}), backend may have stale "
            "session entry",
            session_id, source.id, error_code);
        break;
      }
      default: {
        break;
      }
    }

    return 0;
  }
};

}  // namespace

int main(int argc, char *argv[]) {
  atfw::atapp::app app;
  std::shared_ptr<gateway_module> gw_mod = std::make_shared<gateway_module>();
  if (!gw_mod) {
    fprintf(stderr, "create gateway module failed\n");
    return -1;
  }

  // project directory
  {
    std::string proj_dir;
    atfw::util::file_system::dirname(__FILE__, 0, proj_dir, 4);
    atfw::util::log::log_formatter::set_project_directory(proj_dir.c_str(), proj_dir.size());
  }

  // setup crypto algorithms
  atfw::util::crypto::cipher::init_global_algorithm();

  // setup module
  app.add_module(gw_mod);

  // setup command
  atfw::util::cli::cmd_option_ci::ptr_type cmgr = app.get_command_manager();
  cmgr->bind_cmd("-env",
                 [&app](util::cli::callback_param params) {
                   if (params.get_params_number() <= 0) {
                     return;
                   }

                   if (params[0]->to_cpp_string().empty()) {
                     return;
                   }

                   app.set_metadata_label(opentelemetry::semconv::deployment::kDeploymentEnvironmentName,
                                          params[0]->to_cpp_string());
                 })
      ->set_help_msg("-env [text]                                               set a env name.");
  cmgr->bind_cmd("show-configure",
                 [&app, gw_mod](util::cli::callback_param params) {
                   std::string app_configure =
                       std::string("atapp configure:\n") + app.get_origin_configure().Utf8DebugString();
                   ::atfw::atapp::app::add_custom_command_rsp(params, app_configure);
                   ::atfw::atapp::app::add_custom_command_rsp(
                       params, std::string("gateway configure:\n") +
                                   gw_mod->get_session_manager().get_conf().origin_conf.Utf8DebugString());
                 })
      ->set_help_msg("show-configure                                            show service configure");

  cmgr->bind_cmd("kickoff", &gateway_module::cmd_on_kickoff, gw_mod.get())
      ->set_help_msg(
          "kickoff <session id> [reason]          kickoff a session, session can not be reconnected anymore.");

  cmgr->bind_cmd("disconnect", &gateway_module::cmd_on_disconnect, gw_mod.get())
      ->set_help_msg("disconnect <session id> [reason]       disconnect a session, session can be reconnected later.");

  // setup message handle
  app.set_evt_on_forward_response(app_handle_on_forward_response(*gw_mod));
  app.set_evt_on_forward_request(app_handle_on_recv(*gw_mod));

  // run
  int ret = app.run(uv_default_loop(), argc, (const char **)argv, nullptr);

  // cleanup crypto algorithms
  atfw::util::crypto::cipher::cleanup_global_algorithm();

  return ret;
}
