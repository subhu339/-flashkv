// test_engine.cpp
// Plain-assert integration tests for FlashKV.
// No external test framework — each test prints PASS or FAIL so the CI log
// is easy to scan.  Tests use temporary directories and clean up after
// themselves.

#include "engine.hpp"
#include <atomic>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace flashkv;

// ---------- helpers ---------------------------------------------------------

static int g_pass = 0, g_fail = 0;

#define EXPECT(cond, msg)                                      \
    do {                                                       \
        if (!(cond)) {                                         \
            std::cerr << "  FAIL: " << (msg) << "\n";         \
            ++g_fail;                                          \
        }                                                      \
    } while (0)

static fs::path TempDir(const std::string& name) {
    fs::path p = fs::temp_directory_path() / ("flashkv_test_" + name);
    fs::remove_all(p);
    fs::create_directories(p);
    return p;
}

static void RunTest(const std::string& name, std::function<void()> fn) {
    std::cout << "[ RUN ] " << name << "\n";
    int fail_before = g_fail;
    try {
        fn();
    } catch (const std::exception& e) {
        std::cerr << "  EXCEPTION: " << e.what() << "\n";
        ++g_fail;
    }
    if (g_fail == fail_before) {
        std::cout << "[ PASS ] " << name << "\n";
        ++g_pass;
    } else {
        std::cout << "[ FAIL ] " << name << "\n";
    }
}

// ---------- tests -----------------------------------------------------------

// 1. Basic Put/Get/Delete; overwrite a key.
static void test_basics() {
    auto dir = TempDir("basics");
    auto store = KVStore::Open(dir);

    store->Put("hello", "world");
    EXPECT(store->Get("hello") == std::optional<std::string>("world"), "Get after Put");

    // Overwrite the key.
    store->Put("hello", "earth");
    EXPECT(store->Get("hello") == std::optional<std::string>("earth"), "Overwrite");

    // Delete the key.
    store->Delete("hello");
    EXPECT(store->Get("hello") == std::nullopt, "Get after Delete");

    fs::remove_all(dir);
}

// 2. Missing key returns nullopt.
static void test_missing_key() {
    auto dir = TempDir("missing");
    auto store = KVStore::Open(dir);
    EXPECT(store->Get("no_such_key") == std::nullopt, "Missing key returns nullopt");
    fs::remove_all(dir);
}

// 3. Crash recovery: write without flush, destroy engine, reopen, keys present.
static void test_crash_recovery() {
    auto dir = TempDir("crash");
    {
        auto store = KVStore::Open(dir);
        store->Put("k1", "v1");
        store->Put("k2", "v2");
        // Engine is destroyed here WITHOUT calling Flush() —
        // data is in the WAL but not in an SSTable.
        // The destructor closes the file; the WAL remains on disk.
    }

    // Re-open: WAL replay should restore k1 and k2.
    auto store2 = KVStore::Open(dir);
    EXPECT(store2->Get("k1") == std::optional<std::string>("v1"), "k1 recovered from WAL");
    EXPECT(store2->Get("k2") == std::optional<std::string>("v2"), "k2 recovered from WAL");
    fs::remove_all(dir);
}

// 4. Torn WAL record: truncate last N bytes, reopen, earlier keys survive.
static void test_torn_wal() {
    auto dir = TempDir("torn_wal");
    fs::path wal_path = dir / "wal.log";

    {
        auto store = KVStore::Open(dir);
        store->Put("safe_key", "safe_value");
        store->Put("torn_key", "this_will_be_truncated");
        // Store destroyed; WAL flushed to disk.
    }

    // Truncate the last 8 bytes to simulate a mid-write crash.
    {
        auto size = fs::file_size(wal_path);
        EXPECT(size > 8, "WAL has content to truncate");
        fs::resize_file(wal_path, size - 8);
    }

    // Reopen — Replay should stop at the torn record but keep "safe_key".
    auto store2 = KVStore::Open(dir);
    EXPECT(store2->Get("safe_key") == std::optional<std::string>("safe_value"),
           "safe_key survived torn WAL");
    // torn_key may or may not appear depending on where the truncation cut;
    // the important thing is no crash or exception.
    fs::remove_all(dir);
}

