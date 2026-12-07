// bloom_filter.hpp
// A probabilistic set-membership structure used to skip SSTable disk reads.
// Never returns false negatives; a small false-positive rate is acceptable.

#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace flashkv {

class BloomFilter {
public:
    // expected_keys: how many keys will be inserted.
    // We allocate ~10 bits per key and use 7 hash functions — the
    // classic optimal parameters that minimise the false-positive rate.
    explicit BloomFilter(std::size_t expected_keys);

    // Mark key as present. Must be called for every key written to the SSTable.
    void Add(std::string_view key);

    // Returns true if the key MIGHT be present; false means DEFINITELY absent.
    bool MightContain(std::string_view key) const;

    // Serialise to bytes for storage in an SSTable.
    // Format: [num_bits: 4B little-endian][bit array bytes]
    // num_bits is stored so Deserialize can restore the exact modulus, which
    // must match what was used when Add() was called.
    std::vector<uint8_t> Serialize() const;

    // Reconstruct a BloomFilter from the bytes written by Serialize().
    static BloomFilter Deserialize(const std::vector<uint8_t>& data);

private:
    // Private constructor used by Deserialize.
    BloomFilter(std::size_t num_bits, std::vector<uint8_t> bits);

    std::vector<uint8_t> bits_;  // bit array stored as bytes
    std::size_t num_bits_;       // total number of bits (the hash modulus)
    int num_hashes_;             // number of hash functions (k = 7)

    // Two independent hash functions used to derive k hashes via double hashing:
    //   h_i(key) = h1(key) + i * h2(key)   (mod num_bits_)
    uint64_t Hash1(std::string_view key) const;
    uint64_t Hash2(std::string_view key) const;
};

} // namespace flashkv
