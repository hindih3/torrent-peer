#include "session.hpp"

#include <cstring>
#include <ranges>
#include <span>
#include <utility>

#include "core/log.hpp"
#include "core/peer_id.hpp"

namespace {
    constexpr size_t kPipelineDepth = 32; // requests in flight per peer
    // metadata chunks in flight from the source: libtorrent rejects requests
    // past its own limit, and a reject costs us the source
    constexpr uint32_t kMetadataWindow = 8;
    constexpr auto kMetadataTimeout = std::chrono::seconds(15); // no chunk from the source for this long
    constexpr auto kRequestTimeout = std::chrono::seconds(15); // before a block goes back in the pool

    // announced as 'left' while fetching: the real size is in the info dict we
    // don't have yet, and 0 would announce us as a seeder, which may leave
    // seeders out of the peer lists we get back
    constexpr uint64_t kFetchLeft = 67;

    constexpr auto   kRechokeInterval    = std::chrono::seconds(10);
    constexpr auto   kOptimisticInterval = std::chrono::seconds(30);

    int64_t ms_since(std::chrono::steady_clock::time_point t) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - t).count();
    }

    TorrentFile make_partial(const MagnetLink& link) {
        TorrentFile partial;

        partial.info_hash = link.info_hash;
        if (link.display_name) {
            partial.name = *link.display_name;
        }
        for (const auto& url : link.trackers)
            partial.announce_list.push_back({url});
        return partial;
    }
}

Session::Session(TorrentFile torrent, std::vector<Peer> initial_peers,
                 std::filesystem::path download_dir, size_t max_peers,
                 uint16_t listen_port, PickStrategy strategy, bool use_trackers)
    : torrent_(std::move(torrent)),
      peer_id_(generate_peer_id()),
      peers_(torrent_, peer_id_, listen_port, max_peers),
      trackers_(torrent_, peer_id_, listen_port),
      download_dir_(std::move(download_dir)),
      strategy_(strategy),
      use_trackers_(use_trackers)
{
    start_download();
    peers_.add_peers(std::move(initial_peers));
}

Session::Session(const MagnetLink& magnet, std::vector<Peer> initial_peers,
        std::filesystem::path download_dir, size_t max_peers,
        uint16_t listen_port, PickStrategy strategy, bool use_trackers)
    : torrent_(make_partial(magnet)),
      peer_id_(generate_peer_id()),
      fetch_(std::in_place),
      peers_(torrent_, peer_id_, listen_port, max_peers, /*fetching=*/true),
      trackers_(torrent_, peer_id_, listen_port),
      download_dir_(std::move(download_dir)),
      strategy_(strategy),
      use_trackers_(use_trackers)
{
    peers_.add_peers(std::move(initial_peers));
    peers_.add_peers(magnet.peers);
}

void Session::greet(uint32_t id) {
    if (fetching()) {
        log(LogLevel::Debug, "greet peer {} (fetching phase)", id);
        peers_.send_extended_handshake(id);
        return;
    }

    auto bf = download_->pieces.have_bitfield();
    log(LogLevel::Debug, "greet peer {} ({}/{} pieces)",
        id, download_->pieces.completed(), download_->pieces.total());

    peers_.send_bitfield(id, bf);
    if (!download_->pieces.is_complete())
        peers_.send_interested(id);
}

void Session::poll_once() {
    // peers first, trackers after.
    auto pfds = peers_.build_fds();
    const size_t tracker_base = pfds.size();
    if (use_trackers_) {
        auto tfds = trackers_.build_fds();
        pfds.insert(pfds.end(), tfds.begin(), tfds.end());
    }

    // Sleep until a socket has something, or the next tracker timer is due.
    auto wait = std::chrono::milliseconds(1000);
    if (use_trackers_) wait = std::min(wait, trackers_.until_next_action());
    if (poll(pfds.data(), pfds.size(), static_cast<int>(wait.count())) < 0) {
        if (errno == EINTR) return;
        throw_errno("poll");
    }

    std::span<pollfd> all(pfds);
    for (const auto& ev : peers_.handle_events(all.first(tracker_base)))
        dispatch(ev);
    if (use_trackers_) {
        const AnnounceParams stats = {
            .downloaded = downloaded_,
            .uploaded = uploaded_,
            .left = fetching() ? kFetchLeft : download_->pieces.bytes_left()
        };
        auto fresh = trackers_.tick(all.subspan(tracker_base), stats);
        if (!fresh.empty()) peers_.add_peers(std::move(fresh));
    }
}

