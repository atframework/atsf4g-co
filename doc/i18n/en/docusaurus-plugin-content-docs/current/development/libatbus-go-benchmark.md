---
title: libatbus-go Benchmark
---

# libatbus-go Benchmark

## Scope {#background}

With the default Linux settings, [libatbus-go](https://github.com/atframework/libatbus-go) received **2.68 million 200 B messages per second** over TCP loopback with one sender and one receiver. Throughput reached **5.49 GB/s** with 300 KB messages. Both runs used plaintext, which here means encryption and compression were both off.

:::caution Measuring application RPC capacity
The tests cover the communication library’s node stack. To size an `atsf4g-go` service, replay representative traffic that also exercises RPC encoding and decoding, [ActorExecutor scheduling](../architecture/golang-framework#actor-executor), routing, logging and database access.
:::

## Key results {#summary}

Each cell shows the receive rate (QPS) and payload throughput for plaintext TCP on Linux. K and M mean thousand and million. The single-pair runs used Go defaults. The multi-node runs reserved four cores for the receiver.

| Payload | One sender | 999 senders |
| --- | ---: | ---: |
| 200 B | 2.68M / 510.4 MB/s | 1.63M / 311.7 MB/s |
| 1 KB | 1.97M / 1.88 GB/s | 1.41M / 1.34 GB/s |
| 8 KB | 454.8K / 3.47 GB/s | 498.3K / 3.80 GB/s |
| 300 KB | 19.2K / 5.49 GB/s | 16.2K / 4.63 GB/s |

Go and [C++ libatbus](libatbus-benchmark) ran on the same Linux host. With one core per process, Go delivered **59% to 82%** of C++ plaintext QPS. Go could use multiple cores by default. Its 7% lead at 8 KB was within the observed run-to-run variation.

## Environment and method {#method}

The tests used Go 1.27.4, libatbus-go `5b49ff2` with additional receiver changes for decoding common messages directly, and atframe-utils-go `183913c`. The C++ reference used `4d71928` with mimalloc 2.1.9. Both implementations used protocol version 6, the low 32 bits of XXH3-64 for TCP frame checksums and identical JSON-like text generated with a fixed seed.

| Environment | CPU and memory | Single-pair settings |
| --- | --- | --- |
| Debian 13.7, LXC | Ryzen 9 9950X, 12 vCPUs, 24 GB | `GOMAXPROCS=12`, `GOGC=100`, `CGO_ENABLED=0` |
| Windows 11, build 26300 | Ryzen 9 9950X3D, 32 threads, 125 GB | Both processes shared six idle physical cores, one hardware thread per core, `GOMAXPROCS=6`, `GOGC=100` |

The sender reserves space for the frame header, fills in the checksum and length, then queues the entire buffer. With AEAD encryption alone, it encrypts the body in place. If the first queued frame is at most 7168 B, the sender tries to batch writes up to a total of `64 KB - 256 B`.

The receiver can parse common Protobuf headers and bodies containing a single `forward_data` entry directly. It falls back to `proto.Unmarshal` for parts with unknown fields or other formats. Plaintext data can refer directly to the frame buffer during processing. Checksums accounted for at most 4% of CPU samples on each side in the Linux plaintext pair tests. The tests did not isolate the effect of the checksum algorithm.

Each pair of processes opened a control connection and a data connection on the same host. Encrypted connections used X25519 for key exchange. Senders ran at full speed. QPS counts application messages received per second. Throughput uses original payload bytes, excluding headers and size changes from encryption or compression. KB, MB and GB use multiples of 1024. One fully occupied core counts as 100% CPU. Go can run I/O, the node loop and garbage collection (GC) on separate cores.

Single-pair runs lasted 15 seconds and multi-node runs lasted 10 seconds. Both excluded the first 2 seconds and samples spanning the first connection closure, then used the median weighted by sample duration. Single-pair runs discarded samples shorter than 0.2 seconds or below 20% of peak rate. Multi-node runs required at least 3 seconds of samples at or above 80% of peak rate.

The send queue holds up to 1024 frames. For single-pair runs, the tool also limits pending writes based on payload size and the buffer limit in bytes. At the limit, the sender waits for a write completion before resuming. Sent and received counts matched in the single-pair runs on both Linux and Windows.

## Single-pair TCP and the C++ comparison {#platform-cpp}

### Linux defaults and CPU pinning {#tcp-baseline}

![Plaintext Go TCP rates on Linux and Windows with C++ results from the same Linux host](./diagrams/libatbus-go-benchmark/tcp-platforms.echarts.json)

The pinned runs used CPU 0 and CPU 1, one per process, with `GOMAXPROCS=1`. The table compares plaintext QPS. The last column uses unrounded rates.

| Payload | Go default | Go pinned | C++ | Go pinned / C++ |
| --- | ---: | ---: | ---: | ---: |
| 200 B | 2.68M | 2.34M | 3.96M | 59% |
| 1 KB | 1.97M | 1.60M | 2.51M | 64% |
| 8 KB | 454.8K | 309.3K | 424.1K | 73% |
| 64 KB | 74.5K | 75.3K | 92.2K | 82% |
| 300 KB | 19.2K | 16.7K | 24.8K | 68% |

Receiver CPU usage ranged from 183% to 224% at the default settings. With AES-128-GCM, pinned Go reached 42% to 66% of C++ QPS with the same cipher on the same host.

### Windows receive buffer {#windows-buffer}

Windows received 3.38 million 200 B plaintext messages per second, 26% more than Linux. At 1 KB, 64 KB and 300 KB, writes stalled when the sender filled the receive window. At 64 KB, 23% of write stalls lasted 10 to 16 ms.

Libatbus-go uses the system buffer size by default. A separate build set only the receiver’s `SO_RCVBUF` to 4 MB and ran all 110 cases. The table shows plaintext throughput.

| Payload | System default | SO_RCVBUF = 4 MB | Throughput ratio |
| --- | ---: | ---: | ---: |
| 200 B | 645.3 MB/s | 652.3 MB/s | 1.01× |
| 1 KB | 423.5 MB/s | 1.95 GB/s | 4.71× |
| 8 KB | 838.2 MB/s | 852.2 MB/s | 1.02× |
| 64 KB | 555.9 MB/s | 3.44 GB/s | 6.34× |
| 300 KB | 511.1 MB/s | 5.87 GB/s | 11.75× |

Increasing the receive buffer eliminated the stalls. Increasing only the send buffer did not help. At 8 KB, Windows still delivered just 24% of Linux throughput. In a separate experiment, allowing larger frames in batched writes reduced sender CPU usage from 160% to 57% with little change in QPS. The reason for the 8 KB gap remains unclear.

### Garbage collection and memory use {#gc-impact}

Raising `GOGC` from 100 to 800 on Linux increased QPS by **8.0%** on average across 30 cases. The median increase was 7.5%. The sum of the two processes’ peak resident memory (RSS) rose from 33–93 MB to 88–894 MB. The table shows plaintext results, with the two RSS sums in the same order as the QPS columns.

| Payload | GOGC=100 | GOGC=800 | QPS change | Sum of peak RSS |
| --- | ---: | ---: | ---: | ---: |
| 200 B | 2.68M | 2.88M | +7.4% | 37.5 → 101.3 MB |
| 1 KB | 1.97M | 2.08M | +5.6% | 48.1 → 165.0 MB |
| 8 KB | 454.8K | 339.3K | -25.4% | 72.2 → 261.2 MB |
| 64 KB | 74.5K | 80.0K | +7.4% | 79.4 → 318.5 MB |
| 300 KB | 19.2K | 20.3K | +5.7% | 77.4 → 298.0 MB |

![Linux results for plaintext, AES-128-GCM, lz4 and zstd at both GOGC settings](./diagrams/libatbus-go-benchmark/gc-impact.echarts.json)

At 300 KB with AES-128-GCM, QPS rose 28%. At 8 KB in plaintext it fell 25.4%. Keep the default when many senders share a machine, since the extra memory per process adds up.

### Unix domain sockets and TCP {#unix-vs-tcp}

On Linux, switching to `unix://` changed plaintext QPS by less than 5% at every size. Either transport is a reasonable choice for local traffic.

| Payload | TCP | Unix domain socket | QPS change |
| --- | ---: | ---: | ---: |
| 200 B | 510.4 MB/s | 486.4 MB/s | -4.7% |
| 1 KB | 1.88 GB/s | 1.83 GB/s | -2.5% |
| 8 KB | 3.47 GB/s | 3.46 GB/s | -0.3% |
| 64 KB | 4.55 GB/s | 4.76 GB/s | +4.7% |
| 300 KB | 5.49 GB/s | 5.37 GB/s | -2.1% |

## Encryption and compression {#crypto-compression}

### Ciphers {#crypto-algorithms}

The table shows single-pair TCP QPS with Linux defaults and compression off.

| Cipher | 200 B | 1 KB | 8 KB | 64 KB | 300 KB |
| --- | ---: | ---: | ---: | ---: | ---: |
| Plaintext | 2.68M | 1.97M | 454.8K | 74.5K | 19.2K |
| AES-128-GCM | 805.9K | 663.2K | 291.6K | 47.9K | 9.7K |
| AES-192-GCM | 792.4K | 656.8K | 287.2K | 44.6K | 9.6K |
| AES-256-GCM | 780.5K | 662.4K | 286.1K | 46.4K | 9.7K |
| ChaCha20-Poly1305 | 737.1K | 560.6K | 196.1K | 30.1K | 6.4K |
| ChaCha20 | 547.0K | 236.2K | 44.0K | 5.7K | 1.2K |

![Linux TCP message rates and throughput for six cipher settings](./diagrams/libatbus-go-benchmark/crypto-tcp.echarts.json)

AES-GCM reduced throughput by 36% to 71% relative to plaintext. The three key lengths differed by at most 7%. Avoid raw ChaCha20. It lacks an authentication tag and ran slower than ChaCha20-Poly1305.

### Encryption after compression {#compression-encryption}

Bodies under 1024 B bypass compression, including the 200 B and 256 B messages marked with an asterisk in the charts. The table shows single-pair Linux TCP throughput at the `balanced` level without encryption. The last column gives the fraction of a 1 KB text payload left after a separate compression test.

| Codec | 1 KB | 64 KB | 300 KB | Size left at 1 KB |
| --- | ---: | ---: | ---: | ---: |
| Plaintext | 1.88 GB/s | 4.55 GB/s | 5.49 GB/s | 100% |
| snappy | 432.1 MB/s | 847.6 MB/s | 695.4 MB/s | 50.0% |
| lz4 | 353.8 MB/s | 629.3 MB/s | 434.5 MB/s | 57.2% |
| zstd | 119.3 MB/s | 301.0 MB/s | 257.6 MB/s | 40.2% |
| zlib | 85.6 MB/s | 169.5 MB/s | 152.5 MB/s | 32.0% |

![Four compression algorithms on Linux and AES-128-GCM results for uncompressed, snappy and lz4 messages](./diagrams/libatbus-go-benchmark/compression-encryption.echarts.json)

Snappy was fastest on this text and produced smaller messages than lz4. Zlib gave the smallest output, 14% to 20% smaller than zstd, at 28% to 44% lower throughput. Both ends reuse zstd and zlib codecs through `sync.Pool`. Each message can still be decompressed independently.

The sender compresses before encrypting. At 1 KB, lz4 delivered 362,300 messages per second, or 320,400 with AES-128-GCM added. At the same size, adding encryption to zstd or zlib retained 94% to 100% of the compression-only rate.

## Multiple senders and one receiver {#multinode-scaling}

The Linux receiver had CPUs 0–3 to itself with `GOMAXPROCS=4`. Senders shared CPUs 4–11 with `GOMAXPROCS=1` per process. Node counts include the receiver. **All 480 runs qualified** across 20 configurations, six payload sizes and four node counts. The table gives aggregate plaintext TCP receive rates in messages per second.

| Nodes | 200 B | 256 B | 1 KB | 8 KB | 32 KB | 300 KB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 2 | 2.71M | 2.76M | 1.80M | 301.7K | 142.3K | 23.5K |
| 10 | 2.54M | 2.54M | 2.15M | 669.9K | 148.9K | 17.1K |
| 100 | 1.76M | 1.83M | 2.08M | 559.9K | 138.0K | 16.3K |
| 1000 | 1.63M | 1.63M | 1.41M | 498.3K | 134.4K | 16.2K |

![Aggregate plaintext TCP rates and throughput for 2, 10, 100 and 1000 nodes on Linux](./diagrams/libatbus-go-benchmark/multinode-baseline.echarts.json)

Receive rates peaked at 2 nodes for 200 B, 256 B and 300 KB messages, and at 10 nodes for 1 KB, 8 KB and 32 KB. Increasing the count from 10 to 1000 reduced rates by 5% to 36% across sizes. The longest sampling interval in all 480 runs was 1.0 second.

![Encryption and compression at 1000 nodes with dotted two-node references for snappy and lz4](./diagrams/libatbus-go-benchmark/multinode-n1000-combos.echarts.json)

Multiple senders can compress in parallel. At 300 KB with lz4, the rate rose from 1,583 messages per second at 2 nodes to 8,525 at 1000 nodes, a factor of 5.4. At 1000 nodes, snappy delivered 9,270 messages per second and plaintext delivered 16,193.

The table compares aggregate plaintext TCP rates at 1000 nodes. The Go receiver had four cores available and the C++ receiver had one. At 8 KB, Go delivered 21% more messages per second while using about 3.9 cores.

| Payload | Go QPS | C++ QPS | Go / C++ | Go receiver CPU |
| --- | ---: | ---: | ---: | ---: |
| 200 B | 1.63M | 4.09M | 40% | 273% |
| 256 B | 1.63M | 3.74M | 43% | 332% |
| 1 KB | 1.41M | 1.97M | 72% | 367% |
| 8 KB | 498.3K | 411.2K | 121% | 388% |
| 32 KB | 134.4K | 150.2K | 90% | 384% |
| 300 KB | 16.2K | 18.5K | 88% | 361% |

## Memory use and tuning {#memory-analysis}

### Receiver memory and `GOMEMLIMIT` {#receiver-memory}

Across the standard 1000-node runs, peak receiver RSS was highest at **1.51 GB** for 300 KB plaintext messages. In a separate 90-second test, the live heap after GC ranged from 0.40 to 0.98 GB, with a median of about 658 MB. The first and last 30 seconds had medians of 652 and 664 MB, with no sustained growth.

After a forced GC at 30 seconds, the live heap was 701 MB. Pending large frames accounted for 508 MB (72%), read buffers for 1998 connections used 122 MB and connection state used 62 MB. In three separate connection cycles, the live heap fell back to at most 1.4 MB and the goroutine count returned from 1205 to 5 each time 300 senders disconnected. These tests found no memory leak.

Each of the four runs below used 1000 nodes and 300 KB plaintext messages for 30 seconds. QPS here is the average during continuous traffic. The standard runs above use a weighted median.

| Receiver setting | Mean QPS | Mean RSS | Peak RSS | GC cycles/s | GC share of CPU |
| --- | ---: | ---: | ---: | ---: | ---: |
| `GOGC=100` | 14554 | 1.28 GB | 1.74 GB | 7.3 | 8.7% |
| `GOMEMLIMIT=1GiB` | 14088 | 898 MB | 954 MB | 11.6 | 13.5% |
| `GOGC=50` | 14107 | 856 MB | 1.09 GB | 15.3 | 17.0% |
| `GOMEMLIMIT=600MiB` | 12892 | 479 MB | 604 MB | 35.5 | 30.2% |

With `GOMEMLIMIT=1GiB`, mean RSS fell 32% and QPS fell 3.2% relative to defaults. The `600MiB` setting fell below the median live heap for this workload. GC ran 4.9 times as often and QPS dropped 11%.

### Sender memory with reusable encoders {#zstd-sender-memory}

In a test with 300 senders, each process used `GOMAXPROCS=1` and sent 300 KB messages. Private memory per process was 6.4 MB for plaintext, 7.0 MB for zlib and 8.8 MB for zstd. The zstd encoder used a 1 MB history window. Allocations averaged 719 KB per message with zstd.

In the 1000-node zstd test at 300 KB, each of the 999 senders used about 8.7 MB of private memory, or 8.5 GB in total. Available system memory stayed at or above 11.8 GB, well above the test’s memory cutoff.

## Limitations {#boundaries}

These runs measured one-way throughput under continuous load on one host. They did not measure latency percentiles, physical networks, bidirectional traffic, multi-hop forwarding or handshake time in isolation. Messages can remain in send queues or socket buffers at the end of multi-node runs, so senders can queue more messages than the receiver counts.

Across four runs each of 30 Linux configurations, the median spread between the highest and lowest rates was 2%, with a maximum of 10%. Other applications ran on the Windows workstation, so differences within 25% are inconclusive there. At 1000 nodes, receive rates still varied considerably for messages of 8 KB and above. The cause remains unclear.

## Data {#benchmark-data}

The [full report](https://github.com/atframework/libatbus-go/blob/d0f217f395c0a41b8240d5ffc5de99d3ffd5ec46/docs/Benchmark.md) includes build and reproduction steps. Only summaries remain for repeat runs, memory tests and CPU profiles. The archive does not include per-second samples or heap snapshots.

| Test | CSV | Runs |
| --- | --- | ---: |
| Single-pair TCP | [Linux](pathname:///benchmarks/libatbus-go/summary.linux.csv) · [Windows](pathname:///benchmarks/libatbus-go/summary.windows.csv) | 110 each |
| Windows receive buffer | [4 MB](pathname:///benchmarks/libatbus-go/summary.windows_rcvbuf4m.csv) | 110 |
| Linux CPU pinning | [GOMAXPROCS=1](pathname:///benchmarks/libatbus-go/summary.linux_single.csv) | 30 |
| Linux GC | [GOGC=800](pathname:///benchmarks/libatbus-go/summary.linux_gogc800.csv) | 30 |
| Linux local transport | [Unix domain socket](pathname:///benchmarks/libatbus-go/summary.linux_unix.csv) | 5 |
| Linux multiple nodes | [2, 10, 100 and 1000 nodes](pathname:///benchmarks/libatbus-go/multi_summary.linux.csv) | 480 |

## Configuration guidance {#conclusion}

Start with compression off when bandwidth is plentiful. On constrained links, test snappy and zstd with real messages and compare CPU use and compressed size. When many senders share one receiver, reserve cores for the receiver, measure the live heap under load and set `GOMEMLIMIT` above it.
