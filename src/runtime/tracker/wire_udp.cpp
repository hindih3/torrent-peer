#include "wire_udp.hpp"

#include <cstring>
#include <stdexcept>
#include <endian.h>
#include <arpa/inet.h>

#include "tracker_manager.hpp"
#include "core/log.hpp"

namespace {
    constexpr uint64_t kBitTorrentProtocol = 0x41727101980;

    uint32_t read_be32(const uint8_t* p) {
        uint32_t v;
        std::memcpy(&v, p, 4);
        return ntohl(v);
    }

    uint64_t read_be64(const uint8_t* p) {
        uint64_t v;
        std::memcpy(&v, p, 8);
        return be64toh(v);
    }
}

namespace udp {

    std::vector<uint8_t> build_connect(const uint32_t transaction_id) {
        log(LogLevel::Trace, "building connect request (txn={:#010x})", transaction_id);

        std::vector<uint8_t> packet(16);

        uint64_t protocol_id = htobe64(kBitTorrentProtocol);
        uint32_t action      = htonl(0);
        uint32_t txn_id      = htonl(transaction_id);

        memcpy(packet.data(),      &protocol_id, 8);
        memcpy(packet.data() + 8,  &action,      4);
        memcpy(packet.data() + 12, &txn_id,      4);

        return packet;
    }

    std::optional<uint64_t> parse_connect(const uint8_t* buf, size_t n, uint32_t expect_txn) {
        if (n < 16) return std::nullopt;
        if (read_be32(buf) != 0) return std::nullopt;               // not a connect reply
        if (read_be32(buf + 4) != expect_txn) return std::nullopt;  // txn_id mismatch
        return read_be64(buf + 8);
    }

    std::vector<uint8_t> build_announce(
        const TrackerSession& t, TrackerEvent e, const std::string& peer_id,
        const std::array<uint8_t,20>& info_hash, const uint16_t port, const AnnounceParams& p) {

        if (peer_id.size() != 20)
            throw std::runtime_error("peer_id must be exactly 20 bytes");

        log(LogLevel::Trace,
            "building announce request for {}:{} (txn={:#010x}, event={}, port={}, "
            "downloaded={}, left={}, uploaded={})",
            t.address.host, t.address.port, t.transaction_id,
            static_cast<uint32_t>(e), port, p.downloaded, p.left, p.uploaded);

        std::vector<uint8_t> packet(98);
        uint64_t conn_id_be = htobe64(t.connection_id);
        uint32_t action_be  = htonl(1);
        uint32_t txn_be     = htonl(t.transaction_id);
        uint64_t down_be    = htobe64(p.downloaded);
        uint64_t left_be    = htobe64(p.left);
        uint64_t up_be      = htobe64(p.uploaded);
        uint32_t event_be   = htonl(e);
        uint32_t ip         = 0;           // default IP
        uint32_t key        = htonl(t.key);
        int32_t  num_want   = htonl(-1);   // request default num of peers
        uint16_t port_be    = htons(port);

        memcpy(packet.data(),      &conn_id_be, 8);
        memcpy(packet.data() + 8,  &action_be,  4);
        memcpy(packet.data() + 12, &txn_be,     4);
        memcpy(packet.data() + 16, info_hash.data(), 20);
        memcpy(packet.data() + 36, peer_id.data(),   20);
        memcpy(packet.data() + 56, &down_be,    8);
        memcpy(packet.data() + 64, &left_be,    8);
        memcpy(packet.data() + 72, &up_be,      8);
        memcpy(packet.data() + 80, &event_be,   4);
        memcpy(packet.data() + 84, &ip,         4);
        memcpy(packet.data() + 88, &key,        4);
        memcpy(packet.data() + 92, &num_want,   4);
        memcpy(packet.data() + 96, &port_be,    2);
        return packet;
    }

    // pure function that only extracts meaning. Doesn't alter sockets or state
    AnnounceReply parse_announce(const uint8_t* buf, size_t n, uint32_t expect_txn) {
        AnnounceReply r;
        if (n < 8) return r;

        const uint32_t action = read_be32(buf);
        const uint32_t txn    = read_be32(buf + 4);
        if (txn != expect_txn) return r;                 // txn_id mismatch

        if (action == 3) {                               // tracker-reported error
            r.kind = AnnounceReply::Error;
            r.error.assign(reinterpret_cast<const char*>(buf + 8), n - 8);
            return r;
        }
        if (action != 1 || n < 20) return r;             // not an announce reply

        r.kind     = AnnounceReply::Ok;
        r.interval = read_be32(buf + 8);
        r.leechers = read_be32(buf + 12);
        r.seeders  = read_be32(buf + 16);

        append_compact_peers(buf + 20, n - 20, r.peers);
        return r;
    }
}
