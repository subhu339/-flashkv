// wal.hpp
// Write-Ahead Log (WAL) for FlashKV.
// Every write is first appended here so the MemTable can be reconstructed
// after a crash.  The WAL is deleted once the MemTable is safely flushed
// to an SSTable — at that point the WAL's data is redundant.

#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <fstream>
#include <string>
#include <string_view>

namespace flashkv {

// Record types stored in the WAL.
enum class WALRecordType : uint8_t {
    Put    = 1,
    Delete = 2,
};

// Options that control WAL durability vs. speed.
struct WALOptions {
    // When true, fsync() is called after every record write.
    // This guarantees the record survives a power cut at the cost of ~100x
    // lower write throughput (one syscall round-trip per write instead of
    // relying on the OS buffer).  Leave false for maximum speed; you lose at
    // most the last ~few hundred writes on an unexpected crash.
    bool sync_on_write = false;
};

class WAL {
public:
    // Open (or create) the WAL file at the given path.
    WAL(const std::filesystem::path& path, WALOptions opts = {});
    ~WAL();

    // Non-copyable; the file handle is a unique resource.
    WAL(const WAL&)            = delete;
    WAL& operator=(const WAL&) = delete;

    // Append one record.  Throws std::runtime_error on I/O failure.
    void Append(WALRecordType type, std::string_view key, std::string_view value);

    // Read every complete, CRC-valid record from the beginning of the file.
    // callback(type, key, value) is called for each record in order.
    // Stops at the first incomplete or corrupt record — a crash can leave a
    // torn record at the very end; stopping there preserves all prior data.
    void Replay(std::function<void(WALRecordType, std::string_view, std::string_view)> callback);

    // Flush the OS write buffer to disk (called by Append when sync_on_write).
    void Sync();

private:
    std::filesystem::path path_;
    WALOptions            opts_;
    std::fstream          file_;

    // Write helpers — all little-endian.
    void WriteU8 (uint8_t  v);
    void WriteU32(uint32_t v);

    // CRC32 helpers.
    static uint32_t CRC32(const uint8_t* data, std::size_t len);
    static const uint32_t kCRCTable[256];
    static uint32_t BuildCRCTable_internal(); // used to initialise kCRCTable
};

} // namespace flashkv
