// wal.cpp
// Write-Ahead Log implementation.
// Record layout (all fields little-endian):
//   [crc32: 4 B][type: 1 B][key_len: 4 B][value_len: 4 B][key bytes][value bytes]
// CRC32 covers everything AFTER the crc field (type, key_len, value_len, key, value).
// A Delete record always has value_len == 0 and no value bytes.

#include "wal.hpp"
#include <array>
#include <cstring>
#include <stdexcept>
#include <vector>

#ifdef _WIN32
#  include <io.h>      // _commit
#else
#  include <unistd.h>  // fsync, close
#  include <fcntl.h>   // open, O_WRONLY
#endif

namespace flashkv {

// ---------- CRC32 (table-based, polynomial 0xEDB88320) ----------------------
// We build the lookup table once at program start by initialising a constexpr
// array.  Using a standard polynomial means tools like crc32(1) can verify
// WAL files externally.

static uint32_t BuildCRCTable(int index) {
    uint32_t c = static_cast<uint32_t>(index);
    for (int j = 0; j < 8; ++j) {
        c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
    }
    return c;
}

// Generate the 256-entry table at compile time via a lambda (C++20 consteval
// would work too, but constexpr initialisation is simpler for this size).
static const std::array<uint32_t, 256> kCRCTable = []() {
    std::array<uint32_t, 256> t{};
    for (int i = 0; i < 256; ++i) t[i] = BuildCRCTable(i);
    return t;
}();

static uint32_t crc32_compute(const uint8_t* data, std::size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < len; ++i) {
        crc = kCRCTable[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

// ---------- little-endian read helpers (used in Replay) ---------------------

static uint8_t ReadU8(std::istream& in) {
    uint8_t v = 0;
    in.read(reinterpret_cast<char*>(&v), 1);
    return v;
}

static uint32_t ReadU32LE(std::istream& in) {
    uint8_t buf[4];
    in.read(reinterpret_cast<char*>(buf), 4);
    return static_cast<uint32_t>(buf[0])
         | (static_cast<uint32_t>(buf[1]) << 8)
         | (static_cast<uint32_t>(buf[2]) << 16)
         | (static_cast<uint32_t>(buf[3]) << 24);
}

// ---------- WAL -------------------------------------------------------------

WAL::WAL(const std::filesystem::path& path, WALOptions opts)
    : path_(path), opts_(opts)
{
    // Open for both reading and writing (append mode); create if absent.
    file_.open(path_, std::ios::in | std::ios::out | std::ios::binary);
    if (!file_.is_open()) {
        // File does not exist yet — create it.
        file_.open(path_, std::ios::in | std::ios::out
                        | std::ios::binary | std::ios::trunc);
        if (!file_.is_open()) {
            throw std::runtime_error("WAL: cannot open file: " + path_.string());
        }
    }
    // Always append new records at the end.
    file_.seekp(0, std::ios::end);
}

WAL::~WAL() {
    if (file_.is_open()) {
        file_.flush();
        file_.close();
    }
}

void WAL::WriteU8(uint8_t v) {
    file_.write(reinterpret_cast<const char*>(&v), 1);
}

void WAL::WriteU32(uint32_t v) {
    // Little-endian: low byte first.
    uint8_t buf[4] = {
        static_cast<uint8_t>(v),
        static_cast<uint8_t>(v >> 8),
        static_cast<uint8_t>(v >> 16),
        static_cast<uint8_t>(v >> 24),
    };
    file_.write(reinterpret_cast<const char*>(buf), 4);
}

void WAL::Sync() {
#ifdef _WIN32
    if (!file_.flush()) return;
    _commit(_fileno(/* no C FILE* here, we use fstream */ nullptr));
    // fstream doesn't expose a raw fd, so we reopen via path and fsync.
    // The simplest portable approach on Windows: flush then nothing — the
    // OS page cache will commit on the next metadata update.  For true
    // durability on Windows a user should use FILE_FLAG_WRITE_THROUGH.
    file_.flush();
#else
    file_.flush();
    // Obtain the file descriptor from the underlying rdbuf.
    // fstream's rdbuf is a filebuf; we use a system-specific trick to sync.
    // On POSIX we reopen via path and fsync — simpler and portable.
    int fd = open(path_.c_str(), O_WRONLY);
    if (fd >= 0) {
        fsync(fd);
        close(fd);
    }
#endif
}

void WAL::Append(WALRecordType type, std::string_view key, std::string_view value) {
    // Build the payload that the CRC covers: type(1) + key_len(4) + val_len(4) + key + value.
    const uint32_t key_len = static_cast<uint32_t>(key.size());
    const uint32_t val_len = static_cast<uint32_t>(value.size());

    // Assemble payload into a buffer so we can CRC it in one pass.
    std::vector<uint8_t> payload;
    payload.reserve(1 + 4 + 4 + key.size() + value.size());

    payload.push_back(static_cast<uint8_t>(type));
    // key_len little-endian
    payload.push_back(key_len & 0xFF);
    payload.push_back((key_len >> 8)  & 0xFF);
    payload.push_back((key_len >> 16) & 0xFF);
    payload.push_back((key_len >> 24) & 0xFF);
    // val_len little-endian
    payload.push_back(val_len & 0xFF);
    payload.push_back((val_len >> 8)  & 0xFF);
    payload.push_back((val_len >> 16) & 0xFF);
    payload.push_back((val_len >> 24) & 0xFF);
    for (char c : key)   payload.push_back(static_cast<uint8_t>(c));
    for (char c : value) payload.push_back(static_cast<uint8_t>(c));

    uint32_t crc = crc32_compute(payload.data(), payload.size());

    // Write CRC first, then the payload.
    WriteU32(crc);
    file_.write(reinterpret_cast<const char*>(payload.data()),
                static_cast<std::streamsize>(payload.size()));

    if (!file_) {
        throw std::runtime_error("WAL::Append: write failed for key: " + std::string(key));
    }

    if (opts_.sync_on_write) {
        Sync();
    }
}

void WAL::Replay(std::function<void(WALRecordType, std::string_view, std::string_view)> callback) {
    // Seek to the beginning to read all records.
    file_.seekg(0, std::ios::beg);
    file_.clear();

    while (true) {
        // Try to read a CRC (4 bytes).  If the file ends cleanly here, we're done.
        uint8_t crc_buf[4];
        file_.read(reinterpret_cast<char*>(crc_buf), 4);
        if (file_.eof() && file_.gcount() == 0) break; // clean end-of-file
        if (!file_ || file_.gcount() != 4) {
            // Partial CRC at the end — torn record; stop here.
            break;
        }
        uint32_t stored_crc = static_cast<uint32_t>(crc_buf[0])
                            | (static_cast<uint32_t>(crc_buf[1]) << 8)
                            | (static_cast<uint32_t>(crc_buf[2]) << 16)
                            | (static_cast<uint32_t>(crc_buf[3]) << 24);

        // Read fixed-size header: type(1) + key_len(4) + val_len(4).
        uint8_t  type_byte = ReadU8(file_);
        uint32_t key_len   = ReadU32LE(file_);
        uint32_t val_len   = ReadU32LE(file_);
        if (!file_) break; // partial header — torn record

        // Read key and value bytes.
        std::string key(key_len, '\0');
        file_.read(key.data(), key_len);
        if (!file_ || static_cast<uint32_t>(file_.gcount()) != key_len) break;

        std::string value(val_len, '\0');
        if (val_len > 0) {
            file_.read(value.data(), val_len);
            if (!file_ || static_cast<uint32_t>(file_.gcount()) != val_len) break;
        }

        // Recompute CRC over the payload (same layout as Append).
        std::vector<uint8_t> payload;
        payload.reserve(1 + 4 + 4 + key_len + val_len);
        payload.push_back(type_byte);
        payload.push_back(key_len & 0xFF);
        payload.push_back((key_len >> 8)  & 0xFF);
        payload.push_back((key_len >> 16) & 0xFF);
        payload.push_back((key_len >> 24) & 0xFF);
        payload.push_back(val_len & 0xFF);
        payload.push_back((val_len >> 8)  & 0xFF);
        payload.push_back((val_len >> 16) & 0xFF);
        payload.push_back((val_len >> 24) & 0xFF);
        for (char c : key)   payload.push_back(static_cast<uint8_t>(c));
        for (char c : value) payload.push_back(static_cast<uint8_t>(c));

        uint32_t computed_crc = crc32_compute(payload.data(), payload.size());
        if (computed_crc != stored_crc) {
            // CRC mismatch — corrupt record (likely a torn write).  Stop here
            // so we don't apply partial or garbage data to the MemTable.
            break;
        }

        WALRecordType rec_type = (type_byte == 1) ? WALRecordType::Put
                                                   : WALRecordType::Delete;
        callback(rec_type, key, value);
    }

    // Seek write pointer back to the end so subsequent Append calls work.
    file_.clear();
    file_.seekp(0, std::ios::end);
}

} // namespace flashkv
