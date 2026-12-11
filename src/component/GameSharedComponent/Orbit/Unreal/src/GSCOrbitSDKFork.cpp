#include "GSCOrbitSDKFork.h"
#include "GSCOrbitSDK.h"

#include "Async/Fundamental/Scheduler.h"
#include "Async/TaskGraphInterfaces.h"
#include "Containers/StringConv.h"
#include "CoreGlobals.h"
#include "Engine/Engine.h"
#include "Engine/LevelStreaming.h"
#include "Engine/NetDriver.h"
#include "Engine/World.h"
#include "GenericPlatform/GenericPlatformMisc.h"
#include "HAL/IConsoleManager.h"
#include "HAL/MemoryBase.h"
#include "HAL/PlatformMemory.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformOutputDevices.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "HAL/ThreadManager.h"
#include "HAL/UnrealMemory.h"
#include "HttpManager.h"
#include "HttpModule.h"
#include "Misc/CoreDelegates.h"
#include "Misc/FileHelper.h"
#include "Misc/Fork.h"
#include "HAL/FileManager.h"
#include "Misc/OutputDeviceFile.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "NavigationSystem.h"
#include "ProfilingDebugging/CsvProfiler.h"
#include "ProfilingDebugging/TraceAuxiliary.h"
#include "Stats/Stats.h"
#include "TimerManager.h"
#include "UObject/UObjectArray.h"
#include "UObject/UObjectGlobals.h"
#include "WorldPartition/WorldPartitionSubsystem.h"

#include <cerrno>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#if PLATFORM_LINUX
#  include "Unix/UnixPlatformTLS.h"

#  include <fcntl.h>
#  include <sys/prctl.h>
#  include <unistd.h>
#endif

DEFINE_LOG_CATEGORY_STATIC(LogGSCOrbitSDKFork, Log, All);

namespace {
/** 大小写不敏感地比较参数名。 */
static bool GSCOrbitSDKFork_ArgEquals(const std::string &Key, const char *Expected) {
  if (Expected == nullptr) {
    return false;
  }

  const size_t Length = std::strlen(Expected);
  if (Key.size() != Length) {
    return false;
  }

  for (size_t Index = 0; Index < Length; ++Index) {
    const int Left = std::tolower(static_cast<unsigned char>(Key[Index]));
    const int Right = std::tolower(static_cast<unsigned char>(Expected[Index]));
    if (Left != Right) {
      return false;
    }
  }
  return true;
}

/** 解析监听端口；0 表示由系统分配，超出 0..65535 视为非法。 */
static bool GSCOrbitSDKFork_TryParsePort(const std::string &Input, int32 &OutPort) {
  if (Input.empty()) {
    return false;
  }

  errno = 0;
  char *EndPtr = nullptr;
  const long Parsed = std::strtol(Input.c_str(), &EndPtr, 10);
  if (errno != 0 || EndPtr == nullptr || *EndPtr != '\0') {
    return false;
  }

  if (Parsed < 0 || Parsed > 65535) {
    return false;
  }

  OutPort = static_cast<int32>(Parsed);
  return true;
}

/** 定期内存上报的间隔与上次上报时刻（文件内状态，两条 tick 路径共用）。 */
constexpr double GSCOrbitSDKFork_MemoryReportIntervalSeconds = 30.0;
double GSCOrbitSDKFork_LastMemoryReportSeconds = 0.0;

/** 种子阻塞等待期间主动落盘的间隔与上次落盘时刻。 */
constexpr double GSCOrbitSDKFork_WaitingFlushIntervalSeconds = 1.0;
double GSCOrbitSDKFork_LastWaitingFlushSeconds = 0.0;

/**
 * 种子 fork 过多少个孩子。
 *
 * fork 前一刻自增，fork 之后子进程读到的就是自己的序号——父子共享地址空间的那一瞬
 * 是这个信息唯一能带过去的途径（fork 请求本身不带序号）。
 */
uint16 GSCOrbitSDKFork_ChildSerial = 0;

/** prctl(PR_SET_NAME) 只接受 16 字节（含结尾 0），超出部分会被内核直接截断。 */
constexpr int32 GSCOrbitSDKFork_MaxProcessNameBytes = 15;

/** HTTP 是否已经在 fork 前停过（子进程里只允许 OnAfterFork 一次）。 */
bool GSCOrbitSDKFork_HttpStoppedForFork = false;

/**
 * 取 HTTP 管理器；模块没加载（纯客户端/工具进程）时返回 nullptr。
 *
 * 不能直接用 FHttpModule::Get()：它会顺手把模块加载起来，而 fork 前后加载模块
 * 会引入新的线程与内存，正是我们要避免的。
 */
FHttpManager *GSCOrbitSDKFork_GetHttpManager() {
  if (!FModuleManager::Get().IsModuleLoaded(TEXT("HTTP"))) {
    return nullptr;
  }
  return &FHttpModule::Get().GetHttpManager();
}

/**
 * fork 前通知 HTTP：flush 在途请求并停掉 curl 线程。
 *
 * 不停的话，子进程会继承一个"线程对象存在但真实线程不存在"的状态，
 * 任何一次请求都会写进一个永远没人消费的队列。
 */
void GSCOrbitSDKFork_HttpBeforeFork() {
  if (FHttpManager *HttpManager = GSCOrbitSDKFork_GetHttpManager()) {
    HttpManager->OnBeforeFork();
    GSCOrbitSDKFork_HttpStoppedForFork = true;
  }
}

/** 子进程侧重建 curl；线程要不要立刻起由 SupportsMultithreadingPostFork 决定。 */
void GSCOrbitSDKFork_HttpAfterFork() {
  // 只有"fork 前确实停过"才需要恢复：没停过就 InitCurl 会重复初始化 libcurl 的全局状态。
  if (!GSCOrbitSDKFork_HttpStoppedForFork) {
    return;
  }
  if (FHttpManager *HttpManager = GSCOrbitSDKFork_GetHttpManager()) {
    HttpManager->OnAfterFork();
  }
}

/** 子进程第一帧结束后才允许启动 http 线程（Curl 的约定）。 */
void GSCOrbitSDKFork_HttpEndFramePostFork() {
  // 同上：没走过 OnBeforeFork 就不能走 OnEndFramePostFork，否则会对一个还在跑的
  // http 线程再 StartThread 一次（多出一个线程、事件循环被重建）。
  if (!GSCOrbitSDKFork_HttpStoppedForFork) {
    return;
  }
  if (FHttpManager *HttpManager = GSCOrbitSDKFork_GetHttpManager()) {
    HttpManager->OnEndFramePostFork();
  }
}

/**
 * 读 /proc 下的文件。
 *
 * procfs 的 st_size 恒为 0，FFileHelper::LoadFileToString 会把它当成空文件，
 * 所以这里直接 open + read 循环，不依赖文件大小。
 */
static bool GSCOrbitSDKFork_ReadProcFile(const ANSICHAR *Path, FString &OutContent) {
#if PLATFORM_LINUX
  if (Path == nullptr) {
    return false;
  }

  const int32 Fd = ::open(Path, O_RDONLY);
  if (Fd < 0) {
    return false;
  }

  TArray<ANSICHAR> Raw;
  Raw.Reserve(4096);

  ANSICHAR Buffer[4096];
  ssize_t ReadBytes = 0;
  while ((ReadBytes = ::read(Fd, Buffer, sizeof(Buffer))) > 0) {
    Raw.Append(Buffer, static_cast<int32>(ReadBytes));
  }
  ::close(Fd);

  if (Raw.Num() == 0) {
    return false;
  }

  FUTF8ToTCHAR Converter(Raw.GetData(), Raw.Num());
  OutContent = FString(Converter.Length(), Converter.Get());
  return true;
#else
  (void)Path;
  (void)OutContent;
  return false;
#endif
}

/**
 * 按整行匹配 "Key:" 再取后面的 kB 数值。
 *
 * 不能直接在全文里找子串：`SwapPss:` 里含 `Pss:`，顺序稍有变化就会取错字段。
 */
static bool GSCOrbitSDKFork_ParseSmapsLineKB(const FString &Content, const TCHAR *Key, uint64 &OutKB) {
  if (Key == nullptr) {
    return false;
  }

  const FString Prefix = FString::Printf(TEXT("%s:"), Key);
  int32 LineBegin = 0;
  while (LineBegin < Content.Len()) {
    int32 LineEnd = Content.Find(TEXT("\n"), ESearchCase::CaseSensitive, ESearchDir::FromStart, LineBegin);
    if (LineEnd == INDEX_NONE) {
      LineEnd = Content.Len();
    }

    FString Line = Content.Mid(LineBegin, LineEnd - LineBegin);
    Line.TrimStartAndEndInline();

    if (Line.StartsWith(Prefix, ESearchCase::CaseSensitive)) {
      int32 Cursor = Prefix.Len();
      while (Cursor < Line.Len() && FChar::IsWhitespace(Line[Cursor])) {
        ++Cursor;
      }

      const int32 NumberBegin = Cursor;
      while (Cursor < Line.Len() && FChar::IsDigit(Line[Cursor])) {
        ++Cursor;
      }

      if (Cursor == NumberBegin) {
        return false;
      }

      OutKB = FCString::Strtoui64(*Line.Mid(NumberBegin, Cursor - NumberBegin), nullptr, 10);
      return true;
    }

    LineBegin = LineEnd + 1;
  }

  return false;
}
}  // namespace

