#include "GSCOrbitSDK.h"

#include "DSP/BufferDiagnostics.h"
#include "Engine/NetDriver.h"
#include "Engine/World.h"
#include "GSCOrbitSDKFork.h"
#include "GenericPlatform/GenericPlatformMisc.h"
#include "HAL/PlatformOutputDevices.h"
#include "Misc/OutputDeviceFile.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "PrxTableManager.h"
#include "common/string_oprs.h"
#include "config/excel/config_manager.h"

#include "google/protobuf/stubs/common.h"

#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"

DEFINE_LOG_CATEGORY_STATIC(LogGSCOrbitSDK, Log, All);

#define LOCTEXT_NAMESPACE "FGSCOrbitSDK"

constexpr const char *kMapIdArgs = "--map_id";
constexpr const char *kStartTimeoutArgs = "--start_timeout";

namespace {
constexpr int32 GSCOrbitSDK_DefaultGameplayStartupTimeoutSeconds = 240;

static FString GSCOrbitSDK_NormalizeMapPackage(const FString &MapPath) {
  return UWorld::RemovePIEPrefix(FPackageName::ObjectPathToPackageName(MapPath));
}

/**
 * 初始化失败：记录原因后让进程立即停止。
 *
 * 不用 UE_LOG(Fatal)：Linux 上 Fatal 会 raise 一个 SIGSEGV 去触发 crash handler，
 * 外部看到的是"崩溃 + 调用栈"，真实原因（连不上 Agent、参数不对）反而被埋在一堆符号里。
 * 这里用 RequestExitWithStatus(force=true, 1) 直接退出：日志已经 flush，退出码非 0
 * 让外层知道不是正常结束，同时不会产出 crash 报告。
 */
static void GSCOrbitSDK_StopOnInitFailure(const FString &Reason) {
  UE_LOG(LogGSCOrbitSDK, Error, TEXT("[OrbitSDK] startup failed: %s"), *Reason);
  FGenericPlatformMisc::RequestExitWithStatus(/*bForce=*/true, /*ReturnCode=*/1, TEXT("GSCOrbitSDK::InitSDK"));
}

/**
 * 解析下发参数里的整数。
 *
 * 不用 std::stoi：这条链路上没有任何 catch，`find_custom_launch_argument` 在参数缺失时
 * 返回空串、在格式不匹配时原样返回标记，std::stoi 对这两种输入都会抛 invalid_argument，
 * 未捕获的异常直接 std::terminate——进程连一行诊断都留不下来。
 *
 * 改用 atfw 的 str2int：不抛异常，返回"解析停下的位置"，据此判断整串是否被吃完。
 * 它同时接受 0x 十六进制与 \ 八进制写法；参数值来自受控的下发端，多认几种写法没有歧义。
 */
static bool GSCOrbitSDK_ParseInt(const std::string &Input, int64_t &OutValue) {
  // str2int 内部是 out * 10 + digit，长串会溢出回绕成一个"看起来合法"的小数字，先按长度挡掉。
  if (Input.empty() || Input.size() > 18) {
    return false;
  }

  int64_t Parsed = 0;
  const char *End = atfw::util::string::str2int(Parsed, Input);
  // 完全没消费（首字符就不是数字）或没消费完（夹了非数字）都算非法。
  if (End == nullptr || *End != '\0') {
    return false;
  }

  OutValue = Parsed;
  return true;
}
}  // namespace

FGSCOrbitSDK &FGSCOrbitSDK::Get() { return FModuleManager::LoadModuleChecked<FGSCOrbitSDK>(TEXT("GSCOrbitSDK")); }

bool FGSCOrbitSDK::IsAvailable() { return FModuleManager::Get().IsModuleLoaded(TEXT("GSCOrbitSDK")); }

void FGSCOrbitSDK::StartupModule() { InitSDK(); }

void FGSCOrbitSDK::ShutdownModule() { DestroySdk(); }

