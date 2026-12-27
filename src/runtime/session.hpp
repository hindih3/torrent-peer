#pragma once
#include <atomic>
#include <optional>
#include <string_view>

#include "piece/piece_manager.hpp"
#include "peer/peer_manager.hpp"
#include "disk/disk_manager.hpp"
#include "tracker/tracker_manager.hpp"
#include "ban/ban_manager.hpp"
#include "metainfo/torrent.hpp"

class Session {
public:
    Session(TorrentFile torrent, std::vector<Peer> initial_peers,
        const std::filesystem::path& download_dir, size_t max_peers,
        uint16_t listen_port, PickStrategy strategy, bool use_trackers);
    void run(const std::atomic<bool>& shutdown);

private:
    void greet(uint32_t peer_id);

    void dispatch(const PeerEvent& ev);
    void on_piece(const PeerEvent& ev);
    void on_request(const PeerEvent& ev);
    void ban(const std::string& host, std::string_view why, uint32_t index);
    void shutdown_session();

    struct Download {
        Download(const TorrentFile& torrent, const std::filesystem::path& download_dir,
                 PickStrategy strategy)
            : disk(torrent, download_dir), pieces(torrent, strategy) {}

        DiskManager  disk;
        PieceManager pieces;
    };

    TorrentFile torrent_;
    const std::string peer_id_;

    std::optional<Download> download_;  // empty until the info dict is known
    PeerManager peers_;
    TrackerManager trackers_;
    BanManager bans_;

    bool use_trackers_;
    bool completed_  = false;
    uint64_t downloaded_ = 0;
    uint64_t uploaded_   = 0;
};