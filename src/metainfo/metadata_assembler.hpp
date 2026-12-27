#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

// BEP 9 splits the info dict into chunks of this size; only the last is shorter
inline constexpr uint32_t kMetadataChunk = 16384;

// Collects the info dict from ut_metadata chunks (BEP 9). It's sized from one
// peer's advertised metadata_size and fed only that peer's chunks; switching
// peers means building a new one. It never hashes or parses: once complete(),
// bytes() goes to parse_info(), which checks it against the magnet's info hash.
class MetadataAssembler {
public:
    // throws std::invalid_argument on size 0
    explicit MetadataAssembler(uint32_t size);

    [[nodiscard]] uint32_t chunk_count() const;

    // kMetadataChunk for every chunk but the last, which holds whatever is left.
    // Throws std::out_of_range for index >= chunk_count()
    [[nodiscard]] uint32_t chunk_length(uint32_t index) const;

    // false if the index is out of range, the length isn't chunk_length(index),
    // or the chunk is already here; the buffer is left untouched in all three
    bool add(uint32_t index, std::span<const uint8_t> data);

    [[nodiscard]] bool complete() const { return received_ == have_.size(); }

    // a string because parse_info() takes one, so the finished dict isn't copied
    [[nodiscard]] const std::string& bytes() const { return buffer_; }

private:
    std::string buffer_;        // the whole info dict, filled in at index * kMetadataChunk
    std::vector<bool> have_;    // one per chunk
    uint32_t received_ = 0;
};