void ConvertUECommandLineToMainArgs(std::vector<std::string> &buff_string, std::vector<char *> &buff_char,
                                    int32 &OutArgc, char **&OutArgv) {
  // 1. 获取命令行字符串
  FString FullCommandLine = FCommandLine::Get();
  std::string cmd = (TCHAR_TO_UTF8(*FullCommandLine));

  std::stringstream ss(cmd);
  std::string item;
  while (ss >> item) {
    // 跳过
    if (item.ends_with(".uproject")) {
      continue;
    }
    buff_string.push_back(item);
  }

  int argc = static_cast<int>(buff_string.size());
  // argv 必须是 char* 的数组，且最后一个元素应为 NULL
  for (auto &s : buff_string) {
    buff_char.push_back(&s[0]);  // 获取 string 内部缓冲区的指针
  }
  OutArgc = buff_char.size();
  OutArgv = buff_char.data();
}

int FGSCOrbitSDK::InitSDK() {
  if (bInitialized) {
    UE_LOG(LogGSCOrbitSDK, Warning,
           TEXT("[OrbitSDK] InitSDK ignored because Orbit runtime is already "
                "initialized"));
    return 0;
  }

  std::vector<std::string> buff_string;
  std::vector<char *> buff_char;
  int32 argc;
  char **argv;
  ConvertUECommandLineToMainArgs(buff_string, buff_char, argc, argv);
  if (argc == 0) {
    UE_LOG(LogGSCOrbitSDK, Log, TEXT("[OrbitSDK] Orbit not Enabled"));
    return 0;
  }

  int Result = ORBIT_CLIENT_SDK_NAMESPACE_ID::orbit_client_sdk_easy_api::init(
      argc, argv, std::string((TCHAR_TO_UTF8(*FPaths::ProjectContentDir()))) + "OrbitConfig/orbit_config.yaml", true,
      BuildCallbacks());
  if (Result != 0) {
    // 具体原因看紧邻的 "init rejected: ..." 那行：
    // -1..-6 来自 launch-argument 校验（缺 -id / --orbit-agent-endpoint / --orbit-client-id 等）；
    // -101..-110 来自 runtime 初始化，其中 -108 是 atapp init 失败（最常见的是连不上 Agent）。
    GSCOrbitSDK_StopOnInitFailure(FString::Printf(
        TEXT("Orbit SDK init returned %d (see the preceding \"init rejected\" log for the exact reason)"), Result));
    return Result;
  }
  if (!ORBIT_CLIENT_SDK_NAMESPACE_ID::orbit_client_sdk_easy_api::enabled()) {
    UE_LOG(LogGSCOrbitSDK, Log, TEXT("[OrbitSDK] Orbit not Enabled"));
    return 0;
  }
  // 获取第一个参数 第一个参数是默认地图名字
  if (argc < 1) {
    GSCOrbitSDK_StopOnInitFailure(TEXT("No map name provided in command line"));
    return -1;
  }
  MapPath = argv[0];
  UE_LOG(LogGSCOrbitSDK, Log, TEXT("[OrbitSDK] MapPath %s"), *FString(UTF8_TO_TCHAR(MapPath.c_str())));
  UE_LOG(LogGSCOrbitSDK, Log, TEXT("[OrbitSDK] Orbit runtime is initialized"));

  if (ORBIT_CLIENT_SDK_NAMESPACE_ID::orbit_client_sdk_easy_api::is_seed_process()) {
    UE_LOG(LogGSCOrbitSDK, Log,
           TEXT("[OrbitSDK] seed mode: notify_process_ready will run the fork "
                "flow"));
  }

  const std::string MapIdStr =
      ORBIT_CLIENT_SDK_NAMESPACE_ID::orbit_client_sdk_easy_api::find_custom_launch_argument(kMapIdArgs);

  int64_t ParsedMapId = 0;
  if (!GSCOrbitSDK_ParseInt(MapIdStr, ParsedMapId) || ParsedMapId <= 0 || ParsedMapId > MAX_int32) {
    GSCOrbitSDK_StopOnInitFailure(
        FString::Printf(TEXT("map_id missing or invalid: \"%s\""), *FString(UTF8_TO_TCHAR(MapIdStr.c_str()))));
    return -1;
  }
  MapId = static_cast<int32>(ParsedMapId);
  auto row = UPrxTableManager::GetPrxTableManager()->GetCurrentConfigGroup()->ExcelMapId.get_by_map_id(MapId);
  if (row == nullptr) {
    GSCOrbitSDK_StopOnInitFailure(FString::Printf(TEXT("map_id %d not found in table"), MapId));
    return -1;
  }
  EndGameTimeoutConfig = row->end_timeout();

  const FURL LaunchURL(nullptr, UTF8_TO_TCHAR(MapPath.c_str()), TRAVEL_Absolute);
  if (LaunchURL.Valid == 1 && LaunchURL.IsLocalInternal()) {
    LaunchMapPackage = GSCOrbitSDK_NormalizeMapPackage(LaunchURL.Map);
  }
  bWaitForGameplayReady =
      FCString::Strcmp(LaunchURL.GetOption(TEXT("OrbitWaitForGameplayReady="), TEXT("0")), TEXT("1")) == 0;
  bInitialized = true;
  TickerHandle = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateRaw(this, &FGSCOrbitSDK::Tick));
  PreLoadMapHandle = FCoreUObjectDelegates::PreLoadMap.AddRaw(this, &FGSCOrbitSDK::OnMapLoadStarted);
  PostLoadMapHandle = FCoreUObjectDelegates::PostLoadMapWithWorld.AddRaw(this, &FGSCOrbitSDK::OnMapLoadComplete);

  const std::string StartTimeoutStr =
      ORBIT_CLIENT_SDK_NAMESPACE_ID::orbit_client_sdk_easy_api::find_custom_launch_argument(kStartTimeoutArgs);
  if (!StartTimeoutStr.empty()) {
    int64_t ParsedStartTimeout = 0;
    if (GSCOrbitSDK_ParseInt(StartTimeoutStr, ParsedStartTimeout) && ParsedStartTimeout > 0 &&
        ParsedStartTimeout <= MAX_int32) {
      UE_LOG(LogTemp, Log, TEXT("[OrbitSDK] SetUp StartUp Timeout %d second"), static_cast<int32>(ParsedStartTimeout));
      StartUpTimeout = FDateTime::Now().ToUnixTimestamp() + static_cast<time_t>(ParsedStartTimeout);
    } else {
      // 超时是可选配置：值非法时不该让进程停摆，告警后落回默认值（由下面的分支补）。
      UE_LOG(LogTemp, Warning, TEXT("[OrbitSDK] --start_timeout is not a positive integer: \"%s\", ignored"),
             *FString(UTF8_TO_TCHAR(StartTimeoutStr.c_str())));
    }
  }
  if (!FPackageName::IsValidLongPackageName(LaunchMapPackage)) {
    FailStartup("Invalid launch map URL");
  } else if (bWaitForGameplayReady) {
    const FString ConfiguredMapPackage = GSCOrbitSDK_NormalizeMapPackage(UTF8_TO_TCHAR(row->path().c_str()));
    if (LaunchMapPackage != ConfiguredMapPackage) {
      UE_LOG(LogGSCOrbitSDK, Error, TEXT("[OrbitSDK] Launch map %s differs from map ID %d package %s"),
             *LaunchMapPackage, MapId, *ConfiguredMapPackage);
      FailStartup("Launch map does not match configured map ID");
    } else if (StartUpTimeout == 0) {
      StartUpTimeout = FDateTime::Now().ToUnixTimestamp() + GSCOrbitSDK_DefaultGameplayStartupTimeoutSeconds;
    }
  }
  return 0;
}