// Picks the peer to fetch the info dict from and sends it the first window of
// requests. Only peers that advertised ut_metadata and a size qualify; one that
// already sent a bitfield or a have knows the piece count, so it provably has
// the dict and is taken over the rest.
void Session::pick_source() {
    auto& f = *fetch_;

    const PeerConnection* pick = nullptr;
    for (const auto& c : peers_.connections() | std::views::values) {
        if (c.ut_metadata_id == 0 || c.metadata_size == 0 || f.tried.contains(c.id))
            continue;
        if (!c.early_bitfield.empty() || !c.early_haves.empty()) {
            pick = &c;
            break;
        }
        if (!pick) pick = &c;   // keep looking for a peer that provably has it
    }
    if (!pick) return;   // none yet: the fetch loop asks again after the next poll

    f.tried.insert(pick->id);
    f.chunks.emplace(pick->metadata_size);
    f.source = pick->id;
    f.next   = 0;
    f.last_progress = std::chrono::steady_clock::now();
    log(LogLevel::Info, "fetching metadata ({} bytes, {} chunks) from peer {}",
        pick->metadata_size, f.chunks->chunk_count(), pick->id);

    const uint32_t first = std::min(kMetadataWindow, f.chunks->chunk_count());
    while (f.next < first)
        peers_.send_metadata_request(f.source, f.next++);
}

void Session::run(const std::atomic<bool>& shutdown) {
    const auto started = std::chrono::steady_clock::now();
    auto last_report     = started;
    auto last_rechoke    = started;
    auto last_optimistic = started;

    uint64_t last_down = downloaded_;   // totals at the last status line
    uint64_t last_up   = uploaded_;

    if (fetching())
        log(LogLevel::Info, "fetching metadata from the swarm");

    while (!shutdown.load()) {
        poll_once();

        // fetch phase: poll_once() keeps peers and trackers going; here we only keep one source working
        if (fetching()) {
            auto& f = *fetch_;
            if (f.chunks && std::chrono::steady_clock::now() - f.last_progress > kMetadataTimeout)
                release_source("timed out");
            if (!f.chunks)
                pick_source();
            continue;
        }

        const auto cutoff = std::chrono::steady_clock::now() - kRequestTimeout;
        for (auto& [id, c] : peers_.connections()) {
            const auto stale = take_stale(c.pending, cutoff);
            if (stale.empty()) continue;
            log(LogLevel::Debug, "peer {}: {} request(s) timed out", id, stale.size());
            c.snubbed = true;
            download_->pieces.release(stale, id);
        }

        if (download_->pieces.is_complete() && !completed_) {
            completed_ = true;
            download_->disk.sync();
            for (const auto& ev : peers_.on_download_complete()) dispatch(ev);
            trackers_.on_download_complete();
            log(LogLevel::Info, "download complete in {:.1f} s | seeding",
                static_cast<double>(ms_since(started)) / 1000.0);
        }

        // Optimistic first: when both fire together, rechoke()
        // then chokes the previous pick right away instead of
        // leaving it unchoked for another round
        const auto now = std::chrono::steady_clock::now();
        if (now - last_optimistic >= kOptimisticInterval) {
            peers_.optimistic_unchoke();
            last_optimistic = now;
        }
        if (now - last_rechoke >= kRechokeInterval) {
            peers_.rechoke(completed_);
            last_rechoke = now;
        }

        // Keep every unchoked peer's pipe full instead of one block per round
        // trip: at 50ms RTT a depth of 1 caps a peer at ~320 KiB/s no matter
        // how much bandwidth is available.
        const auto& availability = peers_.get_piece_frequency();
        for (auto& [id, c] : peers_.connections()) {
            if (c.peer_choking || c.snubbed) continue;
            while (c.pending.size() < kPipelineDepth) {
                auto req = download_->pieces.pick_block(c.has_pieces, availability, id);
                if (!req) break;
                peers_.send_request(id, *req);
            }
        }

        // Snubbed peers go second and get one request at a time, so they only
        // get blocks no healthy peer took, and a piece message can clear the snub.
        for (auto& [id, c] : peers_.connections()) {
            if (c.peer_choking || !c.snubbed || !c.pending.empty()) continue;
            if (auto req = download_->pieces.pick_block(c.has_pieces, availability, id))
                peers_.send_request(id, *req);
        }

        if (const int64_t elapsed = ms_since(last_report); elapsed >= 1000) {
            const double secs = static_cast<double>(elapsed) / 1000.0;
            const double down = static_cast<double>(downloaded_ - last_down) / secs / (1024.0 * 1024.0);
            const double up   = static_cast<double>(uploaded_   - last_up)   / secs / (1024.0 * 1024.0);

            log(LogLevel::Info, "{}/{} pieces, {} peers, {:.2f} down / {:.2f} up MiB/s",
                download_->pieces.completed(), download_->pieces.total(),
                peers_.peer_count(), down, up);

            last_down = downloaded_;
            last_up   = uploaded_;
            last_report = std::chrono::steady_clock::now();
        }
    }

    // a shutdown during the fetch phase leaves no download: nothing to flush or resume
    if (download_) {
        download_->disk.sync();
        try {
            download_->disk.save_resume(download_->pieces.have_bitfield());
        } catch (const std::exception& e) {
            log(LogLevel::Warn, "could not save fast resume data: {}", e.what());
        }
    }
    shutdown_session();

    const double secs = static_cast<double>(ms_since(started)) / 1000.0;
    if (download_)
        log(LogLevel::Info, "stopped after {:.1f} s ({}/{} pieces)",
            secs, download_->pieces.completed(), download_->pieces.total());
    else
        log(LogLevel::Info, "stopped after {:.1f} s, before the metadata arrived", secs);
}

