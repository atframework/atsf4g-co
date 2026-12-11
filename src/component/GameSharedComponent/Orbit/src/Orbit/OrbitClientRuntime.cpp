// Copyright 2026 atframework

#include <Orbit/OrbitClientRuntime.h>
#include <Orbit/OrbitRPCDispatcher.h>

#include <log/log_wrapper.h>
#include <nostd/string_view.h>
#include <time/time_utility.h>
#include <uv.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <google/protobuf/text_format.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <future>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#if defined(__linux__) || defined(__unix__)
#  include <sys/wait.h>
#  include <unistd.h>
#endif
#include <string_view>

ORBIT_CLIENT_SDK_NAMESPACE_BEGIN

#define ORBIT_LOG(level, message) log(level, __FILE__, __LINE__, message)

namespace orbit_client_sdk {
namespace {

constexpr const char *kLogCategory = "OrbitClientRuntime";
constexpr const char *kAtappProgramName = "orbit-client-runtime";

constexpr const char *kOrbitArgsAppId = "-id";
constexpr const char *kOrbitArgsClientIdArgument = "--orbit-client-id";
constexpr const char *kOrbitArgsClientInstanceIdArgument = "--orbit-client-instance-id";
constexpr const char *kOrbitArgsAgentInstanceIdArgument = "--orbit-agent-instance-id";
constexpr const char *kOrbitArgsAgentAliveTimeoutArgument = "--orbit-agent-alive-timeout";
constexpr const char *kOrbitArgsAgentEndpointArgument = "--orbit-agent-endpoint";
constexpr const char *kOrbitArgsConfigEnvArgument = "--config_env";
constexpr const char *kOrbitArgsSeedMode = "--seed_mode";
constexpr const char *kOrbitEnable = "--enable_orbit";
// 未被 start_client 认领时，连续丢失多少个心跳响应就认为 Agent 已失联
constexpr int32_t kDefaultAgentAliveMissingHeartbeatCount = 3;

int64_t get_total_process_cpu_time_us(const uv_rusage_t &usage) {
  int64_t total_us = static_cast<int64_t>(usage.ru_stime.tv_sec) + static_cast<int64_t>(usage.ru_utime.tv_sec);
  total_us *= 1000000;
  total_us += static_cast<int64_t>(usage.ru_stime.tv_usec) + static_cast<int64_t>(usage.ru_utime.tv_usec);
  return total_us;
}

void fill_client_instance_id(::atframework::orbit::DClientInstanceId &client_instance_id, uint64_t value) {
  client_instance_id.set_instance_id(value);
}

void emit_log(const OrbitClientCallbacks &callbacks, OrbitClientLogLevel level, const char *file_name, int line_number,
              const std::string &message) {
  if (!callbacks.on_log) {
    return;
  }

  OrbitClientLogRecord record;
  record.file_name = file_name;
  record.line_number = line_number;
  record.level = level;
  record.category = kLogCategory;
  record.message = message;
  callbacks.on_log(record);
}

bool try_consume_argument_value(int argc, char *argv[], int &index, const char *option_name, std::string &output) {
  if (nullptr == argv || index < 0 || index >= argc || nullptr == argv[index]) {
    return false;
  }

  if (0 == std::strcmp(argv[index], option_name)) {
    output.clear();
    if (index + 1 < argc && nullptr != argv[index + 1]) {
      output.assign(argv[++index]);
    }
    return true;
  }
  return false;
}

bool try_consume_argument_mode(int argc, char *argv[], int &index, const char *option_name) {
  if (nullptr == argv || index < 0 || index >= argc || nullptr == argv[index]) {
    return false;
  }

  if (0 == std::strcmp(argv[index], option_name)) {
    return true;
  }
  return false;
}

bool try_parse_uint64_argument(const std::string &input, uint64_t &output) {
  if (input.empty()) {
    return false;
  }

  errno = 0;
  char *end_ptr = nullptr;
  output = std::strtoull(input.c_str(), &end_ptr, 0);
  if (0 != errno || nullptr == end_ptr || '\0' != *end_ptr) {
    return false;
  }
  return true;
}

int set_process_environment_variable(const std::string &key, const std::string &value) {
#if defined(_WIN32)
  return _putenv_s(key.c_str(), value.c_str());
#else
  return setenv(key.c_str(), value.c_str(), 1);
#endif
}

std::string_view trim_ascii_whitespace(std::string_view input) {
  while (!input.empty()) {
    char current = input.front();
    if (current != ' ' && current != '\t' && current != '\r' && current != '\n') {
      break;
    }

    input.remove_prefix(1);
  }

  while (!input.empty()) {
    char current = input.back();
    if (current != ' ' && current != '\t' && current != '\r' && current != '\n') {
      break;
    }

    input.remove_suffix(1);
  }

  return input;
}

int apply_config_env_overrides(const OrbitClientOptions &options) {
  if (options.config_env.empty()) {
    return 0;
  }

  for (const std::string &env_line : options.config_env) {
    std::string_view trimmed_line = trim_ascii_whitespace(env_line);
    size_t equal_pos = env_line.find('=');
    if (equal_pos == std::string_view::npos || 0 == equal_pos) {
      return -1;
    }

    std::string_view key = trim_ascii_whitespace(trimmed_line.substr(0, equal_pos));
    if (key.empty()) {
      return -1;
    }

    std::string_view value = trimmed_line.substr(equal_pos + 1);
    if (0 != set_process_environment_variable(std::string{key}, std::string{value})) {
      return -1;
    }
  }

  return 0;
}

uint64_t make_initial_sequence_allocator() {
  return static_cast<uint64_t>((::util::time::time_utility::get_sys_now() - 1577836800) << 23) +
         static_cast<uint64_t>(::util::time::time_utility::get_now_usec() << 3);
}

std::string get_global_ip() {
  uv_interface_address_t *interface_addrs = nullptr;
  int interface_sz = 0;

  if (uv_interface_addresses(&interface_addrs, &interface_sz) != 0) {
    return "";
  }

  std::string result_ip = "";

  for (int i = 0; i < interface_sz; ++i) {
    uv_interface_address_t *inter_addr = interface_addrs + i;

    if (inter_addr->is_internal) {
      continue;
    }

    if (inter_addr->address.address4.sin_family != AF_INET) {
      continue;
    }

    char ip_str[16] = {0};
    if (uv_ip4_name(&inter_addr->address.address4, ip_str, sizeof(ip_str)) == 0) {
      if (std::strcmp(ip_str, "0.0.0.0") == 0) {
        continue;
      }

      result_ip = ip_str;
      break;
    }
  }

  uv_free_interface_addresses(interface_addrs, interface_sz);

  return result_ip;
}

struct atapp_log_sink_for_orbit {
  OrbitClientLogCallback log_;
  explicit atapp_log_sink_for_orbit(OrbitClientLogCallback log) : log_(log) {}