bool FGSCOrbitSDK::SdkEnabled() const { return ORBIT_CLIENT_SDK_NAMESPACE_ID::orbit_client_sdk_easy_api::enabled(); }

bool FGSCOrbitSDK::MatchesLaunchWorld(const UWorld &World) const {
  return bInitialized && !LaunchMapPackage.IsEmpty() &&
         GSCOrbitSDK_NormalizeMapPackage(World.GetOutermost()->GetName()) == LaunchMapPackage;
}

bool FGSCOrbitSDK::RequireGameplayReady(const UWorld &World) {
  if (!MatchesLaunchWorld(World)) {
    return false;
  }

  bWaitForGameplayReady = true;
  if (StartupState == EStartupState::Pending && StartUpTimeout == 0) {
    StartUpTimeout = FDateTime::Now().ToUnixTimestamp() + GSCOrbitSDK_DefaultGameplayStartupTimeoutSeconds;
  }
  return true;
}

void FGSCOrbitSDK::SetGameplayReady(UWorld &World) {
  if (bWaitForGameplayReady && StartupState == EStartupState::Pending && MatchesLaunchWorld(World)) {
    GameplayReadyWorld = &World;
    TryNotifyStartupReady();
  }
}

void FGSCOrbitSDK::FailGameplayStartup(const UWorld &World, const char *Reason) {
  if (bWaitForGameplayReady && MatchesLaunchWorld(World)) {
    FailStartup(Reason);
  }
}