const TCHAR *FGSCOrbitSDKFork::GetGateName(EPrxForkGate Gate) {
  switch (Gate) {
    case EPrxForkGate::WorldBegunPlay:
      return TEXT("WorldBegunPlay");
    case EPrxForkGate::StreamingComplete:
      return TEXT("StreamingComplete");
    case EPrxForkGate::AsyncLoadingDrained:
      return TEXT("AsyncLoadingDrained");
    case EPrxForkGate::PhysicsReady:
      return TEXT("PhysicsReady");
    case EPrxForkGate::NavigationReady:
      return TEXT("NavigationReady");
    default:
      return TEXT("Unknown");
  }
}

FString FPrxForkWarmupReport::ToLogString() const {
  FString Result = FString::Printf(TEXT("finished=%d succeeded=%d elapsed=%.2fs"), bFinished ? 1 : 0,
                                   bSucceeded ? 1 : 0, ElapsedSeconds);

  for (const FPrxForkGateStatus &Status : Gates) {
    Result += FString::Printf(TEXT(" [%s:%s %.2fs]"), FGSCOrbitSDKFork::GetGateName(Status.Gate),
                              Status.bPassed ? TEXT("ok") : TEXT("pending"), Status.WaitedSeconds);
  }

  if (!bSucceeded && FailedGate != EPrxForkGate::Count) {
    Result += FString::Printf(TEXT(" failed_gate=%s"), FGSCOrbitSDKFork::GetGateName(FailedGate));
  }
  return Result;
}

FString FPrxForkQuiesceReport::ToLogString() const {
  return FString::Printf(TEXT("netdriver=%d async_drained=%d gc=%d trim=%d "
                              "stats=%d taskgraph=%d threads=%d"),
                         bNetDriverDestroyed ? 1 : 0, bAsyncLoadingDrained ? 1 : 0, bGCPerformed ? 1 : 0,
                         bAllocatorTrimmed ? 1 : 0, bStatsThreadStopped ? 1 : 0, bTaskGraphStopped ? 1 : 0,
                         AliveThreadCount);
}

FString FPrxForkMemorySnapshot::ToLogString() const {
  return FString::Printf(
      TEXT("valid=%d pss_kb=%llu uss_kb=%llu private_dirty_kb=%llu private_clean_kb=%llu shared_kb=%llu rss_kb=%llu "
           "uobjects=%d"),
      bValid ? 1 : 0, PssKB, GetUssKB(), PrivateDirtyKB, PrivateCleanKB, SharedCleanKB + SharedDirtyKB, RssKB,
      UObjectCount);
}

void FGSCOrbitSDKFork::tick() {
  // 正常运行期（含 fork 出来的子进程）由帧循环驱动；种子阻塞期间走 RunSeedWaitingTick
  MaybeReportMemory();

  if (bWarmingUp) {
    TickWarmup();
  }
}

void FGSCOrbitSDKFork::MaybeReportMemory() {
  const double Now = FPlatformTime::Seconds();
  if (GSCOrbitSDKFork_LastMemoryReportSeconds != 0.0 &&
      Now - GSCOrbitSDKFork_LastMemoryReportSeconds < GSCOrbitSDKFork_MemoryReportIntervalSeconds) {
    return;
  }
  GSCOrbitSDKFork_LastMemoryReportSeconds = Now;

  // 子进程单独打标签，方便在同一份日志里按进程分组比较
  const TCHAR *Phase = FForkProcessHelper::IsForkedChildProcess() ? TEXT("periodic_child") : TEXT("periodic");
  LogMemorySnapshot(Phase);
}

void FGSCOrbitSDKFork::ConvertCustomArgs(const std::vector<std::string> &custom_args) {
  // 兜底值：没有下发就按"端口由系统分配、日志不切"处理
  ListenPort = 0;
  LogName.Reset();

  for (size_t Index = 0; Index < custom_args.size(); ++Index) {
    if (custom_args[Index].empty()) {
      continue;
    }

    // 先拆开 "-Key=Value" / "-Key:Value"，剩下纯 key；没有内联值时再取下一个 token。
    // 注意：这里不能用 find_first_of，它按字符集匹配，"-Port" 会命中任何含 P/o/r/t 的 token。
    std::string Key = custom_args[Index];
    std::string Value;
    bool bHasInlineValue = false;
    const size_t SeparatorPos = Key.find_first_of("=:");
    if (SeparatorPos != std::string::npos) {
      Value = Key.substr(SeparatorPos + 1);
      Key.erase(SeparatorPos);
      bHasInlineValue = true;
    }

    // 去掉前导 '-'，同时兼容 -Key 与 --Key
    const size_t KeyBegin = Key.find_first_not_of('-');
    if (KeyBegin == std::string::npos) {
      continue;
    }
    Key.erase(0, KeyBegin);

    const bool bIsPort = GSCOrbitSDKFork_ArgEquals(Key, "port");
    const bool bIsLogName = GSCOrbitSDKFork_ArgEquals(Key, "log") || GSCOrbitSDKFork_ArgEquals(Key, "log_name") ||
                            GSCOrbitSDKFork_ArgEquals(Key, "logname");
    if (!bIsPort && !bIsLogName) {
      continue;
    }

    if (!bHasInlineValue && Index + 1 < custom_args.size()) {
      const std::string &Next = custom_args[Index + 1];
      // 下一个 token 仍是开关时，说明本项没有值
      if (!Next.empty() && Next[0] != '-') {
        Value = Next;
        ++Index;
      }
    }

    if (Value.empty()) {
      UE_LOG(LogGSCOrbitSDKFork, Warning, TEXT("[DsFork] custom args: %hs has no value"), Key.c_str());
      continue;
    }

    if (bIsPort) {
      int32 ParsedPort = 0;
      if (GSCOrbitSDKFork_TryParsePort(Value, ParsedPort)) {
        ListenPort = ParsedPort;
      } else {
        UE_LOG(LogGSCOrbitSDKFork, Warning, TEXT("[DsFork] custom args: invalid port '%hs'"), Value.c_str());
      }
      continue;
    }

    LogName = FString(UTF8_TO_TCHAR(Value.c_str()));
  }
}