void Session::start_download() {
    fetch_.reset();     // frees the assembled dict; a no-op for a .torrent session
    download_.emplace(torrent_, download_dir_, strategy_);

    auto& disk   = download_->disk;
    auto& pieces = download_->pieces;

    if (const auto resumed = disk.load_resume()) {
        pieces.adopt(*resumed);
        log(LogLevel::Info, "fast resume: {}/{} pieces restored, skipping recheck",
            pieces.completed(), pieces.total());
    } else {
        for (uint32_t i = 0; i < pieces.total(); ++i)
            pieces.recheck(i, disk.read_block(i, 0, piece_size(torrent_, i)));
        log(LogLevel::Debug, "recheck: {}/{}", pieces.completed(), pieces.total());
    }

    // carried-over peers get their fetch-phase bitfields and haves applied;
    // a no-op for a .torrent session. download_ is set, so Dropped is safe
    for (const auto& ev : peers_.attach_metadata())
        dispatch(ev);

    completed_ = pieces.is_complete();
    if (completed_) {
        log(LogLevel::Info, "all pieces already on disk | seeding");
        peers_.set_seeding();
    }

    // the second greeting for carried-over peers: they were greeted before the
    // piece count was known, and a bitfield is only allowed as the first message,
    // so what we have goes out as haves. This runs inside a single dispatch, so
    // every connection is a carried-over one and broadcasting reaches exactly
    // them. A .torrent session has no connections yet, so both loops do nothing
    for (uint32_t i = 0; i < pieces.total(); ++i)
        if (pieces.have_piece(i)) peers_.broadcast_have(i);
    if (!completed_)
        for (const uint32_t id : peers_.connections() | std::views::keys)
            peers_.send_interested(id);
}

