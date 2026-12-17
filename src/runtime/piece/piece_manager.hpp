#pragma once
#include "metainfo/torrent.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <random>
#include <span>
#include <unordered_map>
#include <vector>

#include "core/types.hpp"
#include "core/bitfield.hpp"

enum class BlockStatus { Incomplete, Rejected,  PieceVerified, PieceFailed };

struct BlockResult {
    BlockStatus status = BlockStatus::Incomplete;
    CompletedPiece piece{}; // filled on Verified / Failed
    std::vector<uint32_t> holders{}; // peers that held a request for this block,
                                     // sender included; empty on Rejected
};

class PieceManager {
public:
    explicit PieceManager(const TorrentFile& torrent, PickStrategy strategy);

    // Given a peer's bitfield, return the next block to request, or nullopt
    // if there's nothing we still need. Pieces already in progress come
    // first; a new piece is chosen by the strategy given at construction.
    // Pieces whose owner differs from 'peer_id' are skipped. Once every
    // missing block has been handed out (endgame), blocks still in flight
    // are offered again, to at most kMaxAssigned peers each and never twice
    // to the same peer.
    std::optional<BlockRequest> pick_block(const Bitfield& peer_has,
                                           const std::vector<uint16_t>& availability,
                                           uint32_t peer_id);

    // file an arrived block; if it completes and verifies a piece,
    // return it (moved out) for the caller to write to disk, else nullopt
    BlockResult on_block(const Block& block);

    // 'peer_id' gives up these requests: it is removed from each block's
    // assigned peers, and a block nobody holds any more goes back to Missing.
    // Blocks already Received, or in pieces that have since completed, are
    // left alone
    void release(std::span<const BlockRequest> reqs, uint32_t peer_id);

    // reserve an active piece for 'owner', or open it to everyone again
    // with nullopt. Does nothing if the piece isn't active
    void set_owner(uint32_t index, std::optional<uint32_t> owner);

    bool is_complete() const;
    bool recheck(uint32_t index, const std::vector<uint8_t>& data);

    // take a bitfield whose pieces are already known to be verified (fast
    // resume), updating every have_* counter. Only valid on a fresh manager
    void adopt(const Bitfield& verified);

    const Bitfield& have_bitfield() const { return have_; }
    bool have_piece(uint32_t index) const { return have_.get(index); }
    uint64_t bytes_left() const { return torrent_.total_length - have_bytes_; }
    uint32_t completed()  const { return have_count_; }
    uint32_t total()      const { return piece_count_; }
    size_t   active()     const { return active_.size(); }

private:
    enum class BlockState { Missing, Requested, Received };

    struct PartialPiece {
        std::vector<uint8_t> data;
        std::vector<BlockState> states;
        // assigned[b] = ids of the peers currently holding a request for
        // block b; same length as states, cleared once b is Received
        std::vector<std::vector<uint32_t>> assigned;
        uint32_t received = 0;

        // opaque tag set by the caller. When filled, pick_block()
        // only offers this piece to a caller passing the same tag
        std::optional<uint32_t> owner;
    };

    std::optional<BlockRequest> next_missing(uint32_t index,
                                             PartialPiece& pp,
                                             uint32_t peer_id) const;
    std::optional<BlockRequest> endgame_block(const Bitfield& peer_has, uint32_t peer_id);
    BlockRequest block_request(uint32_t index, uint32_t b) const;

    std::optional<uint32_t> rarest_first(const Bitfield& peer_has,
                                         const std::vector<uint16_t>& availability);
    std::optional<uint32_t> sequential(const Bitfield& peer_has) const;

    const TorrentFile& torrent_;
    uint32_t piece_count_;

    bool endgame_mode_ = false;

    Bitfield have_;
    uint64_t have_bytes_ = 0;
    uint32_t have_count_ = 0;

    PickStrategy strategy_;
    std::minstd_rand rng_;

    std::unordered_map<uint32_t, PartialPiece> active_;

    PartialPiece& activate(uint32_t index);
    void mark_have(uint32_t index);
    bool verify(uint32_t index, const std::vector<uint8_t>& data) const;
};