  UTIL_SANITIZER_NO_THREAD void operator()(const util::log::log_wrapper::caller_info_t &caller,
                                           ::atframework::util::nostd::string_view content) {
    if (log_) {
      OrbitClientLogRecord record;
      switch (caller.level_id) {
        case ::atframework::util::log::log_level::kTrace:
        case ::atframework::util::log::log_level::kDebug:
        case ::atframework::util::log::log_level::kNotice:
          record.level = OrbitClientLogLevel::kDebug;
          break;
        case ::atframework::util::log::log_level::kInfo:
          record.level = OrbitClientLogLevel::kInfo;
          break;
        case ::atframework::util::log::log_level::kWarning:
          record.level = OrbitClientLogLevel::kWarning;
          break;
        case ::atframework::util::log::log_level::kError:
        case ::atframework::util::log::log_level::kFatal:
          record.level = OrbitClientLogLevel::kError;
          break;
        default:
          record.level = OrbitClientLogLevel::kInfo;
          break;
      }
      record.file_name = caller.file_path.data();
      record.line_number = static_cast<int>(caller.line_number);
      record.message = content;
      log_(record);
    }
  }
};

struct atapp_log_maker_for_orbit {
  OrbitClientLogCallback log_;
  explicit atapp_log_maker_for_orbit(OrbitClientLogCallback log) : log_(log) {}
  util::log::log_wrapper::log_handler_t operator()(util::log::log_wrapper & /*logger*/, int32_t /*index*/,
                                                   const ::atapp::protocol::atapp_log & /*log_cfg*/,
                                                   const ::atapp::protocol::atapp_log_category & /*cat_cfg*/,
                                                   const ::atapp::protocol::atapp_log_sink & /*cat_cfg*/) {
    if (!log_) {
      return nullptr;
    }
    return atapp_log_sink_for_orbit(log_);
  }
};

}  // namespace

namespace service {
ORBIT_CLIENT_SDK_API const ::google::protobuf::ServiceDescriptor *get_agent_to_client_service_descriptor() {
  static const ::google::protobuf::ServiceDescriptor *service_desc =
      ::google::protobuf::DescriptorPool::generated_pool()->FindServiceByName("atframework.orbit.AgentToClientService");
  return service_desc;
}

ORBIT_CLIENT_SDK_API const ::google::protobuf::ServiceDescriptor *get_client_to_agent_service_descriptor() {
  static const ::google::protobuf::ServiceDescriptor *service_desc =
      ::google::protobuf::DescriptorPool::generated_pool()->FindServiceByName("atframework.orbit.ClientToAgentService");
  return service_desc;
}

ORBIT_CLIENT_SDK_API const ::google::protobuf::ServiceDescriptor *get_orbit_client_rpc_service_descriptor() {
  static const ::google::protobuf::ServiceDescriptor *service_desc =
      ::google::protobuf::DescriptorPool::generated_pool()->FindServiceByName(
          "atframework.shared.OrbitClientRpcService");
  return service_desc;
}
}  // namespace service

#if defined(ORBIT_CLIENT_SDK_DLL) && ORBIT_CLIENT_SDK_DLL
#  if defined(ORBIT_CLIENT_SDK_NATIVE) && ORBIT_CLIENT_SDK_NATIVE
ATFW_UTIL_DESIGN_PATTERN_SINGLETON_EXPORT_DATA_DEFINITION(OrbitClientRuntime);
#  else
ATFW_UTIL_DESIGN_PATTERN_SINGLETON_IMPORT_DATA_DEFINITION(OrbitClientRuntime);
#  endif
#else
ATFW_UTIL_DESIGN_PATTERN_SINGLETON_VISIBLE_DATA_DEFINITION(OrbitClientRuntime);
#endif

ORBIT_CLIENT_SDK_API OrbitClientRuntime::OrbitClientRuntime()
    : app_init_(false),
      app_(),
      enabled_(false),
      callbacks_(),
      options_(),
      configured_(false),
      app_callbacks_installed_(false),
      agent_bus_id_(0),
      sequence_allocator_(0),
      last_heartbeat_timepoint_(0),
      last_heartbeat_rsp_timepoint_(0),
      start_client_received_(false),
      agent_instance_id_mismatch_(false),
      shutdown_finalized_(false) {
  state_.store(OrbitClientRuntimeState::kIdle);
}

ORBIT_CLIENT_SDK_API OrbitClientRuntime::~OrbitClientRuntime() { reset(); }

ORBIT_CLIENT_SDK_API int OrbitClientRuntime::init(int argc, char *argv[], const std::string &config_path,
                                                  bool io_thread, const OrbitClientCallbacks &callbacks) {
  OrbitClientOptions options;
  options.config_path = config_path;
  uint64_t app_id = 0;

  int extract_result = extract_launch_options(argc, argv, app_id, options);
  if (extract_result >= 0) {
    if (!enabled()) {
      ORBIT_LOG(OrbitClientLogLevel::kWarning, "Orbit Not Enabled");
      return 0;
    }
    OrbitRPCDispatcher::me()->init();
    options.io_thread = io_thread;
    return init(app_id, options, callbacks);
  } else {
    emit_log(callbacks, OrbitClientLogLevel::kError, __FILE__, __LINE__,
             LOG_WRAPPER_FWAPI_FORMAT("init rejected: invalid extract_launch_options result {}", extract_result));
  }
  return extract_result;
}

ORBIT_CLIENT_SDK_API bool OrbitClientRuntime::enabled() const { return enabled_; }

ORBIT_CLIENT_SDK_API bool OrbitClientRuntime::enabled_io_thread() const { return io_thread_enabled_.load(); }

ORBIT_CLIENT_SDK_API void OrbitClientRuntime::post_to_io_thread(std::function<void()> task) {
  if (!task) {
    return;
  }
  io_task_.push(std::move(task));
}

ORBIT_CLIENT_SDK_API int32_t OrbitClientRuntime::post_to_io_thread_until_done(std::function<int32_t()> task) {
  if (!task) {
    return 0;
  }
  if (!enabled_io_thread()) {
    return task();
  }

  auto promise = std::make_shared<std::promise<int32_t>>();
  std::future<int32_t> future = promise->get_future();

  io_task_.push([promise, task]() { promise->set_value(task()); });
  return future.get();
}

ORBIT_CLIENT_SDK_API void OrbitClientRuntime::post_to_caller_thread(std::function<void()> task) {
  if (!task) {
    return;
  }

  caller_task_.push(std::move(task));
}

int OrbitClientRuntime::extract_launch_options(int argc, char *argv[], uint64_t &app_id, OrbitClientOptions &options) {
  if (argc <= 0 || nullptr == argv) {
    return -1;
  }

  app_id = 0;
  bool has_app_id = false;
  bool has_agent_endpoint = false;
  bool has_client_id = false;
  bool app_id_value_invalid = false;

  for (int index = 1; index < argc; ++index) {
    if (try_consume_argument_mode(argc, argv, index, kOrbitArgsSeedMode)) {
#if defined(__linux__) || defined(__unix__)
      options.seed_mode = true;
#else
      options.seed_mode = false;
#endif
      continue;
    }

    if (try_consume_argument_mode(argc, argv, index, kOrbitEnable)) {
      enabled_ = true;
    }

    std::string parsed_value;
    if (try_consume_argument_value(argc, argv, index, kOrbitArgsAppId, parsed_value)) {
      if (!try_parse_uint64_argument(parsed_value, app_id)) {
        app_id_value_invalid = true;
      } else {
        has_app_id = true;
      }
      continue;
    }

    if (try_consume_argument_value(argc, argv, index, kOrbitArgsAgentEndpointArgument, parsed_value)) {
      options.agent_endpoint = parsed_value;
      has_agent_endpoint = !options.agent_endpoint.empty();
      continue;
    }

    if (try_consume_argument_value(argc, argv, index, kOrbitArgsClientIdArgument, parsed_value)) {
      options.client_id = parsed_value;
      has_client_id = !options.client_id.empty();
      continue;
    }

    if (try_consume_argument_value(argc, argv, index, kOrbitArgsClientInstanceIdArgument, parsed_value)) {
      uint64_t parsed_instance_id = 0;
      if (try_parse_uint64_argument(parsed_value, parsed_instance_id)) {
        options.client_instance_id = parsed_instance_id;
      }
      continue;
    }

    if (try_consume_argument_value(argc, argv, index, kOrbitArgsAgentInstanceIdArgument, parsed_value)) {
      options.agent_instance_id = parsed_value;
      continue;
    }

    if (try_consume_argument_value(argc, argv, index, kOrbitArgsAgentAliveTimeoutArgument, parsed_value)) {
      uint64_t parsed_timeout = 0;
      if (try_parse_uint64_argument(parsed_value, parsed_timeout)) {
        options.agent_alive_timeout_second = static_cast<time_t>(parsed_timeout);
      }
      continue;
    }

    if (try_consume_argument_value(argc, argv, index, kOrbitArgsConfigEnvArgument, parsed_value)) {
      if (!parsed_value.empty()) {
        options.config_env.push_back(parsed_value);
      }
      continue;
    }

    if (argv[index] != nullptr) {
      // 非预留都写入custom_launch_arguments
      options.custom_launch_arguments.push_back(std::string(argv[index]));
    }
  }

  if (!enabled_) {
    return 0;
  }

  if (app_id_value_invalid) {
    return -2;
  }

  if (!has_app_id || 0 == app_id) {
    return -3;
  }

  if (!has_agent_endpoint) {
    return -4;
  }

  if (!has_client_id) {
    return -5;
  }

  if (0 == options.client_instance_id) {
    return -6;
  }

  return 0;
}

ORBIT_CLIENT_SDK_API int OrbitClientRuntime::init(uint64_t app_id, const OrbitClientOptions &options,
                                                  const OrbitClientCallbacks &callbacks) {
  callbacks_ = callbacks;
  OrbitClientRuntimeState state = state_.load();
  if (state == OrbitClientRuntimeState::kConnecting || state == OrbitClientRuntimeState::kRunning ||
      state == OrbitClientRuntimeState::kStopping) {
    ORBIT_LOG(OrbitClientLogLevel::kWarning, "init rejected: runtime is busy");
    return -1;
  }

  if (options.client_id.empty()) {
    ORBIT_LOG(OrbitClientLogLevel::kError, "init rejected: client_id is empty");
    return -2;
  }

  if (options.agent_endpoint.empty()) {
    ORBIT_LOG(OrbitClientLogLevel::kError, "init rejected: agent_endpoint is empty");
    return -3;
  }

  if (0 == options.client_instance_id) {
    ORBIT_LOG(OrbitClientLogLevel::kError, "init rejected: client_instance_id is zero");
    return -9;
  }

  if (options.heartbeat_interval_second <= 0) {
    ORBIT_LOG(OrbitClientLogLevel::kError, "init rejected: heartbeat_interval must be positive");
    return -4;
  }

  if (options.config_path.empty()) {
    ORBIT_LOG(OrbitClientLogLevel::kError, "init rejected: config_path is empty");
    return -6;
  }

  restore_app_callbacks();

  options_ = options;
  configured_ = false;
  agent_bus_id_ = 0;
  sequence_allocator_ = make_initial_sequence_allocator();
  last_heartbeat_rsp_timepoint_ = 0;
  start_client_received_ = false;
  agent_instance_id_mismatch_ = false;
  shutdown_finalized_ = false;
  set_state(OrbitClientRuntimeState::kIdle);

  // 将Endpoint 写入 ATAPP_BUS_PROXY
  options_.config_env.emplace_back("ATAPP_BUS_PROXY=" + options.agent_endpoint);

  if (0 != apply_config_env_overrides(options_)) {
    ORBIT_LOG(OrbitClientLogLevel::kError, "init rejected: failed to inject config env overrides");
    return -8;
  }

  uint64_t resolved_app_id = app_id;
  if (0 == resolved_app_id) {
    resolved_app_id = allocate_sequence();
  } else if (sequence_allocator_ < resolved_app_id) {
    sequence_allocator_ = resolved_app_id;
  }

  std::vector<std::string> launch_arguments;
  build_client_launch_arguments(resolved_app_id, launch_arguments, options.config_path);

  std::vector<const char *> launch_argv;
  launch_argv.reserve(launch_arguments.size());
  for (const std::string &launch_argument : launch_arguments) {
    launch_argv.emplace_back(launch_argument.c_str());
  }

  app_init_ = true;
  app_ = std::make_unique<::atframework::atapp::app>();
  install_app_callbacks();
  // 把 atapp 的停止流程接到 Orbit 的退出流程（进程被 kill 时 atapp 会走 module
  // stop）
  app_->add_module(std::make_shared<stop_module_t>());
  app_->add_log_sink_maker("orbit_client", atapp_log_maker_for_orbit(callbacks.on_log));
  int app_init_result =
      app_->init(uv_default_loop(), static_cast<int>(launch_argv.size()), launch_argv.data(), nullptr);
  if (0 != app_init_result) {
    std::ostringstream stream;
    stream << "init rejected: atapp init failed for app_id=" << resolved_app_id << ", code=" << app_init_result;
    ORBIT_LOG(OrbitClientLogLevel::kError, stream.str());
    return -5;
  }

  if (!app_->get_bus_node()) {
    ORBIT_LOG(OrbitClientLogLevel::kError, "init rejected: bus node is unavailable");
    return -6;
  }

  configured_ = true;
  ORBIT_LOG(OrbitClientLogLevel::kInfo,
            LOG_WRAPPER_FWAPI_FORMAT("runtime begin connecting, app_id={}", resolved_app_id));

  if (!wait_connect()) {
    restore_app_callbacks();
    configured_ = false;
    return -7;
  }
  ORBIT_LOG(OrbitClientLogLevel::kInfo, "runtime initialized");

  if (options_.io_thread) {
    io_thread_enabled_.store(true);
    io_thread_ = std::thread([this] {
      io_thread_running_.store(true);
      while (io_thread_enabled_.load() && app_) {
        io_tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
      }
      io_thread_running_.store(false);
    });
    io_thread_.detach();
  }
  return 0;
}

void OrbitClientRuntime::build_client_launch_arguments(uint64_t app_id, std::vector<std::string> &output,
                                                       const std::string &config_path) const {
  output.clear();
  output.reserve(6);
  output.emplace_back(kAtappProgramName);
  output.emplace_back("-id");
  output.emplace_back(std::to_string(app_id));
  output.emplace_back("-c");
  output.emplace_back(config_path);
  output.emplace_back("start");
}

bool OrbitClientRuntime::wait_connect() {
  if (!configured_) {
    ORBIT_LOG(OrbitClientLogLevel::kError, "connect rejected: runtime is not configured");
    return false;
  }

  if (nullptr == app_ || !app_init_) {
    ORBIT_LOG(OrbitClientLogLevel::kError, "connect rejected: bus node is unavailable");
    return false;
  }

  OrbitClientRuntimeState state = state_.load();
  if (state != OrbitClientRuntimeState::kIdle && state != OrbitClientRuntimeState::kStopped) {
    ORBIT_LOG(OrbitClientLogLevel::kWarning, "connect rejected: runtime state does not allow reconnect");
    return false;
  }

  set_state(OrbitClientRuntimeState::kConnecting);

  // 等待连接完成
  time_t begin_connect =
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  while (state_.load() == OrbitClientRuntimeState::kConnecting) {
    auto node = app_->get_bus_node();
    if (node) {
      if (node->get_state() == ::atframework::atbus::node::state_t::kRunning && agent_bus_id_ != 0) {
        set_state(OrbitClientRuntimeState::kConnected);
      }
    }
    app_->run_once(0, std::chrono::seconds{0});
    time_t now =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    if (now - begin_connect > 5) {
      set_state(OrbitClientRuntimeState::kIdle);
      ORBIT_LOG(OrbitClientLogLevel::kError, "connect rejected: timeout while waiting for connection");
      return false;
    }
  }

  ORBIT_LOG(OrbitClientLogLevel::kInfo, "agent connect requested");
  return true;
}

ORBIT_CLIENT_SDK_API bool OrbitClientRuntime::is_seed_process() const { return options_.seed_mode; }

int32_t OrbitClientRuntime::notify_seed_process_ready_inner() {
  ::atframework::orbit::DTAClientStartReq request;
  fill_client_instance_id(*request.mutable_client_instance_id(), options_.client_instance_id);
  OrbitClientRequestOptions request_options;
  request_options.reliable = true;
  request_options.retry_times = 3;
  int32_t send_result = rpc_send_client_start(request, nullptr, request_options);
  if (send_result < 0) {
    ORBIT_LOG(OrbitClientLogLevel::kError,
              LOG_WRAPPER_FWAPI_FORMAT("failed to send client_start request, code={}", send_result));
    return send_result;
  }
  last_heartbeat_timepoint_ = ::util::time::time_utility::get_sys_now();
  set_state(OrbitClientRuntimeState::kRunning);
  ORBIT_LOG(OrbitClientLogLevel::kInfo, "client_start sent");
  return ::atframework::orbit::EN_ORBIT_ERROR_CODE_SUCCESS;
}

ORBIT_CLIENT_SDK_API int32_t OrbitClientRuntime::notify_seed_process_ready() {
  if (!is_seed_process()) {
    ORBIT_LOG(OrbitClientLogLevel::kWarning, "notify_seed_process_ready rejected: not a seed process");
    return ::atframework::orbit::EN_ORBIT_ERROR_CODE_PARAM_ERROR;
  }

  if (state_.load() != OrbitClientRuntimeState::kConnected) {
    ORBIT_LOG(OrbitClientLogLevel::kWarning, "notify_seed_process_ready rejected: runtime is not connected");
    return ::atframework::orbit::EN_ORBIT_ERROR_CODE_PARAM_ERROR;
  }

  if (enabled_io_thread()) {
    post_to_io_thread([this] { notify_seed_process_ready_inner(); });
    return ::atframework::orbit::EN_ORBIT_ERROR_CODE_SUCCESS;
  }
  return notify_seed_process_ready_inner();
}

void OrbitClientRuntime::advance_seed_fork() {
  switch (seed_fork_state_) {
    case OrbitClientSeedForkState::kNone:
    case OrbitClientSeedForkState::kWaitingFork:
    case OrbitClientSeedForkState::kDone:
      return;

    case OrbitClientSeedForkState::kBeforeFork: {
      int32_t before_result =
          callbacks_.on_before_fork ? callbacks_.on_before_fork() : ::atframework::orbit::EN_ORBIT_ERROR_CODE_SUCCESS;
      if (before_result < 0) {
        ORBIT_LOG(OrbitClientLogLevel::kError, LOG_WRAPPER_FWAPI_FORMAT("before_fork failed, code={}", before_result));
        seed_fork_state_ = OrbitClientSeedForkState::kDone;
        request_end(::atframework::orbit::EN_CLIENT_EXIT_REASON_NORMAL, before_result, "Before Fork Failed");
        return;
      }
      if (before_result > 0) {
        return;
      }
      // 预热完成：上报种子就绪，然后进入阻塞等待 fork
      seed_fork_state_ = OrbitClientSeedForkState::kWaitingFork;
      int32_t ready_result = notify_seed_process_ready_inner();
      if (ready_result != 0) {
        ORBIT_LOG(OrbitClientLogLevel::kError,
                  LOG_WRAPPER_FWAPI_FORMAT("notify_seed_process_ready failed, code={}", ready_result));
        seed_fork_state_ = OrbitClientSeedForkState::kDone;
        request_end(::atframework::orbit::EN_CLIENT_EXIT_REASON_NORMAL, ready_result, "Notify Seed Process Failed");
        return;
      }

      ORBIT_LOG(OrbitClientLogLevel::kInfo, "seed ready, blocking until fork");
      int32_t wait_result = blocking_seed_process(child_data_);
      if (wait_result < 0) {
        ORBIT_LOG(OrbitClientLogLevel::kError,
                  LOG_WRAPPER_FWAPI_FORMAT("blocking_seed_process failed, code={}", wait_result));
        seed_fork_state_ = OrbitClientSeedForkState::kDone;
        if (!is_seed_process()) {
          finalize_shutdown();
        } else {
          request_end(::atframework::orbit::EN_CLIENT_EXIT_REASON_NORMAL, wait_result, "Wait Fork Failed");
        }
        return;
      }

      if (is_seed_process()) {
        seed_fork_state_ = OrbitClientSeedForkState::kDone;
        request_end(::atframework::orbit::EN_CLIENT_EXIT_REASON_NORMAL, 0, "End Seed Blocking");
      } else {
        seed_fork_state_ = OrbitClientSeedForkState::kAfterFork;
      }
      return;
    }
    case OrbitClientSeedForkState::kAfterFork: {
      // 子进程侧
      int32_t after_result = callbacks_.on_after_fork_tick ? callbacks_.on_after_fork_tick(child_data_)
                                                           : ::atframework::orbit::EN_ORBIT_ERROR_CODE_SUCCESS;
      if (after_result < 0) {
        ORBIT_LOG(OrbitClientLogLevel::kError, LOG_WRAPPER_FWAPI_FORMAT("after_fork failed, code={}", after_result));
        seed_fork_state_ = OrbitClientSeedForkState::kDone;
        // 这个进程已经无法对外服务：走 Orbit 自己的结束流程（发 client_exit、等在途
        // 请求收尾），收尾完成时回调 on_request_stop。
        request_end(::atframework::orbit::EN_CLIENT_EXIT_REASON_NORMAL, after_result, "After Fork Failed");
        return;
      }
      if (after_result == 0) {
        ORBIT_LOG(OrbitClientLogLevel::kInfo, "after_fork done");
        seed_fork_state_ = OrbitClientSeedForkState::kDone;
      }
      return;
    }
  }
}

int32_t OrbitClientRuntime::blocking_seed_process(google::protobuf::Map<std::string, std::string> &child_data) {
  while (true) {
    OrbitClientRuntimeState state = state_.load();
    if (state == OrbitClientRuntimeState::kStopping || state == OrbitClientRuntimeState::kStopped) {
      break;
    }

    tick_inner();
    if (callbacks_.on_seed_waiting_tick) {
      callbacks_.on_seed_waiting_tick();
    }
    int32_t res = process_fork_request(child_data);
    if (res < 0) {
      ORBIT_LOG(OrbitClientLogLevel::kError, LOG_WRAPPER_FWAPI_FORMAT("process_fork_request failed, code={}", res));
      return res;
    }
    if (!is_seed_process()) {
      // 变成了Child进程 退出循环
      ORBIT_LOG(OrbitClientLogLevel::kInfo, LOG_WRAPPER_FWAPI_FORMAT("blocking_seed_process child return"));
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  return ::atframework::orbit::EN_ORBIT_ERROR_CODE_SUCCESS;
}

int32_t OrbitClientRuntime::on_received_fork_request(const ::atframework::orbit::ATDForkSeedClientReq &request) {
  if (!is_seed_process()) {
    ORBIT_LOG(OrbitClientLogLevel::kWarning, "on_received_fork_request rejected: not a seed process");
    return ::atframework::orbit::EN_ORBIT_ERROR_CODE_PARAM_ERROR;
  }
  pending_fork_requests_.push(request);
  return ::atframework::orbit::EN_ORBIT_ERROR_CODE_SUCCESS;
}

void OrbitClientRuntime::on_received_stop_request(const ::atframework::orbit::ATDStopClientReq &request) {
  request_end(request.reason(), 0);
}

int32_t OrbitClientRuntime::process_fork_request(
    ATFW_EXPLICIT_UNUSED_ATTR google::protobuf::Map<std::string, std::string> &child_data) {
  if (!is_seed_process()) {
    ORBIT_LOG(OrbitClientLogLevel::kWarning, "process_fork_request rejected: not a seed process");
    return ::atframework::orbit::EN_ORBIT_ERROR_CODE_PARAM_ERROR;
  }

  ::atframework::orbit::ATDForkSeedClientReq request;
  if (!pending_fork_requests_.try_pop(request)) {
    return ::atframework::orbit::EN_ORBIT_ERROR_CODE_SUCCESS;
  }

  ORBIT_LOG(OrbitClientLogLevel::kInfo, LOG_WRAPPER_FWAPI_FORMAT("process_fork_request receive fork request"));

#if defined(__linux__) || defined(__unix__)
  // Fork
  // 对于app的操作都要放在IO线程里
  {
    int32_t task_result = post_to_io_thread_until_done([this] {
      int prepare_fork_result = app_->prepare_fork(
          ::atframework::atapp::app::fork_mode::exec_child,
          std::chrono::system_clock::now() +
              std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds(5)));
      if (prepare_fork_result != 0) {
        ORBIT_LOG(OrbitClientLogLevel::kError, LOG_WRAPPER_FWAPI_FORMAT("prepare_fork rejected: fork failed, errno={}",
                                                                        static_cast<int>(prepare_fork_result)));
        return prepare_fork_result;
      }
      return 0;
    });
    if (task_result != 0) {
      return task_result;
    }
  }

  // 紧贴 fork() 之前的最后一次回调：调用方在这里刷日志、停 HTTP 线程、
  // 清 malloc 的 per-thread 缓存。放在 prepare_fork 之后，是因为这些动作都要
  // 发生在 app 已经为 fork 做好准备的时刻；prepare_fork 本身不 fork。
  if (callbacks_.on_pre_fork) {
    callbacks_.on_pre_fork();
  }

  pid_t child_pid = fork();
  if (child_pid < 0) {
    ORBIT_LOG(
        OrbitClientLogLevel::kError,
        LOG_WRAPPER_FWAPI_FORMAT("process_fork_request rejected: fork failed, errno={}", static_cast<int>(errno)));
    return ::atframework::orbit::EN_ORBIT_ERROR_CODE_PARAM_ERROR;
  }

  if (child_pid != 0) {
    // Seed
    forked_client_ids_.insert(child_pid);
    // 放到IO线程
    int32_t task_result = post_to_io_thread_until_done([this] {
      int finish_fork_result = app_->finish_fork();
      if (finish_fork_result != 0) {
        ORBIT_LOG(OrbitClientLogLevel::kInfo, LOG_WRAPPER_FWAPI_FORMAT("finish_fork rejected: fork failed, errno={}",
                                                                       static_cast<int>(finish_fork_result)));
        return finish_fork_result;
      }
      return 0;
    });
    if (task_result != 0) {
      return task_result;
    }
  } else {
    int finish_fork_result = app_->finish_fork();
    if (finish_fork_result != 0) {
      ORBIT_LOG(OrbitClientLogLevel::kInfo, LOG_WRAPPER_FWAPI_FORMAT("finish_fork rejected: fork failed, errno={}",
                                                                     static_cast<int>(finish_fork_result)));
      return finish_fork_result;
    }
  }

  if (child_pid != 0) {
    // Seed返回
    ORBIT_LOG(OrbitClientLogLevel::kInfo, LOG_WRAPPER_FWAPI_FORMAT("process_fork_request seed process return"));
    return ::atframework::orbit::EN_ORBIT_ERROR_CODE_SUCCESS;
  }

  // 阻断对于app的行为直到重新init
  app_init_ = false;
  set_state(OrbitClientRuntimeState::kIdle);
  options_.seed_mode = false;
  pending_fork_requests_.clear();
  options_.client_id = request.start_args().client_id().client_id();
  if (request.start_args().client_instance_id() != 0) {
  	options_.client_instance_id = request.start_args().client_instance_id();
  }
  options_.custom_launch_arguments =
  	std::vector<std::string>(request.start_args().custom_args().begin(), request.start_args().custom_args().end());
  if (callbacks_.on_after_fork_once) {
    int32_t after_fork_once_result = callbacks_.on_after_fork_once(request.start_args().child_data());
    if (after_fork_once_result != 0) {
      ORBIT_LOG(OrbitClientLogLevel::kError,
                LOG_WRAPPER_FWAPI_FORMAT("on_after_fork_once rejected: fork failed, errno={}",
                                         static_cast<int>(after_fork_once_result)));
      // 1) 统一走 Orbit 自己的结束流程。
      request_end(::atframework::orbit::EN_CLIENT_EXIT_REASON_NORMAL, after_fork_once_result, "After Fork Failed");

      // 2) 此时 app 还停在 prepare_fork 状态（app_init_ == false），io_tick() 在
      //    !app_init_ 时直接返回，finish_stopping_if_ready() 不会被驱动，
      //    on_request_stop 也就永远不会回调。所以这里按正常子进程路径把 app 停干净，
      //    再手动推进一次收尾，让状态真正走到 kStopped。
      if (app_) {
        while (true) {
          int32_t stop_result = app_->stop();
          if (stop_result > 0) {
            app_->run_once(0, std::chrono::seconds{0});
            continue;
          }
          break;
        }
        app_.reset();
      }
      finish_stopping_if_ready();

      if (callbacks_.on_request_stop && state_.load() != OrbitClientRuntimeState::kStopped) {
        // finish_stopping_if_ready 因状态不符没有回调时，至少把停止请求送出去，
        // 不能把子进程留在"不再服务但还活着"的状态。
        ORBIT_LOG(OrbitClientLogLevel::kWarning,
                  "on_after_fork_once failed: runtime did not reach stopped state, notifying request_stop anyway");
        callbacks_.on_request_stop();
      }
      return after_fork_once_result;
    }
  }

  // 子进程 这边现在是单线程环境 直接stop即可
  while (true) {
    int stop_result = app_->stop();
    if (stop_result > 0) {
      app_->run_once(0, std::chrono::seconds{0});
      continue;
    }
    if (stop_result != 0) {
      ORBIT_LOG(OrbitClientLogLevel::kError,
                LOG_WRAPPER_FWAPI_FORMAT("app stop rejected: fork failed, errno={}", static_cast<int>(stop_result)));
      return stop_result;
    }
    // 成功
    ORBIT_LOG(OrbitClientLogLevel::kWarning, LOG_WRAPPER_FWAPI_FORMAT("app stop success"));
    app_.reset();
    break;
  }
  // Child进程 需要重新初始化自己
  child_data = request.start_args().child_data();
  return init(request.app_id(), options_, callbacks_);
#else
  ORBIT_LOG(OrbitClientLogLevel::kError, "process_fork_request rejected: not linux or unix platform, cannot fork");
  return ::atframework::orbit::EN_ORBIT_ERROR_CODE_PARAM_ERROR;
#endif
}

ORBIT_CLIENT_SDK_API const std::vector<std::string> &OrbitClientRuntime::get_custom_launch_arguments() const {
  return options_.custom_launch_arguments;
}

ORBIT_CLIENT_SDK_API const std::string &OrbitClientRuntime::find_custom_launch_argument(const std::string &key) const {
  auto it = std::find(options_.custom_launch_arguments.begin(), options_.custom_launch_arguments.end(), key);

  if (it != options_.custom_launch_arguments.end() && std::next(it) != options_.custom_launch_arguments.end()) {
    return *std::next(it);
  }

  static const std::string empty_string;
  return empty_string;
}

int32_t OrbitClientRuntime::notify_process_ready_inner(int32_t port, const std::string &custom_data) {
  ::atframework::orbit::DTAClientStartReq request;
  fill_client_instance_id(*request.mutable_client_instance_id(), options_.client_instance_id);
  request.set_client_ip(get_global_ip());
  request.set_client_port(port);
  request.set_custom_data(custom_data);
  OrbitClientRequestOptions request_options;
  request_options.reliable = true;
  request_options.retry_times = 3;

  int32_t send_result = rpc_send_client_start(request, nullptr, request_options);
  if (send_result < 0) {
    ORBIT_LOG(OrbitClientLogLevel::kError,
              LOG_WRAPPER_FWAPI_FORMAT("failed to send client_start request, code={}", send_result));
    return send_result;
  }

  last_heartbeat_timepoint_ = ::util::time::time_utility::get_sys_now();
  set_state(OrbitClientRuntimeState::kRunning);

  ORBIT_LOG(OrbitClientLogLevel::kInfo, "client_start sent");
  return ::atframework::orbit::EN_ORBIT_ERROR_CODE_SUCCESS;
}

ORBIT_CLIENT_SDK_API int32_t OrbitClientRuntime::notify_process_ready(int32_t port, const std::string &custom_data) {
  if (state_.load() != OrbitClientRuntimeState::kConnected) {
    ORBIT_LOG(OrbitClientLogLevel::kWarning, "notify_process_ready rejected: runtime is not connected");
    return ::atframework::orbit::EN_ORBIT_ERROR_CODE_PARAM_ERROR;
  }

  if (port <= 0) {
    ORBIT_LOG(OrbitClientLogLevel::kError, "notify_process_ready rejected: port is invalid");
    return ::atframework::orbit::EN_ORBIT_ERROR_CODE_PARAM_ERROR;
  }

  if (is_seed_process()) {
    if (seed_fork_state_ != OrbitClientSeedForkState::kNone) {
      ORBIT_LOG(OrbitClientLogLevel::kWarning, "notify_process_ready ignored: seed fork flow already started");
      return ::atframework::orbit::EN_ORBIT_ERROR_CODE_SUCCESS;
    }
    seed_fork_state_ = OrbitClientSeedForkState::kBeforeFork;
    ORBIT_LOG(OrbitClientLogLevel::kInfo,
              LOG_WRAPPER_FWAPI_FORMAT("seed process: waiting for before_fork on external tick, port={}", port));
    return ::atframework::orbit::EN_ORBIT_ERROR_CODE_SUCCESS;
  }

  if (enabled_io_thread()) {
    post_to_io_thread([this, port, custom_data] { notify_process_ready_inner(port, custom_data); });
    return ::atframework::orbit::EN_ORBIT_ERROR_CODE_SUCCESS;
  }
  return notify_process_ready_inner(port, custom_data);
}

ORBIT_CLIENT_SDK_API void OrbitClientRuntime::reset() {
  restore_app_callbacks();
  if (app_) {
    app_.reset();
  }

  last_heartbeat_rsp_timepoint_ = 0;
  start_client_received_ = false;
  agent_instance_id_mismatch_ = false;
  shutdown_finalized_ = false;
}

ORBIT_CLIENT_SDK_API void OrbitClientRuntime::tick() {
  tick_inner();
  advance_seed_fork();
}

void OrbitClientRuntime::tick_inner() {
  if (!enabled_io_thread()) {
    io_tick();
  }
  // 处理 caller_task
  {
    std::function<void()> task;
    while (caller_task_.try_pop(task)) {
      if (!task) {
        continue;
      }
      task();
    }
  }
#if defined(__linux__) || defined(__unix__)
  // 回收子进程。注意不能在遍历时直接改容器：先收集已结束的 pid 再统一摘除。
  // waitpid 返回 -1 且 errno == ECHILD 说明这个 pid 已经被回收过（或不是本进程
  // 的子进程），同样要从集合里摘掉，否则会永远留在集合里。
  if (!forked_client_ids_.empty()) {
    std::vector<pid_t> ended_client_ids;
    for (const auto &pid : forked_client_ids_) {
      int status = 0;
      pid_t ended_pid = waitpid(pid, &status, WNOHANG);
      if (ended_pid > 0) {
        if (WIFSIGNALED(status)) {
          ORBIT_LOG(OrbitClientLogLevel::kWarning,
                    LOG_WRAPPER_FWAPI_FORMAT("forked child {} exited by signal {}, code={}", static_cast<int>(pid),
                                             WTERMSIG(status), WEXITSTATUS(status)));
        } else {
          ORBIT_LOG(OrbitClientLogLevel::kInfo,
                    LOG_WRAPPER_FWAPI_FORMAT("forked child {} exited, code={}", static_cast<int>(pid),
                                             WEXITSTATUS(status)));
        }
        ended_client_ids.push_back(pid);
      } else if (ended_pid < 0 && errno == ECHILD) {
        ended_client_ids.push_back(pid);
      }
    }

    for (const auto &pid : ended_client_ids) {
      forked_client_ids_.erase(pid);
    }
  }
#endif
}

void OrbitClientRuntime::io_tick() {
  if (!app_init_) {
    return;
  }

  if (!app_) {
    // app 已释放（如已收尾）时直接完成收尾
    finish_stopping_if_ready();
    return;
  }

  // 处理 io_task
  {
    std::function<void()> task;
    while (io_task_.try_pop(task)) {
      if (!task) {
        continue;
      }
      task();
    }
  }

  if (app_->is_inited() && !app_->check_flag(::atframework::atapp::app::flag_t::kInTick)) {
    app_->run_once(0, std::chrono::seconds{0});
  }

  OrbitClientRuntimeState current_state = state_.load();

  // 收尾等待期间也要继续处理回包、重试与超时，否则在途请求无法结束
  if (current_state == OrbitClientRuntimeState::kRunning || current_state == OrbitClientRuntimeState::kStopping) {
    execute_pending_request_timeouts();

    OrbitRPCDispatcher::me()->tick();
  }

  if (current_state == OrbitClientRuntimeState::kRunning) {
    do {
      time_t now = ::util::time::time_utility::get_sys_now();
      check_agent_alive(now);

      if (state_.load() != OrbitClientRuntimeState::kRunning) {
        break;
      }

      if (now - last_heartbeat_timepoint_ < options_.heartbeat_interval_second) {
        break;
      }

      ORBIT_LOG(OrbitClientLogLevel::kInfo, "heartbeat begin");
      send_heartbeat(make_default_load_snapshot());
    } while (false);
  }

  if (state_.load() == OrbitClientRuntimeState::kStopping) {
    // 兜底：在途请求可能已在重试/超时流程里全部结束；
    // app_->stop() 之后需要继续跑 run_once（由外层 tick/io 线程驱动）才能等到
    // kStopped
    finish_stopping_if_ready();
  }
}

int32_t OrbitClientRuntime::send_heartbeat(const OrbitClientLoadSnapshot &snapshot) {
  if (state_.load() != OrbitClientRuntimeState::kRunning) {
    ORBIT_LOG(OrbitClientLogLevel::kWarning, "send_heartbeat rejected: runtime is not running");
    return ::atframework::orbit::EN_ORBIT_ERROR_CODE_PARAM_ERROR;
  }

  ::atframework::orbit::DTAClientHeartbeatReq request;
  request.mutable_client_instance_id()->set_instance_id(options_.client_instance_id);
  request.mutable_snapshot()->set_cpu_used(snapshot.cpu_used);
  request.mutable_snapshot()->set_memory_used_mb(snapshot.memory_used_mb);

  OrbitClientRequestOptions request_options;
  request_options.timeout_second = options_.heartbeat_interval_second;
  // 心跳不阻塞 request_end 的收尾等待
  request_options.not_count_in_shutdown_wait = true;
  int32_t send_result = rpc_send_client_heartbeat(
      request,
      [this](int32_t result, const ::atframework::orbit::ATDClientHeartbeatRsp &response) {
        on_heartbeat_response(result, response);
      },
      request_options);
  // 无论发送成败都推进下一次心跳的时间点：发送失败时若不推进，
  // io_tick 会在每个 tick 里重复尝试，导致密集重试
  last_heartbeat_timepoint_ = ::util::time::time_utility::get_sys_now();
  if (send_result < 0) {
    ORBIT_LOG(OrbitClientLogLevel::kError,
              LOG_WRAPPER_FWAPI_FORMAT("failed to send client_heartbeat request, code={}, next "
                                       "attempt after {} second",
                                       send_result, options_.heartbeat_interval_second));
    return send_result;
  }

  return ::atframework::orbit::EN_ORBIT_ERROR_CODE_SUCCESS;
}

void OrbitClientRuntime::on_heartbeat_response(int32_t result,
                                               const ::atframework::orbit::ATDClientHeartbeatRsp &response) {
  if (result < 0) {
    ORBIT_LOG(OrbitClientLogLevel::kWarning, LOG_WRAPPER_FWAPI_FORMAT("client_heartbeat failed, code={}", result));
    return;
  }

  last_heartbeat_rsp_timepoint_ = ::util::time::time_utility::get_sys_now();

  if (response.agent_instance_id().empty() || options_.agent_instance_id.empty()) {
    return;
  }

  if (response.agent_instance_id() != options_.agent_instance_id) {
    agent_instance_id_mismatch_ = true;
  }
}

time_t OrbitClientRuntime::get_agent_alive_timeout_second() const {
  if (options_.agent_alive_timeout_second > 0) {
    return options_.agent_alive_timeout_second;
  }

  time_t interval = options_.heartbeat_interval_second;
  if (interval <= 0) {
    interval = 5;
  }
  return interval * static_cast<time_t>(kDefaultAgentAliveMissingHeartbeatCount);
}

void OrbitClientRuntime::check_agent_alive(time_t now) {
  // 已认领的 Client 不再做该自检
  if (start_client_received_ || state_.load() != OrbitClientRuntimeState::kRunning) {
    return;
  }

  if (agent_instance_id_mismatch_) {
    ORBIT_LOG(OrbitClientLogLevel::kError, "agent instance changed, stopping orbit client");
    request_end_inner(::atframework::orbit::EN_CLIENT_EXIT_REASON_NORMAL, 0, "agent instance changed");
    return;
  }

  const time_t alive_timeout = get_agent_alive_timeout_second();
  if (alive_timeout <= 0) {
    return;
  }

  if (last_heartbeat_rsp_timepoint_ <= 0) {
    // 还没有收到过心跳响应，以当前时间为起点
    last_heartbeat_rsp_timepoint_ = now;
    return;
  }

  if (now >= last_heartbeat_rsp_timepoint_ + alive_timeout) {
    ORBIT_LOG(OrbitClientLogLevel::kError, "agent heartbeat response timeout, stopping orbit client");
    request_end_inner(::atframework::orbit::EN_CLIENT_EXIT_REASON_NORMAL, 0, "agent heartbeat timeout");
  }
}

ORBIT_CLIENT_SDK_API int32_t OrbitClientRuntime::send_to_server(
    const std::string &payload, OrbitClientRpcCallback<::atframework::orbit::ATDSendToServerRsp> callback,
    const OrbitClientRequestOptions &request_options) {
  if (state_.load() != OrbitClientRuntimeState::kRunning) {
    ORBIT_LOG(OrbitClientLogLevel::kWarning, "send_to_server rejected: runtime is not running");
    return ::atframework::orbit::EN_ORBIT_ERROR_CODE_PARAM_ERROR;
  }

  ::atframework::orbit::DTASendToServerReq request;
  fill_client_instance_id(*request.mutable_client_instance_id(), options_.client_instance_id);
  request.set_payload(payload);

  int32_t send_result = rpc_send_send_to_server(request, std::move(callback), request_options);
  if (send_result < 0) {
    ORBIT_LOG(OrbitClientLogLevel::kError,
              LOG_WRAPPER_FWAPI_FORMAT("failed to send send_to_server request, code={}", send_result));
    return send_result;
  }

  return ::atframework::orbit::EN_ORBIT_ERROR_CODE_SUCCESS;
}

int32_t OrbitClientRuntime::request_end_inner(::atframework::orbit::EnClientExitReason reason, int32_t exit_code,
                                              const std::string &custom_data) {
  OrbitClientRuntimeState previous_state = state_.load();
  if (previous_state == OrbitClientRuntimeState::kStopping) {
    // 已在收尾等待中：等回包/重试/超时把在途请求收完，重复调用不再触发结束
    return ::atframework::orbit::EN_ORBIT_ERROR_CODE_SUCCESS;
  }

  if (previous_state == OrbitClientRuntimeState::kStopped) {
    // 已经收尾完成：避免重复触发 on_request_stop；需要重新使用请先 init
    ORBIT_LOG(OrbitClientLogLevel::kWarning, "request_end ignored: runtime already stopped");
    return ::atframework::orbit::EN_ORBIT_ERROR_CODE_SUCCESS;
  }

  set_state(OrbitClientRuntimeState::kStopping);
  OrbitClientRequestOptions request_options;
  request_options.reliable = true;
  request_options.retry_times = 3;

  int32_t send_result = ::atframework::orbit::EN_ORBIT_ERROR_CODE_SUCCESS;
  if (previous_state == OrbitClientRuntimeState::kConnected || previous_state == OrbitClientRuntimeState::kRunning) {
    ::atframework::orbit::DTAClientExitReq request;
    fill_client_instance_id(*request.mutable_client_instance_id(), options_.client_instance_id);
    request.set_exit_reason(reason);
    request.set_custom_data(custom_data);
    request.set_exit_code(exit_code);
    // 不在这里直接结束：等 exit 请求和其他在途/可靠请求都收尾后再 finalize
    send_result = rpc_send_client_exit(request, nullptr, request_options);
    if (send_result < 0) {
      ORBIT_LOG(OrbitClientLogLevel::kError,
                LOG_WRAPPER_FWAPI_FORMAT("failed to send client_exit request, code={}", send_result));
    }
  }

  if (send_result < 0 ||
      (previous_state != OrbitClientRuntimeState::kConnected && previous_state != OrbitClientRuntimeState::kRunning)) {
    finalize_shutdown();
    return send_result;
  }

  // 在途请求已清空时立即结束，否则由回包/重试/超时驱动收尾
  try_finalize_shutdown();
  return ::atframework::orbit::EN_ORBIT_ERROR_CODE_SUCCESS;
}

ORBIT_CLIENT_SDK_API int32_t OrbitClientRuntime::request_end(::atframework::orbit::EnClientExitReason reason,
                                                             int32_t exit_code, const std::string &custom_data) {
  if (enabled_io_thread()) {
    post_to_io_thread([this, reason, exit_code, custom_data] { request_end_inner(reason, exit_code, custom_data); });
    return ::atframework::orbit::EN_ORBIT_ERROR_CODE_SUCCESS;
  }
  return request_end_inner(reason, exit_code, custom_data);
}

void OrbitClientRuntime::finalize_shutdown() {
  // 检查并置位一次完成，避免并发下重复执行收尾
  if (shutdown_finalized_.exchange(true)) {
    return;
  }

  ORBIT_LOG(OrbitClientLogLevel::kInfo, "finalize shutdown");
  // 只请求停止：app::stop() 仅置 kStoping 并 uv_stop，kStopped 要等下一次
  // run_once 里 uv_run 返回后才置位。 这里不能停 io 线程，否则没人再跑
  // run_once，收尾会永远卡在 kStopping。
  if (app_init_ && app_) {
    app_->stop();
  }
  pending_client_request_map_.clear();
  pending_client_request_timeout_map_.clear();
  agent_bus_id_ = 0;
  configured_ = false;
}

void OrbitClientRuntime::try_finalize_shutdown() {
  if (state_.load() != OrbitClientRuntimeState::kStopping) {
    return;
  }

  // 等所有在途/可靠请求收尾（回包，或重试耗尽/超时）；
  // 标记为不参与收尾等待的请求（如心跳）不计入
  for (const auto &pending : pending_client_request_map_) {
    if (!pending.second.not_count_in_shutdown_wait) {
      return;
    }
  }

  finalize_shutdown();
}

void OrbitClientRuntime::finish_stopping_if_ready() {
  if (state_.load() != OrbitClientRuntimeState::kStopping) {
    return;
  }

  try_finalize_shutdown();

  // app 未初始化或已关闭时，收尾已完成；否则还要再跑一轮 run_once 才能观察到
  // kStopped
  if (nullptr != app_ && app_->is_inited() && !app_->is_closed()) {
    return;
  }

  ORBIT_LOG(OrbitClientLogLevel::kInfo, "stopping finalized");
  set_state(OrbitClientRuntimeState::kStopped);
  io_thread_enabled_.store(false);
  reset();
  if (callbacks_.on_request_stop) {
    if (enabled_io_thread()) {
      post_to_caller_thread([] { OrbitClientRuntime::me()->callbacks_.on_request_stop(); });
    } else {
      callbacks_.on_request_stop();
    }
  }
}

ORBIT_CLIENT_SDK_API bool OrbitClientRuntime::is_shutdown_finalized() const noexcept {
  return shutdown_finalized_.load();
}

// ---- stop_module_t ----
// 该 module 只在 atapp 的停止流程里被调用，此时已经在 app::run_ev_loop
// 的调用栈内， 因此这里不能触发 finish_stopping_if_ready（它会 reset() 释放
// app_），只做两件事：
// 1. 把停止串到 Orbit 的 request_end，让在途/可靠请求继续收尾
// 2. 未收尾完成时返回 > 0，让 atapp 保留 kStopped=false 并继续驱动 uv_run
int OrbitClientRuntime::stop_module_t::init() { return 0; }

int OrbitClientRuntime::stop_module_t::stop() {
  if (!OrbitClientRuntime::me()->app_init_) {
    return 0;
  }
  OrbitClientRuntime::me()->request_end(::atframework::orbit::EN_CLIENT_EXIT_REASON_NORMAL, 0, "atapp stopped");
  if (!OrbitClientRuntime::me()->is_shutdown_finalized()) {
    // 还有在途/可靠请求没结束，阻止本次 stop，由 atapp 后续轮次继续调用
    return 1;
  }

  return 0;
}

int OrbitClientRuntime::stop_module_t::timeout() {
  OrbitClientRuntime::me()->log(OrbitClientLogLevel::kError, __FILE__, __LINE__,
                                "orbit client stop timeout, in-flight requests "
                                "are still pending, stop will be forced");
  return 0;
}

const char *OrbitClientRuntime::stop_module_t::name() const { return "orbit_client_stop"; }

void OrbitClientRuntime::install_app_callbacks() {
  if (app_callbacks_installed_ || nullptr == app_ || !app_init_) {
    return;
  }

  app_->set_evt_on_forward_request(
      [this](::atframework::atapp::app &app, const ::atframework::atapp::app::message_sender_t &source,
             const ::atframework::atapp::app::message_t &msg) { return on_atapp_forward_request(app, source, msg); });
  app_->set_evt_on_forward_response(
      [this](::atframework::atapp::app &app, const ::atframework::atapp::app::message_sender_t &source,
             const ::atframework::atapp::app::message_t &msg,
             int32_t error_code) { return on_atapp_forward_response(app, source, msg, error_code); });
  app_->set_evt_on_app_connected([this](::atframework::atapp::app &app, ::atbus::endpoint &ep, int status) {
    return on_atapp_connected(app, ep, status);
  });
  app_->set_evt_on_app_disconnected([this](::atframework::atapp::app &app, ::atbus::endpoint &ep, int status) {
    return on_atapp_disconnected(app, ep, status);
  });

  app_callbacks_installed_ = true;
}

void OrbitClientRuntime::restore_app_callbacks() {
  if (!app_callbacks_installed_) {
    return;
  }

  if (app_) {
    app_->set_evt_on_forward_request({});
    app_->set_evt_on_forward_response({});
    app_->set_evt_on_app_connected({});
    app_->set_evt_on_app_disconnected({});
  }

  app_callbacks_installed_ = false;
}

int OrbitClientRuntime::on_atapp_forward_request(::atframework::atapp::app &app,
                                                 const ::atframework::atapp::app::message_sender_t &source,
                                                 const ::atframework::atapp::app::message_t &msg) {
  if (should_handle_atapp_message(app, source, msg)) {
    std::string payload;
    payload.assign(reinterpret_cast<const char *>(msg.data.data()), msg.data.size());
    on_received_message(payload);
    return 0;
  }

  return 0;
}

int OrbitClientRuntime::on_atapp_forward_response(::atframework::atapp::app &app,
                                                  const ::atframework::atapp::app::message_sender_t &source,
                                                  const ::atframework::atapp::app::message_t &msg, int32_t error_code) {
  if (&app == app_.get() && source.id == agent_bus_id_ && error_code < 0) {
    ORBIT_LOG(OrbitClientLogLevel::kWarning,
              LOG_WRAPPER_FWAPI_FORMAT("send message to agent failed, code={}", error_code));

    atframework::SSMsg failed_message;
    if (failed_message.ParseFromArray(msg.data.data(), static_cast<int>(msg.data.size())) &&
        failed_message.has_head() && failed_message.head().has_rpc_request() &&
        0 != failed_message.head().source_task_id()) {
      uint64_t task_id = failed_message.head().source_task_id();
      auto pending_iter = pending_client_request_map_.find(task_id);
      if (pending_iter != pending_client_request_map_.end()) {
        if (!retry_pending_request(task_id, pending_iter->second, error_code, "transport send failed")) {
          complete_pending_request(task_id, error_code, nullptr);
        }
      }
    }
  }

  return 0;
}

int OrbitClientRuntime::on_atapp_connected(::atframework::atapp::app &app, ::atbus::endpoint &ep, int status) {
  ORBIT_LOG(OrbitClientLogLevel::kInfo, "atapp connected");
  if (&app == app_.get() && 0 == status && 0 == agent_bus_id_) {
    agent_bus_id_ = ep.get_id();
    ORBIT_LOG(OrbitClientLogLevel::kInfo, LOG_WRAPPER_FWAPI_FORMAT("agent connected, endpoint id={}", agent_bus_id_));
  }
  return 0;
}

int OrbitClientRuntime::on_atapp_disconnected(::atframework::atapp::app &app, ::atbus::endpoint &ep, int status) {
  ORBIT_LOG(OrbitClientLogLevel::kInfo, "atapp disconnected");
  if (&app == app_.get() && 0 != agent_bus_id_ && ep.get_id() == agent_bus_id_) {
    agent_bus_id_ = 0;
    ORBIT_LOG(OrbitClientLogLevel::kWarning, LOG_WRAPPER_FWAPI_FORMAT("agent disconnected, status={}", status));
  }

  return 0;
}

bool OrbitClientRuntime::should_handle_atapp_message(const ::atframework::atapp::app &app,
                                                     const ::atframework::atapp::app::message_sender_t &source,
                                                     const ::atframework::atapp::app::message_t &msg) const {
  (void)msg;

  return &app == app_.get() && 0 != agent_bus_id_ && source.id == agent_bus_id_;
}

uint64_t OrbitClientRuntime::allocate_sequence() { return ++sequence_allocator_; }

void OrbitClientRuntime::set_state(OrbitClientRuntimeState next_state) { state_.store(next_state); }

ORBIT_CLIENT_SDK_API void OrbitClientRuntime::log(OrbitClientLogLevel level, const char *file_name, int line_number,
                                                  ::atframework::util::nostd::string_view message) const {
  if (!callbacks_.on_log) {
    return;
  }

  OrbitClientLogRecord record;
  record.file_name = file_name;
  record.line_number = line_number;
  record.level = level;
  record.category = kLogCategory;
  record.message = message;
  callbacks_.on_log(record);
}

ORBIT_CLIENT_SDK_API std::string OrbitClientRuntime::protobuf_mini_dumper_get_readable(
    const ::google::protobuf::Message &msg) {
  std::string debug_string;
  // 16K is in bin of tcache in jemalloc, and MEDIUM_PAGE in mimalloc
  debug_string.reserve(16 * 1024);

  ::google::protobuf::TextFormat::Printer printer;
  printer.SetUseUtf8StringEscaping(true);
  // printer.SetExpandAny(true);
  printer.SetUseShortRepeatedPrimitives(true);
  printer.SetSingleLineMode(false);
  printer.SetTruncateStringFieldLongerThan(4096);
  printer.SetPrintMessageFieldsInIndexOrder(false);

  if (!printer.PrintToString(msg, &debug_string)) {
    // Handle the error, e.g., log it or append an error message
    debug_string += "... PrintToString failed";
  }

  // Old implementation will use COW and the new compiler will use NRVO here.
  return debug_string;
}

OrbitClientLoadSnapshot OrbitClientRuntime::make_default_load_snapshot() {
  double cpu_used = 0.0;
  double memory_used_mb = 0.0;

  do {
    uv_rusage_t current_usage;
    if (0 != uv_getrusage(&current_usage)) {
      break;
    }

    auto now = std::chrono::steady_clock::now();
    if (has_self_usage_sample_) {
      int64_t elapsed_us =
          std::chrono::duration_cast<std::chrono::microseconds>(now - last_self_usage_sample_timepoint_).count();
      if (elapsed_us > 0) {
        int64_t cpu_offset_us =
            get_total_process_cpu_time_us(current_usage) - get_total_process_cpu_time_us(last_self_rusage_);
        if (cpu_offset_us < 0) {
          cpu_offset_us = 0;
        }

        cpu_used = static_cast<double>(cpu_offset_us) / static_cast<double>(elapsed_us);
        last_self_cpu_used_ = cpu_used;
      }
    } else {
      has_self_usage_sample_ = true;
      last_self_cpu_used_ = 0.0;
      cpu_used = 0.0;
    }

    last_self_rusage_ = current_usage;
    last_self_usage_sample_timepoint_ = now;
  } while (false);

  size_t self_memory_rss = 0;
  if (0 == uv_resident_set_memory(&self_memory_rss)) {
    memory_used_mb = static_cast<double>(self_memory_rss) / (1024.0 * 1024.0);
  }

  return OrbitClientLoadSnapshot{cpu_used, memory_used_mb};
}

}  // namespace orbit_client_sdk

ORBIT_CLIENT_SDK_NAMESPACE_END