void Session::dispatch(const PeerEvent& ev) {
    // the same in both phases: greet() picks the right greeting itself
    if (ev.type == PeerEvent::Joined) {
        if (auto it = peers_.connections().find(ev.peer_id); it != peers_.connections().end())
            bans_.on_join(ev.peer_id, it->second.peer.host);
        greet(ev.peer_id);
        return;
    }
    if (fetching()) {
        on_fetch_event(ev);
        return;
    }

    switch (ev.type) {
        case PeerEvent::Piece:   on_piece(ev);   break;
        case PeerEvent::Request: on_request(ev); break;

        case PeerEvent::Choke:
        case PeerEvent::Dropped: download_->pieces.release(ev.released, ev.peer_id); break;

        case PeerEvent::Joined:     // handled above
        case PeerEvent::Unchoke:

        // a late chunk or reject from the same batch of events that finished
        // the fetch: the info dict is already in use, so there's nothing to do
        case PeerEvent::MetadataPiece:
        case PeerEvent::MetadataReject: break;
    }
}

// Before the info dict is known there are no pieces to request, serve or
// release, so only the source's metadata traffic matters.
void Session::on_fetch_event(const PeerEvent& ev) {
    const auto& f = *fetch_;
    if (!f.chunks || ev.peer_id != f.source) return;

    switch (ev.type) {
        case PeerEvent::MetadataPiece:  on_metadata_piece(ev);                break;
        case PeerEvent::MetadataReject: release_source("rejected a request"); break;
        case PeerEvent::Dropped:        release_source("disconnected");       break;
        default: break;
    }
}

void Session::on_metadata_piece(const PeerEvent& ev) {
    auto& f = *fetch_;

    // a chunk we didn't ask for, or the wrong length: likelier a buggy client
    // than an attack, and it's in 'tried', so it won't be asked again
    if (!f.chunks->add(ev.block.piece_index, ev.block.data)) {
        release_source("sent a bad metadata chunk");
        return;
    }
    f.last_progress = std::chrono::steady_clock::now();
    if (f.next < f.chunks->chunk_count())
        peers_.send_metadata_request(f.source, f.next++);   // keep the window full
    if (!f.chunks->complete()) return;

    auto parsed = parse_info(f.chunks->bytes(), torrent_.info_hash);
    if (!parsed) {
        // only the source sent this dict, so it's the one that lied. Release
        // first, so the Dropped event from the ban finds no source to release
        const uint32_t id = f.source;
        release_source("sent metadata that doesn't match the info hash");
        if (auto it = peers_.connections().find(id); it != peers_.connections().end()) {
            const std::string host = it->second.peer.host;  // a copy: ban() erases its connection
            log(LogLevel::Warn, "banning {}: sent a bad info dict", host);
            for (const auto& drop : peers_.ban(host))
                dispatch(drop);
        }
        return;
    }

    // the info dict carries no trackers: keep the ones from the magnet link
    parsed->announce_list = std::move(torrent_.announce_list);
    torrent_ = std::move(*parsed);
    log(LogLevel::Info, "metadata received: '{}', {} pieces",
        torrent_.name, torrent_.pieces.size());

    start_download();   // resets fetch_, so f dangles: nothing may follow this
}

void Session::release_source(std::string_view why) {
    auto& f = *fetch_;
    log(LogLevel::Info, "metadata source peer {} {}; trying another", f.source, why);
    f.chunks.reset();   // the peer stays in 'tried'; pick_source() moves on
}