int32 FGSCOrbitSDKFork::RunBeforeForkPhase() {
  // 由 SDK 的外部 tick 逐帧调用。基础流程：引擎 gate → 业务回调 → 收敛。
  if (BeforeState == EPrxForkBeforeState::Done) {
    return 0;
  }

  if (BeforeState == EPrxForkBeforeState::Idle) {
    // 多线程 seed 直接拒绝：fork 时只要有其它线程持有 malloc 的 per-thread 缓存，
    // GMalloc->OnPostFork() 的自检就会在子进程里 Fatal（Binned2 的
    // CheckThreadFreeBlockListsForFork）。与其让子进程崩在半路，不如在种子这里报错
    // 退出，由 Agent 重新拉起一个 -nothreading 的种子。
    if (FPlatformProcess::SupportsMultithreading()) {
      UE_LOG(LogGSCOrbitSDKFork, Error,
             TEXT("[DsFork] before_fork refused: seed is running multithreaded. Launch the seed with -nothreading "
                  "(and -PostForkThreading) so the child can be rebuilt with threads after fork"));
      BeforeState = EPrxForkBeforeState::Done;
      return -1;
    }

    UWorld *World = ResolveFlowWorld();
    if (World == nullptr) {
      UE_LOG(LogGSCOrbitSDKFork, Error, TEXT("[DsFork] before_fork aborted: no game world"));
      BeforeState = EPrxForkBeforeState::Done;
      return -1;
    }

    FlowWorld = World;
    AfterState = EPrxForkAfterState::Idle;
    bRebasedAfterFork = false;

    FPrxForkWarmupOptions Options;
    Options.GateTimeoutSeconds = 60.0f;
    // 这个时间点世界未必 tick 过，流送 gate 不保证能推进
    Options.bWaitStreaming = false;
    StartWarmup(World, Options);

    BeforeState = EPrxForkBeforeState::EngineWarmup;
    UE_LOG(LogGSCOrbitSDKFork, Log, TEXT("[DsFork] before_fork begin, map=%s"), *World->GetMapName());
  }

  if (BeforeState == EPrxForkBeforeState::EngineWarmup) {
    if (!WarmupReport.bFinished) {
      return 1;
    }

    if (!WarmupReport.bSucceeded) {
      UE_LOG(LogGSCOrbitSDKFork, Error, TEXT("[DsFork] before_fork failed at warmup: %s"), *WarmupReport.ToLogString());
      BeforeState = EPrxForkBeforeState::Done;
      return -1;
    }

    BeforeState = EPrxForkBeforeState::BusinessPhase;
  }

  if (BeforeState == EPrxForkBeforeState::BusinessPhase) {
    const int32 Result = BeforeForkCallback ? BeforeForkCallback() : 0;
    if (Result < 0) {
      UE_LOG(LogGSCOrbitSDKFork, Error, TEXT("[DsFork] before_fork failed at business phase, code=%d"), Result);
      BeforeState = EPrxForkBeforeState::Done;
      return -1;
    }

    if (Result > 0) {
      return 1;
    }

    UE_LOG(LogGSCOrbitSDKFork, Log, TEXT("[DsFork] business phase done"));
    BeforeState = EPrxForkBeforeState::Quiesce;
  }

  if (BeforeState == EPrxForkBeforeState::Quiesce) {
    // 官方路线下 seed 以 -nothreading 启动，本来就没有 worker，不需要停任务图
    const FPrxForkQuiesceReport Quiesce = QuiesceForFork(ResolveFlowWorld());
    if (!Quiesce.IsCleanEnoughToFork()) {
      UE_LOG(LogGSCOrbitSDKFork, Error, TEXT("[DsFork] before_fork failed at quiesce: %s"), *Quiesce.ToLogString());
      BeforeState = EPrxForkBeforeState::Done;
      return -1;
    }

    BeforeState = EPrxForkBeforeState::Done;
    UE_LOG(LogGSCOrbitSDKFork, Log, TEXT("[DsFork] before_fork done"));
    LogMemorySnapshot(TEXT("before_fork_done"));
    return 0;
  }

  return 1;
}

int32 FGSCOrbitSDKFork::RunAfterForkPhase(const google::protobuf::Map<std::string, std::string> &) {
  // 基础流程：低层重建 → 按端口监听 → 业务重绑（业务内部上报）。
  // 日志接管与线程重建已经在 on_after_fork_once 里做完，这里不再碰。
  if (AfterState == EPrxForkAfterState::Done) {
    return 0;
  }

  if (AfterState == EPrxForkAfterState::Idle) {
    UE_LOG(LogGSCOrbitSDKFork, Log, TEXT("[DsFork] after_fork begin, pid=%u"), FPlatformProcess::GetCurrentProcessId());
    LogMemorySnapshot(TEXT("after_fork_begin"));
    AfterState = EPrxForkAfterState::Rebase;
  }

  if (AfterState == EPrxForkAfterState::Rebase) {
    FString ProcessTag = LogName;
    ProcessTag.RemoveFromEnd(TEXT(".log"), ESearchCase::IgnoreCase);
    if (!RebaseAfterFork(ResolveFlowWorld(), ProcessTag)) {
      UE_LOG(LogGSCOrbitSDKFork, Error, TEXT("[DsFork] after_fork failed at rebase"));
      AfterState = EPrxForkAfterState::Done;
      return -1;
    }
    AfterState = EPrxForkAfterState::Listen;
  }

  if (AfterState == EPrxForkAfterState::Listen) {
    FString Error;
    if (!ListenWithNewPort(ResolveFlowWorld(), ListenPort, Error)) {
      UE_LOG(LogGSCOrbitSDKFork, Error, TEXT("[DsFork] after_fork failed at listen: %s"), *Error);
      AfterState = EPrxForkAfterState::Done;
      return -1;
    }

    AfterState = EPrxForkAfterState::BusinessPhase;
  }

  if (AfterState == EPrxForkAfterState::BusinessPhase) {
    const int32 Result = AfterForkCallback ? AfterForkCallback() : 0;
    if (Result < 0) {
      UE_LOG(LogGSCOrbitSDKFork, Error, TEXT("[DsFork] after_fork failed at business phase, code=%d"), Result);
      AfterState = EPrxForkAfterState::Done;
      return -1;
    }

    if (Result > 0) {
      return 1;
    }

    AfterState = EPrxForkAfterState::Done;
    UE_LOG(LogGSCOrbitSDKFork, Log, TEXT("[DsFork] after_fork done: port=%d log=%s"), ListenPort,
           *LogName);
    LogMemorySnapshot(TEXT("after_fork_done"));
    return 0;
  }

  return 1;
}