bool FGSCOrbitSDK::CanAcceptPlayers() const {
  return !bWaitForGameplayReady || (bInitialized && StartupState == EStartupState::Ready);
}

void FGSCOrbitSDK::OnMapLoadStarted(const FString &MapPackage) {
  bLoadingStartupMap = bInitialized && bWaitForGameplayReady && StartupState == EStartupState::Pending &&
                      GSCOrbitSDK_NormalizeMapPackage(MapPackage) == LaunchMapPackage;
  if (bLoadingStartupMap && !FPackageName::DoesPackageExist(LaunchMapPackage)) {
    FailStartup("Startup map package is missing");
  }
}

void FGSCOrbitSDK::OnMapLoadComplete(UWorld *LoadedWorld) {
  if (bLoadingStartupMap && LoadedWorld == nullptr) {
    FailStartup("Startup map load failed");
  }
  bLoadingStartupMap = false;
  if (LoadedWorld == nullptr || StartupState != EStartupState::Pending || !MatchesLaunchWorld(*LoadedWorld)) {
    return;
  }

  LoadedStartupWorld = LoadedWorld;
  UE_LOG(LogGSCOrbitSDK, Log, TEXT("[OrbitSDK] Loaded startup map %s"), *LaunchMapPackage);
  TryNotifyStartupReady();
}

bool FGSCOrbitSDK::HasStartupTimedOut() const {
  return StartUpTimeout != 0 && FDateTime::Now().ToUnixTimestamp() >= StartUpTimeout;
}

void FGSCOrbitSDK::TryNotifyStartupReady() {
  UWorld *World = LoadedStartupWorld.Get();
  if (StartupState != EStartupState::Pending || World == nullptr ||
      (bWaitForGameplayReady && GameplayReadyWorld.Get() != World)) {
    return;
  }
  if (HasStartupTimedOut()) {
    FailStartup("Startup Timeout");
    return;
  }

  const UNetDriver *NetDriver = World->GetNetDriver();
  if (NetDriver == nullptr || !NetDriver->LocalAddr.IsValid()) {
    if (bWaitForGameplayReady) {
      FailStartup("Startup map has no listening net driver");
    } else {
      UE_LOG(LogGSCOrbitSDK, Error, TEXT("[OrbitSDK] Startup map loaded without a valid net driver"));
    }
    return;
  }

  const int32 Port = NetDriver->LocalAddr->GetPort();
  UE_LOG(LogGSCOrbitSDK, Log, TEXT("[OrbitSDK] Start With Port: %d"), Port);
  if (NotifyProcessReady(Port) != 0) {
    FailStartup("Startup Notify Error");
    return;
  }
  StartupState = EStartupState::Ready;
  StartUpTimeout = 0;
}

void FGSCOrbitSDK::FailStartup(const char *Reason) {
  if (StartupState != EStartupState::Pending) {
    return;
  }

  StartupState = EStartupState::Failed;
  StartUpTimeout = 0;
  if (EndGame(Reason) != 0 && bWaitForGameplayReady) {
    Shutdown();
  }
}