void Session::on_piece(const PeerEvent& ev) {
    downloaded_ += ev.block.data.size();

    auto [status, piece, holders] = download_->pieces.on_block(ev.block);

    // endgame: tell every other peer that held this block to stop. The sender
    // is almost always in 'holders', so > 1 means someone else is too. Rare
    // miss: after a hash failure, a stale duplicate can arrive from a peer no
    // longer listed, leaving one re-request uncanceled (one wasted block).
    // It's a hassle to implement for a harmless and rare edge-case
    if (holders.size() > 1) {
        const BlockRequest req{
            .piece_index = ev.block.piece_index,
            .offset      = ev.block.offset,
            .length      = static_cast<uint32_t>(ev.block.data.size()),
        };
        log(LogLevel::Debug, "piece {} off {}: peer {} won, canceling {} duplicate(s)",
            req.piece_index, req.offset, ev.peer_id, holders.size() - 1);
        for (const uint32_t id : holders)
            if (id != ev.peer_id) peers_.send_cancel(id, req);
    }

    // before the verdict: the block that completes a piece is one of its senders
    if (status != BlockStatus::Rejected)
        bans_.on_block(ev.peer_id, ev.block);

    switch (status) {
        case BlockStatus::Rejected:
        case BlockStatus::Incomplete:
            break;
        case BlockStatus::PieceVerified:
            download_->disk.write_piece(piece);
            peers_.broadcast_have(piece.index);
            log(LogLevel::Debug, "piece {} complete & verified ({}/{})",
                piece.index, download_->pieces.completed(), download_->pieces.total());
            for (const auto& host : bans_.on_piece_verified(piece))
                ban(host, "sent a mismatching block of piece", piece.index);
            break;
        case BlockStatus::PieceFailed:
            log(LogLevel::Warn, "piece {} failed ({}/{})",
                piece.index, download_->pieces.completed(), download_->pieces.total());
            for (const auto& host : bans_.on_piece_failed(piece))
                ban(host, "was the sole sender of failed piece", piece.index);
            break;
    }
}

void Session::ban(const std::string& host, std::string_view why, uint32_t index) {
    if (peers_.is_banned(host)) return;
    log(LogLevel::Warn, "banning {}: {} {}", host, why, index);
    for (const auto& ev : peers_.ban(host))
        dispatch(ev);
}

void Session::on_request(const PeerEvent& ev) {
    if (!download_->pieces.have_piece(ev.req.piece_index)) {
        log(LogLevel::Debug, "peer {} requested unavailable piece {}; ignoring",
            ev.peer_id, ev.req.piece_index);
        return;
    }
    if (!peers_.can_queue(ev.peer_id)) {
        log(LogLevel::Debug, "peer {} write queue full or peer gone; ignoring request piece {} off {}",
            ev.peer_id, ev.req.piece_index, ev.req.offset);
        return;
    }
    try {
        auto data = download_->disk.read_block(ev.req.piece_index, ev.req.offset, ev.req.length);
        peers_.send_piece(ev.peer_id, ev.req.piece_index, ev.req.offset, data);
        uploaded_ += data.size();
    } catch (const std::exception& e) {
        log(LogLevel::Debug, "peer {} bad request piece {} off {} len {}: {}",
            ev.peer_id, ev.req.piece_index, ev.req.offset, ev.req.length, e.what());
    }
}

void Session::shutdown_session() {
    using namespace std::chrono;
    if (!use_trackers_) return;

    log(LogLevel::Info, "starting tracker shutdown");
    trackers_.begin_shutdown();
    const AnnounceParams final_stats{
        .downloaded = downloaded_,
        .uploaded   = uploaded_,
        .left       = fetching() ? kFetchLeft : download_->pieces.bytes_left(),
    };
    const auto deadline = steady_clock::now() + seconds(5);

    while (!trackers_.shutdown_done() && steady_clock::now() < deadline) {
        auto fds = trackers_.build_fds();

        // wait until a reply arrives, a tracker timer is due, or the deadline
        const auto remaining = ceil<milliseconds>(deadline - steady_clock::now());
        const auto wait = std::min(remaining, trackers_.until_next_action());
        if (poll(fds.data(), fds.size(), static_cast<int>(wait.count())) < 0) {
            if (errno == EINTR) continue;
            log(LogLevel::Warn, "poll failed during tracker shutdown: {}", std::strerror(errno));
            break; // no use throwing; it's inconsequential if the poll fails in this stage
        }
        (void)trackers_.tick(fds, final_stats); // returned peers are irrelevant here
    }

    if (trackers_.shutdown_done()) {
        log(LogLevel::Info, "tracker shutdown completed");
    } else {
        log(LogLevel::Info,
            "tracker shutdown deadline reached; "
            "some trackers may not have received the final announce");
        trackers_.log_unfinished();
    }
}