void FGSCOrbitSDKFork::RunSeedWaitingTick() {
  // 阻塞期间帧循环不跑，tick() 不会进来，所以定期内存上报只能挂在这里。
  // fork 前的低层动作都在 RunPreForkHook：它们必须紧贴 fork()，不能每 100ms 做一遍
  // （LowLevelPreFork 会释放缓存页，代价远高于一次内存采样）。
  MaybeReportMemory();

  // 日志落盘。这条在 -nothreading 的种子上不是可选项：
  // 每个 FOutputDeviceFile 的 FAsyncWriter 都是 forkable 线程，落盘只发生在
  // FAsyncWriter::Tick() 里，而它由 FThreadManager::Tick() 每帧驱动
  // （LaunchEngineLoop.cpp 的 DeferredTickTime 段）。阻塞等待期间帧循环停了，
  // 没人 tick 它，日志就只写进环形缓冲区，直到下一次 fork 前的 GLog->Flush() 才落盘。
  //
  // 这里主动 flush：此时 fake 线程的 Tick 没有持有 RunCritical（那把锁只有 Run() 拿），
  // FAsyncWriter::FlushBuffer 的 TryLock 必然成功，直接在当前线程把缓冲区写进 archive
  // 并 Ar.Flush()，不依赖任何线程被调度。
  const double Now = FPlatformTime::Seconds();
  if (Now - GSCOrbitSDKFork_LastWaitingFlushSeconds < GSCOrbitSDKFork_WaitingFlushIntervalSeconds) {
    return;
  }
  GSCOrbitSDKFork_LastWaitingFlushSeconds = Now;

  if (GLog != nullptr) {
    GLog->Flush();
  }
}

void FGSCOrbitSDKFork::RunPreForkHook() {
  // 走到这里说明种子已经把"要交给子进程的那一份世界"准备好了，只剩最后一步 fork。
  ++GSCOrbitSDKFork_ChildSerial;
  ForkChildIndex = GSCOrbitSDKFork_ChildSerial;

  // 这行必须写在刷新之前：LowLevelPreFork 之后再打日志会重新弄脏堆和 malloc 缓存，
  // 等于把刚清干净的状态又破坏掉。
  UE_LOG(LogGSCOrbitSDKFork, Log, TEXT("[DsFork] pre-fork begin: child_index=%d"), static_cast<int32>(ForkChildIndex));

  // 1. HTTP：先 flush 在途请求，再停掉 curl 线程。curl 的全局状态（DNS 缓存、连接池）
  // 不能跨 fork 复用，必须由 curl 自己 shutdown/init。
  //
  // 引擎的约定是父子两侧都要调 OnAfterFork；父进程这一侧没有合适的回调点（fork 返回后
  // 种子很快就开始收尾），所以延迟到下一次 fork 前补做——这样连续 fork 多个孩子时
  // curl 不会一直处于 shutdown 状态而让种子的请求全部失败。
  if (GSCOrbitSDKFork_HttpStoppedForFork) {
    GSCOrbitSDKFork_HttpAfterFork();
    GSCOrbitSDKFork_HttpStoppedForFork = false;
  }
  GSCOrbitSDKFork_HttpBeforeFork();

  // 2. 日志：fork 会把 FAsyncWriter 的环形缓冲区一起复制。不在这里 flush，父子会各写
  // 一遍同样的字节，种子日志里就会出现重复行。
  if (GLog != nullptr) {
    GLog->Flush();
  }

  // 3. malloc：清空 per-thread 缓存并释放缓存页。必须最后做，因为前面几步的分配
  // 会重新弄脏堆；Binned2 的自检也要求 fork 时注册表里只剩当前线程。
  // 之后到 fork() 之间不允许再有任何日志或分配。
#if PLATFORM_LINUX
  FForkProcessHelper::LowLevelPreFork();
#endif
}

void FGSCOrbitSDKFork::RunPostForkEndOfFrame() {
  if (!bPendingEndFramePostFork) {
    return;
  }
  bPendingEndFramePostFork = false;

  // HTTP：curl 全局状态已经在 on_after_fork_once 里恢复过了，这里只决定"什么时候
  // 起 http 线程"——引擎要求它在 fork 后第一帧结束之后才允许启动。
  GSCOrbitSDKFork_HttpEndFramePostFork();

#if CSV_PROFILER
  // CSV：处理线程同样不跨 fork。引擎的实现要求"fork 前不能开始捕获"，
  // 捕获中调用会直接断言，所以这里只在不捕获时重建策略。
  if (FCsvProfiler *CsvProfiler = FCsvProfiler::Get()) {
    if (CsvProfiler->IsCapturing()) {
      UE_LOG(LogGSCOrbitSDKFork, Warning,
             TEXT("[DsFork] CSV capture was active before fork, its processing thread did not survive; "
                  "stop the capture and start it again in this process"));
    } else {
      CsvProfiler->OnEndFramePostFork();
    }
  }
#endif

  // Trace：写线程（socket/file writer）不随 fork 复制，而 FTraceAuxiliary::Initialize
  // 有一次性 check，子进程无法重新初始化；引擎自己的做法是 fork 前不启动 Trace，
  // 由 -WaitAndFork 路径在子进程里补初始化。我们不使用 -WaitAndFork，因此这里只能
  // 明确告知：子进程没有 trace 数据。
  if (FTraceAuxiliary::IsConnected()) {
    UE_LOG(LogGSCOrbitSDKFork, Warning,
           TEXT("[DsFork] trace session does not survive fork: the trace writer thread is gone in this process. "
                "Trace the seed (or a single DS) instead of a forked child"));
  }

  UE_LOG(LogGSCOrbitSDKFork, Log, TEXT("[DsFork] post-fork end of frame hooks done: pid=%u"),
         FPlatformProcess::GetCurrentProcessId());
}

void FGSCOrbitSDKFork::StartWarmup(UWorld *World, const FPrxForkWarmupOptions &InOptions) {
  if (World == nullptr) {
    UE_LOG(LogGSCOrbitSDKFork, Warning, TEXT("[DsFork] StartWarmup ignored: world is null"));
    return;
  }

  WarmupWorld = World;
  WarmupOptions = InOptions;
  WarmupReport = FPrxForkWarmupReport();
  WarmupReport.Gates.SetNum(static_cast<int32>(EPrxForkGate::Count));
  for (int32 Index = 0; Index < WarmupReport.Gates.Num(); ++Index) {
    WarmupReport.Gates[Index].Gate = static_cast<EPrxForkGate>(Index);
  }

  WarmupStartSeconds = FPlatformTime::Seconds();
  GateStartSeconds = WarmupStartSeconds;
  CurrentGateIndex = 0;
  bWarmingUp = true;

  UE_LOG(LogGSCOrbitSDKFork, Log, TEXT("[DsFork] warmup started: map=%s gate_timeout=%.1fs"), *World->GetMapName(),
         WarmupOptions.GateTimeoutSeconds);
}

