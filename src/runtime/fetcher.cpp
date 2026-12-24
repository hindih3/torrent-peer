#include "fetcher.hpp"

namespace {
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

MetadataFetcher::MetadataFetcher(const MagnetLink& link, std::string peer_id, uint16_t listen_port)
: partial_(make_partial(link)),   // info_hash + one tier per tr= URL
  peer_id_(std::move(peer_id)),
  trackers_(partial_, peer_id_, listen_port),
  outbound_({partial_, peer_id_, banned_}) {
    outbound_.add(link.peers);
}