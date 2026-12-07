// memtable.cpp
// Implementation of the MemTable write buffer.
// All public methods that mutate state acquire a unique_lock (exclusive write).
// Get() acquires a shared_lock so multiple readers can run concurrently.

#include "memtable.hpp"
#include <mutex>

namespace flashkv {

void MemTable::Put(std::string_view key, std::string_view value) {
    std::unique_lock lock(mu_);

    auto it = data_.find(std::string(key));
    if (it != data_.end()) {
        // Key already exists — update size accounting before overwriting.
        size_bytes_ -= it->first.size() + it->second.value.size();
        it->second = Entry{std::string(value), /*deleted=*/false};
    } else {
        data_[std::string(key)] = Entry{std::string(value), false};
    }
    size_bytes_ += key.size() + value.size() + kEntryOverhead;
}

void MemTable::Delete(std::string_view key) {
    std::unique_lock lock(mu_);

    auto it = data_.find(std::string(key));
    if (it != data_.end()) {
        // Replace the existing entry with a tombstone.
        // Update size: drop old value bytes, the tombstone has an empty value.
        size_bytes_ -= it->second.value.size();
        it->second = Entry{"", /*deleted=*/true};
    } else {
        // Key not in memtable yet — insert a tombstone so the engine knows
        // to shadow any value in older SSTables.
        data_[std::string(key)] = Entry{"", true};
        size_bytes_ += key.size() + kEntryOverhead;
    }
}

GetResult MemTable::Get(std::string_view key) const {
    std::shared_lock lock(mu_);

    auto it = data_.find(std::string(key));
    if (it == data_.end()) {
        return {LookupResult::NotFound, {}};
    }
    if (it->second.deleted) {
        // Tombstone: the key was explicitly deleted; stop the read chain here.
        return {LookupResult::Deleted, {}};
    }
    return {LookupResult::Found, it->second.value};
}

std::size_t MemTable::ApproximateSize() const {
    std::shared_lock lock(mu_);
    return size_bytes_;
}

void MemTable::Clear() {
    std::unique_lock lock(mu_);
    data_.clear();
    size_bytes_ = 0;
}

} // namespace flashkv
