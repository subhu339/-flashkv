# FlashKV — Multi-Threaded LSM-Tree Key-Value Storage Engine

A lightweight, persistent, thread-safe Key-Value storage engine written from scratch in **C++20**. Inspired by RocksDB, FlashKV optimizes write-heavy workloads using an in-memory **MemTable**, crash-safe **Write-Ahead Logging (WAL)**, immutable **Sorted String Tables (SSTables)**, and **Bloom Filters**.

## Architecture

```text
Write (Put/Del) ──► Append to WAL (Disk) ──► Insert into MemTable (RAM)
                                                    │ (When MemTable >= 4MB)
                                                    ▼
Read (Get) ───────► Check MemTable ──► Check Bloom Filter ──► Binary Search SSTable (Disk)
```

- **Write-Ahead Log (WAL):** Guarantees durability by appending binary records with CRC32 checksums before updating memory, enabling full state recovery after a crash.
- **Concurrent MemTable:** Uses `std::shared_mutex` to support parallel concurrent reads alongside serialized writes.
- **SSTables & Sparse Index:** Flushes sorted key-value blocks to immutable binary files on disk with an in-memory sparse index for fast offset lookups.
- **Bloom Filter:** Space-efficient bit-array filter per SSTable that eliminates unnecessary disk I/O for non-existent keys.

## Build & Run

### Prerequisites
- C++20 compatible compiler (`g++ 11+` or `clang++ 14+`)
- CMake `3.16+`

### Compile
```bash
mkdir build && cd build
cmake -DCMAKE_BUILD_TYPE=Release ..
make -j\$(nproc)
```

### Run Tests & Benchmarks
```bash
./test_engine
./benchmark
```

## Benchmarks *(Update with your measured results)*
Tested on Linux (Ubuntu 22.04, NVMe SSD, 1,000,000 keys, 16B key / 64B value):

| Workload | Throughput (ops/sec) | p99 Latency |
| :--- | :--- | :--- |
| Sequential Writes (`Put`) | ~XXX,XXX ops/s | XX µs |
| Random Reads (`Get` - Hit) | ~XXX,XXX ops/s | XX µs |
| Random Reads (`Get` - Miss w/ Bloom Filter) | ~XXX,XXX ops/s | XX µs |
| Random Reads (`Get` - Miss w/o Bloom Filter) | ~XX,XXX ops/s | XXX µs |

## Project Structure
- `include/` & `src/`: Core storage engine, WAL, MemTable, SSTable, and Bloom Filter implementation.
- `tests/test_engine.cpp`: Correctness and simulated crash-recovery tests.
- `tests/benchmark.cpp`: Multi-threaded throughput and p99 latency profiler.
