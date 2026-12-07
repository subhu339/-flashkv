// engine.hpp
// KVStore — the public face of FlashKV.
// Ties together the WAL, MemTable, and a list of SSTable readers to form
// a complete LSM-tree key-value store with crash recovery.

#pragma once
#include "memtable.hpp"
#include "sstable.hpp"
#include "wal.hpp"
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace flashkv {

struct Options {
    // Mirror the WAL option: call fsync after every write.
    // Tradeoff: durability (data survives power loss) vs. throughput.
    bool sync_on_write = false;

    // Flush the MemTable to an SSTable when it exceeds this size.
    std::size_t memtable_limit_bytes = 4 * 1024 * 1024; // 4 MB

    // Set to false in the benchmark to measure how much the Bloom filter helps.
    bool use_bloom_filter = true;
};

class KVStore {
public:
    // Open (or create) a store in `dir`.  Loads existing SSTables, cleans up
    // leftover .tmp files, and replays the WAL into the MemTable.
    // Returns a heap-allocated KVStore via unique_ptr.
    // Using unique_ptr sidesteps the problem that std::mutex and
    // std::shared_mutex are not movable, which would otherwise prevent
    // returning KVStore by value.
    static std::unique_ptr<KVStore> Open(const std::filesystem::path& dir,
                                         const Options& opts = {});

    // Not copyable or movable — the mutex members must stay at a fixed address
    // once threads have a pointer to this object.
    KVStore(const KVStore&)            = delete;
    KVStore& operator=(const KVStore&) = delete;
    KVStore(KVStore&&)                 = delete;
    KVStore& operator=(KVStore&&)      = delete;

    // Write a key-value pair.  Appends to WAL then inserts into MemTable.
    // Triggers a Flush() automatically if the MemTable limit is reached.
    void Put(std::string_view key, std::string_view value);

    // Write a tombstone for the key.  Same WAL + MemTable path as Put.
    void Delete(std::string_view key);

    // Read the most recent value for the key across the MemTable and all SSTables.
    // Returns std::nullopt if the key does not exist or was deleted.
    std::optional<std::string> Get(std::string_view key) const;

    // Flush the MemTable to a new numbered SSTable, clear the MemTable,
    // and start a fresh WAL.
    // NOTE: Flush runs on the calling thread and holds the write mutex for its
    // entire duration.  Concurrent readers (via the MemTable shared_mutex) are
    // not blocked; writes are blocked.  See Limitations in README.
    void Flush();

private:
    // Private constructor — use Open().
    KVStore(const std::filesystem::path& dir, const Options& opts);

    std::filesystem::path dir_;
    Options               opts_;

    MemTable              memtable_;
    std::unique_ptr<WAL>  wal_;

    // SSTables ordered oldest-to-newest (sstables_[0] is the oldest).
    // Reads search from newest (back) to oldest (front).
    std::vector<std::unique_ptr<SSTableReader>> sstables_;

    // Protects the write path (WAL append + MemTable insert + Flush).
    // Many readers can proceed while no writer holds this lock.
    mutable std::mutex write_mu_;

    // The next SSTable sequence number (incremented on each Flush).
    uint32_t next_sst_number_ = 1;

    // Helpers.
    std::filesystem::path SSTPath(uint32_t number) const;
    std::filesystem::path WALPath() const;
    void OpenWAL();
    // Internal flush logic, assumes write_mu_ is already held by the caller.
    void FlushLocked();
};

} // namespace flashkv
