#include "piece_manager.hpp"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <limits>
#include <ranges>
#include <utility>

#include "core/log.hpp"
#include "core/sha1.hpp"

namespace {
    // endgame: most peers that may hold a request for the same block at once
    constexpr size_t kMaxAssigned = 3;
}

PieceManager::PieceManager(const TorrentFile& torrent, PickStrategy strategy) :
    torrent_(torrent),
    piece_count_(static_cast<uint32_t>(torrent.pieces.size())),
    have_(static_cast<uint32_t>(torrent.pieces.size())),
    strategy_(strategy),
    rng_(std::random_device{}()) {}


std::optional<BlockRequest>
PieceManager::pick_block(const Bitfield& peer_has,
                         const std::vector<uint16_t>& availability,
                         const uint32_t peer_id) {
    // finish in-progress pieces first, skipping ones reserved for someone else
    for (auto& [index, pp] : active_) {
        if (!peer_has.get(index)) continue;
        if (pp.owner && *pp.owner != peer_id) continue;
        if (auto r = next_missing(index, pp, peer_id)) return r;
    }

    std::optional<uint32_t> index;
    switch (strategy_) {
        case PickStrategy::RarestFirst:
            index = rarest_first(peer_has, availability);
            break;
        case PickStrategy::Sequential:
            index = sequential(peer_has);
            break;
    }
    if (!index) return endgame_block(peer_has, peer_id);

    return next_missing(index.value(), activate(index.value()), peer_id);
}

BlockResult PieceManager::on_block(const Block& block) {
    using enum BlockStatus;
    if (block.piece_index >= piece_count_)          return {Rejected};
    if (have_.get(block.piece_index))               return {Rejected};

    auto it = active_.find(block.piece_index);
    if (it == active_.end())                        return {Rejected};
    PartialPiece& pp = it->second;

    if (block.offset % kBlockSize != 0)             return {Rejected};
    uint32_t b = block.offset / kBlockSize;
    size_t end = block.offset + block.data.size();
    if (b >= pp.states.size())                      return {Rejected};
    if (end > pp.data.size())                       return {Rejected};
    if (pp.states[b] == BlockState::Received)       return {Rejected};

    std::memcpy(pp.data.data() + block.offset,
                block.data.data(), block.data.size());

    ++pp.received;
    pp.states[b] = BlockState::Received;
    auto holders = std::exchange(pp.assigned[b], {});

    if (pp.received < pp.states.size())             return {Incomplete, {}, std::move(holders)};

    if (!verify(block.piece_index, pp.data)) {
        for (auto& s : pp.states) s = BlockState::Missing;
        pp.received = 0;
        // copied, not moved: pp.data stays allocated for the retry
        return {PieceFailed, {block.piece_index, pp.data}, std::move(holders)};
    }

    CompletedPiece done{block.piece_index, std::move(pp.data)};
    active_.erase(it);
    mark_have(block.piece_index);
    return {PieceVerified, std::move(done), std::move(holders)};
}

void PieceManager::release(std::span<const BlockRequest> reqs, const uint32_t peer_id) {
    for (const auto& req : reqs) {
        auto it = active_.find(req.piece_index);
        if (it == active_.end()) continue;           // piece completed since

        PartialPiece& pp = it->second;
        const uint32_t b = req.offset / kBlockSize;
        assert(req.offset % kBlockSize == 0);        // verifying our own request
        if (b >= pp.states.size()) continue;

        auto& assigned = pp.assigned[b];
        std::erase(assigned, peer_id);
        if (assigned.empty() && pp.states[b] == BlockState::Requested)
            pp.states[b] = BlockState::Missing;
    }
}

void PieceManager::set_owner(const uint32_t index, const std::optional<uint32_t> owner) {
    auto it = active_.find(index);
    if (it == active_.end()) return;                 // piece completed since
    it->second.owner = owner;
}

std::optional<BlockRequest> PieceManager::next_missing(uint32_t index,
                                                       PartialPiece& pp,
                                                       uint32_t peer_id) const {
    for (uint32_t b = 0; b < pp.states.size(); ++b) {
        if (pp.states[b] != BlockState::Missing) continue;
        pp.states[b] = BlockState::Requested;
        pp.assigned[b].push_back(peer_id);
        return block_request(index, b);
    }
    return std::nullopt;
}

