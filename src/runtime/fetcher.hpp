#pragma once
#include <atomic>
#include <optional>
#include <vector>
#include <string>
#include <chrono>
#include <cstdint>
#include <unordered_map>

#include "core/types.hpp"
#include "core/unique_fd.hpp"
#include "metainfo/magnet.hpp"
#include "metainfo/torrent.hpp"
#include "peer/outbound.hpp"
#include "tracker/tracker_manager.hpp"

struct MetadataPeer {
    UniqueFd sock;
    Peer peer;

    std::vector<uint8_t> read_buffer;
    std::vector<uint8_t> write_buffer;

    uint8_t ut_metadata_id = 0;   // the peer's ID for ut_metadata; 0 until its ext handshake
    int64_t metadata_size  = 0;   // as the peer reported it

    std::vector<uint32_t> requested;  // chunk indices in flight from this peer (cap ~2)
    std::chrono::steady_clock::time_point last_received;  // drop peers that go quiet
};

class MetadataFetcher {
public:
    MetadataFetcher(const MagnetLink& link, std::string peer_id, uint16_t listen_port);

    MetadataFetcher(const MetadataFetcher&)            = delete;
    MetadataFetcher& operator=(const MetadataFetcher&) = delete;

    // polls until the info dict is fetched and verified; nullopt if interrupted
    std::optional<TorrentFile> run(const std::atomic<bool>& shutdown);

    const std::vector<Peer>& responsive_peers() const;

private:
    TorrentFile partial_;                     // info hash + announce_list only
    std::string peer_id_;
    std::unordered_set<std::string> banned_;  // empty; HandshakeContext needs one
    TrackerManager trackers_;
    Outbound outbound_;
    std::unordered_map<uint32_t, MetadataPeer> conns_;
    uint32_t next_id_ = 0;
};