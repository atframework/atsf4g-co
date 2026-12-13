---
title: libatbus-go 性能测试
---

# libatbus-go 性能测试

## 测试范围 {#background}

[libatbus-go](https://github.com/atframework/libatbus-go) 在 Linux 默认配置下，通过 TCP 回环一发一收，每秒能收到 **268 万条 200 B 消息**。发送 300 KB 消息时，吞吐量为 **5.49 GB/s**。这两组都没有加密或压缩，下文把这样的消息称为明文。

:::caution 业务 RPC 需要单独压测
测试范围仅限于通信库的节点协议栈。评估 `atsf4g-go` 服务容量时，还要用实际业务流量测量 RPC 编解码、[ActorExecutor 调度](../architecture/golang-framework#actor-executor)、路由转发、日志和数据库访问等开销。
:::

## 主要结果 {#summary}

下表比较 Linux 上 1 个和 999 个发送端向同一接收端发送明文 TCP 消息的结果。每格依次列出 QPS 和吞吐量。K 表示千，M 表示百万。单对测试使用 Go 默认配置，多节点测试给接收端单独分配了 4 个核。

| 消息大小 | 一发一收 | 999 发 1 收 |
| --- | ---: | ---: |
| 200 B | 2.68M / 510.4 MB/s | 1.63M / 311.7 MB/s |
| 1 KB | 1.97M / 1.88 GB/s | 1.41M / 1.34 GB/s |
| 8 KB | 454.8K / 3.47 GB/s | 498.3K / 3.80 GB/s |
| 300 KB | 19.2K / 5.49 GB/s | 16.2K / 4.63 GB/s |

Go 和 [C++ libatbus](libatbus-benchmark) 在同一台 Linux 测试机上运行。收发进程各用一个核时，Go 的明文 QPS 为 C++ 的 **59% 至 82%**。Go 默认可用多个核，8 KB 时测得的 QPS 比 C++ 高 7%，差距在测试波动范围内。

## 测试环境与方法 {#method}

测试使用 Go 1.27.4。libatbus-go 基于 `5b49ff2`，另含接收端直接解析常见消息的改动，atframe-utils-go 使用 `183913c`。C++ 对照组为 `4d71928`，使用 mimalloc 2.1.9。两者都用第 6 版协议，TCP 帧校验取 XXH3-64 的低 32 位，负载是用相同随机种子生成的类 JSON 文本。

| 环境 | CPU 和内存 | 单对测试设置 |
| --- | --- | --- |
| Debian 13.7，LXC | Ryzen 9 9950X，12 vCPU，24 GB | `GOMAXPROCS=12`，`GOGC=100`，`CGO_ENABLED=0` |
| Windows 11，构建号 26300 | Ryzen 9 9950X3D，32 线程，125 GB | 收发进程共用 6 个空闲物理核，每核只用一个硬件线程，`GOMAXPROCS=6`，`GOGC=100` |

发送端打包时为帧头预留空间，写入校验值和长度后就能把整个缓冲区放入队列。只启用 AEAD 加密时，消息体直接在原缓冲区内加密。队首帧不超过 7168 B 时，发送端会尝试合并写入，合并后的总大小不能超过 `64 KB - 256 B`。

接收端可以直接读取常见的 Protobuf 消息头和只含一条 `forward_data` 的消息体。遇到未知字段或其他格式时，相应部分交给 `proto.Unmarshal`。处理明文消息期间，接收端可直接引用帧缓冲区。Linux 单对明文测试中，帧校验占两端各自 CPU 采样的比例均不超过 4%。本次没有单独测量更换校验算法带来的收益。

收发进程在同一台机器上建立控制连接和数据连接，加密连接通过 X25519 交换密钥。发送端持续全速发送。QPS 只统计接收端每秒收到的应用消息，吞吐量按原始负载计算，不含协议头和加密、压缩引起的大小变化。KB、MB、GB 按 1024 进位。一个核用满记作 100%，Go 的 I/O、节点主循环和垃圾回收（GC）可以同时使用多个核。

单对测试每组 15 秒，多节点每组 10 秒。统计时去掉前 2 秒和跨过首条连接关闭时间的样本，按实际采样时长取加权中位数。单对测试排除不足 0.2 秒或速率低于峰值 20% 的样本。多节点测试只取速率达到峰值 80% 及以上的样本，累计至少 3 秒。

发送队列最多容纳 1024 帧。单对测试还根据消息大小和缓冲区字节上限，限制等待写出的消息数。达到上限后，发送端等通道通知写入完成再继续。单对测试中，Linux 和 Windows 的收发条数都相符。

## 单对 TCP 与 C++ 对比 {#platform-cpp}

### Linux 默认配置与单核测试 {#tcp-baseline}

![Go 在 Linux 和 Windows 上的明文 TCP 性能，以及同一台 Linux 测试机上的 C++ 结果](./diagrams/libatbus-go-benchmark/tcp-platforms.echarts.json)

单核测试将收发进程分别绑定到 CPU 0 和 CPU 1，各设 `GOMAXPROCS=1`。下表比较明文 QPS，最后一列按原始数据计算。

| 消息大小 | Go 默认 | Go 单核 | C++ | Go 单核 / C++ |
| --- | ---: | ---: | ---: | ---: |
| 200 B | 2.68M | 2.34M | 3.96M | 59% |
| 1 KB | 1.97M | 1.60M | 2.51M | 64% |
| 8 KB | 454.8K | 309.3K | 424.1K | 73% |
| 64 KB | 74.5K | 75.3K | 92.2K | 82% |
| 300 KB | 19.2K | 16.7K | 24.8K | 68% |

默认配置下，接收端 CPU 占用为 183% 至 224%。用 AES-128-GCM 加密后，单核 Go 的 QPS 为同机 C++ 相同加密配置的 42% 至 66%。

### Windows 接收缓冲区 {#windows-buffer}

Windows 上，200 B 明文消息每秒收到 338 万条，比 Linux 高 26%。发送 1 KB、64 KB 和 300 KB 消息时，发送端会在填满接收窗口后暂停写入。64 KB 测试中，23% 的写入阻塞持续了 10 至 16 ms。

libatbus-go 默认沿用系统缓冲区大小。对照组只把接收端的 `SO_RCVBUF` 设为 4 MB，重新构建后测试了全部 110 组。下表是明文结果。

| 消息大小 | 系统默认 | SO_RCVBUF = 4 MB | 吞吐量之比 |
| --- | ---: | ---: | ---: |
| 200 B | 645.3 MB/s | 652.3 MB/s | 1.01× |
| 1 KB | 423.5 MB/s | 1.95 GB/s | 4.71× |
| 8 KB | 838.2 MB/s | 852.2 MB/s | 1.02× |
| 64 KB | 555.9 MB/s | 3.44 GB/s | 6.34× |
| 300 KB | 511.1 MB/s | 5.87 GB/s | 11.75× |

调大接收缓冲区后，写入停顿消失。只调大发送缓冲区没有改善。8 KB 消息仍只有 Linux 吞吐量的 24%。另一次实验放宽了合并写入的帧长限制，发送端 CPU 占用从 160% 降到 57%，QPS 变化很小。两个平台在 8 KB 时相差较大的原因仍不清楚。

### 垃圾回收和内存占用 {#gc-impact}

Linux 上把 `GOGC` 从 100 调到 800，30 组测试的 QPS 平均提高 **8.0%**，增幅中位数为 7.5%。收发进程的峰值常驻内存（RSS）之和也从 33 至 93 MB 增至 88 至 894 MB。下表列出明文结果，最后一列依次为两种设置下的值。

| 消息大小 | GOGC=100 | GOGC=800 | QPS 变化 | 两端峰值 RSS 之和 |
| --- | ---: | ---: | ---: | ---: |
| 200 B | 2.68M | 2.88M | +7.4% | 37.5 → 101.3 MB |
| 1 KB | 1.97M | 2.08M | +5.6% | 48.1 → 165.0 MB |
| 8 KB | 454.8K | 339.3K | -25.4% | 72.2 → 261.2 MB |
| 64 KB | 74.5K | 80.0K | +7.4% | 79.4 → 318.5 MB |
| 300 KB | 19.2K | 20.3K | +5.7% | 77.4 → 298.0 MB |

![Linux 上明文、AES-128-GCM、lz4 和 zstd 在两种 GOGC 设置下的表现](./diagrams/libatbus-go-benchmark/gc-impact.echarts.json)

300 KB 消息使用 AES-128-GCM 时，QPS 提高了 28%。8 KB 明文消息却下降了 25.4%。如果同机运行大量发送进程，建议保留默认值，避免各进程合计占用过多内存。

### Unix domain socket 与 TCP {#unix-vs-tcp}

Linux 上改用 `unix://` 后，五种明文消息的 QPS 与 TCP 相差都不到 5%，可以按部署需要选择。

| 消息大小 | TCP | Unix domain socket | QPS 变化 |
| --- | ---: | ---: | ---: |
| 200 B | 510.4 MB/s | 486.4 MB/s | -4.7% |
| 1 KB | 1.88 GB/s | 1.83 GB/s | -2.5% |
| 8 KB | 3.47 GB/s | 3.46 GB/s | -0.3% |
| 64 KB | 4.55 GB/s | 4.76 GB/s | +4.7% |
| 300 KB | 5.49 GB/s | 5.37 GB/s | -2.1% |

## 加密和压缩 {#crypto-compression}

### 加密算法 {#crypto-algorithms}

下表列出 Linux 默认配置下，单对 TCP 关闭压缩时的 QPS。

| 加密算法 | 200 B | 1 KB | 8 KB | 64 KB | 300 KB |
| --- | ---: | ---: | ---: | ---: | ---: |
| 明文 | 2.68M | 1.97M | 454.8K | 74.5K | 19.2K |
| AES-128-GCM | 805.9K | 663.2K | 291.6K | 47.9K | 9.7K |
| AES-192-GCM | 792.4K | 656.8K | 287.2K | 44.6K | 9.6K |
| AES-256-GCM | 780.5K | 662.4K | 286.1K | 46.4K | 9.7K |
| ChaCha20-Poly1305 | 737.1K | 560.6K | 196.1K | 30.1K | 6.4K |
| ChaCha20 | 547.0K | 236.2K | 44.0K | 5.7K | 1.2K |

![Linux 上六种加密配置的 TCP 消息速率和吞吐量](./diagrams/libatbus-go-benchmark/crypto-tcp.echarts.json)

AES-GCM 吞吐量比明文低 36% 至 71%，三种密钥长度之间的差异不超过 7%。单独使用 ChaCha20 没有认证标签，速度也低于 ChaCha20-Poly1305，不建议使用。

### 压缩后再加密 {#compression-encryption}

消息体小于 1024 B 时跳过压缩，图中带星号的 200 B 和 256 B 消息都没有压缩。下表列出 Linux 单对 TCP 使用 `balanced` 等级、不加密时的吞吐量。最后一列为单独压缩 1 KB 测试文本后，数据大小占原文的比例。

| 算法 | 1 KB | 64 KB | 300 KB | 压缩后大小（1 KB） |
| --- | ---: | ---: | ---: | ---: |
| 明文 | 1.88 GB/s | 4.55 GB/s | 5.49 GB/s | 100% |
| snappy | 432.1 MB/s | 847.6 MB/s | 695.4 MB/s | 50.0% |
| lz4 | 353.8 MB/s | 629.3 MB/s | 434.5 MB/s | 57.2% |
| zstd | 119.3 MB/s | 301.0 MB/s | 257.6 MB/s | 40.2% |
| zlib | 85.6 MB/s | 169.5 MB/s | 152.5 MB/s | 32.0% |

![Linux 上四种压缩算法的性能，以及不压缩、snappy 和 lz4 搭配 AES-128-GCM 的结果](./diagrams/libatbus-go-benchmark/compression-encryption.echarts.json)

测试文本用 snappy 压缩最快，压完也比 lz4 小。zlib 压缩后最小，比 zstd 小 14% 至 20%，吞吐量则低 28% 至 44%。发送端和接收端都通过 `sync.Pool` 复用 zstd 和 zlib 编解码器。每条消息仍可独立解压。

发送端先压缩再加密。用 lz4 压缩 1 KB 消息时，接收端每秒收到 36.23 万条，加上 AES-128-GCM 后为 32.04 万条。相同大小的消息用 zstd 或 zlib 压缩后再加密，QPS 为只压缩时的 94% 至 100%。

## 多个发送端共用一个接收端 {#multinode-scaling}

Linux 接收端独占 CPU 0 至 3，设 `GOMAXPROCS=4`。发送端共用 CPU 4 至 11，每个进程设 `GOMAXPROCS=1`。节点总数包含接收端。20 种配置、6 种消息大小和 4 种节点数共 **480 组，全部计入统计**。下表为明文 TCP 的总接收速率，单位为条/秒。

| 节点数 | 200 B | 256 B | 1 KB | 8 KB | 32 KB | 300 KB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 2 | 2.71M | 2.76M | 1.80M | 301.7K | 142.3K | 23.5K |
| 10 | 2.54M | 2.54M | 2.15M | 669.9K | 148.9K | 17.1K |
| 100 | 1.76M | 1.83M | 2.08M | 559.9K | 138.0K | 16.3K |
| 1000 | 1.63M | 1.63M | 1.41M | 498.3K | 134.4K | 16.2K |

![Linux 上 2、10、100 和 1000 个节点的明文 TCP 总接收速率和吞吐量](./diagrams/libatbus-go-benchmark/multinode-baseline.echarts.json)

200 B、256 B 和 300 KB 消息在 2 个节点时最快。1 KB、8 KB 和 32 KB 消息则在 10 个节点时最快。节点数从 10 增至 1000 后，各种大小的消息接收速率下降了 5% 至 36%。480 组测试中最长采样间隔为 1.0 秒。

![1000 个节点的加密和压缩测试，点线为 2 个节点的 snappy 和 lz4 结果](./diagrams/libatbus-go-benchmark/multinode-n1000-combos.echarts.json)

多个发送端可以并行压缩。用 lz4 压缩 300 KB 消息时，2 个节点每秒收到 1583 条，1000 个节点每秒收到 8525 条，约为前者的 5.4 倍。同样是 1000 个节点，snappy 每秒收到 9270 条，明文为 16193 条。

下表比较 1000 个节点的明文 TCP 总接收速率。Go 接收端可用 4 个核，C++ 接收端只用 1 个核。8 KB 时 Go 总接收速率高 21%，此时接收端实际用了约 3.9 个核。

| 消息大小 | Go QPS | C++ QPS | Go / C++ | Go 接收端 CPU |
| --- | ---: | ---: | ---: | ---: |
| 200 B | 1.63M | 4.09M | 40% | 273% |
| 256 B | 1.63M | 3.74M | 43% | 332% |
| 1 KB | 1.41M | 1.97M | 72% | 367% |
| 8 KB | 498.3K | 411.2K | 121% | 388% |
| 32 KB | 134.4K | 150.2K | 90% | 384% |
| 300 KB | 16.2K | 18.5K | 88% | 361% |

## 内存占用与调优 {#memory-analysis}

### 接收端内存与 `GOMEMLIMIT` {#receiver-memory}

1000 个节点的常规测试中，接收端峰值 RSS 最高为 **1.51 GB**，出现在 300 KB 明文组。单独延长到 90 秒后，每秒记录的 GC 后存活堆在 0.40 至 0.98 GB 之间，中位数约为 658 MB。前后各 30 秒的中位数分别是 652 MB 和 664 MB，没有持续增长。

第 30 秒强制 GC 后，存活堆为 701 MB。尚未处理完的大帧占 508 MB（72%），1998 条连接的读缓冲区占 122 MB，连接信息占 62 MB。另做了三轮连接测试，每轮 300 个发送端断开后，存活堆都回落到 1.4 MB 以内，协程数从 1205 降回 5。测试中没有发现内存泄漏。

下表是 1000 个节点收发 300 KB 明文消息的四次独立测试，每次 30 秒。QPS 取持续收发期间的平均值，和上面常规测试的加权中位数分开统计。

| 接收端设置 | 平均 QPS | 平均 RSS | 峰值 RSS | 每秒 GC 次数 | GC 占 CPU 时间 |
| --- | ---: | ---: | ---: | ---: | ---: |
| `GOGC=100` | 14554 | 1.28 GB | 1.74 GB | 7.3 | 8.7% |
| `GOMEMLIMIT=1GiB` | 14088 | 898 MB | 954 MB | 11.6 | 13.5% |
| `GOGC=50` | 14107 | 856 MB | 1.09 GB | 15.3 | 17.0% |
| `GOMEMLIMIT=600MiB` | 12892 | 479 MB | 604 MB | 35.5 | 30.2% |

`GOMEMLIMIT=1GiB` 时，平均 RSS 比默认配置低 32%，QPS 低 3.2%。设为 `600MiB` 时，限值低于这组负载的存活堆中位数，GC 频率升至默认值的 4.9 倍，QPS 下降 11%。

### 复用压缩编码器时的发送端内存 {#zstd-sender-memory}

300 个发送端同时发送 300 KB 消息，每个进程都设 `GOMAXPROCS=1`。发送明文时，每个进程占用 6.4 MB 私有内存。使用 zlib 时为 7.0 MB，使用 zstd 时为 8.8 MB。zstd 编码器使用 1 MB 历史窗口，每条消息分配约 719 KB。

1000 个节点用 zstd 发送 300 KB 消息时，999 个发送进程各占约 8.7 MB 私有内存，合计约 8.5 GB。系统可用内存最低为 11.8 GB，未触发内存保护。

## 测试局限 {#boundaries}

本次只测同机单向满载吞吐量，未测延迟分位数、跨机传输、双向并发、多跳转发或单独的握手耗时。多节点测试结束时，发送队列和套接字缓冲区里可能还有消息，因此发送端提交量可能高于实际接收量。

Linux 上 30 组配置各测 4 次，最高与最低速率的差距中位数为 2%，最大为 10%。Windows 工作站还运行着日常应用，差异在 25% 以内时不宜判断优劣。1000 个节点时，8 KB 及以上消息的接收速率仍有较大波动，原因尚未查明。

## 原始数据 {#benchmark-data}

[完整报告](https://github.com/atframework/libatbus-go/blob/d0f217f395c0a41b8240d5ffc5de99d3ffd5ec46/docs/Benchmark.md)列出了构建和复现步骤。重复测试、内存测试和 CPU 采样只保留了汇总结果，未归档逐秒记录和堆快照。

| 测试 | CSV | 组数 |
| --- | --- | ---: |
| 单对 TCP | [Linux](pathname:///benchmarks/libatbus-go/summary.linux.csv) · [Windows](pathname:///benchmarks/libatbus-go/summary.windows.csv) | 各 110 |
| Windows 接收缓冲区 | [4 MB](pathname:///benchmarks/libatbus-go/summary.windows_rcvbuf4m.csv) | 110 |
| Linux 单核 | [GOMAXPROCS=1](pathname:///benchmarks/libatbus-go/summary.linux_single.csv) | 30 |
| Linux GC | [GOGC=800](pathname:///benchmarks/libatbus-go/summary.linux_gogc800.csv) | 30 |
| Linux 同机通信 | [Unix domain socket](pathname:///benchmarks/libatbus-go/summary.linux_unix.csv) | 5 |
| Linux 多节点 | [2、10、100 和 1000 个节点](pathname:///benchmarks/libatbus-go/multi_summary.linux.csv) | 480 |

## 配置建议 {#conclusion}

带宽充足时先关闭压缩。带宽受限时，用实际消息测试 snappy 和 zstd，再根据可用 CPU 和压缩后的大小选择。大量发送端共用一个接收端时，建议给接收端留出独立的核，测量高负载下的存活堆，再把 `GOMEMLIMIT` 设在存活堆之上。
