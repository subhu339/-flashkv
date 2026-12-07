// engine.cpp
// KVStore implementation — brings WAL, MemTable, and SSTables together.
// Write path:  WAL.Append -> MemTable.Put/Delete -> maybe FlushLocked()
// Read path:   MemTable.Get -> SSTableReader.Get (newest to oldest)
// Recovery:    scan directory for .sst, sort by number, replay WAL

#include "engine.hpp"
#include <algorithm>
#include <iomanip>
#include <sstream>
#include <stdexcept>

namespace flashkv {

// ---------- helpers ---------------------------------------------------------

static uint32_t ParseSSTNumber(const std::filesystem::path& p) {
    // Filenames are "000001.sst" — six zero-padded decimal digits.
    std::string stem = p.stem().string();
    try { return static_cast<uint32_t>(std::stoul(stem)); }
    catch (...) { return 0; }
}

// ---------- KVStore ---------------------------------------------------------

KVStore::KVStore(const std::filesystem::path& dir, const Options& opts)
    : dir_(dir), opts_(opts)
{}

std::unique_ptr<KVStore> KVStore::Open(const std::filesystem::path& dir,
                                        const Options& opts) {
    // Create the directory if it doesn't exist yet.
    std::filesystem::create_directories(dir);

    // unique_ptr because KVStore holds mutex members that cannot be moved.
    // We use 'new' once here (RAII via unique_ptr) and never elsewhere.
    auto store = std::unique_ptr<KVStore>(new KVStore(dir, opts));

    // 1. Remove any leftover .tmp files from a previous crashed write.
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.path().extension() == ".tmp") {
            std::filesystem::remove(entry.path());
        }
    }

    // 2. Find all existing .sst files, sort by number (oldest first).
    std::vector<std::filesystem::path> sst_paths;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.path().extension() == ".sst") {
            sst_paths.push_back(entry.path());
        }
    }
    std::sort(sst_paths.begin(), sst_paths.end(),
              [](const auto& a, const auto& b) {
                  return ParseSSTNumber(a) < ParseSSTNumber(b);
              });

    // 3. Open readers for each SSTable.
    for (const auto& p : sst_paths) {
        store->sstables_.push_back(std::make_unique<SSTableReader>(p));
        uint32_t n = ParseSSTNumber(p);
        if (n >= store->next_sst_number_) {
            store->next_sst_number_ = n + 1;
        }
    }

    // 4. Replay the WAL (if it exists) into the MemTable.
    store->OpenWAL();

    return store;
}

void KVStore::OpenWAL() {
    WALOptions wal_opts;
    wal_opts.sync_on_write = opts_.sync_on_write;
    wal_ = std::make_unique<WAL>(WALPath(), wal_opts);

    // Replay any records into the MemTable (recovers data from the last run).
    wal_->Replay([this](WALRecordType type, std::string_view key, std::string_view value) {
        if (type == WALRecordType::Put) {
            memtable_.Put(key, value);
        } else {
            memtable_.Delete(key);
        }
    });
}

std::filesystem::path KVStore::WALPath() const {
    return dir_ / "wal.log";
}

std::filesystem::path KVStore::SSTPath(uint32_t number) const {
    // Zero-pad to 6 digits: "000001.sst"
    std::ostringstream ss;
    ss << std::setw(6) << std::setfill('0') << number << ".sst";
    return dir_ / ss.str();
}

// ---------- FlushLocked (internal) ------------------------------------------
// Called only when write_mu_ is already held.

void KVStore::FlushLocked() {
    // Don't create an empty SSTable.
    if (memtable_.ApproximateSize() == 0) return;

    uint32_t sst_num = next_sst_number_++;
    SSTableWriter writer(SSTPath(sst_num));
    {
        // Hold a shared (read) lock on the MemTable while iterating its data.
        std::shared_lock<std::shared_mutex> rlock(memtable_.Mutex());
        writer.WriteFromMemTable(memtable_.Data());
    }
    writer.Finish();

    // Open a reader for the new SSTable and register it.
    sstables_.push_back(std::make_unique<SSTableReader>(SSTPath(sst_num)));

    // Clear the MemTable — data is safely on disk.
    memtable_.Clear();

    // The WAL is now redundant — its data lives in the new SSTable.
    // Delete the old WAL and start a fresh one for future writes.
    wal_.reset();
    std::filesystem::remove(WALPath());
    OpenWAL();
}

// ---------- write path ------------------------------------------------------

void KVStore::Put(std::string_view key, std::string_view value) {
    std::lock_guard<std::mutex> lock(write_mu_);

    // 1. Persist to WAL first.  If the process crashes after WAL but before
    //    MemTable, the WAL replay on next Open() will recover the write.
    wal_->Append(WALRecordType::Put, key, value);

    // 2. Insert into MemTable.
    memtable_.Put(key, value);

    // 3. If the MemTable has grown beyond the limit, flush it to disk.
    if (memtable_.ApproximateSize() >= opts_.memtable_limit_bytes) {
        FlushLocked(); // write_mu_ is already held
    }
}

void KVStore::Delete(std::string_view key) {
    std::lock_guard<std::mutex> lock(write_mu_);
    wal_->Append(WALRecordType::Delete, key, "");
    memtable_.Delete(key);
    if (memtable_.ApproximateSize() >= opts_.memtable_limit_bytes) {
        FlushLocked();
    }
}

void KVStore::Flush() {
    std::lock_guard<std::mutex> lock(write_mu_);
    FlushLocked();
}

// ---------- read path -------------------------------------------------------

std::optional<std::string> KVStore::Get(std::string_view key) const {
    // 1. Check the MemTable first (most recent data).
    //    MemTable.Get() takes its own shared_lock internally.
    GetResult mem = memtable_.Get(key);
    if (mem.status == LookupResult::Found)   return mem.value;
    if (mem.status == LookupResult::Deleted) return std::nullopt; // tombstone stops here

    // 2. Search SSTables from newest to oldest.
    //    The first result (value OR tombstone) wins — newer data always takes
    //    precedence over older data.
    for (int i = static_cast<int>(sstables_.size()) - 1; i >= 0; --i) {
        GetResult res = sstables_[i]->Get(key, opts_.use_bloom_filter);
        if (res.status == LookupResult::Found)   return res.value;
        if (res.status == LookupResult::Deleted) return std::nullopt;
    }

    return std::nullopt; // key not found anywhere
}

} // namespace flashkv