bool FGSCOrbitSDKFork::TickWarmup() {
  UWorld *World = WarmupWorld.Get();
  if (!bWarmingUp || World == nullptr) {
    FinishWarmup(false, static_cast<EPrxForkGate>(
                            FMath::Clamp(CurrentGateIndex, 0, static_cast<int32>(EPrxForkGate::Count) - 1)));
    return false;
  }

  FPrxForkGateStatus &Status = WarmupReport.Gates[CurrentGateIndex];
  const EPrxForkGate Gate = Status.Gate;

  if (EvaluateGate(World, Gate, WarmupOptions)) {
    Status.bPassed = true;
    Status.WaitedSeconds = FPlatformTime::Seconds() - GateStartSeconds;

    ++CurrentGateIndex;
    GateStartSeconds = FPlatformTime::Seconds();
    if (CurrentGateIndex >= static_cast<int32>(EPrxForkGate::Count)) {
      FinishWarmup(true, EPrxForkGate::Count);
      return false;
    }
    return true;
  }

  const double Waited = FPlatformTime::Seconds() - GateStartSeconds;
  if (Waited > WarmupOptions.GateTimeoutSeconds) {
    Status.WaitedSeconds = Waited;
    FinishWarmup(false, Gate);
    return false;
  }

  Status.WaitedSeconds = Waited;
  return true;
}

bool FGSCOrbitSDKFork::EvaluateGate(UWorld *World, EPrxForkGate Gate, const FPrxForkWarmupOptions &Options) const {
  switch (Gate) {
    case EPrxForkGate::WorldBegunPlay:
      return World->AreActorsInitialized() && World->HasBegunPlay();

    case EPrxForkGate::StreamingComplete: {
      if (!Options.bWaitStreaming) {
        return true;
      }

      if (const UWorldPartitionSubsystem *WorldPartition = World->GetSubsystem<UWorldPartitionSubsystem>()) {
        if (!WorldPartition->IsStreamingCompleted()) {
          return false;
        }
      }

      for (ULevelStreaming *Level : World->GetStreamingLevels()) {
        if (Level != nullptr && Level->IsStreamingStatePending()) {
          return false;
        }
      }
      return true;
    }

    case EPrxForkGate::AsyncLoadingDrained:
      return GetNumAsyncPackages() == 0;

    case EPrxForkGate::PhysicsReady: {
      if (!Options.bEnsurePhysicsScene) {
        return true;
      }

      if (World->GetPhysicsScene() == nullptr) {
        World->CreatePhysicsScene();
      }
      return World->GetPhysicsScene() != nullptr;
    }

    case EPrxForkGate::NavigationReady: {
      if (!Options.bWaitNavigation) {
        return true;
      }
      return !UNavigationSystemV1::IsNavigationBeingBuilt(World);
    }

    default:
      return true;
  }
}

void FGSCOrbitSDKFork::FinishWarmup(bool bSucceeded, EPrxForkGate FailedGate) {
  if (WarmupTickerHandle.IsValid()) {
    FTSTicker::GetCoreTicker().RemoveTicker(WarmupTickerHandle);
    WarmupTickerHandle.Reset();
  }

  bWarmingUp = false;
  WarmupReport.bFinished = true;
  WarmupReport.bSucceeded = bSucceeded;
  WarmupReport.FailedGate = bSucceeded ? EPrxForkGate::Count : FailedGate;
  WarmupReport.ElapsedSeconds = FPlatformTime::Seconds() - WarmupStartSeconds;

  if (bSucceeded) {
    UE_LOG(LogGSCOrbitSDKFork, Log, TEXT("[DsFork] warmup finished: %s"), *WarmupReport.ToLogString());
  } else {
    UE_LOG(LogGSCOrbitSDKFork, Error, TEXT("[DsFork] warmup failed: %s"), *WarmupReport.ToLogString());
  }
}

FPrxForkQuiesceReport FGSCOrbitSDKFork::QuiesceForFork(UWorld *World, const FPrxForkQuiesceOptions &Options) {
  FPrxForkQuiesceReport Report;

  if (Options.bDestroyNetDriver && World != nullptr) {
    if (UNetDriver *Driver = World->GetNetDriver()) {
      const FName DriverName = Driver->NetDriverName;
      if (GEngine != nullptr) {
        GEngine->DestroyNamedNetDriver(World, DriverName);
      }
    }
    Report.bNetDriverDestroyed = (World->GetNetDriver() == nullptr);
  } else {
    Report.bNetDriverDestroyed = (World == nullptr || World->GetNetDriver() == nullptr);
  }

  if (Options.bFlushAsyncLoading) {
    FlushAsyncLoading();
    Report.bAsyncLoadingDrained = (GetNumAsyncPackages() == 0);
  }

  if (Options.bCollectGarbage) {
    CollectGarbage(RF_NoFlags, true);
    Report.bGCPerformed = true;
  }

  if (Options.bTrimAllocator && UE::Private::GMalloc != nullptr) {
    UE::Private::GMalloc->Trim(true);
    Report.bAllocatorTrimmed = true;
  }

  if (Options.bStopStatsThread) {
    FThreadStats::StopThread();
    Report.bStatsThreadStopped = true;
  }

  if (Options.bStopTaskGraph && FTaskGraphInterface::IsRunning()) {
    // worker 退出时会 ClearAndDisableTLSCachesOnCurrentThread，把 malloc 的 per-thread
    // 缓存从注册表里摘掉。但实测只停任务图仍不足以让注册表归零（IoDispatcher 只注册
    // 不注销），所以官方路线是 seed 直接以 -nothreading 启动，而不是在 fork 前停任务图。
    // 这个开关只在需要"运行时退化成单线程"的实验场景下打开。
    FTaskGraphInterface::Shutdown();
    bTaskGraphStoppedForFork = !FTaskGraphInterface::IsRunning();
    Report.bTaskGraphStopped = bTaskGraphStoppedForFork;
    UE_LOG(LogGSCOrbitSDKFork, Log, TEXT("[DsFork] task graph stopped for fork"));
  }

  if (Options.bFlushLog && GLog != nullptr) {
    GLog->Flush();
  }

  // 停完任务图再采集，否则数到的是即将退出的 worker
  CollectAliveThreadNames(Report.AliveThreadNames, Report.AliveThreadCount);

  UE_LOG(LogGSCOrbitSDKFork, Log, TEXT("[DsFork] quiesce: %s"), *Report.ToLogString());
  for (const FString &ThreadName : Report.AliveThreadNames) {
    UE_LOG(LogGSCOrbitSDKFork, Log, TEXT("[DsFork] alive thread: %s"), *ThreadName);
  }

  return Report;
}

