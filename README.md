# FlashKV

A multi-threaded, persistent key-value storage engine in C++20, built on the LSM-tree design.

---

## Architecture

### Write path

```
Put(key, value)
     │
     ▼
 ┌────────┐   append record   ┌──────────┐
 │ KVStore│ ─────────────────▶│  WAL     │  (crash-safe, append-only binary log)
 └────────┘                   └──────────┘
     │
     │ insert
     ▼
 ┌────────────┐
 │  MemTable  │  (std::map, sorted, in RAM, shared_mutex)
 └────────────┘
     │  size >= limit → Flush()
     ▼
 ┌──────────────────────────────────────┐
 │  SSTableWriter                       │
 │  1. write  000001.tmp  (data+index   │
 │            +bloom+footer)            │
 │  2. fsync                            │
 │  3. rename .tmp → .sst  (atomic)     │
 └──────────────────────────────────────┘
  → old WAL deleted; MemTable cleared; new WAL started
```

### Read path

```
Get(key)
     │
     ▼
 ┌────────────┐
 │  MemTable  │── Found ──────────────────────────────▶ return value
 │            │── Tombstone ──────────────────────────▶ return nullopt
 │            │── NotFound
 └────────────┘
     │
     │ search SSTables newest → oldest
     ▼
 ┌──────────────┐
 │ BloomFilter  │── "definitely not" ─────────────────▶ skip file, next SSTable
 └──────────────┘
     │ might contain
     ▼
 ┌──────────────┐
 │ Sparse Index │  binary search → block offset
 └──────────────┘
     │
     ▼
 ┌──────────────┐
 │ Data section │  linear scan ≤16 entries
 └──────────────┘── Found ──────────────────────────▶ return value
                 ── Tombstone ──────────────────────▶ return nullopt
                 ── NotFound → try next (older) SSTable
```

---

## Components

**WAL (Write-Ahead Log):** An append-only binary file. Every write (Put or Delete) is recorded here before it touches the MemTable. After a crash, replaying the WAL restores the in-memory state exactly. Each record includes a CRC32 checksum; replay stops at the first bad checksum so a torn record at the end of the file never corrupts earlier data.

**MemTable:** An in-memory sorted map (`std::map<string, Entry>`) protected by a `std::shared_mutex`. Many reader threads can hold a shared lock simultaneously; a writer acquires an exclusive lock. Deleted keys are stored as tombstones rather than being erased, so the read path can stop immediately on seeing one instead of continuing to search older SSTables.

**SSTable (Sorted String Table):** An immutable on-disk file. The data section holds entries sorted by key. A sparse index (one entry every 16 keys) lives after the data, followed by a Bloom filter and a fixed-size footer. Writing is safe by design: the writer creates a `.tmp` file, fsyncs it, then renames it to `.sst`. An atomic rename means a crash can never leave a half-written SSTable visible to readers.

**Bloom Filter:** A probabilistic membership structure using ~10 bits per key and 7 hash functions derived by double hashing from FNV-1a and a second hash. It never produces false negatives (a key that was added is always found), so a "definitely not present" answer lets the reader skip the entire SSTable without a single disk read. This is the main performance win for miss-heavy read workloads.

---

## Design decisions

| Decision | Reason |
|---|---|
| **Tombstones** | SSTables are immutable, so a delete cannot remove an older entry. A tombstone written to a newer SSTable shadows it. |
| **Atomic SSTable write** | Write `.tmp`, fsync, rename. The OS guarantees rename is all-or-nothing, so a crash never leaves a corrupt `.sst`. |
| **Old WAL deleted after flush** | The WAL only protects data not yet on disk. Once the SSTable is written, the WAL's records are redundant. |
| **Recovery stops at first bad CRC** | A crash can leave a torn record at the very end. Stopping there preserves all complete records before it. |
| **fsync policy is off by default** | fsync on every write is ~100× slower. Turn on `sync_on_write` when you need durability over speed. |
| **`std::map` + `shared_mutex`** | Simpler than a skip list; sorted order is free. RocksDB uses a concurrent skip list for higher write throughput at the cost of complexity. |
| **Newest-first SSTable search** | A newer SSTable always has more authoritative data. Stopping at the first match (value or tombstone) is correct. |

---

## Build & Run

```bash
mkdir build && cd build
cmake -DCMAKE_BUILD_TYPE=Release ..
make -j$(nproc)

./test_engine   # all 8 tests
./benchmark     # 1M-key performance table
```

**AddressSanitizer + UBSan:**
```bash
cmake -DCMAKE_BUILD_TYPE=Debug -DFLASHKV_SANITIZE=ON ..
make -j$(nproc) && ./test_engine
```

