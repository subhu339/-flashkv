// sstable.hpp
// Immutable on-disk sorted string table (SSTable).
// Once written an SSTable is never modified — this is the core property
// that makes the LSM-tree design work.  Deletes are expressed as tombstones.
//
// On-disk layout:
//   [Data section]  : entries in sorted key order
//   [Sparse index]  : (key, file_offset) every 16th entry
//   [Bloom filter]  : raw bit array serialised by BloomFilter::Serialize()
//   [Footer 32 B]   : index_offset u64 | bloom_offset u64 |
//                     entry_count u64  | magic u64 (0xF1A5HKVF1A5HKVULL)

#pragma once
#include "bloom_filter.hpp"
#include "memtable.hpp"        // for Entry, LookupResult, GetResult
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace flashkv {

// Magic number written in the footer to validate a file is a FlashKV SSTable.
// 0xF1A5 = "FLAS" mnemonic; arbitrary constant chosen to detect truncated files.
constexpr uint64_t kSSTableMagic = 0xF1A5F1A5F1A5F1A5ULL;

// Number of data entries between consecutive sparse-index entries.
constexpr int kSparseIndexInterval = 16;

// One entry in the sparse index: the key of an entry and its byte offset
// within the data section.  We load all index entries into RAM at open time.
struct IndexEntry {
    std::string key;
    uint64_t    offset = 0;
};

// ---------- SSTableWriter ---------------------------------------------------

class SSTableWriter {
public:
    // path: final destination path, e.g. "data/000001.sst"
    // The writer creates "data/000001.tmp", writes, fsyncs, then renames to
    // "data/000001.sst".  A crash during writing leaves a .tmp file (not a
    // .sst), which is harmless and cleaned up on the next Open().
    explicit SSTableWriter(const std::filesystem::path& path);

    // Write all entries from the MemTable in sorted key order.
    // The MemTable must NOT be mutated while this runs.
    void WriteFromMemTable(const std::map<std::string, Entry>& entries);

    // Finalise: fsync + atomic rename .tmp -> .sst.
    void Finish();

private:
    std::filesystem::path final_path_;  // "000001.sst"
    std::filesystem::path tmp_path_;    // "000001.tmp"
    std::fstream          file_;

    uint64_t                 entry_count_  = 0;
    std::vector<IndexEntry>  sparse_index_;
    std::unique_ptr<BloomFilter> bloom_;

    // Write helpers — little-endian.
    void WriteU8 (uint8_t  v);
    void WriteU32(uint32_t v);
    void WriteU64(uint64_t v);
};

// ---------- SSTableReader ---------------------------------------------------

class SSTableReader {
public:
    // Open an existing .sst file: read footer, load sparse index + Bloom filter.
    explicit SSTableReader(const std::filesystem::path& path);

    // Look up key.  Checks Bloom filter first; if "definitely not" returns
    // NotFound without a disk seek.  Otherwise binary-searches the sparse
    // index to find the closest block, then scans up to 16 entries.
    // use_bloom: set to false to skip the Bloom filter check (benchmark use).
    GetResult Get(std::string_view key, bool use_bloom = true);

    const std::filesystem::path& Path() const { return path_; }

private:
    std::filesystem::path   path_;
    mutable std::fstream    file_;
    uint64_t                entry_count_  = 0;
    uint64_t                index_offset_ = 0;
    uint64_t                bloom_offset_ = 0;
    std::vector<IndexEntry> sparse_index_;
    BloomFilter             bloom_;

    // Scan at most kSparseIndexInterval entries starting at file offset `pos`,
    // looking for `key`.  Returns Found/Deleted/NotFound.
    GetResult ScanBlock(uint64_t pos, std::string_view key);

    // Read helpers — little-endian.
    uint8_t  ReadU8 () const;
    uint32_t ReadU32() const;
    uint64_t ReadU64() const;
    std::string ReadBytes(uint32_t n) const;
};

} // namespace flashkv