int32 FGSCOrbitSDKFork::OnAfterForkOnce(const std::vector<std::string> &custom_args) {
  // 对应 Orbit 的 on_after_fork_once：fork 返回后最早的一次 UE 侧回调。
  // 顺序有意为之，每一步都依赖前一步：
  //  1. 解析下发参数：后面选日志文件要用；
  //  2. 低层修复：先把子进程标记、GMalloc 分支、线程 ID、进程名修好，之后才允许分配和写日志；
  //  3. 日志接管：从这一刻起所有输出落到子进程自己的文件；
  //  4. 线程重建：把 fork 前不存在的 worker 补回来；
  //  5. HTTP 恢复（真正的线程启动在 fork 后第一帧结束）。
  ConvertCustomArgs(custom_args);

  if (!PrepareAfterForkOnce()) {
    UE_LOG(LogGSCOrbitSDKFork, Error, TEXT("[DsFork] after_fork_once failed at low level fixups, pid=%u"),
           FPlatformProcess::GetCurrentProcessId());
    return -1;
  }

  if (!SetForkLogFile()) {
    UE_LOG(LogGSCOrbitSDKFork, Error, TEXT("[DsFork] after_fork_once failed at log takeover, pid=%u"),
           FPlatformProcess::GetCurrentProcessId());
    return -1;
  }

  // 参数回显：确认 Fork 请求到底下发了什么，以及解析结果
  FString RawArgs;
  for (const std::string &Arg : custom_args) {
    if (!RawArgs.IsEmpty()) {
      RawArgs += TEXT(' ');
    }
    RawArgs += FString(UTF8_TO_TCHAR(Arg.c_str()));
  }

  UE_LOG(LogGSCOrbitSDKFork, Log, TEXT("[DsFork] after_fork_once: pid=%u index=%d port=%d http_stopped=%d log=%s args=[%s]"),
         FPlatformProcess::GetCurrentProcessId(), static_cast<int32>(ForkChildIndex), ListenPort,
         GSCOrbitSDKFork_HttpStoppedForFork ? 1 : 0, *ForkLogPath,
         RawArgs.IsEmpty() ? TEXT("<empty>") : *RawArgs);

  // 线程重建：-nothreading 启动的种子在 fork 前没有 worker，子进程这里一次性补回。
  // 必须在日志接管之后：SetForkLogFile 触发的那次写入会创建一个 forkable 写线程，
  // OnForkingOccured 会把它转成真线程（它的 Tick 走 fake 分支，不会和主线程抢）。
  if (FForkProcessHelper::SupportsMultithreadingPostFork()) {
    FForkProcessHelper::OnForkingOccured();

    if (FForkProcessHelper::IsForkedMultithreadInstance()) {
      // 前台/后台 worker 的拆分不自己算：StartWorkers(0, 0) 时引擎会按
      // NumberOfWorkerThreadsToSpawn() 自行分配（FTaskGraphInterface::Startup 用的就是这套），
      // 传 FThread::Forkable 与引擎在 IsForkedMultithreadInstance() 下的选择一致。
      LowLevelTasks::FScheduler::Get().StartWorkers(0, 0, FThread::Forkable);
      UE_LOG(LogGSCOrbitSDKFork, Log, TEXT("[DsFork] post-fork threading enabled: %d task workers (forkable)"),
             static_cast<int32>(LowLevelTasks::FScheduler::Get().GetNumWorkers()));
    } else {
      UE_LOG(LogGSCOrbitSDKFork, Warning,
             TEXT("[DsFork] child stays single-threaded: launch with -PostForkThreading to enable post-fork "
                  "threading"));
    }
  } else {
    UE_LOG(LogGSCOrbitSDKFork, Warning,
           TEXT("[DsFork] child stays single-threaded: -PostForkThreading was not on the seed command line"));
  }

  // 子进程侧把 curl 恢复出来。放在线程重建之后：Curl 的实现靠
  // IsForkedChildProcess / SupportsMultithreadingPostFork 决定线程什么时候起，
  // 真线程要等到 OnEndFramePostFork（见 RunPostForkEndOfFrame）。
  GSCOrbitSDKFork_HttpAfterFork();

  // HTTP/CSV 需要在"fork 后的第一帧结束"再动一次，交给外部 tick 驱动。
  bPendingEndFramePostFork = true;

  UE_LOG(LogGSCOrbitSDKFork, Log, TEXT("[DsFork] after_fork_once done: pid=%u log=%s"),
         FPlatformProcess::GetCurrentProcessId(), *ForkLogPath);
  return 0;
}

bool FGSCOrbitSDKFork::PrepareAfterForkOnce(const FString &FallbackProcessTag) {
  if (bPreparedAfterFork) {
    return true;
  }

  // 子进程标记（含序号）与 GMalloc 分支。顺序要求：先标 child 再动 GMalloc，
  // 引擎里所有"fork 后行为不同"的判断都依赖 IsForkedChildProcess。
  // 这里不做多线程判断：RunBeforeForkPhase 已经拒绝多线程 seed，走到这里的种子
  // 一定只有主线程持有 malloc 缓存。
#if PLATFORM_LINUX
  FForkProcessHelper::LowLevelPostForkChild(ForkChildIndex);

  FUnixTLS::ClearThreadIdTLS();
  GGameThreadId = FUnixTLS::GetCurrentThreadId();
#endif

  if (GLog != nullptr) {
    GLog->SetCurrentThreadAsPrimaryThread();
  }

  // 进程名：内核只接受 15 字节，超长会被静默截断，所以在用户态先截好并告警。
  // 名字来源仍是日志名（去掉扩展名），没有就退回调用方给的 tag。
#if PLATFORM_LINUX
  FString ProcessTag = LogName;
  ProcessTag.RemoveFromEnd(TEXT(".log"), ESearchCase::IgnoreCase);
  if (ProcessTag.IsEmpty()) {
    ProcessTag = FallbackProcessTag;
  }

  if (!ProcessTag.IsEmpty()) {
    const FTCHARToUTF8 Utf8Tag(*ProcessTag);
    std::string NarrowName(Utf8Tag.Get(), static_cast<size_t>(Utf8Tag.Length()));
    if (NarrowName.size() > static_cast<size_t>(GSCOrbitSDKFork_MaxProcessNameBytes)) {
      UE_LOG(LogGSCOrbitSDKFork, Warning,
             TEXT("[DsFork] process name truncated to %d bytes for prctl(PR_SET_NAME): %s"),
             GSCOrbitSDKFork_MaxProcessNameBytes, *ProcessTag);
      NarrowName.resize(static_cast<size_t>(GSCOrbitSDKFork_MaxProcessNameBytes));
    }

    if (prctl(PR_SET_NAME, NarrowName.c_str()) != 0) {
      UE_LOG(LogGSCOrbitSDKFork, Warning, TEXT("[DsFork] prctl(PR_SET_NAME) failed, tag=%s"), *ProcessTag);
    }
  }
#endif

  bPreparedAfterFork = true;
  return true;
}

bool FGSCOrbitSDKFork::RebaseAfterFork(UWorld *World, const FString &ProcessTag) {
  if (bRebasedAfterFork) {
    UE_LOG(LogGSCOrbitSDKFork, Warning, TEXT("[DsFork] RebaseAfterFork ignored: already rebased"));
    return true;
  }

  // 兜底：正常路径已在 on_after_fork_once 里做完低层修复。
  // 这里不能再碰 GLog，否则会把已经切好的子进程日志设备一起拆掉。
  if (!PrepareAfterForkOnce(ProcessTag)) {
    return false;
  }

  if (!FTaskGraphInterface::IsRunning()) {
    FTaskGraphInterface::Startup(FPlatformMisc::NumberOfWorkerThreadsToSpawn());
    bTaskGraphStoppedForFork = false;
    UE_LOG(LogGSCOrbitSDKFork, Log, TEXT("[DsFork] task graph restarted"));
  }

  ResetWorldState(World);

  FCoreDelegates::OnPostFork.Broadcast(EForkProcessRole::Child);

  bRebasedAfterFork = true;
  UE_LOG(LogGSCOrbitSDKFork, Log, TEXT("[DsFork] rebase done: pid=%u world=%s"),
         FPlatformProcess::GetCurrentProcessId(), World != nullptr ? *World->GetMapName() : TEXT("<null>"));
  return true;
}

