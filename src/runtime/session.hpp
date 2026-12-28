#pragma once
#include <atomic>
#include <optional>
#include <string_view>
#include <unordered_set>
#include <chrono>

#include "piece/piece_manager.hpp"
#include "peer/peer_manager.hpp"
#include "disk/disk_manager.hpp"
#include "tracker/tracker_manager.hpp"
#include "ban/ban_manager.hpp"
#include "metainfo/magnet.hpp"
#include "metainfo/metadata_assembler.hpp"
#include "metainfo/torrent.hpp"

class Session {
public:
    Session(TorrentFile torrent, std::vector<Peer> initial_peers,
        std::filesystem::path download_dir, size_t max_peers,
        uint16_t listen_port, PickStrategy strategy, bool use_trackers);

    Session(const MagnetLink& magnet, std::vector<Peer> initial_peers,
        std::filesystem::path download_dir, size_t max_peers,
        uint16_t listen_port, PickStrategy strategy, bool use_trackers);

    void fetch(const std::atomic<bool>& shutdown);
    void run(const std::atomic<bool>& shutdown);

private:
    void greet(uint32_t peer_id);
    void poll_once();
    void pick_source();
    void on_fetch_event(const PeerEvent& ev);
    void on_metadata_piece(const PeerEvent& ev);
    void release_source(std::string_view why);
    void start_download();
    void dispatch(const PeerEvent& ev);
    void on_piece(const PeerEvent& ev);
    void on_request(const PeerEvent& ev);
    void ban(const std::string& host, std::string_view why, uint32_t index);
    void shutdown_session();

    bool fetching() const { return !download_.has_value(); }

    // source and next have no '= 0': pick_source() sets both whenever it sets
    // chunks, and they're meaningless without it. A default member initializer
    // here would also make clang reject fetch_(std::in_place): a nested class's
    // initializers aren't parsed until Session is complete, so clang decides too
    // early that Fetch isn't default-constructible.
    struct Fetch {
        std::optional<MetadataAssembler> chunks;   // empty: no source right now
        uint32_t source;   // valid only while chunks is set
        uint32_t next;     // next chunk index to request
        std::chrono::steady_clock::time_point last_progress;
        std::unordered_set<uint32_t> tried;
    };

    struct Download {
        Download(const TorrentFile& torrent, const std::filesystem::path& download_dir,
                 PickStrategy strategy)
            : disk(torrent, download_dir), pieces(torrent, strategy) {}

        DiskManager  disk;
        PieceManager pieces;
    };

    TorrentFile torrent_;
    const std::string peer_id_;

    // both states cannot exist at once: Session is either fetching or downloading.
    std::optional<Fetch> fetch_;       // set until the info dict is known
    std::optional<Download> download_;  // empty until the info dict is known

    PeerManager peers_;
    TrackerManager trackers_;
    BanManager bans_;

    std::filesystem::path download_dir_;
    PickStrategy strategy_;

    bool use_trackers_;
    bool completed_  = false;
    uint64_t downloaded_ = 0;
    uint64_t uploaded_   = 0;
};