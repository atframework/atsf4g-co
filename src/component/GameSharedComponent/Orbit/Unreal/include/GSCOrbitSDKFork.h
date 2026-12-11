#pragma once

#include "Containers/Ticker.h"
#include "CoreMinimal.h"
#include "UObject/WeakObjectPtr.h"

// clang-format off
#include <config/compiler/protobuf_prefix.h>
// clang-format on

#include <google/protobuf/map.h>

// clang-format off
#include <config/compiler/protobuf_suffix.h>
// clang-format on

class UWorld;

/**
 * UE 侧 Fork 支持（引擎层，与业务无关）。
 *
 * 本类不主动接入
 * Fork：预热、收敛、重建都通过显式调用触发，未调用时不产生任何行为。
 * 业务流程（端口重绑、会话状态、地图信息等）不在此处，见 DataCacheFork.cpp。
 */

/** Fork 预热阶段的前置条件，枚举顺序即评估顺序。 */
enum class EPrxForkGate : uint8 {
  WorldBegunPlay = 0,
  StreamingComplete,
  AsyncLoadingDrained,
  PhysicsReady,
  NavigationReady,
  Count
};

struct FPrxForkGateStatus {
  EPrxForkGate Gate = EPrxForkGate::WorldBegunPlay;
  bool bPassed = false;
  double WaitedSeconds = 0.0;
};

struct FPrxForkWarmupOptions {
  /** 单个 gate 的等待上限。超过即判定预热失败。 */
  float GateTimeoutSeconds = 30.0f;
  /** 是否等待关卡流送完成（World Partition / 传统 streaming）。 */
  bool bWaitStreaming = true;
  /** 是否提前创建物理场景。 */
  bool bEnsurePhysicsScene = true;
  /** 是否等待导航构建结束。 */
  bool bWaitNavigation = true;
};

struct FPrxForkWarmupReport {
  bool bFinished = false;
  bool bSucceeded = false;
  /** 失败时停在哪个 gate；成功时为 Count。 */
  EPrxForkGate FailedGate = EPrxForkGate::Count;
  double ElapsedSeconds = 0.0;
  TArray<FPrxForkGateStatus> Gates;

  GSCORBITSDK_API FString ToLogString() const;
};

struct FPrxForkQuiesceOptions {
  bool bDestroyNetDriver = true;
  bool bFlushAsyncLoading = true;
  bool bCollectGarbage = true;
  bool bTrimAllocator = true;
  bool bFlushLog = true;
  /** 关闭统计线程。Shipping 下通常本就没起，属确认项。 */
  bool bStopStatsThread = false;
  /**
   * fork 前关掉任务图。
   *
   * worker 退出时会注销自己的 malloc per-thread 缓存，是 GMalloc fork 分支的前置条件之一。
   * 默认关闭；只有 PrxFork.MallocPostFork 打开时才需要，否则只会让 seed 在等待期失去并行能力。
   * 子进程重建时再 Startup。
   */
  bool bStopTaskGraph = false;
};

struct FPrxForkQuiesceReport {
  bool bNetDriverDestroyed = false;
  bool bAsyncLoadingDrained = false;
  bool bGCPerformed = false;
  bool bAllocatorTrimmed = false;
  bool bStatsThreadStopped = false;
  bool bTaskGraphStopped = false;
  int32 AliveThreadCount = 0;
  TArray<FString> AliveThreadNames;

  bool IsCleanEnoughToFork() const { return bNetDriverDestroyed && bAsyncLoadingDrained; }

  GSCORBITSDK_API FString ToLogString() const;
};

struct FPrxForkMemorySnapshot {
  /** smaps_rollup 完整读到时为 true；false 表示退化成了平台 RSS 统计，只能看趋势。 */
  bool bValid = false;
  /** PSS：共享页按共享进程数均摊，跨进程比较与共享率判断看这个。 */
  uint64 PssKB = 0;
  /** 进程独享的匿名页（写时复制已经发生过的部分），子进程的"净增量"看这个。 */
  uint64 PrivateDirtyKB = 0;
  uint64 PrivateCleanKB = 0;
  /** 共享页的原始大小合计（未均摊），用来算共享比例。 */
  uint64 SharedCleanKB = 0;
  uint64 SharedDirtyKB = 0;
  uint64 RssKB = 0;
  int32 UObjectCount = 0;

