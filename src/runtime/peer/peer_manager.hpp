#pragma once

#include <cstdint>
#include <string>
#include <deque>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <sys/poll.h>
#include <span>
#include <random>
#include <optional>
#include <chrono>
#include <ranges>

#include "metainfo/torrent.hpp"
#include "core/unique_fd.hpp"
#include "core/bitfield.hpp"
#include "core/types.hpp"
#include "handshake.hpp"

#include "inbound.hpp"
#include "outbound.hpp"

// BEP 9 splits the info dict into chunks of this size; only the last is shorter
inline constexpr uint32_t kMetadataChunk = 16384;

struct PeerEvent {
    enum Type { Choke, Unchoke, Piece, Dropped, Request, Joined, MetadataPiece, MetadataReject } type;
    uint32_t     peer_id;
    Block        block;    // valid when type == Piece; for Metadata*, piece_index is the chunk
                           // and data holds the chunk bytes (MetadataPiece only)
    BlockRequest req{};    // valid when type == Request
    std::vector<BlockRequest> released{};   // valid when type == Choked or Dropped
};

struct PeerConnection {
    uint32_t id = 0;
    UniqueFd sock;

    Peer peer;
    Bitfield has_pieces;
    std::vector<PendingRequest> pending;
    std::vector<uint8_t>  early_bitfield;   // raw, until piece_count_ is known
    std::vector<uint32_t> early_haves;

    bool am_choking      = true;
    bool am_interested   = false;
    bool peer_choking    = true;
    bool peer_interested = false;
    bool got_bitfield    = false;
    bool snubbed         = false;
    bool supports_extensions = false;

    uint8_t  ut_metadata_id = 0;   // the ID a peer wants ut_metadata on; 0 = not supported
    uint32_t metadata_size  = 0;   // 0 = not advertised

    uint64_t bytes_down  = 0;  // bytes downloaded from the peer
    uint64_t bytes_up    = 0;  // bytes downloaded to the peer
    uint64_t round_down  = 0;
    uint64_t round_up    = 0;

    std::chrono::steady_clock::time_point last_sent;
    std::chrono::steady_clock::time_point last_received;

    std::vector<uint8_t> read_buffer;
    std::deque<std::vector<uint8_t>> write_buffer;  // one whole message per element
    size_t cursor = 0;  // bytes of write_buffer.front() already handed to the kernel
    size_t queued_bytes = 0;
};

class PeerManager {
public:
    PeerManager(const TorrentFile& torrent, std::string peer_id,
                uint16_t listen_port, size_t max_peers, bool fetching = false);

    PeerManager(const PeerManager&)            = delete;
    PeerManager& operator=(const PeerManager&) = delete;

    std::vector<pollfd> build_fds();
    std::vector<PeerEvent> handle_events(std::span<pollfd> pfds);

    void add_peers(std::vector<Peer> peers);

    void rechoke(bool seeding);
    void optimistic_unchoke();

    void send_keep_alive(uint32_t peer_id);                         // -
    void send_choke(uint32_t peer_id);                              // 0
    void send_unchoke(uint32_t peer_id);                            // 1
    void send_interested(uint32_t peer_id);                         // 2
    void send_bitfield(uint32_t peer_id, const Bitfield& our_have); // 5
    void send_request(uint32_t peer_id, const BlockRequest& req);   // 6
    void send_piece(uint32_t peer_id, uint32_t index, uint32_t begin,
                    const std::vector<uint8_t>& data);              // 7
    void send_cancel(uint32_t peer_id, const BlockRequest& req);    // 8
    void send_extended_handshake(uint32_t peer_id);                 // 20
    void send_metadata_request(uint32_t peer_id, uint32_t index);   // 20
    void send_metadata_reject(uint32_t peer_id, uint32_t index);    // 20

    void broadcast_have(uint32_t index);

    // drop every connection from 'host' and refuse it from now on, inbound
    // and outbound. Returns the Dropped events for the caller to dispatch
    std::vector<PeerEvent> ban(const std::string& host);

    void set_seeding() { am_seeding_ = true; }
    std::vector<PeerEvent> on_download_complete();
    std::vector<PeerEvent> attach_metadata();

    bool is_banned(const std::string& host) const { return banned_.contains(host); }
    bool can_queue(uint32_t peer_id) const;

    std::unordered_map<uint32_t, PeerConnection>& connections() { return conns_; }

    const std::vector<uint16_t>& get_piece_frequency() const { return piece_frequency_; }

    // "empty" means: nothing connected, nothing mid-handshake, and no way
    // for anything new to arrive. A seeder with an open listen socket is not
    // idle just because no one is talking to it right now.
    bool empty() const {
        return conns_.empty() && inbound_.empty() && outbound_.empty();
    }
    size_t peer_count()  const { return conns_.size(); }
    bool   listening()   const { return inbound_.listening(); }

private:
    std::unordered_map<uint32_t, PeerConnection> conns_;
    std::unordered_set<std::string> banned_;    // hosts refused for sending bad data

    const TorrentFile& torrent_;
    std::string        peer_id_;
    uint16_t           port_;
    HandshakeContext   ctx_;
    Inbound            inbound_;
    Outbound           outbound_;
    uint32_t           piece_count_;
    uint32_t           next_id_ = 0;
    size_t             max_peers_;

    std::vector<uint16_t>   piece_frequency_;
    std::vector<uint32_t>   ids_;
    std::optional<uint32_t> optimistic_;
    std::minstd_rand        rng_;
    size_t inbound_at_   = 0;
    size_t inbound_len_  = 0;
    size_t outbound_at_  = 0;
    size_t outbound_len_ = 0;
    size_t conns_at_     = 0;
    bool am_seeding_ = false;
    bool fetching_;

    size_t      free_slots() const;
    uint32_t    promote(CompletedHandshake hs, std::vector<PeerEvent>& out);
    void        send_to(uint32_t peer_id, std::vector<uint8_t> msg);
    static void enqueue(PeerConnection& c, std::vector<uint8_t> msg);

    void handle_message(uint32_t peer_id, const std::vector<uint8_t>& msg,
                        std::vector<PeerEvent>& out);

    void handle_metadata_message(uint32_t peer_id, const uint8_t* body, size_t len,
                                 std::vector<PeerEvent>& out);

    void apply_availability(const Bitfield& bf, int delta);

    bool open_slot() const;

    void drop(uint32_t id, std::vector<PeerEvent>& out);
};