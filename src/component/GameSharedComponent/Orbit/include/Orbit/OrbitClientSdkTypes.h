// Copyright 2026 atframework

#pragma once

#include <Orbit/OrbitConfig.h>

#include <nostd/string_view.h>

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <protocol/common/orbit.common.pb.h>
#include <protocol/pbdesc/client_service.pb.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

ORBIT_CLIENT_SDK_NAMESPACE_BEGIN

namespace orbit_client_sdk {

enum class OrbitClientLogLevel : uint8_t { kDebug = 0, kInfo = 1, kWarning = 2, kError = 3 };

enum class OrbitClientRuntimeState : uint8_t {
  kIdle = 0,
  kConnecting = 1,
  kConnected = 2,
  kRunning = 3,
  kStopping = 4,
  kStopped = 5,
};

struct OrbitClientLoadSnapshot {
  double cpu_used = 0;
  double memory_used_mb = 0;
};

struct OrbitClientOptions {
  std::string client_id;
  // Agent 拉起进程时分配的通信标识，进程存活期内不变；Client 与 Agent
  // 之间的报文都用它
  uint64_t client_instance_id = 0;
  std::string agent_endpoint;
  // Agent 实例唯一标识，随启动参数下发；心跳响应里的值不一致说明 Agent 已重启
  std::string agent_instance_id;
  // 未被 start_client 认领时，多久收不到心跳响应就自行退出；<=0 时取 3
  // 个心跳周期
  time_t agent_alive_timeout_second = 0;
  time_t heartbeat_interval_second = 5;
  std::vector<std::string> config_env;
  std::vector<std::string> custom_launch_arguments;
  std::string config_path;
  bool seed_mode = false;
  // 所有请求会被转入IO线程 所有回调会在主动Tick时调用
  bool io_thread = false;
};

struct OrbitClientRequestOptions {
  bool reliable = false;
  int32_t retry_times = 0;
  time_t timeout_second = 4;
  // 不参与 request_end 的收尾等待（例如周期心跳，不应该阻塞退出）
  bool not_count_in_shutdown_wait = false;
};

struct OrbitClientLogRecord {
  OrbitClientLogLevel level = OrbitClientLogLevel::kInfo;
  const char *file_name = nullptr;
  int line_number = 0;
  ::atframework::util::nostd::string_view category;
  ::atframework::util::nostd::string_view message;
};

using OrbitClientLogCallback = std::function<void(const OrbitClientLogRecord &record)>;
using OrbitClientMessageCallback = std::function<void(const std::string &payload)>;
using OrbitClientStopCallback = std::function<void()>;
using OrbitClientSeedWaitingTickCallback = std::function<void()>;
// fork() 系统调用前最后一次回调，运行在种子进程里、紧跟 fork 之前。
// 只允许做"必须发生在 fork 前一瞬间"的低层动作（刷缓冲、停线程、清分配器缓存），
// 不要在这里阻塞或再做高层业务逻辑。
using OrbitClientPreForkCallback = std::function<void()>;
// Fork 阶段回调：>0 表示还没完成（SDK 继续轮询），==0 成功，<0 失败
using OrbitClientBeforeForkPhaseCallback = std::function<int32_t()>;
using OrbitClientAfterForkPhaseCallback =
    std::function<int32_t(const google::protobuf::Map<std::string, std::string> &custom_data)>;
// 收到 Agent 的 start_client：调用方上报 Ready 且被接受后，Agent
// 一定会下发该通知， 此时进程真正可用，可以开始对外服务；client_id
// 为空表示沿用拉起时下发的值
using OrbitClientStartCallback = std::function<void(
    const std::string &client_id, const google::protobuf::Map<std::string, std::string> &custom_data)>;

template <class TResponse>
using OrbitClientRpcCallback = std::function<void(int32_t, const TResponse &response)>;

struct OrbitClientCallbacks {
  // 日志接口 io_thread True 时 on_log !!需要线程安全!!
  OrbitClientLogCallback on_log = nullptr;
  // 主动Stop调用接口 需要调用方准备退出自身
  OrbitClientStopCallback on_request_stop = nullptr;
  // 接收到转发协议
  OrbitClientMessageCallback on_forward_to_client = nullptr;
  // 接收到 start_client io_thread True 时会回到调用线程
  // 普通启动与预启动认领统一：只要进程真正可用就会回调，调用方不需要区分是否预启动
  OrbitClientStartCallback on_start_client = nullptr;

  // 等待Fork时需要注册的Tick回调
  OrbitClientSeedWaitingTickCallback on_seed_waiting_tick = nullptr;

  // fork() 前一刻的回调（种子进程），见 OrbitClientPreForkCallback 的约定
  OrbitClientPreForkCallback on_pre_fork = nullptr;

  OrbitClientBeforeForkPhaseCallback on_before_fork = nullptr;
  // fork后立刻调用一次
  OrbitClientAfterForkPhaseCallback on_after_fork_once = nullptr;
  // fork后底层连接建立后持续调用
  OrbitClientAfterForkPhaseCallback on_after_fork_tick = nullptr;
};

}  // namespace orbit_client_sdk

ORBIT_CLIENT_SDK_NAMESPACE_END