// 5. Flush then reopen: data readable from SSTables.
static void test_flush_and_reopen() {
    auto dir = TempDir("flush_reopen");
    {
        auto store = KVStore::Open(dir);
        store->Put("persistent", "data");
        store->Flush();
        // SSTable written; on reopen the WAL is empty.
    }
    auto store2 = KVStore::Open(dir);
    EXPECT(store2->Get("persistent") == std::optional<std::string>("data"),
           "Data readable after flush+reopen");
    fs::remove_all(dir);
}

// 6. Delete after flush: tombstone in MemTable hides value in SSTable.
static void test_delete_after_flush() {
    auto dir = TempDir("delete_after_flush");
    {
        auto store = KVStore::Open(dir);
        store->Put("gone", "value");
        store->Flush();          // "gone=value" is now in an SSTable.
        store->Delete("gone");   // Tombstone written to WAL + MemTable.
        store->Flush();          // Tombstone is now in a second SSTable.
    }

    // On reopen, the tombstone in SSTable #2 must hide the value in SSTable #1.
    auto store2 = KVStore::Open(dir);
    EXPECT(store2->Get("gone") == std::nullopt, "Deleted key hidden after flush+reopen");
    fs::remove_all(dir);
}

// 7. Newer value in a newer SSTable overrides an older one.
static void test_newer_value_wins() {
    auto dir = TempDir("newer_wins");
    {
        auto store = KVStore::Open(dir);
        store->Put("key", "old_value");
        store->Flush();
        store->Put("key", "new_value");
        store->Flush();
    }
    auto store2 = KVStore::Open(dir);
    EXPECT(store2->Get("key") == std::optional<std::string>("new_value"),
           "Newer value wins across SSTables");
    fs::remove_all(dir);
}

// 8. Concurrency: 4 reader threads + 1 writer thread, no crashes, no wrong values.
static void test_concurrency() {
    auto dir = TempDir("concurrency");
    auto store = KVStore::Open(dir);

    // Seed some initial values.
    for (int i = 0; i < 100; ++i) {
        store->Put("key" + std::to_string(i), "val" + std::to_string(i));
    }

    std::atomic<bool> stop{false};
    std::atomic<int>  bad_reads{0};

    // Writer thread: continuously overwrites keys.
    std::thread writer([&] {
        int n = 0;
        while (!stop) {
            std::string k = "key" + std::to_string(n % 100);
            std::string v = "val" + std::to_string(n);
            store->Put(k, v);
            ++n;
        }
    });

    // 4 reader threads: read random keys; value must be non-null (key was seeded).
    std::vector<std::thread> readers;
    readers.reserve(4);
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&, t] {
            for (int i = 0; i < 2000; ++i) {
                std::string k = "key" + std::to_string((i + t * 37) % 100);
                // We don't check the exact value (writer may have changed it),
                // just that Get() doesn't crash and doesn't return nullopt
                // (the writer only overwrites, never deletes these keys).
                auto v = store->Get(k);
                if (!v.has_value()) ++bad_reads;
            }
        });
    }

    for (auto& r : readers) r.join();
    stop = true;
    writer.join();

    EXPECT(bad_reads.load() == 0, "No null reads under concurrency");
    fs::remove_all(dir);
}

// ---------- main ------------------------------------------------------------

int main() {
    RunTest("1. Put/Get/Delete basics",   test_basics);
    RunTest("2. Missing key -> nullopt",  test_missing_key);
    RunTest("3. Crash recovery (WAL)",    test_crash_recovery);
    RunTest("4. Torn WAL record",         test_torn_wal);
    RunTest("5. Flush then reopen",       test_flush_and_reopen);
    RunTest("6. Delete after flush",      test_delete_after_flush);
    RunTest("7. Newer value wins",        test_newer_value_wins);
    RunTest("8. Concurrency",             test_concurrency);

    std::cout << "\n========================================\n";
    std::cout << "Results: " << g_pass << " passed, " << g_fail << " failed.\n";
    return (g_fail == 0) ? 0 : 1;
}