void FGSCOrbitSDK::DestroySdk() {
  FCoreUObjectDelegates::PreLoadMap.Remove(PreLoadMapHandle);
  FCoreUObjectDelegates::PostLoadMapWithWorld.Remove(PostLoadMapHandle);
  if (TickerHandle.IsValid()) {
    FTSTicker::GetCoreTicker().RemoveTicker(TickerHandle);
  }

  if (!bInitialized) {
    return;
  }

  ORBIT_CLIENT_SDK_NAMESPACE_ID::orbit_client_sdk_easy_api::request_end(atfw::orbit::EN_CLIENT_EXIT_REASON_NORMAL, 0);
  if (bInitialized) {
    UE_LOG(LogGSCOrbitSDK, Warning, TEXT("[OrbitSDK] Orbit runtime shutdown did not finish before timeout"));
    bInitialized = false;
  }
}

int32 FGSCOrbitSDK::NotifyProcessReady(int32_t port, const std::string &CustomData) {
  if (bWaitForGameplayReady && (StartupState == EStartupState::Failed || !GameplayReadyWorld.IsValid() ||
                               LoadedStartupWorld.Get() != GameplayReadyWorld.Get())) {
    return atfw::orbit::EN_ORBIT_ERROR_CODE_PARAM_ERROR;
  }
  return ORBIT_CLIENT_SDK_NAMESPACE_ID::orbit_client_sdk_easy_api::notify_process_ready(port, CustomData);
}

bool FGSCOrbitSDK::IsSeedProcess() {
  return FGSCOrbitSDKFork::IsSeedProcess();
}

void FGSCOrbitSDK::SetBeforeForkCallback(FGSCOrbitSDKFork::FGSCOrbitForkPhaseCallback Callback) {
  ForkData.BeforeForkCallback = MoveTemp(Callback);
  UE_LOG(LogGSCOrbitSDK, Log, TEXT("[DsFork] BeforeFork callback %s"), Callback ? TEXT("registered") : TEXT("cleared"));
}

void FGSCOrbitSDK::SetAfterForkCallback(FGSCOrbitSDKFork::FGSCOrbitForkPhaseCallback Callback) {
  ForkData.AfterForkCallback = MoveTemp(Callback);
  UE_LOG(LogGSCOrbitSDK, Log, TEXT("[DsFork] AfterFork callback %s"), Callback ? TEXT("registered") : TEXT("cleared"));
}

void FGSCOrbitSDK::SetOnEndGame(std::function<void()> onEndGame) { onEndGameCallback = onEndGame; }

int32 FGSCOrbitSDK::EndGame(const std::string &CustomData) {
  UE_LOG(LogTemp, Warning, TEXT("[OrbitSDK] EndGame with: %s"), *FString(UTF8_TO_TCHAR(CustomData.c_str())));
  if (onEndGameCallback) {
    onEndGameCallback();
  }
  return ORBIT_CLIENT_SDK_NAMESPACE_ID::orbit_client_sdk_easy_api::request_end(
      atfw::orbit::EN_CLIENT_EXIT_REASON_NORMAL, 0, CustomData);
}

bool FGSCOrbitSDK::Tick(float DeltaTime) {
  if (!bInitialized) {
    return false;
  }
  ORBIT_CLIENT_SDK_NAMESPACE_ID::orbit_client_sdk_easy_api::tick();
  if (HasStartupTimedOut()) {
    FailStartup("Startup Timeout");
    return true;
  }
  if (EndGameTimeout != 0 && FDateTime::Now().ToUnixTimestamp() > EndGameTimeout) {
    EndGameTimeout = 0;
    UE_LOG(LogGSCOrbitSDK, Warning, TEXT("[OrbitSDK] Orbit EndGame Timeout, End"));
    EndGame("Startup Timeout");
    return true;
  }
  ForkData.tick();

  // fork 出来的子进程：第一帧结束后才允许启动 http 线程（Curl 的约定），
  // CSV 的处理线程策略也在同一时机重建。非子进程内部直接返回。
  ForkData.RunPostForkEndOfFrame();

  // fork 前关掉的任务图：子进程在 RebaseAfterFork 里恢复；
  // seed 侧如果阻塞等待已结束（fork 失败或退出）仍在跑，就这里补回来。
  // 等待期间 Tick 不会返回，所以不会在错误时机提前启动。
  if (FGSCOrbitSDKFork::IsSeedProcess()) {
    ForkData.EnsureTaskGraphRunning();
  }

  return true;
}