void FGSCOrbitSDKFork::EnsureTaskGraphRunning() {
  if (FTaskGraphInterface::IsRunning()) {
    bTaskGraphStoppedForFork = false;
    return;
  }

  if (!bTaskGraphStoppedForFork) {
    // 不是本流程关掉的，不擅自启动
    return;
  }

  FTaskGraphInterface::Startup(FPlatformMisc::NumberOfWorkerThreadsToSpawn());
  bTaskGraphStoppedForFork = false;
  UE_LOG(LogGSCOrbitSDKFork, Log, TEXT("[DsFork] task graph restarted after fork wait"));
}

void FGSCOrbitSDKFork::ResetWorldState(UWorld *World) {
  if (World == nullptr) {
    return;
  }

  // 子进程的对局计时从 0 开始，否则继承 seed 已运行的时间
  World->TimeSeconds = 0.0;
  World->UnpausedTimeSeconds = 0.0;
  World->RealTimeSeconds = 0.0;
  World->AudioTimeSeconds = 0.0;

  // 引擎没有清空全部定时器的公开接口；定时器按对象登记，由各对象的 Fork
  // 复位方法 调用 ClearAllTimersForObject(this) 清理，见 DataCacheFork.cpp
  // 中的业务复位。

  // 每个子进程使用独立随机序列，避免所有实例行为完全一致
  const int32 Seed =
      static_cast<int32>(FPlatformTime::Cycles() ^ static_cast<uint32>(FPlatformProcess::GetCurrentProcessId()));
  FMath::RandInit(Seed);
  FMath::SRandInit(Seed);
}

bool FGSCOrbitSDKFork::IsSeedProcess() {
  // 复用模块自身的启用判断，避免 SDK 未初始化时直接访问 runtime 单例
  if (!FGSCOrbitSDK::IsAvailable() || !FGSCOrbitSDK::Get().SdkEnabled()) {
    return false;
  }

  return ORBIT_CLIENT_SDK_NAMESPACE_ID::orbit_client_sdk_easy_api::is_seed_process();
}

bool FGSCOrbitSDKFork::ListenWithNewPort(UWorld *World, int32 Port, FString &OutError) {
  if (World == nullptr) {
    OutError = TEXT("world is null");
    return false;
  }

  if (World->GetNetDriver() != nullptr) {
    // 子进程不能复用 seed 的监听 socket
    OutError = TEXT("net driver already exists; destroy it before listening");
    return false;
  }

  FURL ListenURL;
  ListenURL.Port = Port > 0 ? Port : 0;  // 0 表示由系统分配

  if (!World->Listen(ListenURL)) {
    OutError = TEXT("UWorld::Listen failed");
    return false;
  }

  UNetDriver *Driver = World->GetNetDriver();
  if (Driver == nullptr || !Driver->LocalAddr.IsValid()) {
    OutError = TEXT("net driver or local address unavailable after listen");
    return false;
  }

  ListenPort = Driver->LocalAddr->GetPort();
  UE_LOG(LogGSCOrbitSDKFork, Log, TEXT("[DsFork] listen done: Port=%d"), ListenPort);
  return true;
}

FString FGSCOrbitSDKFork::BuildForkLogPath(const FString &InInheritedLogPath) const {
  FString FinalLogName = LogName;

  // 目录沿用启动时的日志目录；拿不到就退回工程日志目录
  const FString Directory =
      InInheritedLogPath.IsEmpty() ? FPaths::ProjectLogDir() : FPaths::GetPath(InInheritedLogPath);
  const FString InheritedFileName =
      InInheritedLogPath.IsEmpty() ? FString() : FPaths::GetCleanFilename(InInheritedLogPath);

  const FString BaseName =
      InInheritedLogPath.IsEmpty() ? FString(TEXT("PrxServer")) : FPaths::GetBaseFilename(InInheritedLogPath);

  if (FinalLogName.IsEmpty()) {
    // Fork 请求不一定带 -log=：按子进程序号派生一个，比 pid 稳定，方便和 Agent 侧对上。
    FinalLogName = ForkChildIndex > 0
                       ? FString::Printf(TEXT("%s_child_%d.log"), *BaseName, static_cast<int32>(ForkChildIndex))
                       : FString::Printf(TEXT("%s_child_%u.log"), *BaseName, FPlatformProcess::GetCurrentProcessId());
    UE_LOG(LogGSCOrbitSDKFork, Warning, TEXT("[DsFork] fork log: no log_name given, derived %s"), *FinalLogName);
  } else if (!InheritedFileName.IsEmpty() && InheritedFileName == FinalLogName) {
    // 防止和 seed 抢同一个文件：请求里的 -log= 有可能就是 seed 自己那个名字
    FinalLogName = ForkChildIndex > 0
                       ? FString::Printf(TEXT("%s_child_%d.log"), *BaseName, static_cast<int32>(ForkChildIndex))
                       : FString::Printf(TEXT("%s_child_%u.log"), *BaseName, FPlatformProcess::GetCurrentProcessId());
    UE_LOG(LogGSCOrbitSDKFork, Warning, TEXT("[DsFork] fork log: log_name equals seed file, derived %s"), *FinalLogName);
  }

  return FPaths::Combine(Directory, FinalLogName);
}

bool FGSCOrbitSDKFork::SetForkLogFile() {
  if (bLogFileSwitched) {
    return true;
  }

  if (GLog == nullptr) {
    return false;
  }

  // 平台日志单例就是 fork 继承下来的那个 FOutputDeviceFile。
  // 只读文件名不触发 IO。
  FOutputDeviceFile *InheritedFile = static_cast<FOutputDeviceFile *>(FPlatformOutputDevices::GetLog());
  if (InheritedFile != nullptr) {
    const FString CurrentPath = InheritedFile->GetFilename();
    InheritedLogPath = CurrentPath;
  }

  const FString NewPath = BuildForkLogPath(InheritedLogPath);

  if (InheritedFile != nullptr) {
    // 方案 A：接管平台单例。SetFilename 会 TearDown 旧 writer（fork 前已 flush，
    // 缓冲为空；写线程是 fake thread，不会卡在等待上），并把名字换成子进程的路径，
    // 下一次写入时按新名字懒打开——因此日志从第一行起就在最终文件里。
    //
    // bSuppressEventTag 只在 TearDown 期间打开，避免 TearDown 自己那行
    // "Log file closed" 写进 seed 的文件；取反后立刻恢复，不影响正常格式。
    const bool bPreviousSuppressEventTag = InheritedFile->GetSuppressEventTag();
    InheritedFile->SetSuppressEventTag(true);
    InheritedFile->SetFilename(*NewPath);
    InheritedFile->SetSuppressEventTag(bPreviousSuppressEventTag);

    // 它本来就挂在 GLog 上；万一被摘掉了（例如别的分支做过 Remove），补回来。
    // AddOutputDevice 不去重，所以先问一次，否则每行日志会写两遍。
    if (!GLog->IsRedirectingTo(InheritedFile)) {
      GLog->AddOutputDevice(InheritedFile);
    }

    ForkLogDevice = InheritedFile;
  } else {
    // 退化路径：没有文件日志设备（-NOLOG / -stdout-only / 平台不支持日志文件）。
    // 自己建一个，让 UE_LOG 至少在文件里有落点。
    FOutputDeviceFile *NewDevice = new FOutputDeviceFile(*NewPath, /*bDisableBackup=*/true, /*bAppendIfExists=*/true);
    GLog->AddOutputDevice(NewDevice);
    ForkLogDevice = NewDevice;
  }

  ForkLogPath = NewPath;
  bLogFileSwitched = true;
  UE_LOG(LogGSCOrbitSDKFork, Log, TEXT("[DsFork] fork log taken over: pid=%u index=%d path=%s inherited=%s port=%d"),
         FPlatformProcess::GetCurrentProcessId(), static_cast<int32>(ForkChildIndex), *ForkLogPath,
         InheritedLogPath.IsEmpty() ? TEXT("<none>") : *InheritedLogPath, ListenPort);
  return true;
}