// Endgame: only once every piece is done or in progress and no block is
// waiting for a taker. Then re-offer the block held by the fewest peers
// (under the cap, not already held by this peer) in a piece this peer has.
std::optional<BlockRequest> PieceManager::endgame_block(const Bitfield& peer_has,
                                                        const uint32_t peer_id) {
    if (have_count_ + active_.size() != piece_count_) return std::nullopt;
    for (const auto &pp: active_ | std::views::values)
        if (std::ranges::find(pp.states, BlockState::Missing) != pp.states.end())
            return std::nullopt;

    if (!endgame_mode_) {
        endgame_mode_ = true;
        log(LogLevel::Debug, "entered endgame, {} pieces in flight", active_.size());
    }
    PartialPiece* best_pp = nullptr;
    uint32_t best_index = 0;
    uint32_t best_b = 0;
    size_t best_count = kMaxAssigned;           // a block needs fewer than this

    for (auto& [index, pp] : active_) {
        if (!peer_has.get(index)) continue;
        if (pp.owner && *pp.owner != peer_id) continue;

        for (uint32_t b = 0; b < pp.states.size(); ++b) {
            if (pp.states[b] == BlockState::Received) continue;
            const auto& assigned = pp.assigned[b];
            if (assigned.size() >= best_count) continue;
            if (std::ranges::find(assigned, peer_id) != assigned.end()) continue;

            best_pp = &pp;
            best_index = index;
            best_b = b;
            best_count = assigned.size();
        }
    }

    if (!best_pp) return std::nullopt;
    best_pp->assigned[best_b].push_back(peer_id);

    log(LogLevel::Debug, "endgame: piece {} off {} -> peer {} ({} holders)",
        best_index, best_b * kBlockSize, peer_id, best_pp->assigned[best_b].size());

    return block_request(best_index, best_b);
}

BlockRequest PieceManager::block_request(const uint32_t index, const uint32_t b) const {
    const uint32_t offset = b * kBlockSize;
    const uint32_t length = static_cast<uint32_t>(std::min<uint64_t>(
        kBlockSize, piece_size(torrent_, index) - offset));
    return BlockRequest{.piece_index = index, .offset = offset, .length = length};
}

bool PieceManager::is_complete() const {
    return have_count_ == piece_count_;
}

bool PieceManager::recheck(const uint32_t index, const std::vector<uint8_t>& data) {
    if (!verify(index, data)) return false;
    mark_have(index);
    return true;
}

void PieceManager::adopt(const Bitfield& verified) {
    if (verified.size() != piece_count_)
        throw std::invalid_argument("adopt: bitfield size mismatch");
    if (have_count_ != 0) // throws if adopt() is called when manager isn't fresh
        throw std::invalid_argument("adopt: manager not empty");

    for (uint32_t i = 0; i < piece_count_; ++i)
        if (verified.get(i)) mark_have(i);
}

void PieceManager::mark_have(const uint32_t index) {
    have_.set(index);
    ++have_count_;
    have_bytes_ += piece_size(torrent_, index);
}

PieceManager::PartialPiece& PieceManager::activate(uint32_t index) {
    PartialPiece pp;
    const uint64_t len = piece_size(torrent_, index);
    pp.data.resize(len);
    pp.states.resize((len + kBlockSize - 1) / kBlockSize);
    pp.assigned.resize(pp.states.size());
    return active_.emplace(index, std::move(pp)).first->second;
}

bool PieceManager::verify(const uint32_t index, const std::vector<uint8_t>& data) const {
    const std::array<uint8_t, 20> digest = sha1(data.data(), data.size());
    const std::string& expected = torrent_.pieces[index];

    return expected.size() == 20 && std::memcmp(digest.data(), expected.data(), 20) == 0;
}

std::optional<uint32_t> PieceManager::rarest_first(const Bitfield& peer_has,
                                                   const std::vector<uint16_t>& availability) {
    // scan all eligible new pieces, tracking the rarest and collecting ties
    uint16_t best = std::numeric_limits<uint16_t>::max();
    std::vector<uint32_t> candidates;

    for (uint32_t i = 0; i < piece_count_; ++i) {
        if (have_.get(i) || active_.contains(i) || !peer_has.get(i)) continue;

        const uint16_t avail = availability[i];
        if (avail < best) {
            best = avail;
            candidates.clear();
        }
        if (avail == best)
            candidates.push_back(i); // tie
    }

    if (candidates.empty()) return std::nullopt;

    std::uniform_int_distribution<size_t> dist(0, candidates.size() - 1);
    return candidates[dist(rng_)];
}

std::optional<uint32_t> PieceManager::sequential(const Bitfield& peer_has) const {
    for (uint32_t i = 0; i < piece_count_; ++i)
        if (!have_.get(i) && !active_.contains(i) && peer_has.get(i))
            return i;
    return std::nullopt;
}