int32 FGSCOrbitSDK::GetMapId() const { return MapId; }

ORBIT_CLIENT_SDK_NAMESPACE_ID::orbit_client_sdk::OrbitClientCallbacks FGSCOrbitSDK::BuildCallbacks() {
  ORBIT_CLIENT_SDK_NAMESPACE_ID::orbit_client_sdk::OrbitClientCallbacks CombinedCallbacks;
  CombinedCallbacks.on_log = [](const ORBIT_CLIENT_SDK_NAMESPACE_ID::orbit_client_sdk::OrbitClientLogRecord &Record) {
    HandleOrbitLog(Record);
  };
  CombinedCallbacks.on_request_stop = [this]() {
    bInitialized = false;
    Shutdown();
  };
  CombinedCallbacks.on_forward_to_client = nullptr;
  CombinedCallbacks.on_before_fork = [this]() { return ForkData.RunBeforeForkPhase(); };
  CombinedCallbacks.on_seed_waiting_tick = [this]() { ForkData.RunSeedWaitingTick(); };
  CombinedCallbacks.on_pre_fork = [this]() { ForkData.RunPreForkHook(); };
  CombinedCallbacks.on_after_fork_once = [this](const google::protobuf::Map<std::string, std::string> &) -> int32 {
    // 一次性准备：解析下发参数 → 低层修复（子进程标记、GMalloc、线程 ID）→ 接管日志 → 重建线程。
    // 返回 0 才算 fork 成功，不能把 bool 直接返回（true 会被当成失败）。
    // 失败时只回报错误码：SDK 内部会走 request_end 收尾，接入层不做退出动作。
    const int32 Result = ForkData.OnAfterForkOnce(
        ORBIT_CLIENT_SDK_NAMESPACE_ID::orbit_client_sdk_easy_api::get_custom_launch_arguments());
    if (Result != 0) {
      UE_LOG(LogGSCOrbitSDK, Error, TEXT("[DsFork] after_fork_once failed, sdk will end this child"));
      return -1;
    }
    return 0;
  };
  CombinedCallbacks.on_after_fork_tick = [this](const google::protobuf::Map<std::string, std::string> &child_data) {
    const int32 Result = ForkData.RunAfterForkPhase(child_data);
    if (Result < 0) {
      // 重绑/监听/业务阶段任一失败都意味着这个进程无法对外服务：只回报错误码，
      // SDK 内部会走 request_end 收尾。
      UE_LOG(LogGSCOrbitSDK, Error, TEXT("[DsFork] after_fork failed, sdk will end this child"));
    }
    return Result;
  };
  CombinedCallbacks.on_start_client = [this](const std::string &client_id,
                                             const google::protobuf::Map<std::string, std::string> &custom_data) {
    UE_LOG(LogTemp, Log, TEXT("[OrbitSDK] StartClient %s"), *FString(UTF8_TO_TCHAR(client_id.c_str())));
    auto LogNameIter = custom_data.find("log_name");
    if (LogNameIter != custom_data.end()) {
      const FString FinalLogName = FString(UTF8_TO_TCHAR(LogNameIter->second.c_str()));

      // fork 出来的子进程：日志在 on_after_fork_once 里就已经指向最终文件了，
      // 正常情况下这里的名字和 fork 参数一致，RenameForkLogFile 直接返回。
      // 万一 Agent 下发的名字不同，也只动自己那份文件。
      if (ForkData.IsForkLogReady()) {
        ForkData.RenameForkLogFile(FinalLogName);
      } else {
        // 非 fork 的普通进程（直接拉起的 DS）：启动时用的是默认日志名，
        // 拿到 log_name 后把文件改名再重新挂一个设备。
        FOutputDeviceFile *OldOutputDevice = static_cast<FOutputDeviceFile *>(FPlatformOutputDevices::GetLog());
        if (OldOutputDevice) {
          // 1. 直接从 OutputDevice
          // 获取当前实际生效的完整路径（即使之前被修改过也能准确拿到）
          FString CurrentFullPath = OldOutputDevice->GetFilename();
          if (CurrentFullPath.IsEmpty()) {
            return;
          }

          // 2.
          // 提取当前所在的目录（不包含文件名），并与新文件名拼接，确保目录完全不变
          FString CurrentDirectory = FPaths::GetPath(CurrentFullPath);
          FString NewFullPath = FPaths::Combine(CurrentDirectory, FString(UTF8_TO_TCHAR(LogNameIter->second.c_str())));
          // 如果新旧路径完全一致，直接返回
          if (CurrentFullPath == NewFullPath) {
            return;
          }

          // 3. 刷新并释放当前文件占用句柄
          OldOutputDevice->Flush();
          if (GLog) {
            GLog->RemoveOutputDevice(OldOutputDevice);
          }
          OldOutputDevice->TearDown();

          // 3. 在同目录下重命名旧日志文件（保留原内容）
          IFileManager &FileManager = IFileManager::Get();
          if (FileManager.FileExists(*CurrentFullPath)) {
            if (!FileManager.Move(*NewFullPath, *CurrentFullPath,
                                  /*bReplace=*/true)) {
              // 如果重命名失败，恢复旧设备
              OldOutputDevice->SetFilename(*CurrentFullPath);
              if (GLog) {
                GLog->AddOutputDevice(OldOutputDevice);
              }
              return;
            }
          }
          // 4. 创建新的 FOutputDeviceFile：bDisableBackup =
          // true（不备份），bAppendIfExists = true（直接追加到旧内容末尾）
          FOutputDeviceFile *NewOutputDevice = new FOutputDeviceFile(*NewFullPath,
                                                                     /*bDisableBackup=*/true,
                                                                     /*bAppendIfExists=*/true);
          if (GLog) {
            GLog->AddOutputDevice(NewOutputDevice);
          }
        }
      }
    }

    if (EndGameTimeoutConfig != 0) {
      EndGameTimeout = FDateTime::Now().ToUnixTimestamp() + EndGameTimeoutConfig;
      UE_LOG(LogTemp, Log, TEXT("[OrbitSDK] EndGameTimeout: %llu"), EndGameTimeout);
    }
  };
  return CombinedCallbacks;
}

