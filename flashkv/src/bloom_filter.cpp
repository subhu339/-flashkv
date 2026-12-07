// bloom_filter.cpp
// Implements the Bloom filter using double hashing to generate k probes.
// No external hash library — FNV-1a and a second Murmur-inspired hash are
// implemented below so the whole file is self-contained.

#include "bloom_filter.hpp"
#include <stdexcept>

namespace flashkv {

// ---------- helpers ---------------------------------------------------------

// FNV-1a 64-bit: good avalanche, fast, well-understood.
static uint64_t fnv1a_64(std::string_view data) {
    constexpr uint64_t kFNVPrime  = 0x00000100000001B3ULL;
    constexpr uint64_t kFNVOffset = 0xcbf29ce484222325ULL;
    uint64_t hash = kFNVOffset;
    for (unsigned char c : data) {
        hash ^= c;
        hash *= kFNVPrime;
    }
    return hash;
}

// A second independent 64-bit hash (Murmur-inspired finaliser on FNV output).
// XOR-shifting plus multiplication spreads bits differently from FNV-1a,
// giving the statistical independence needed for double hashing.
static uint64_t hash2_64(std::string_view data) {
    uint64_t h = 0x9e3779b97f4a7c15ULL; // golden ratio constant for mixing
    for (unsigned char c : data) {
        h ^= c;
        h = (h << 27) | (h >> 37); // rotate left 27
        h = h * 0x94d049bb133111ebULL + 0xbf58476d1ce4e5b9ULL;
    }
    // Final mix to ensure all bits depend on input.
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return h;
}

// ---------- BloomFilter -----------------------------------------------------

BloomFilter::BloomFilter(std::size_t expected_keys) {
    // Optimal k = ln(2) * m/n ≈ 6.93; we round to 7.
    num_hashes_ = 7;

    // Optimal m/n ≈ 14.4 for k=7 and target FPR ~1%.  We use 10 bits/key
    // as a simple round number; FPR ends up around 0.82% — good enough.
    // Use at least 64 bits (8 bytes) so the filter is never trivially tiny.
    num_bits_ = (expected_keys < 1) ? 64 : expected_keys * 10;

    // Round up to a whole number of bytes.
    bits_.assign((num_bits_ + 7) / 8, 0);
}

// Private constructor used by Deserialize — restores exact num_bits_.
BloomFilter::BloomFilter(std::size_t num_bits, std::vector<uint8_t> bits)
    : bits_(std::move(bits))
    , num_bits_(num_bits)
    , num_hashes_(7)
{}

uint64_t BloomFilter::Hash1(std::string_view key) const {
    return fnv1a_64(key);
}

uint64_t BloomFilter::Hash2(std::string_view key) const {
    return hash2_64(key);
}

void BloomFilter::Add(std::string_view key) {
    uint64_t h1 = Hash1(key);
    uint64_t h2 = Hash2(key);
    for (int i = 0; i < num_hashes_; ++i) {
        // Double hashing: derive probe position from two base hashes.
        uint64_t bit_pos = (h1 + static_cast<uint64_t>(i) * h2) % num_bits_;
        bits_[bit_pos / 8] |= static_cast<uint8_t>(1u << (bit_pos % 8));
    }
}

bool BloomFilter::MightContain(std::string_view key) const {
    uint64_t h1 = Hash1(key);
    uint64_t h2 = Hash2(key);
    for (int i = 0; i < num_hashes_; ++i) {
        uint64_t bit_pos = (h1 + static_cast<uint64_t>(i) * h2) % num_bits_;
        if (!(bits_[bit_pos / 8] & (1u << (bit_pos % 8)))) {
            return false; // This bit is 0 → key is DEFINITELY absent.
        }
    }
    return true; // All k bits are set → key MIGHT be present.
}

std::vector<uint8_t> BloomFilter::Serialize() const {
    // Format: [num_bits: 4B LE][bit array bytes]
    // We store num_bits_ (not byte count) so Deserialize can reconstruct
    // the exact modulus used by Add() — without it, h % num_bits_ differs
    // from h % (byte_count*8) when num_bits_ is not a multiple of 8.
    std::vector<uint8_t> out;
    out.reserve(4 + bits_.size());
    uint32_t nb = static_cast<uint32_t>(num_bits_);
    out.push_back(uint8_t(nb));
    out.push_back(uint8_t(nb >> 8));
    out.push_back(uint8_t(nb >> 16));
    out.push_back(uint8_t(nb >> 24));
    out.insert(out.end(), bits_.begin(), bits_.end());
    return out;
}

BloomFilter BloomFilter::Deserialize(const std::vector<uint8_t>& data) {
    if (data.size() < 4) {
        throw std::runtime_error("BloomFilter::Deserialize: data too short");
    }
    // Read num_bits from the first 4 bytes (little-endian).
    uint32_t num_bits = uint32_t(data[0])
                      | (uint32_t(data[1]) << 8)
                      | (uint32_t(data[2]) << 16)
                      | (uint32_t(data[3]) << 24);
    std::vector<uint8_t> bits(data.begin() + 4, data.end());
    return BloomFilter(static_cast<std::size_t>(num_bits), std::move(bits));
}

} // namespace flashkv