  /** USS = Private_Clean + Private_Dirty，即这个进程真正独占的物理内存。 */
  uint64 GetUssKB() const { return PrivateCleanKB + PrivateDirtyKB; }

  GSCORBITSDK_API FString ToLogString() const;
};

class FOutputDeviceFile;

class FGSCOrbitSDKFork {
 public:
  using FGSCOrbitForkPhaseCallback = TFunction<int32()>;

  void tick();

  int32 RunBeforeForkPhase();
  int32 RunAfterForkPhase(const google::protobuf::Map<std::string, std::string> &child_data);

  /**
   * 种子阻塞等待期间的每轮回调，由 SDK 的 on_seed_waiting_tick 驱动（100ms 一次）。
   *
   * 阻塞期间帧循环不跑，tick() 不会进来，所以只能挂在这里：
   * - 周期内存上报；
   * - 按 1s 间隔 GLog->Flush()。日志设备的写线程是 forkable 线程（-nothreading 下
   *   靠 FThreadManager::Tick() 每帧驱动），等待期间没人 tick 它，不主动 flush 的话
   *   日志会一直留在内存缓冲里，直到下一次 fork 前才落盘。
   *
   * fork 前的低层动作（刷日志、HTTP、malloc）不在这里做：它们要求"紧贴 fork()"，
   * 见 RunPreForkHook()。
   */
  void RunSeedWaitingTick();

  /**
   * fork() 系统调用前一刻的一次性回调，由 SDK 的 on_pre_fork 驱动，只在种子进程执行。
   *
   * 顺序固定：
   *  1. 记录本次 fork 的子进程序号（fork 后子进程读到的就是自己的序号）；
   *  2. 通知 HTTP 管理器（flush 在途请求、停 curl 线程、释放 curl 全局状态）；
   *  3. flush 全部输出设备；
   *  4. FForkProcessHelper::LowLevelPreFork()。
   *
   * 3 必须在 4 之前：fork 会把日志的环形缓冲区一起复制，父进程之后还会再写一遍，
   * 不先 flush 就会在种子日志里出现重复行。
   * 4 必须最后做：它会清空 malloc 的 per-thread 缓存，之后任何分配都会重新弄脏堆。
   */
  void RunPreForkHook();

  /**
   * 子进程 fork 后第一帧结束时的回调，由外部 tick 驱动。
   *
   * 只有确实 fork 过的子进程才会真正执行（内部用 pending 标记去重）。
   * 处理那些"必须在 fork 后过一帧才能做"的子系统：HTTP 线程启动、CSV 处理线程策略。
   */
  void RunPostForkEndOfFrame();

  static const TCHAR *GetGateName(EPrxForkGate Gate);

  /**
   * 从 Fork 请求下发的自定义参数里取出本流程用到的字段。
   *
   * 入参是扁平 token 列表，兼容 `-Port 7777` 与 `-log=ASDASD` 两种写法；
   * 识别 `port` / `log` / `log_name`（大小写不敏感），分别写入 ListenPort 与 LogName。
   * 没给出的字段保持默认值：ListenPort = 0（由系统分配）、LogName 为空（不切日志）。
   */
  void ConvertCustomArgs(const std::vector<std::string> &custom_args);

  /**
   * Fork 后立刻执行的一次性准备（对应 Orbit 的 on_after_fork_once）。
   *
   * 顺序固定：解析下发参数 → 低层 fork 修复（子进程标记/序号、GMalloc、线程 ID、进程名）→
   * 把日志设备指向子进程自己的文件 → 重建线程 → 恢复 HTTP（线程启动推迟到第一帧结束）。
   *
   * 低层修复必须早于第一次日志落盘，否则子进程会继续写父进程的日志 inode，父子内容互相覆盖。
   * 返回 0 成功；<0 失败，调用方必须让这个子进程退出。
   */
  int32 OnAfterForkOnce(const std::vector<std::string> &custom_args);

