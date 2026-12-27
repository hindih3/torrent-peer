#include "metadata_assembler.hpp"

#include <algorithm>
#include <cstddef>
#include <stdexcept>

MetadataAssembler::MetadataAssembler(uint32_t size)
    : buffer_(size, '\0'),
      // not (size + kMetadataChunk - 1) / kMetadataChunk: that wraps near UINT32_MAX
      have_(size / kMetadataChunk + (size % kMetadataChunk != 0 ? 1 : 0), false) {
    if (size == 0) throw std::invalid_argument("metadata size is 0");
}

uint32_t MetadataAssembler::chunk_count() const {
    return static_cast<uint32_t>(have_.size());
}

uint32_t MetadataAssembler::chunk_length(uint32_t index) const {
    if (index >= chunk_count()) throw std::out_of_range("metadata chunk index");
    if (index + 1 < chunk_count()) return kMetadataChunk;
    return static_cast<uint32_t>(buffer_.size()) - index * kMetadataChunk;   // the last one
}

bool MetadataAssembler::add(uint32_t index, std::span<const uint8_t> data) {
    if (index >= chunk_count() || have_[index]) return false;
    if (data.size() != chunk_length(index)) return false;

    const auto offset = static_cast<std::ptrdiff_t>(index) * kMetadataChunk;
    std::ranges::copy(data, buffer_.begin() + offset);
    have_[index] = true;
    ++received_;
    return true;
}
