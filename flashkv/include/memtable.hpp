// memtable.hpp
// In-memory write buffer (MemTable) for FlashKV.
// Keeps keys sorted (std::map) so they can be flushed to a sorted SSTable
// without an extra sort pass.  Protected by a shared_mutex so many concurrent
// readers can proceed in parallel while a writer holds the exclusive lock.

#pragma once
#include <map>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>

namespace flashkv {

// An entry in the MemTable.  When deleted == true the entry is a "tombstone":
// it records that the key was explicitly deleted and must hide any older value
// that might exist in an SSTable.
struct Entry {
    std::string value;
    bool        deleted = false;
};

// Three possible outcomes when looking up a key.
enum class LookupResult { Found, Deleted, NotFound };

struct GetResult {
    LookupResult status;
    std::string  value; // only meaningful when status == Found
};

class MemTable {
public:
    MemTable() = default;

    // Insert or overwrite a key with a live value.
    void Put(std::string_view key, std::string_view value);

    // Write a tombstone so the key reads as deleted.
    // We do NOT erase the key: the tombstone must be visible to callers
    // so they know to stop reading older SSTables.
    void Delete(std::string_view key);

    // Look up a key.  Returns Found, Deleted (tombstone), or NotFound.
    GetResult Get(std::string_view key) const;

    // Approximate memory footprint in bytes (key + value + a small overhead).
    std::size_t ApproximateSize() const;

    // Erase all entries and reset the size counter.
    void Clear();

    // Read-only access to the sorted map for the flush path.
    // The caller must hold a shared lock on the mutex (or be the sole user).
    const std::map<std::string, Entry>& Data() const { return data_; }

    // Expose the mutex so the engine can lock it properly during a flush.
    std::shared_mutex& Mutex() { return mu_; }

private:
    std::map<std::string, Entry> data_;
    mutable std::shared_mutex    mu_;
    std::size_t                  size_bytes_ = 0;

    // Overhead per entry beyond key+value bytes: map node (~56 B) + Entry struct.
    static constexpr std::size_t kEntryOverhead = 64;
};

} // namespace flashkv