  /**
   * 把子进程的日志切到自己那个文件上。
   *
   * 做法是"接管"而不是"新建"：FPlatformOutputDevices::GetLog() 是进程级单例，
   * fork 之后它仍然指向 fork 继承下来的 FOutputDeviceFile。直接对它调
   * SetFilename() 就能让这个设备（以及所有走 GetLog() 的引擎代码）从下一行起
   * 写到子进程自己的文件，日志因此只有一份、没有"先写临时文件再改名"的两段。
   *
   * 第一次写入时才真正创建文件、创建写线程，所以这个函数本身几乎不产生 IO。
   * 依赖 OnAfterForkOnce / PrepareAfterForkOnce 已经跑过（子进程标记必须先置位，
   * 否则写线程会被当成 fork 前的 fake thread 创建）；重复调用无副作用。
   */
  bool SetForkLogFile();

  /**
   * 子进程是否已经切到自己的日志文件。
   *
   * 为 true 时 on_start_client 只需要走 RenameForkLogFile 这条兜底路径
   * （正常情况下 fork 下发的名字就是最终名字，连改名都不需要）。
   */
  bool IsForkLogReady() const { return bLogFileSwitched; }

  /**
   * 把子进程自己的日志文件改名（on_start_client 拿到与 fork 参数不同的名字时用）。
   *
   * 只操作 SetForkLogFile 接管的那个设备。改名走"先 move 文件、后继续写同一个
   * fd"：Linux 下 rename 不影响已打开的 fd，因此内容不会断成两段。
   * 失败时保持原文件继续写，不影响服务。
   */
  bool RenameForkLogFile(const FString &NewFileName);

  /** 子进程当前日志文件的完整路径；未切换时为空。 */
  const FString &GetForkLogPath() const { return ForkLogPath; }

  /**
   * 任务图恢复。
   *
   * fork 前会在 QuiesceForFork 里关掉任务图，让 worker 退出并注销 malloc 缓存。
   * 子进程在 RebaseAfterFork 里恢复；seed 侧如果 fork 失败退出等待，由 Tick 调这里恢复。
   * 不是本流程关掉的不会擅自启动。
   */
  void EnsureTaskGraphRunning();

  /** 当前进程是否由 Agent 以种子模式拉起。SDK 未启用时恒为 false。 */
  static bool IsSeedProcess();

  FGSCOrbitForkPhaseCallback BeforeForkCallback;
  FGSCOrbitForkPhaseCallback AfterForkCallback;

 private:
  /** 预热*/
  void StartWarmup(UWorld *World, const FPrxForkWarmupOptions &InOptions = FPrxForkWarmupOptions());

  /**
   * 按 Options 逐项收敛进程状态。
   *
   * 顺序固定：销毁 NetDriver → 排空异步加载 → GC → 分配器 Trim → 停可选线程 →
   * flush 日志 → 采集线程清单。 调用方负责确认 IsCleanEnoughToFork() 后再
   * fork。
   */
  FPrxForkQuiesceReport QuiesceForFork(UWorld *World, const FPrxForkQuiesceOptions &Options = FPrxForkQuiesceOptions());

  // ---- Fork 后重建 ----

  /**
   * 子进程低层修复（仅 Linux 有实质动作，其它平台直接通过）。
   *
   * 覆盖 GMalloc 的 fork 分支、线程 ID、子进程标记（含子进程序号）与进程名。
   * 内部用 bPreparedAfterFork 去重，重复调用直接返回 true。
   */
  bool PrepareAfterForkOnce(const FString &FallbackProcessTag = FString());

  /** 算出子进程日志文件的完整路径（请求没给名字时按 base + 子进程序号派生）。 */
  FString BuildForkLogPath(const FString &InheritedLogPath) const;

  /**
   * 子进程侧重建：任务图重启、世界时间与定时器复位、OnPostFork 广播。
   *
   * 低层修复（线程 ID、进程名、日志设备）不在这里，已前移到 OnAfterForkOnce；
   * 这里若发现尚未修复会自动补做一次，避免单独调用时漏掉。
   * ProcessTag 仅用于补做时的进程名，正常路径已有 LogName 作为来源。
   * 业务侧重绑（端口、会话、对局阶段）不在此处，需另行调用。
   */
  bool RebaseAfterFork(UWorld *World, const FString &ProcessTag = FString());

  // ---- 度量 ----

