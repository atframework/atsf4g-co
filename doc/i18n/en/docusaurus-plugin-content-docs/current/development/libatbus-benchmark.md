---
title: libatbus Benchmark
---

# libatbus Benchmark

## Scope {#background}

On Linux, a single [libatbus](https://github.com/atframework/libatbus) receiver core handled **3.96 million 200 B messages per second** over TCP loopback. With 300 KB messages, it received 24,800 messages per second, or **7.09 GB/s**. Both runs used one sender and one receiver. Throughout this page, plaintext means that encryption and compression were both off.

:::caution Measuring application RPC capacity
These runs cover the `atbus::node` stack. Application RPCs also incur costs for [dispatch](../architecture/message-flow), [routing](../architecture/router), [proxy forwarding](../architecture/gateway-proxy), [tracing](../architecture/telemetry) and any database calls. Replay representative traffic with the [load test client](../services/robot) to measure service capacity.
:::

## Key results {#summary}

The table compares plaintext TCP runs with one receiver on Linux. Each cell gives the message rate (QPS) followed by payload throughput. K and M mean thousand and million. See the [libatbus-go benchmark](libatbus-go-benchmark) for Go results on the same host.

| Payload | One sender | 999 senders |
| --- | ---: | ---: |
| 200 B | 3.96M / 755.9 MB/s | 4.09M / 779.5 MB/s |
| 1 KB | 2.51M / 2.39 GB/s | 1.97M / 1.88 GB/s |
| 8 KB | 424.1K / 3.24 GB/s | 411.2K / 3.14 GB/s |
| 300 KB | 24.8K / 7.09 GB/s | 18.5K / 5.29 GB/s |

Adding senders made little difference to the total receive rate at 200 B. At 300 KB, aggregate throughput with 999 senders fell below that of a single sender. The benefit of shared memory also depended on message size. It beat TCP on Linux only at 8 KB and 64 KB.

## Environment and method {#method}

The December 12–13, 2026 runs used a static build of libatbus `4d71928` and protocol version 6. TCP uses the low 32 bits of the payload’s XXH3-64 checksum. Shared memory (`shm://`) uses all 64 bits. The tests exercised framing, Protobuf encoding and decoding, and the handshake, including X25519 key exchange for encrypted connections.

Snappy was added after the first round. Linux, WSL2 and Windows were each built and run again from `4c0691c`, which differs from `4d71928` only in the shared memory write timeout change and in Snappy support in the benchmark tools. The `shm://` and TCP repeat runs were not repeated.

| Environment | CPU and memory | Compiler | Allocator | Crypto library |
| --- | --- | --- | --- | --- |
| Debian 13, LXC | Ryzen 9 9950X, 12 vCPUs, 24 GB | GCC 14.2, `-O3` | mimalloc 2.1.9 | OpenSSL 3.5.7 |
| Debian 13, WSL2 | Ryzen 9 9950X3D, 32 threads, 32 GB | GCC 14.2, `-O3` | glibc or mimalloc | OpenSSL 3.5.9 |
| Windows 11, build 26300 | Ryzen 9 9950X3D, 32 threads, 125 GB | MSVC 14.52, `/O2` | MSVC CRT | LibreSSL 4.4.0 |

Senders and receivers ran in separate processes on the same host. Each pair established a control connection and a data connection. Senders streamed fixed-size JSON-like text, pausing when the send buffer filled until the queue drained. The receiver checked the 8-byte sequence number in each message.

QPS counts application messages received per second. Throughput counts original payload bytes, excluding headers and any change in size due to compression or encryption. KB, MB and GB use multiples of 1024. CPU usage of 100% means one fully occupied core.

Single-pair runs lasted 15 seconds and multi-node runs lasted 10 seconds. Both excluded the first 2 seconds and used the median weighted by sample duration. Single-pair runs excluded samples shorter than 0.2 seconds or below 20% of peak rate. Multi-node runs required at least 3 seconds of samples at or above 80% of peak rate.

Sent and received counts matched in every single-pair TCP run. The `seq_gaps` and `errors` columns include sequence anomalies during warm-up, when messages on the control and data connections arrived out of order during the switch to the data connection. No sequence anomalies occurred during steady traffic.

## TCP performance by platform {#platform-allocator}

### Plaintext throughput {#tcp-baseline}

| Payload | Linux | WSL2 (mimalloc) | WSL2 (glibc) | Windows |
| --- | ---: | ---: | ---: | ---: |
| 200 B | 755.9 MB/s | 839.6 MB/s | 765.2 MB/s | 220.7 MB/s |
| 1 KB | 2.39 GB/s | 1.93 GB/s | 1.55 GB/s | 215.4 MB/s |
| 8 KB | 3.24 GB/s | 1.36 GB/s | 1.28 GB/s | 1008.9 MB/s |
| 64 KB | 5.63 GB/s | 3.97 GB/s | 1.41 GB/s | 496.7 MB/s |
| 300 KB | 7.09 GB/s | 4.13 GB/s | 1.41 GB/s | 825.9 MB/s |

![Plaintext TCP message rates and throughput on Linux, WSL2 and Windows](./diagrams/libatbus-benchmark/tcp-platforms.echarts.json)

With mimalloc on both systems, WSL2 throughput ranged from 70% to 130% of Linux throughput in 121 of 130 cases. The largest gap was at 8 KB in plaintext, where WSL2 reached 42% of Linux throughput. Switching to glibc on WSL2 still gave about 1.3 GB/s at that size. The cause remains unclear.

Windows reached 9% to 30% of Linux plaintext TCP throughput. Across 110 TCP configurations, the median difference between two runs was 14.5% on Windows and 5.3% on WSL2. The hosts also differed in CPU and crypto library, so the platform comparisons are approximate.

### Memory allocators on WSL2 {#allocator-impact}

The same binary ran with glibc and with mimalloc loaded via `LD_PRELOAD`. Solid lines show mimalloc and dashed lines show glibc.

![WSL2 allocator comparison for plaintext, AES-128-GCM, LZ4 and zstd](./diagrams/libatbus-benchmark/allocator-wsl.echarts.json)

The largest differences were for large, uncompressed messages. Across two glibc runs, plaintext throughput ranged from 1.41 to 1.82 GB/s at 64 KB and from 1.41 to 1.62 GB/s at 300 KB. With mimalloc, throughput reached **3.97 GB/s and 4.13 GB/s**, respectively. Peak resident memory (RSS) at the receiver increased by 6.0 to 8.1 MB.

Mimalloc was faster in 115 of 130 cases against the first glibc run and in 62 of 110 against the repeat run. With compression enabled, the median difference from the glibc repeat run stayed within 11% at each payload size.

## Encryption and compression {#crypto-compression}

### Ciphers {#crypto-algorithms}

The table gives single-pair QPS on Linux TCP with compression off.

| Cipher | 200 B | 1 KB | 8 KB | 64 KB | 300 KB |
| --- | ---: | ---: | ---: | ---: | ---: |
| Plaintext | 3.96M | 2.51M | 424.1K | 92.2K | 24.8K |
| AES-128-GCM | 1.70M | 1.21M | 282.2K | 78.5K | 18.1K |
| AES-192-GCM | 1.70M | 1.25M | 280.9K | 89.6K | 17.8K |
| AES-256-GCM | 1.68M | 1.21M | 272.0K | 76.3K | 17.6K |
| ChaCha20-Poly1305 | 934.9K | 712.9K | 162.6K | 30.2K | 6.6K |
| ChaCha20 | 314.0K | 81.3K | 10.5K | 1.4K | 285 |

![Linux TCP message rates and throughput for six cipher settings](./diagrams/libatbus-benchmark/crypto-tcp.echarts.json)

The Linux host supports AES-NI. At 200 B, AES-GCM delivered 42% to 43% of plaintext QPS. At 64 KB, AES-128-GCM and AES-256-GCM reached 4.79 and 4.66 GB/s, down 15% and 17% from plaintext. AES-192-GCM outperformed AES-128-GCM by 14% at 64 KB in this run. The gap did not recur at other sizes or on WSL2.

On Windows, AES-GCM reached 10% to 26% of plaintext throughput for messages of 8 KB and above, trailing ChaCha20-Poly1305 at 15% to 47%. The reason remains unclear. Avoid raw ChaCha20. It has no authentication tag and delivered only 1% to 8% of plaintext throughput on Linux.

### Encryption after compression {#compression-encryption}

Compression starts at a body size of 1024 B, so the 200 B and 256 B messages marked with an asterisk in the charts bypassed it. The table shows 64 KB messages over single-pair Linux TCP. The last column gives the fraction of the original text left after a separate compression test at the default level.

| Codec | No encryption | AES-128-GCM | ChaCha20-Poly1305 | Size left |
| --- | ---: | ---: | ---: | ---: |
| None | 5.63 GB/s | 4.79 GB/s | 1.84 GB/s | 100% |
| LZ4 | 1.34 GB/s | 1.32 GB/s | 1.12 GB/s | 43.6% |
| zstd | 543.9 MB/s | 544.8 MB/s | 492.4 MB/s | 23.8% |
| Snappy | 1.11 GB/s | 1.07 GB/s | 954.0 MB/s | 36.2% |

![Linux TCP rates with LZ4, zstd and Snappy alone and in combination with encryption](./diagrams/libatbus-benchmark/compression-encryption.echarts.json)

LZ4 reduced the text to 43.6% of its original size. Adding AES-128-GCM reduced throughput by just 1.9% compared with LZ4 alone. Zstd reduced the text to 23.8% but processed only about 544 MB/s. The CSV records sizes measured separately at the requested level. The tested build used `kBalanced` when sending messages, so these throughput figures cannot rank compression levels.

Snappy reduced the text to 36.2% and reached 1.11 GB/s, between LZ4 and zstd in both compressed size and throughput. Adding AES-128-GCM cost only 2.9%. From 1 KB to 300 KB, Snappy delivered 2.1 to 4.5 times the throughput of zstd. From 1 KB to 64 KB it was 7% to 18% slower than LZ4, and at 300 KB it was 17% faster.

## Shared memory and TCP {#shm-vs-tcp}

With `shm://`, the handshake uses TCP and data travels through shared memory. Across all three platforms, the data channel negotiated `none/none` in all 315 runs that requested encryption or compression. Each shared segment mapped 256 MB by default. Peak RSS was about 270 MB per process, compared with 11 to 40 MB for TCP.

Each cell gives shared memory throughput and its ratio to plaintext TCP on the same platform. WSL2 used glibc. The ratios use the first TCP run on WSL2 and Windows.

| Payload | Linux | WSL2 | Windows |
| --- | ---: | ---: | ---: |
| 200 B | 553.9 MB/s (0.73×) | 531.8 MB/s (0.70×) | 193.7 MB/s (0.88×) |
| 1 KB | 2.16 GB/s (0.90×) | 2.20 GB/s (1.41×) | 1.02 GB/s (4.87×) |
| 8 KB | 6.97 GB/s (2.15×) | 7.52 GB/s (5.88×) | 4.05 GB/s (4.11×) |
| 64 KB | 9.66 GB/s (1.72×) | 4.52 GB/s (3.20×) | 3.77 GB/s (7.78×) |
| 300 KB | 6.58 GB/s (0.93×) | 1.69 GB/s (1.20×) | 4.69 GB/s (5.82×) |

![Plaintext TCP and shared memory performance on all three platforms](./diagrams/libatbus-benchmark/shm-platforms.echarts.json)

On Windows, shared memory delivered 4.1 to 7.8 times TCP throughput at 1 KB and above, but 12% less at 200 B. WSL2 saw its largest gains at 8 KB and 64 KB. Using the repeat TCP run as the baseline puts the ratios at just 1.13 and 1.05 for 1 KB and 300 KB.

:::caution Shared memory write timeout
The tested build used a 4 ms write timeout. If a sender paused mid-write for longer, the receiver skipped the unfinished message. Counts matched in all 110 Linux runs. One WSL2 run missed one message and five Windows runs missed one to five each, all at 64 KB or 300 KB. A follow-up build used a 1000 ms default and a monotonic clock. It missed no messages in the same pause test. The throughput figures above still refer to `4d71928`.
:::

## Multiple senders and one receiver {#multinode-scaling}

On Linux, the receiver had CPU 0 to itself. Senders shared the other 11 logical CPUs. Node counts include the receiver. Each sender had a 1 MB buffer limit at 1000 nodes and 8 MB otherwise. The 576 results cover 24 configurations, six payload sizes and four node counts. Two cases required reruns with the same settings.

The table gives aggregate plaintext TCP receive rates in messages per second.

| Nodes | 200 B | 256 B | 1 KB | 8 KB | 32 KB | 300 KB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 2 | 3.95M | 3.79M | 2.58M | 356.1K | 175.8K | 25.7K |
| 10 | 4.11M | 3.92M | 2.17M | 470.7K | 174.4K | 22.4K |
| 100 | 3.97M | 3.83M | 2.08M | 434.0K | 145.9K | 16.8K |
| 1000 | 4.09M | 3.74M | 1.97M | 411.2K | 150.2K | 18.5K |

![Aggregate plaintext TCP rates and throughput for 2, 10, 100 and 1000 nodes on Linux](./diagrams/libatbus-benchmark/multinode-baseline.echarts.json)

Receiver CPU usage stayed between 99.6% and 100% across all 576 runs. As the node count grew from 2 to 1000, the 200 B rate stayed between 3.95 and 4.11 million messages per second. Rates at 1 KB, 32 KB and 300 KB fell by 24%, 15% and 28%, respectively. The 8 KB rate peaked at 10 nodes.

![Encryption and compression at 1000 nodes with dotted two-node references for LZ4, zstd and Snappy](./diagrams/libatbus-benchmark/multinode-n1000-combos.echarts.json)

Multiple senders can compress in parallel. With `lz4@fast` and 300 KB messages, the receive rate rose from 3,400 messages per second at 2 nodes to 13,300 at 10 nodes. The receiver still decompressed on one core. At 1000 nodes the two LZ4 settings delivered 11,700 to 11,900 messages per second, below the plaintext rate of 18,500.

Snappy showed no such lift. From 2 to 1000 nodes, its aggregate rate for 1 KB messages stayed between 778,000 and 829,000 messages per second, and for 300 KB messages between 3,761 and 3,880. At 1000 nodes, Snappy trailed LZ4 at every size from 1 KB up, and also trailed zstd at 32 KB and 300 KB. One explanation is that the receiver's single-core limit for decompressing Snappy is close to the compression speed of one sender, so extra senders add nothing. Why the receiver handles Snappy messages so much more slowly than LZ4 remains unexplained.

**Saturation can delay timers on the same thread.** Across the 144 runs at 1000 nodes, receiver RSS peaked at 348.2 MB. In 129 runs, at least one sampling interval exceeded 1.5 seconds. The longest was 15.6 seconds. A single `poll()` call can keep draining incoming data across connections. Sampling and timers must wait for it to return. This interval does not measure individual message latency.

## Limitations {#boundaries}

These runs measured one-way throughput under continuous load on one host. They did not measure P50 or P99 latency, physical networks, bidirectional traffic, multiple hops or in-process `mem://`. During a single Linux plaintext TCP run at 8 KB, the rate dropped from 463,000–610,000 to 337,000–385,000 messages per second. Small differences at this size are inconclusive. The Snappy results come from a later batch of runs, so their comparison with the first-round LZ4 and zstd results crosses batches.

## Data {#benchmark-data}

The [interactive results table](pathname:///benchmarks/libatbus/matrix.html?lang=en) covers 850 single-pair and 576 multi-node runs. The WSL2 and Windows TCP repeats are separate downloads. The [full report](https://github.com/atframework/libatbus/blob/4c0691cfe612ee22ff723b1457b4884427b14709/docs/Benchmark.md) includes build and reproduction steps.

| Platform | CSV |
| --- | --- |
| Linux | [TCP](pathname:///benchmarks/libatbus/linux-tcp.csv) · [Shared memory](pathname:///benchmarks/libatbus/linux-shm.csv) · [Multiple nodes](pathname:///benchmarks/libatbus/multinode.csv) |
| WSL2 | [TCP, glibc](pathname:///benchmarks/libatbus/wsl-tcp.csv) · [glibc repeat](pathname:///benchmarks/libatbus/wsl-repeat-tcp.csv) · [TCP, mimalloc](pathname:///benchmarks/libatbus/wsl-mimalloc-tcp.csv) · [Shared memory](pathname:///benchmarks/libatbus/wsl-shm.csv) |
| Windows | [TCP](pathname:///benchmarks/libatbus/windows-tcp.csv) · [TCP repeat](pathname:///benchmarks/libatbus/windows-repeat-tcp.csv) · [Shared memory](pathname:///benchmarks/libatbus/windows-shm.csv) |

## Configuration guidance {#conclusion}

Use TCP when local traffic requires encryption. If plaintext is acceptable and most messages are at least 1 KB, try shared memory on Windows. On Linux, compare both transports at representative message sizes. Include mimalloc in tests with frequent large, uncompressed messages.

Start with compression off when bandwidth is plentiful. On constrained links, test real messages to weigh LZ4’s speed against the bandwidth saved by zstd. Snappy fell between the two in both compressed size and throughput, and its aggregate rate did not rise with more senders. If the receiver thread also runs time-sensitive callbacks, measure timer delays under load.