**ThreadSanitizer** (mutually exclusive with ASan — use a separate build):
```bash
cmake -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_FLAGS="-fsanitize=thread -g" ..
make -j$(nproc) && ./test_engine
```

---

## Usage example

```cpp
#include "engine.hpp"
using namespace flashkv;

int main() {
    // Open (or create) a store in the given directory.
    auto store = KVStore::Open("/tmp/my_db");

    store.Put("user:1:name", "Alice");
    store.Put("user:1:age",  "30");

    auto name = store.Get("user:1:name");
    if (name) {
        // prints: Alice
        std::cout << *name << "\n";
    }

    store.Delete("user:1:age");

    // Get on a deleted or missing key returns std::nullopt.
    auto age = store.Get("user:1:age");  // nullopt

    // Explicitly flush the MemTable to an SSTable.
    store.Flush();
    return 0;
}
```

---

## Benchmarks

Fill in the values from your own run (`./benchmark`).

| Scenario | Throughput (ops/s) | p99 latency |
|---|---|---|
| Sequential Put (1M keys) | 127,914 | 25.1 µs |
| Random Get — hit, Bloom ON | 84,494 | 41.1 µs |
| Random Get — miss, Bloom ON | 452,836 | 9.4 µs |
| Random Get — miss, Bloom OFF | 46,302 | 64.8 µs |

The miss-with-Bloom row is ~10× faster than miss-without-Bloom — the filter rejects absent keys entirely in RAM with no disk seek.

---

## On-disk formats

### WAL record (little-endian)

```
┌────────────┬──────┬─────────┬───────────┬──────────┬────────────┐
│ crc32 (4B) │type  │key_len  │ value_len │ key data │ value data │
│            │ (1B) │  (4B)   │   (4B)    │          │            │
└────────────┴──────┴─────────┴───────────┴──────────┴────────────┘
type: 1 = Put, 2 = Delete (value_len = 0 for Delete)
CRC32 covers everything after the crc field.
```

### SSTable layout

```
┌─────────────────────────────────────────────────────────────────┐
│  Data section                                                   │
│  For each entry (sorted by key):                                │
│    [type:1B][key_len:4B][val_len:4B][key bytes][value bytes]    │
│    type: 1 = value, 2 = tombstone                               │
├─────────────────────────────────────────────────────────────────┤
│  Sparse index (1 entry per 16 data entries)                     │
│    [key_len:4B][key bytes][file_offset:8B]                      │
├─────────────────────────────────────────────────────────────────┤
│  Bloom filter                                                   │
│    [byte_count:4B][raw bit array]                               │
├─────────────────────────────────────────────────────────────────┤
│  Footer (32 bytes)                                              │
│    [index_offset:8B][bloom_offset:8B][entry_count:8B][magic:8B] │
└─────────────────────────────────────────────────────────────────┘
```

---

## Limitations / Future work

- **No compaction.** SSTables accumulate on every Flush. Over time reads must check more files and get slower. A production engine runs a background compaction thread that merges SSTables and removes obsolete tombstones (RocksDB's leveled or tiered compaction).
- **Flush blocks writers.** The Flush() path holds the write mutex for its full duration. A background flush thread and a double-buffered MemTable would let writes continue during a flush.
- **No manifest file.** SSTables are discovered by scanning the directory on Open(). A manifest would record the canonical set of live files and avoid any ambiguity.
- **Single process only.** No file locking prevents two processes from opening the same directory. A production engine uses an advisory lock file (e.g. `LOCK`).
- **No compaction = no garbage collection.** Deleted keys and old versions of overwritten keys stay on disk forever until a compaction pass removes them.

---

## Project structure

```
flashkv/
├── CMakeLists.txt          # Build system: library + executables + CTest
├── README.md               # This file
├── LICENSE                 # MIT
├── .github/workflows/
│   └── ci.yml              # GitHub Actions: build + test on ubuntu-latest
├── include/
│   ├── bloom_filter.hpp    # Bloom filter interface
│   ├── memtable.hpp        # In-memory write buffer interface
│   ├── wal.hpp             # Write-ahead log interface
│   ├── sstable.hpp         # SSTable writer/reader interface
│   └── engine.hpp          # KVStore public API
└── src/
│   ├── bloom_filter.cpp    # Bloom filter: double hashing, FNV-1a
│   ├── memtable.cpp        # std::map + shared_mutex
│   ├── wal.cpp             # Binary append-only log, CRC32, replay
│   ├── sstable.cpp         # Sorted immutable file, sparse index, atomic write
│   └── engine.cpp          # Ties WAL + MemTable + SSTables together
└── tests/
    ├── test_engine.cpp     # 8 correctness tests (no framework)
    └── benchmark.cpp       # 1M-key throughput + p99 latency table
```

---

## License

MIT — see [LICENSE](LICENSE).
