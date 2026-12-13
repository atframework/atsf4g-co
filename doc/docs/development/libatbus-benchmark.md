---
title: libatbus 性能测试
---

# libatbus 性能测试

## 测试范围 {#background}

[libatbus](https://github.com/atframework/libatbus) 在 Linux 上用一个核接收 200 B 的明文消息，每秒能收到 **396 万条**。消息增至 300 KB 时，每秒收到 2.48 万条，吞吐量为 **7.09 GB/s**。这两组都用 TCP 回环，一发一收。下文的“明文”指既不加密也不压缩。

:::caution 业务 RPC 需要单独压测
测试只运行 `atbus::node` 协议栈。业务 RPC 还要经过[消息分发](../architecture/message-flow)、[路由](../architecture/router)、[代理转发](../architecture/gateway-proxy)和[链路跟踪](../architecture/telemetry)，还可能访问数据库。评估服务容量时，请用[压测机器人](../services/robot)回放实际业务流量。
:::

## 主要结果 {#summary}

下表比较 Linux 上一个接收节点处理明文 TCP 消息的速度。每格依次列出 QPS 和吞吐量。K 表示千，M 表示百万。同一台测试机上的 Go 数据见 [libatbus-go 性能测试](libatbus-go-benchmark)。

| 消息大小 | 一发一收 | 999 发 1 收 |
| --- | ---: | ---: |
| 200 B | 3.96M / 755.9 MB/s | 4.09M / 779.5 MB/s |
| 1 KB | 2.51M / 2.39 GB/s | 1.97M / 1.88 GB/s |
| 8 KB | 424.1K / 3.24 GB/s | 411.2K / 3.14 GB/s |
| 300 KB | 24.8K / 7.09 GB/s | 18.5K / 5.29 GB/s |

增加发送端对 200 B 消息的总接收速率影响很小。消息增至 300 KB 时，999 个发送端的总吞吐量低于单个发送端。改用共享内存也要看消息大小，Linux 上只有 8 KB 和 64 KB 两组比 TCP 快。

## 测试环境与方法 {#method}

测试于 2026 年 12 月 12 日至 13 日运行，使用 libatbus `4d71928` 静态库和第 6 版协议。TCP 帧校验取负载 XXH3-64 的低 32 位，`shm://` 使用完整的 64 位。测试包含帧封装、Protobuf 编解码和握手，加密连接使用 X25519 交换密钥。

Snappy 是首轮测试之后补测的。Linux、WSL2 和 Windows 各用 `4c0691c`（只比 `4d71928` 多出共享内存写入超时的修改和压测工具的 Snappy 支持）单独构建并单独运行，没有补测 `shm://` 和 TCP 复测。

| 环境 | CPU 和内存 | 编译器 | 分配器 | 加密库 |
| --- | --- | --- | --- | --- |
| Debian 13，LXC | Ryzen 9 9950X，12 vCPU，24 GB | GCC 14.2，`-O3` | mimalloc 2.1.9 | OpenSSL 3.5.7 |
| Debian 13，WSL2 | Ryzen 9 9950X3D，32 线程，32 GB | GCC 14.2，`-O3` | glibc 或 mimalloc | OpenSSL 3.5.9 |
| Windows 11，构建号 26300 | Ryzen 9 9950X3D，32 线程，125 GB | MSVC 14.52，`/O2` | MSVC CRT | LibreSSL 4.4.0 |

发送端和接收端是同机的独立进程。双方建立控制连接和数据连接，发送端持续发送固定大小的类 JSON 文本。发送缓冲区满时，发送端等队列排空后再继续。接收端检查每条消息的 8 字节序号。

QPS 是接收端每秒收到的应用消息数。吞吐量按原始负载计算，不含协议头，也不计压缩或加密引起的大小变化。KB、MB、GB 按 1024 进位。CPU 占用 100% 表示用满一个核。

单对测试每组 15 秒，多节点每组 10 秒。两者都去掉前 2 秒，按样本实际时长取加权中位数。单对测试排除速率低于峰值 20% 或不足 0.2 秒的样本。多节点测试只取速率达到峰值 80% 及以上的样本，累计至少 3 秒。

单对 TCP 测试中，每组的收发条数都相符。CSV 的 `seq_gaps` 和 `errors` 统计了整个运行期间的序号异常。预热时从控制连接切换到数据连接，两条连接上的消息会交错到达，稳定收发期间没有出现序号异常。

## 各平台的 TCP 性能 {#platform-allocator}

### 明文吞吐量 {#tcp-baseline}

| 消息大小 | Linux | WSL2 (mimalloc) | WSL2 (glibc) | Windows |
| --- | ---: | ---: | ---: | ---: |
| 200 B | 755.9 MB/s | 839.6 MB/s | 765.2 MB/s | 220.7 MB/s |
| 1 KB | 2.39 GB/s | 1.93 GB/s | 1.55 GB/s | 215.4 MB/s |
| 8 KB | 3.24 GB/s | 1.36 GB/s | 1.28 GB/s | 1008.9 MB/s |
| 64 KB | 5.63 GB/s | 3.97 GB/s | 1.41 GB/s | 496.7 MB/s |
| 300 KB | 7.09 GB/s | 4.13 GB/s | 1.41 GB/s | 825.9 MB/s |

![Linux、WSL2 和 Windows 上明文 TCP 的 QPS 和吞吐量](./diagrams/libatbus-benchmark/tcp-platforms.echarts.json)

Linux 和 WSL2 都用 mimalloc 时，130 组中有 121 组的 WSL2 吞吐量为 Linux 的 70% 至 130%。8 KB 明文消息的差距最大，WSL2 只有 Linux 的 42%。在 WSL2 上换用 glibc 后，8 KB 吞吐量仍在 1.3 GB/s 左右，原因尚未查明。

Windows 明文 TCP 吞吐量为 Linux 的 9% 至 30%。复测全部 110 组 TCP 配置时，Windows 两次结果的偏差中位数为 14.5%，WSL2 为 5.3%。两台机器的 CPU 和加密库也不同，跨平台比较只能估计大致差距。

### WSL2 上的内存分配器 {#allocator-impact}

同一份程序分别用 glibc 和通过 `LD_PRELOAD` 加载的 mimalloc 运行。图中实线表示 mimalloc，虚线表示 glibc。

![WSL2 上两种分配器处理明文、AES-128-GCM、LZ4 和 zstd 消息的速度](./diagrams/libatbus-benchmark/allocator-wsl.echarts.json)

差距最明显的是未压缩的大消息。两轮 glibc 测试中，64 KB 明文吞吐量为 1.41 至 1.82 GB/s，300 KB 为 1.41 至 1.62 GB/s。用 mimalloc 后分别达到 **3.97 GB/s 和 4.13 GB/s**，接收端峰值常驻内存（RSS）增加了 6.0 至 8.1 MB。

在 130 组测试中，mimalloc 有 115 组比 glibc 首轮快。和 glibc 复测结果相比，110 组中有 62 组更快。启用压缩后，按消息大小分别比较，mimalloc 和 glibc 复测结果的差异中位数都在 11% 以内。

## 加密和压缩 {#crypto-compression}

### 加密算法 {#crypto-algorithms}

下表列出 Linux 单对 TCP 关闭压缩时的 QPS。

| 加密算法 | 200 B | 1 KB | 8 KB | 64 KB | 300 KB |
| --- | ---: | ---: | ---: | ---: | ---: |
| 明文 | 3.96M | 2.51M | 424.1K | 92.2K | 24.8K |
| AES-128-GCM | 1.70M | 1.21M | 282.2K | 78.5K | 18.1K |
| AES-192-GCM | 1.70M | 1.25M | 280.9K | 89.6K | 17.8K |
| AES-256-GCM | 1.68M | 1.21M | 272.0K | 76.3K | 17.6K |
| ChaCha20-Poly1305 | 934.9K | 712.9K | 162.6K | 30.2K | 6.6K |
| ChaCha20 | 314.0K | 81.3K | 10.5K | 1.4K | 285 |

![Linux 上六种加密配置的 TCP 消息速率和吞吐量](./diagrams/libatbus-benchmark/crypto-tcp.echarts.json)

Linux 测试机支持 AES-NI。200 B 消息启用 AES-GCM 后，QPS 为明文的 42% 至 43%。64 KB 消息使用 AES-128-GCM 和 AES-256-GCM 时，吞吐量分别为 4.79 和 4.66 GB/s，比明文低 15% 和 17%。同一轮的 AES-192-GCM 在 64 KB 时比 AES-128-GCM 快 14%，其他大小的消息和 WSL2 测试都没有复现这一差距。

Windows 上，8 KB 及以上消息使用 AES-GCM 时，吞吐量只有明文的 10% 至 26%，低于 ChaCha20-Poly1305 的 15% 至 47%。原因尚未查明。单独使用 ChaCha20 缺少认证标签，在 Linux 上也只有明文吞吐量的 1% 至 8%，不建议使用。

### 压缩后再加密 {#compression-encryption}

消息体达到 1024 B 才尝试压缩，图中带星号的 200 B 和 256 B 消息都会跳过压缩。下表为 Linux 单对 TCP 发送 64 KB 消息的结果。最后一列是单独用默认等级压缩测试文本后，数据大小占原文的比例。

| 压缩算法 | 不加密 | AES-128-GCM | ChaCha20-Poly1305 | 压缩后大小 |
| --- | ---: | ---: | ---: | ---: |
| 不压缩 | 5.63 GB/s | 4.79 GB/s | 1.84 GB/s | 100% |
| LZ4 | 1.34 GB/s | 1.32 GB/s | 1.12 GB/s | 43.6% |
| zstd | 543.9 MB/s | 544.8 MB/s | 492.4 MB/s | 23.8% |
| Snappy | 1.11 GB/s | 1.07 GB/s | 954.0 MB/s | 36.2% |

![Linux TCP 使用 LZ4、zstd、Snappy 以及搭配不同加密算法时的性能](./diagrams/libatbus-benchmark/compression-encryption.echarts.json)

这组文本用 LZ4 压缩后还剩 43.6%，再用 AES-128-GCM 加密，吞吐量只比单用 LZ4 低 1.9%。zstd 能压到 23.8%，但每秒只能处理约 544 MB。CSV 按指定等级单独测量压缩后的大小，测试版本发送消息时固定用 `kBalanced`，不能用表中的吞吐量判断不同压缩等级的快慢。

Snappy 把这组文本压到 36.2%，吞吐量为 1.11 GB/s，压缩后大小和吞吐量都介于 LZ4 和 zstd 之间。叠加 AES-128-GCM 后，吞吐量只降低 2.9%。1 KB 至 300 KB 消息上，Snappy 的吞吐量是 zstd 的 2.1 至 4.5 倍；1 KB 至 64 KB 时比 LZ4 慢 7% 至 18%，300 KB 时比 LZ4 快 17%。

## 共享内存与 TCP {#shm-vs-tcp}

`shm://` 通过 TCP 完成握手，数据走共享内存。三平台共 315 组指定了加密或压缩算法的测试，数据通道协商结果均为 `none/none`。每段共享内存默认映射 256 MB，两端进程的峰值 RSS 各约 270 MB，TCP 为 11 至 40 MB。

下表列出共享内存吞吐量，括号内为同平台明文 TCP 吞吐量的倍数。WSL2 使用 glibc，WSL2 和 Windows 均以首轮 TCP 结果为准。

| 消息大小 | Linux | WSL2 | Windows |
| --- | ---: | ---: | ---: |
| 200 B | 553.9 MB/s (0.73×) | 531.8 MB/s (0.70×) | 193.7 MB/s (0.88×) |
| 1 KB | 2.16 GB/s (0.90×) | 2.20 GB/s (1.41×) | 1.02 GB/s (4.87×) |
| 8 KB | 6.97 GB/s (2.15×) | 7.52 GB/s (5.88×) | 4.05 GB/s (4.11×) |
| 64 KB | 9.66 GB/s (1.72×) | 4.52 GB/s (3.20×) | 3.77 GB/s (7.78×) |
| 300 KB | 6.58 GB/s (0.93×) | 1.69 GB/s (1.20×) | 4.69 GB/s (5.82×) |

![三个平台的明文 TCP 与共享内存性能对比](./diagrams/libatbus-benchmark/shm-platforms.echarts.json)

Windows 上，1 KB 及以上消息用共享内存时的吞吐量为 TCP 的 4.1 至 7.8 倍，200 B 时则低 12%。WSL2 上，8 KB 和 64 KB 的优势最明显。按 TCP 复测结果计算，1 KB 和 300 KB 的倍数只有 1.13 和 1.05。

:::caution 共享内存写入超时
本次压测的写入超时为 4 ms。发送进程写到一半被暂停超过这个时间，接收端就会跳过尚未写完的消息。Linux 的 110 组收发条数全部相符。WSL2 有 1 组少收 1 条，Windows 有 5 组各少收 1 至 5 条，都出现在 64 KB 或 300 KB 测试中。测试后将默认超时改为 1000 ms，并改用单调时钟。相同的暂停实验未再丢消息，表中吞吐量仍取自 `4d71928`。
:::

## 多个发送端共用一个接收端 {#multinode-scaling}

Linux 上，接收端独占 CPU 0，发送端共用其余 11 个逻辑核。节点总数包含接收端。1000 个节点时，每个发送端的缓冲区上限设为 1 MB，其余组为 8 MB。24 种配置、6 种消息大小和 4 种节点数共 576 组，其中 2 组按原配置重测后计入统计。

下表为明文 TCP 的总接收速率，单位为条/秒。

| 节点数 | 200 B | 256 B | 1 KB | 8 KB | 32 KB | 300 KB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 2 | 3.95M | 3.79M | 2.58M | 356.1K | 175.8K | 25.7K |
| 10 | 4.11M | 3.92M | 2.17M | 470.7K | 174.4K | 22.4K |
| 100 | 3.97M | 3.83M | 2.08M | 434.0K | 145.9K | 16.8K |
| 1000 | 4.09M | 3.74M | 1.97M | 411.2K | 150.2K | 18.5K |

![Linux 上 2、10、100 和 1000 个节点的明文 TCP 总接收速率和吞吐量](./diagrams/libatbus-benchmark/multinode-baseline.echarts.json)

576 组测试中，接收端的 CPU 占用都在 99.6% 至 100% 之间。节点数从 2 增至 1000 时，200 B 消息的 QPS 保持在 395 万至 411 万之间，1 KB、32 KB 和 300 KB 消息的 QPS 分别下降 24%、15% 和 28%。8 KB 在 10 个节点时最快。

![1000 个节点的加密和压缩测试，点线为 2 个节点的 LZ4、zstd 和 Snappy 结果](./diagrams/libatbus-benchmark/multinode-n1000-combos.echarts.json)

多个发送端可以并行压缩。用 `lz4@fast` 发送 300 KB 消息时，总接收速率从 2 个节点的每秒 3400 条升至 10 个节点的 1.33 万条。接收端仍要用一个核解压。1000 个节点时，两种 LZ4 配置每秒收到 1.17 万至 1.19 万条，低于明文的 1.85 万条。

Snappy 没有出现这种抬升。节点数从 2 增至 1000 时，1 KB 消息的总接收速率在每秒 77.8 万至 82.9 万条之间，300 KB 消息在每秒 3761 至 3880 条之间。1000 个节点时，Snappy 在 1 KB 及以上各档都低于 LZ4，32 KB 和 300 KB 还低于 zstd。一种解释是接收端解压 Snappy 的单核上限与单个发送端的压缩速度相近，多出的发送端用不上。接收端处理 Snappy 压缩消息为什么比 LZ4 慢这么多，原因尚未查明。

**满载会推迟同线程的定时器。** 1000 个节点的 144 组测试中，接收端峰值 RSS 最高为 348.2 MB。有 129 组出现过超过 1.5 秒的采样间隔，最长达 15.6 秒。一次 `poll()` 会持续处理各连接上已到达的数据，返回事件循环后才能采样和执行定时器。这个间隔不能当作单条消息的延迟。

## 测试局限 {#boundaries}

测试只测了同机单向满载吞吐量，未测 P50 或 P99 延迟、跨机网络、双向并发、多跳转发和进程内 `mem://`。Linux 的 8 KB 明文 TCP 测试中，接收速率在同一次运行内从每秒 46.3 万至 61 万条降到 33.7 万至 38.5 万条，不能据此判断小幅差异。Snappy 的数据来自后补的另一批测试，和首轮的 LZ4、zstd 结果不是同一批次。

## 原始数据 {#benchmark-data}

[交互式性能对比表](pathname:///benchmarks/libatbus/matrix.html)包含 850 组单对测试和 576 组多节点测试。WSL2 和 Windows 的两份 TCP 复测数据单独列出。构建和复现步骤见[完整报告](https://github.com/atframework/libatbus/blob/4c0691cfe612ee22ff723b1457b4884427b14709/docs/Benchmark.md)。

| 平台 | CSV |
| --- | --- |
| Linux | [TCP](pathname:///benchmarks/libatbus/linux-tcp.csv) · [共享内存](pathname:///benchmarks/libatbus/linux-shm.csv) · [多节点](pathname:///benchmarks/libatbus/multinode.csv) |
| WSL2 | [TCP，glibc](pathname:///benchmarks/libatbus/wsl-tcp.csv) · [glibc 复测](pathname:///benchmarks/libatbus/wsl-repeat-tcp.csv) · [TCP，mimalloc](pathname:///benchmarks/libatbus/wsl-mimalloc-tcp.csv) · [共享内存](pathname:///benchmarks/libatbus/wsl-shm.csv) |
| Windows | [TCP](pathname:///benchmarks/libatbus/windows-tcp.csv) · [TCP 复测](pathname:///benchmarks/libatbus/windows-repeat-tcp.csv) · [共享内存](pathname:///benchmarks/libatbus/windows-shm.csv) |

## 配置建议 {#conclusion}

同机通信需要加密时用 TCP。允许明文时，Windows 上以 1 KB 及以上消息为主的服务可优先试用共享内存。Linux 上先按实际消息大小比较两种通道，大量收发未压缩的大消息时也可测试 mimalloc。

带宽充足时，建议先关闭压缩。带宽受限时，用实际报文比较 LZ4 的处理速度和 zstd 节省的带宽。Snappy 的压缩后大小和吞吐量都介于两者之间，总接收速率也不随发送端增加而提升。若接收线程还要按时执行定时器，压测时应同时记录定时器延迟。
