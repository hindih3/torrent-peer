#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string>

#include "announce.hpp"

struct TrackerSession;

// BEP 3 announces over HTTP. Pure functions: bytes in, text or values out
namespace http {
    // unreserved bytes (A-Z a-z 0-9 - . _ ~) pass through, the rest become %XX
    std::string percent_encode(std::span<const uint8_t> bytes);

    // HTTP/1.0 GET with every field in the query string
    std::string build_announce(
        const TrackerSession& t, TrackerEvent e, const std::string& peer_id,
        const std::array<uint8_t, 20>& info_hash, uint16_t port, const AnnounceParams& p);

    // whole HTTP/1.x response -> AnnounceReply; never Ignore, anything unusable is an Error
    AnnounceReply parse_announce(const std::string& response);
}
