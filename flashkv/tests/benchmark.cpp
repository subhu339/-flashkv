// benchmark.cpp
// Performance benchmark for FlashKV.
// Measures: sequential Put, random Get (hit), random Get (miss with Bloom),
//           and random Get (miss without Bloom).
// Reports ops/second and p99 latency for each scenario.

#include "engine.hpp"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <random>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace flashkv;
using Clock = std::chrono::high_resolution_clock;
using Nanos = std::chrono::nanoseconds;

static constexpr int    kNumKeys   = 1'000'000;
static constexpr int    kKeyLen    = 16;
static constexpr int    kValLen    = 64;
static constexpr uint64_t kSeed    = 42;

// ---------- helpers ---------------------------------------------------------

static std::string MakeKey(int n) {
    // 16-byte zero-padded decimal key: "0000000000000000" .. "0000000000999999"
    char buf[kKeyLen + 1];
    snprintf(buf, sizeof(buf), "%016d", n);
    return std::string(buf, kKeyLen);
}

static std::string MakeValue(int n, std::mt19937_64& rng) {
    // 64-byte deterministic value derived from n and a random suffix.
    (void)n; // key is enough for determinism
    std::string v(kValLen, '\0');
    uint64_t r = rng();
    for (int i = 0; i < kValLen; ++i) {
        v[i] = 'a' + (r ^ i) % 26;
    }
    return v;
}

// Returns p99 of a vector of nanosecond latencies (sorted in-place).
static double P99ns(std::vector<int64_t>& latencies) {
    if (latencies.empty()) return 0.0;
    std::sort(latencies.begin(), latencies.end());
    std::size_t idx = static_cast<std::size_t>(latencies.size() * 0.99);
    return static_cast<double>(latencies[idx]);
}

static void PrintRow(const std::string& label, int ops, double elapsed_s, double p99_us) {
    double throughput = ops / elapsed_s;
    std::cout << std::left  << std::setw(38) << label
              << std::right << std::setw(14) << std::fixed << std::setprecision(0)
              << throughput << "  "
              << std::setw(10) << std::fixed << std::setprecision(1)
              << p99_us << " µs\n";
}

// ---------- benchmark sections ----------------------------------------------

static void BenchSequentialPut(KVStore* store, const std::vector<std::string>& values) {
    std::vector<int64_t> latencies;
    latencies.reserve(kNumKeys);

    auto t0 = Clock::now();
    for (int i = 0; i < kNumKeys; ++i) {
        auto s = Clock::now();
        store->Put(MakeKey(i), values[i]);
        auto e = Clock::now();
        latencies.push_back(std::chrono::duration_cast<Nanos>(e - s).count());
    }
    auto t1 = Clock::now();

    double elapsed = std::chrono::duration<double>(t1 - t0).count();
    PrintRow("Sequential Put (1M keys)", kNumKeys, elapsed,
             P99ns(latencies) / 1000.0);
}

static void BenchRandomGetHit(KVStore* store, std::mt19937_64& rng) {
    // All keys are present (we just wrote them).
    std::uniform_int_distribution<int> dist(0, kNumKeys - 1);
    std::vector<int64_t> latencies;
    constexpr int kReads = 100'000;
    latencies.reserve(kReads);

    auto t0 = Clock::now();
    for (int i = 0; i < kReads; ++i) {
        std::string k = MakeKey(dist(rng));
        auto s = Clock::now();
        auto v = store->Get(k);
        auto e = Clock::now();
        latencies.push_back(std::chrono::duration_cast<Nanos>(e - s).count());
        (void)v;
    }
    auto t1 = Clock::now();

    double elapsed = std::chrono::duration<double>(t1 - t0).count();
    PrintRow("Random Get (hit, Bloom on)", kReads, elapsed,
             P99ns(latencies) / 1000.0);
}

static void BenchRandomGetMiss(KVStore* store, bool use_bloom) {
    // Keys start at kNumKeys, so they are guaranteed misses.
    std::mt19937_64 rng2(kSeed + 1);
    std::uniform_int_distribution<int> dist(kNumKeys, 2 * kNumKeys - 1);
    std::vector<int64_t> latencies;
    constexpr int kReads = 100'000;
    latencies.reserve(kReads);

    auto t0 = Clock::now();
    for (int i = 0; i < kReads; ++i) {
        std::string k = MakeKey(dist(rng2));
        auto s = Clock::now();
        auto v = store->Get(k);
        auto e = Clock::now();
        latencies.push_back(std::chrono::duration_cast<Nanos>(e - s).count());
        (void)v;
    }
    auto t1 = Clock::now();

    double elapsed = std::chrono::duration<double>(t1 - t0).count();
    std::string label = use_bloom ? "Random Get (miss, Bloom ON)"
                                  : "Random Get (miss, Bloom OFF)";
    PrintRow(label, kReads, elapsed, P99ns(latencies) / 1000.0);
}

// ---------- main ------------------------------------------------------------

int main() {
    fs::path dir = fs::temp_directory_path() / "flashkv_bench";
    fs::remove_all(dir);
    fs::create_directories(dir);

    std::cout << "\nFlashKV Benchmark — " << kNumKeys / 1'000'000 << "M keys, "
              << kKeyLen << "-byte keys, " << kValLen << "-byte values, "
              << "seed=" << kSeed << "\n\n";
    std::cout << std::left  << std::setw(38) << "Scenario"
              << std::right << std::setw(14) << "Throughput"
              << "  " << std::setw(10) << "p99 lat\n";
    std::cout << std::string(66, '-') << "\n";

    // Build value table once so writes are deterministic.
    std::mt19937_64 rng(kSeed);
    std::vector<std::string> values(kNumKeys);
    for (int i = 0; i < kNumKeys; ++i) values[i] = MakeValue(i, rng);

    // ---- Phase 1: sequential writes ----------------------------------------
    {
        Options opts;
        opts.sync_on_write        = false;
        opts.memtable_limit_bytes = 64 * 1024 * 1024; // 64 MB: fewer flushes
        opts.use_bloom_filter     = true;
        auto store = KVStore::Open(dir, opts);
        BenchSequentialPut(store.get(), values);
        store->Flush(); // commit everything to SSTables
    }

    // ---- Phase 2: random Get (hit) with Bloom filter -----------------------
    {
        Options opts;
        opts.use_bloom_filter = true;
        auto store = KVStore::Open(dir, opts);
        BenchRandomGetHit(store.get(), rng);
    }

    // ---- Phase 3: miss WITH Bloom filter -----------------------------------
    {
        Options opts;
        opts.use_bloom_filter = true;
        auto store = KVStore::Open(dir, opts);
        BenchRandomGetMiss(store.get(), /*use_bloom=*/true);
    }

    // ---- Phase 4: miss WITHOUT Bloom filter (Bloom disabled in options) ----
    {
        Options opts;
        opts.use_bloom_filter = false; // bypass the filter — forces a full scan
        auto store = KVStore::Open(dir, opts);
        BenchRandomGetMiss(store.get(), /*use_bloom=*/false);
    }

    std::cout << std::string(66, '-') << "\n";
    std::cout << "\nNote: miss WITHOUT Bloom must scan every SSTable; "
              << "miss WITH Bloom is filtered in memory.\n";
    std::cout << "Fill the README table with these measured numbers.\n\n";

    fs::remove_all(dir);
    return 0;
}