#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "announce.hpp"

struct TrackerSession;

// BEP 15 packets. Pure functions: bytes in, bytes or values out
namespace udp {
    std::vector<uint8_t> build_connect(uint32_t transaction_id);

    // connect response -> connection id; nullopt if short, not a connect reply or wrong txn
    std::optional<uint64_t> parse_connect(const uint8_t* buf, size_t n, uint32_t expect_txn);

    std::vector<uint8_t> build_announce(
        const TrackerSession& t, TrackerEvent e, const std::string& peer_id,
        const std::array<uint8_t, 20>& info_hash, uint16_t port, const AnnounceParams& p);

    // announce response -> AnnounceReply; Ignore when it isn't a reply to expect_txn
    AnnounceReply parse_announce(const uint8_t* buf, size_t n, uint32_t expect_txn);
}