bool FGSCOrbitSDKFork::RenameForkLogFile(const FString &NewFileName) {
  if (!bLogFileSwitched || ForkLogDevice == nullptr || ForkLogPath.IsEmpty()) {
    UE_LOG(LogGSCOrbitSDKFork, Warning, TEXT("[DsFork] RenameForkLogFile ignored: fork log not ready"));
    return false;
  }

  if (NewFileName.IsEmpty()) {
    return false;
  }

  const FString NewPath = FPaths::Combine(FPaths::GetPath(ForkLogPath), NewFileName);
  if (NewPath == ForkLogPath) {
    return true;
  }

  // 只改磁盘上的文件名，设备保持打开：Linux 下 rename 不影响已经打开的 fd，
  // 后续日志会继续写进改名后的文件，内容不断成两段。
  //
  // 这里刻意不调 ForkLogDevice->SetFilename()：它内部会 TearDown，之后按
  // bAppendIfExists=false 重新打开，会把刚改好名的文件截断；设备里记录的路径
  // 因此会暂时偏旧，仅影响 GetFilename() 这类元数据读取。
  IFileManager &FileManager = IFileManager::Get();
  if (!FileManager.FileExists(*ForkLogPath)) {
    UE_LOG(LogGSCOrbitSDKFork, Warning, TEXT("[DsFork] RenameForkLogFile: %s not found, keep %s"), *ForkLogPath,
           *NewFileName);
    return false;
  }

  if (!FileManager.Move(*NewPath, *ForkLogPath, /*bReplace=*/true)) {
    UE_LOG(LogGSCOrbitSDKFork, Warning, TEXT("[DsFork] RenameForkLogFile failed: %s -> %s"), *ForkLogPath, *NewPath);
    return false;
  }

  UE_LOG(LogGSCOrbitSDKFork, Log, TEXT("[DsFork] fork log renamed: %s -> %s"), *ForkLogPath, *NewFileName);
  ForkLogPath = NewPath;
  LogName = NewFileName;
  return true;
}

FPrxForkMemorySnapshot FGSCOrbitSDKFork::CaptureMemorySnapshot() {
  FPrxForkMemorySnapshot Snapshot;
  Snapshot.UObjectCount = GUObjectArray.GetObjectArrayNum();

#if PLATFORM_LINUX
  FString Content;
  if (GSCOrbitSDKFork_ReadProcFile("/proc/self/smaps_rollup", Content)) {
    const bool bPss = GSCOrbitSDKFork_ParseSmapsLineKB(Content, TEXT("Pss"), Snapshot.PssKB);
    const bool bPrivateDirty =
        GSCOrbitSDKFork_ParseSmapsLineKB(Content, TEXT("Private_Dirty"), Snapshot.PrivateDirtyKB);
    const bool bPrivateClean =
        GSCOrbitSDKFork_ParseSmapsLineKB(Content, TEXT("Private_Clean"), Snapshot.PrivateCleanKB);
    const bool bSharedClean =
        GSCOrbitSDKFork_ParseSmapsLineKB(Content, TEXT("Shared_Clean"), Snapshot.SharedCleanKB);
    const bool bSharedDirty =
        GSCOrbitSDKFork_ParseSmapsLineKB(Content, TEXT("Shared_Dirty"), Snapshot.SharedDirtyKB);
    const bool bRss = GSCOrbitSDKFork_ParseSmapsLineKB(Content, TEXT("Rss"), Snapshot.RssKB);

    Snapshot.bValid = bPss && bPrivateDirty && bPrivateClean && bRss;
    if (!Snapshot.bValid) {
      UE_LOG(LogGSCOrbitSDKFork, Warning,
             TEXT("[DsFork] smaps_rollup parsed incompletely: pss=%d private_dirty=%d private_clean=%d rss=%d"),
             bPss ? 1 : 0, bPrivateDirty ? 1 : 0, bPrivateClean ? 1 : 0, bRss ? 1 : 0);
    }
    (void)bSharedClean;
    (void)bSharedDirty;
  } else {
    UE_LOG(LogGSCOrbitSDKFork, Warning, TEXT("[DsFork] failed to read /proc/self/smaps_rollup"));
  }
#endif

  if (!Snapshot.bValid) {
    const FPlatformMemoryStats Stats = FPlatformMemory::GetStats();
    Snapshot.RssKB = Stats.UsedPhysical / 1024;
    Snapshot.PssKB = Snapshot.RssKB;
    Snapshot.PrivateDirtyKB = 0;
  }

  return Snapshot;
}

void FGSCOrbitSDKFork::LogMemorySnapshot(const TCHAR *Phase) {
  const FPrxForkMemorySnapshot Snapshot = CaptureMemorySnapshot();
  UE_LOG(LogGSCOrbitSDKFork, Log, TEXT("[DsFork] mem snapshot phase=%s %s"), Phase != nullptr ? Phase : TEXT("<null>"),
         *Snapshot.ToLogString());
}

void FGSCOrbitSDKFork::CollectAliveThreadNames(TArray<FString> &OutNames, int32 &OutCount) {
  OutNames.Reset();

  FThreadManager::Get().ForEachThread([&OutNames](uint32 ThreadId, FRunnableThread *Thread) {
    const FString Name = (Thread != nullptr) ? Thread->GetThreadName() : FString::Printf(TEXT("Thread-%u"), ThreadId);
    OutNames.Add(FString::Printf(TEXT("%s(%u)"), *Name, ThreadId));
  });

  OutCount = OutNames.Num();
}

UWorld *FGSCOrbitSDKFork::GetActiveGameWorld() {
  if (GEngine == nullptr) {
    return nullptr;
  }

  for (const FWorldContext &Context : GEngine->GetWorldContexts()) {
    UWorld *World = Context.World();
    if (World == nullptr) {
      continue;
    }

    if (Context.WorldType == EWorldType::Game || Context.WorldType == EWorldType::PIE) {
      return World;
    }
  }

  return nullptr;
}

UWorld *FGSCOrbitSDKFork::ResolveFlowWorld() const {
  if (UWorld *World = FlowWorld.Get()) {
    return World;
  }

  return GetActiveGameWorld();
}