void FGSCOrbitSDK::HandleOrbitLog(const ORBIT_CLIENT_SDK_NAMESPACE_ID::orbit_client_sdk::OrbitClientLogRecord &Record) {
  auto CategoryConv = StringCast<TCHAR>((const UTF8CHAR *)Record.category.data());
  auto MessageConv = StringCast<TCHAR>((const UTF8CHAR *)Record.message.data());
  const TCHAR *Category = CategoryConv.Get();
  const TCHAR *Message = MessageConv.Get();

  switch (Record.level) {
    case ORBIT_CLIENT_SDK_NAMESPACE_ID::orbit_client_sdk::OrbitClientLogLevel::kDebug:
    case ORBIT_CLIENT_SDK_NAMESPACE_ID::orbit_client_sdk::OrbitClientLogLevel::kInfo:
      UE_LOG(LogGSCOrbitSDK, Display, TEXT("[OrbitSDK][%s:%d]%s"), Category, Record.line_number, Message);
      break;
    case ORBIT_CLIENT_SDK_NAMESPACE_ID::orbit_client_sdk::OrbitClientLogLevel::kWarning:
      UE_LOG(LogGSCOrbitSDK, Warning, TEXT("[OrbitSDK][%s:%d]%s"), Category, Record.line_number, Message);
      break;
    case ORBIT_CLIENT_SDK_NAMESPACE_ID::orbit_client_sdk::OrbitClientLogLevel::kError:
    default:
      UE_LOG(LogGSCOrbitSDK, Error, TEXT("[OrbitSDK][%s:%d]%s"), Category, Record.line_number, Message);
      break;
  }
}

void FGSCOrbitSDK::Shutdown() {
  // 调用优雅退出
  FGenericPlatformMisc::RequestExit(false);
}

#undef LOCTEXT_NAMESPACE

IMPLEMENT_MODULE(FGSCOrbitSDK, GSCOrbitSDK)
