---
title: Go 版本框架（开发中）
---

# Go 版本框架（atsf4g-go）

:::note 当前状态：整体开发中，libatbus-go 已完成
Go 版本服务端框架 **[atsf4g-go](https://github.com/atframework/atsf4g-go)** 仍在持续开发与完善中，当前仅列出核心架构、仓库分布与阶段性性能基线。其中通信总线组件 **[libatbus-go](https://github.com/atframework/libatbus-go)** 已完成开发并产出完整协议栈压测报告（见[libatbus-go 性能测试](../development/libatbus-go-benchmark)）。
:::

## 仓库与组件状态 {#repositories}

`atsf4g-go` 对应 C++ 版 `atsf4g-co` 的分层设计，采用 Go 1.27+ 单根模块配合 `go.work` 挂载独立基础库子模块，各组件仓库如下：

| 仓库 | 对应 C++ 组件 | 职责 | 当前状态 |
| --- | --- | --- | --- |
| [atsf4g-go](https://github.com/atframework/atsf4g-go) | `atsf4g-co` | 游戏服务端主框架：公共组件（`src/component/`）、大厅示例服（`src/lobbysvr/`）、Mako 模板与 `go tool dev` 纯 Go 构建工具 | 开发中 |
| [libatbus-go](https://github.com/atframework/libatbus-go) | `libatbus` | 服务器间通信总线：完整 v2 协议栈、X25519 密钥协商、加密、压缩与拓扑路由 | **已完成**（[性能报告](../development/libatbus-go-benchmark)） |
| [libatapp-go](https://github.com/atframework/libatapp-go) | `libatapp` | 应用框架：进程生命周期、模块管理、配置、信号处理与基于 `ants` 的内置协程池 | 开发中 |
| [atframe-utils-go](https://github.com/atframework/atframe-utils-go) | `atframe_utils` | 基础工具库：日志、算法、加解密与压缩适配、`protoc-gen-mutable` 插件与 `buildkit` 构建套件 | 开发中 |

Excel 配置转换同样复用 [xresloader](https://github.com/xresloader/xresloader) 与 [xres-code-generator](https://github.com/xresloader/xres-code-generator)。

## 与 C++ 版本的共用设计 {#shared-architecture}

`atsf4g-go` 与 `atsf4g-co` 共用同一套通信协议与开发范式，便于同一集群内混合部署 Go 与 C++ 服务：

- **同款通信组件与协议栈**：`libatbus-go` 实现与 C++ `libatbus` 一致的 v2 帧协议、握手、加解密与路由语义，Go 服务可接入现有 `atgateway` / `atproxy` 并与 C++ 业务服互通。
- **同款应用与任务抽象**：沿用 `libatapp` 模块生命周期、`Dispatcher` / `TaskManager` / `TaskAction` 分发模型、路由对象缓存（`RouterObjectBase`）及 Redis 数据层设计。
- **同款声明式代码生成**：以 Protobuf 和 Excel 为源头，通过 Mako 模板、`protoc-gen-mutable` 与 `xresloader` 生成配置加载、数据库接口、RPC Handler 注册和下行推送 API。

## ActorExecutor 与令牌调度机制 {#actor-executor}

C++ 版 `atsf4g-co` 在单线程 `libuv` 事件循环上运行协程任务，同进程内对象状态天然串行访问。Go 运行时则在多核 OS 线程上并行调度 goroutine，`libatapp-go` 通过内置 `ants` 协程池（`AppInstance.PushAction`）并发派发任务。如果同一业务对象（如同一玩家）的多个任务直接在协程池中并行运行，会引发共享状态的数据竞争。

为此，`atsf4g-go` 在任务调度层（`src/component/dispatcher/`）引入了 **`ActorExecutor` 与运行令牌机制**：

- **多 `ActorExecutor` 多线程并发**：每个有状态对象（例如 `RouterObjectBase` / 玩家 `User`）持有独立的 `ActorExecutor`。不同 `ActorExecutor` 互不阻塞，由 `libatapp-go` 内置线程池并发派发到多个工作协程和 OS 线程执行，充分利用多核。
- **单 `ActorExecutor` 串行执行、I/O 期间多任务并发**：同一 `ActorExecutor` 通过令牌（`currentRunningLock` 与 `currentRunningAction`）保证任意时刻最多只有一个 `TaskAction` 修改该对象状态；当任务发起 RPC、数据库访问或定时等待（`YieldTaskAction`）时，在阻塞等待结果前主动**释放令牌**并重新触发队列调度，允许同一 `ActorExecutor` 上的其他排队任务并发运行；I/O 返回或超时唤醒后，原任务重新获取令牌再恢复执行。

```mermaid {alt="atsf4g-go ActorExecutor 与令牌多线程并发调度示意"}
flowchart TB
    Pool["libatapp-go 内置协程池 (ants workerPool)<br/>多线程并发调度"]

    Pool --> Thread1["Worker 线程 1：执行 Actor A"]
    Pool --> Thread2["Worker 线程 2：执行 Actor B"]

    subgraph ActorA["Actor A（单个 ActorExecutor 持有一枚令牌）"]
        direction TB
        T1A["Task 1 获取令牌，执行业务逻辑"] --> Y1["发起 RPC / DB I/O<br/>YieldTaskAction 释放令牌并阻塞等待"]
        Y1 -->|"令牌交出，触发排队任务"| T2["Task 2 获取令牌并执行"]
        T2 --> T2Done["Task 2 完成或让出令牌"]
        Y1 -.->|"RPC 响应到达唤醒"| T1B["Task 1 重新获取令牌，继续执行直至结束"]
        T2Done --> T1B
    end

    subgraph ActorB["Actor B（独立 ActorExecutor 与令牌）"]
        direction TB
        TB1["Task 3 获取 Actor B 令牌"] --> TB2["在独立线程与 Actor A 并行执行，互不阻塞"]
    end

    Thread1 --> T1A
    Thread2 --> TB1
```

实现层面还包含三项保护约束：

- **运行时归属校验**：操作路由对象或玩家数据时通过 `ActorExecutor.CheckActorExecutor(ctx)` 校验当前任务绑定的 `ActorExecutor` 一致，防止跨 Actor 误改状态。
- **队列与单轮上限**：单个 `ActorExecutor` 的待执行队列受 `actor_max_pending_count` 限制（超限直接返回 `EN_ERR_ACTOR_MAX_PENDING_COUNT`），每次工作线程出队循环受 `actor_max_loop_count` 限制，避免单个热点对象长时间独占 worker。
- **无 Actor 任务**：不依赖对象状态的全局或系统任务可将 `AllowNoActor()` 设为允许，直接交由 `AppInstance.PushAction` 执行。

## 通信层基线与后续进度 {#benchmark-and-status}

已完成开发的 `libatbus-go` 在与 C++ `libatbus` 相同的 Linux 独立测试机上完成了完整协议栈压测：无加密无压缩单节点对 TCP 达到 **919.2K msg/s**（200 B）与 **1.91 GB/s**（300 KB），1000 节点汇聚达到 **1.14M msg/s**（200 B）与 **2.43 GB/s**（300 KB）。跨平台基线、单核对比、GC 与内存调优、加密压缩开销及与 C++ 版本的详细对照见[libatbus-go 性能测试](../development/libatbus-go-benchmark)。

`libatapp-go` 的连接器、服务发现与策略路由以及 `atsf4g-go` 的业务服务模块仍在迭代中，本地构建与开发命令可直接参考 [atsf4g-go 仓库 README](https://github.com/atframework/atsf4g-go#readme)。