  /** 采集当前进程内存（Linux 读
   * /proc/self/smaps_rollup，其他平台退化为平台统计）。 */
  static FPrxForkMemorySnapshot CaptureMemorySnapshot();

  /** 采集并打印一行快照，Phase 用于区分阶段。 */
  static void LogMemorySnapshot(const TCHAR *Phase);

  /** 枚举当前存活线程，用于确认收敛是否彻底。 */
  static void CollectAliveThreadNames(TArray<FString> &OutNames, int32 &OutCount);

  // ---- 种子进程 Fork 流程（由 FGSCOrbitSDK::NotifyProcessReady 触发） ----

  // ---- 子进程服务重建（F3） ----
  /**
   * 在已销毁 NetDriver 的世界里按新端口重新监听。
   *
   * RequestedPort <= 0 时交给系统分配，实际端口通过 OutActualPort
   * 返回，供调用方上报 Agent。 内部走 UWorld::Listen，会一并处理
   * LevelCollection 与失败清理。
   */
  bool ListenWithNewPort(UWorld *World, int32 Port, FString &OutError);

  /** BeforeFork 基础流程的分段。 */
  enum class EPrxForkBeforeState : uint8 {
    Idle = 0,
    EngineWarmup,
    BusinessPhase,
    Quiesce,
    Done,
  };

  /** AfterFork 基础流程的分段。 */
  enum class EPrxForkAfterState : uint8 {
    Idle = 0,
    Rebase,
    Listen,
    BusinessPhase,
    Done,
  };

  /** 取当前 Game / PIE 世界，用作基础流程的默认 World。 */
  static UWorld *GetActiveGameWorld();

  /** 基础流程当前操作的 World；prefork 阶段填入，fork 后仍在同一地址空间。 */
  UWorld *ResolveFlowWorld() const;

  /**
   * 定期打印内存快照（30s 一次）。
   *
   * 由两条 tick 路径共同驱动：正常运行期由 tick() 调，seed 阻塞等待 fork
   * 期间由 RunSeedWaitingTick() 调（此时帧循环不跑，只能靠 SDK 的等待循环）。
   * 两条路径共用一个时间戳，不会重复打印。
   */
  void MaybeReportMemory();

  bool TickWarmup();
  bool EvaluateGate(UWorld *World, EPrxForkGate Gate, const FPrxForkWarmupOptions &Options) const;
  void FinishWarmup(bool bSucceeded, EPrxForkGate FailedGate);
  static void ResetWorldState(UWorld *World);

  EPrxForkBeforeState BeforeState = EPrxForkBeforeState::Idle;
  EPrxForkAfterState AfterState = EPrxForkAfterState::Idle;

  FString LogName;
  int32 ListenPort = 0;

  TWeakObjectPtr<UWorld> FlowWorld;

  TWeakObjectPtr<UWorld> WarmupWorld;
  FPrxForkWarmupOptions WarmupOptions;
  FPrxForkWarmupReport WarmupReport;

  FTSTicker::FDelegateHandle WarmupTickerHandle;

  double WarmupStartSeconds = 0.0;
  double GateStartSeconds = 0.0;
  int32 CurrentGateIndex = 0;
  bool bWarmingUp = false;

  /** 任务图是不是被本流程在 fork 前关掉的。 */
  bool bTaskGraphStoppedForFork = false;

  bool bPreparedAfterFork = false;
  bool bLogFileSwitched = false;
  bool bRebasedAfterFork = false;
  /** 子进程第一帧结束时还要跑一次 fork 收尾钩子（HTTP/CSV）。 */
  bool bPendingEndFramePostFork = false;

  /**
   * 本次 fork 出来的子进程序号（0 表示当前进程不是 fork 出来的）。
   *
   * 序号在 fork() 前一刻写进全局变量，fork 之后子进程读到的就是自己的序号：
   * 父子共享地址空间的那一瞬间，这个值是唯一能带过去的信息。
   */
  uint16 ForkChildIndex = 0;

  /** 子进程自己那份日志设备（就是平台日志单例）与路径。 */
  FOutputDeviceFile *ForkLogDevice = nullptr;
  FString ForkLogPath;

  /** fork 前那个日志文件的完整路径，用作子进程日志的目录来源。 */
  FString InheritedLogPath;
};
