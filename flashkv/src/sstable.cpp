// sstable.cpp
// SSTable writer and reader implementation.
// Writing: entries -> data section, build sparse index + Bloom filter,
//           write index, write Bloom bytes, write footer, fsync, rename.
// Reading: footer first (fixed offset from end), then index & Bloom into RAM,
//           Bloom-filter check, binary search on index, linear scan of block.

#include "sstable.hpp"
#include <cstring>
#include <stdexcept>
#include <filesystem>

#ifdef _WIN32
#  include <io.h>
#else
#  include <unistd.h>
#  include <fcntl.h>
#endif

namespace flashkv {

// Footer is exactly 32 bytes: 4 × uint64_t.
static constexpr std::streamsize kFooterSize = 32;

// ---------- little-endian helpers -------------------------------------------

static void write_u8(std::fstream& f, uint8_t v) {
    f.write(reinterpret_cast<const char*>(&v), 1);
}
static void write_u32(std::fstream& f, uint32_t v) {
    uint8_t buf[4] = {uint8_t(v), uint8_t(v>>8), uint8_t(v>>16), uint8_t(v>>24)};
    f.write(reinterpret_cast<const char*>(buf), 4);
}
static void write_u64(std::fstream& f, uint64_t v) {
    uint8_t buf[8];
    for (int i = 0; i < 8; ++i) buf[i] = uint8_t(v >> (8*i));
    f.write(reinterpret_cast<const char*>(buf), 8);
}

static uint8_t read_u8(std::istream& f) {
    uint8_t v = 0; f.read(reinterpret_cast<char*>(&v), 1); return v;
}
static uint32_t read_u32(std::istream& f) {
    uint8_t b[4]; f.read(reinterpret_cast<char*>(b), 4);
    return uint32_t(b[0])|(uint32_t(b[1])<<8)|(uint32_t(b[2])<<16)|(uint32_t(b[3])<<24);
}
static uint64_t read_u64(std::istream& f) {
    uint8_t b[8]; f.read(reinterpret_cast<char*>(b), 8);
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= (uint64_t(b[i]) << (8*i));
    return v;
}
static std::string read_bytes(std::istream& f, uint32_t n) {
    std::string s(n, '\0');
    if (n > 0) f.read(s.data(), n);
    return s;
}

// Portable fsync via re-open.
static void fsync_path(const std::filesystem::path& p) {
#ifdef _WIN32
    // On Windows flushing the fstream is usually sufficient for local disks.
    (void)p;
#else
    int fd = open(p.c_str(), O_WRONLY);
    if (fd >= 0) { fsync(fd); close(fd); }
#endif
}

// ---------- SSTableWriter ---------------------------------------------------

SSTableWriter::SSTableWriter(const std::filesystem::path& path)
    : final_path_(path)
    , tmp_path_(path.parent_path() / (path.stem().string() + ".tmp"))
{
    file_.open(tmp_path_, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!file_.is_open()) {
        throw std::runtime_error("SSTableWriter: cannot create: " + tmp_path_.string());
    }
}

void SSTableWriter::WriteU8 (uint8_t  v) { write_u8 (file_, v); }
void SSTableWriter::WriteU32(uint32_t v) { write_u32(file_, v); }
void SSTableWriter::WriteU64(uint64_t v) { write_u64(file_, v); }

void SSTableWriter::WriteFromMemTable(const std::map<std::string, Entry>& entries) {
    // Allocate a Bloom filter sized for the number of entries.
    bloom_ = std::make_unique<BloomFilter>(entries.size());

    uint64_t entry_index = 0;
    for (const auto& [key, entry] : entries) {
        // Record the offset of every 16th entry in the sparse index so we can
        // binary-search to within 16 entries on a read.
        if (entry_index % kSparseIndexInterval == 0) {
            uint64_t offset = static_cast<uint64_t>(file_.tellp());
            sparse_index_.push_back({key, offset});
        }

        // Add every key to the Bloom filter (even tombstones — a key that was
        // deleted still exists in the SSTable so the filter must cover it).
        bloom_->Add(key);

        // Data entry layout: [type:1][key_len:4][val_len:4][key][value]
        uint8_t  type    = entry.deleted ? 2 : 1;
        uint32_t key_len = static_cast<uint32_t>(key.size());
        uint32_t val_len = entry.deleted ? 0 : static_cast<uint32_t>(entry.value.size());

        WriteU8 (type);
        WriteU32(key_len);
        WriteU32(val_len);
        file_.write(key.data(), key_len);
        if (val_len > 0) {
            file_.write(entry.value.data(), val_len);
        }

        ++entry_index;
    }
    entry_count_ = entry_index;

    if (!file_) {
        throw std::runtime_error("SSTableWriter: data write failed");
    }
}

void SSTableWriter::Finish() {
    // 1. Record where the sparse index starts.
    uint64_t index_offset = static_cast<uint64_t>(file_.tellp());

    // 2. Write sparse index: [key_len:4][key][offset:8] for each entry.
    for (const auto& ie : sparse_index_) {
        WriteU32(static_cast<uint32_t>(ie.key.size()));
        file_.write(ie.key.data(), static_cast<std::streamsize>(ie.key.size()));
        WriteU64(ie.offset);
    }

    // 3. Record where the Bloom filter starts.
    uint64_t bloom_offset = static_cast<uint64_t>(file_.tellp());

    // 4. Write Bloom filter bytes.
    if (bloom_) {
        const auto& bits = bloom_->Serialize();
        WriteU32(static_cast<uint32_t>(bits.size()));
        file_.write(reinterpret_cast<const char*>(bits.data()),
                    static_cast<std::streamsize>(bits.size()));
    } else {
        WriteU32(0);
    }

    // 5. Write footer (32 bytes): index_offset | bloom_offset | entry_count | magic.
    WriteU64(index_offset);
    WriteU64(bloom_offset);
    WriteU64(entry_count_);
    WriteU64(kSSTableMagic);

    file_.flush();
    if (!file_) {
        throw std::runtime_error("SSTableWriter: footer write failed");
    }
    file_.close();

    // 6. fsync then atomic rename .tmp -> .sst.
    // Atomic rename: the OS guarantees this is all-or-nothing — a crash
    // mid-rename leaves either the old file or the new one, never a partial.
    fsync_path(tmp_path_);
    std::filesystem::rename(tmp_path_, final_path_);
}

// ---------- SSTableReader ---------------------------------------------------

SSTableReader::SSTableReader(const std::filesystem::path& path)
    : path_(path)
    , bloom_(0) // placeholder; will be replaced after reading from disk
{
    file_.open(path_, std::ios::in | std::ios::binary);
    if (!file_.is_open()) {
        throw std::runtime_error("SSTableReader: cannot open: " + path_.string());
    }

    // ---- Read footer from the last 32 bytes --------------------------------
    file_.seekg(-kFooterSize, std::ios::end);
    if (!file_) {
        throw std::runtime_error("SSTableReader: file too small: " + path_.string());
    }

    index_offset_ = read_u64(file_);
    bloom_offset_ = read_u64(file_);
    entry_count_  = read_u64(file_);
    uint64_t magic = read_u64(file_);
    if (magic != kSSTableMagic) {
        throw std::runtime_error("SSTableReader: bad magic in: " + path_.string());
    }

    // ---- Load sparse index -------------------------------------------------
    file_.seekg(static_cast<std::streamoff>(index_offset_), std::ios::beg);
    if (!file_) {
        throw std::runtime_error("SSTableReader: cannot seek to index: " + path_.string());
    }
    // Read index entries until we reach the bloom section.
    // Guard against file_ going bad or tellg() returning -1 (which wraps to
    // a huge uint64_t and would falsely satisfy the loop condition).
    while (file_.good()) {
        auto pos = file_.tellg();
        if (pos < 0) break; // bad stream state
        if (static_cast<uint64_t>(pos) >= bloom_offset_) break;

        uint32_t klen = read_u32(file_);
        if (!file_ || klen > 65536) break; // sanity check: keys can't be >64KB
        std::string key = read_bytes(file_, klen);
        if (!file_) break;
        uint64_t off  = read_u64(file_);
        if (!file_) break;
        sparse_index_.push_back({std::move(key), off});
    }
    file_.clear(); // clear any EOF flags set during index read

    // ---- Load Bloom filter -------------------------------------------------
    file_.seekg(static_cast<std::streamoff>(bloom_offset_), std::ios::beg);
    uint32_t bloom_size = read_u32(file_);
    // Sanity check: Bloom filter can't be larger than a few MB.
    if (!file_ || bloom_size > 64 * 1024 * 1024) {
        throw std::runtime_error("SSTableReader: corrupt bloom size in: " + path_.string());
    }
    std::vector<uint8_t> bloom_data(bloom_size);
    if (bloom_size > 0) {
        file_.read(reinterpret_cast<char*>(bloom_data.data()), bloom_size);
    }
    bloom_ = BloomFilter::Deserialize(bloom_data.empty()
                                      ? std::vector<uint8_t>(5, 0) // 4-byte num_bits=0 + 0 bit bytes
                                      : bloom_data);
}

uint8_t  SSTableReader::ReadU8 () const { return read_u8 (file_); }
uint32_t SSTableReader::ReadU32() const { return read_u32(file_); }
uint64_t SSTableReader::ReadU64() const { return read_u64(file_); }
std::string SSTableReader::ReadBytes(uint32_t n) const { return read_bytes(file_, n); }

GetResult SSTableReader::ScanBlock(uint64_t pos, std::string_view target_key) {
    file_.seekg(static_cast<std::streamoff>(pos), std::ios::beg);

    for (int i = 0; i < kSparseIndexInterval; ++i) {
        // Check we haven't wandered into the index section.
        if (static_cast<uint64_t>(file_.tellg()) >= index_offset_) break;

        uint8_t  type    = ReadU8();
        uint32_t key_len = ReadU32();
        uint32_t val_len = ReadU32();
        if (!file_) break;

        std::string key   = ReadBytes(key_len);
        std::string value = (val_len > 0) ? ReadBytes(val_len) : std::string{};
        if (!file_) break;

        if (key == target_key) {
            if (type == 2) return {LookupResult::Deleted, {}};
            return {LookupResult::Found, std::move(value)};
        }
        // Entries are sorted — if we've passed the target, it's not in this block.
        if (key > std::string(target_key)) break;
    }
    return {LookupResult::NotFound, {}};
}

GetResult SSTableReader::Get(std::string_view key, bool use_bloom) {
    // Fast path: Bloom filter says the key is definitely absent — skip the disk read.
    if (use_bloom && !bloom_.MightContain(key)) {
        return {LookupResult::NotFound, {}};
    }

    if (sparse_index_.empty()) {
        // No index entries means the SSTable is empty.
        return {LookupResult::NotFound, {}};
    }

    // Binary search the sparse index for the last entry whose key <= target.
    // That block is the one that MIGHT contain the key.
    int lo = 0, hi = static_cast<int>(sparse_index_.size()) - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2; // upper-mid to avoid infinite loop
        if (sparse_index_[mid].key <= std::string(key)) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }

    return ScanBlock(sparse_index_[lo].offset, key);
}

} // namespace flashkv
