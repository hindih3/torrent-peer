#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "core/types.hpp"

// What both tracker protocols share: what goes into an announce and what
// comes back. No sockets or session state, so the wire code can use it freely

enum TrackerEvent : uint8_t {
    EventNone = 0, EventCompleted = 1, EventStarted = 2, EventStopped = 3
};

struct AnnounceParams {
    uint64_t downloaded;
    uint64_t uploaded;
    uint64_t left;
};

struct AnnounceReply {
    enum Kind { Ignore, Ok, Error } kind = Ignore;
    uint32_t interval = 0, leechers = 0, seeders = 0;
    std::vector<Peer> peers;
    std::string error;
};

// BEP 23 compact peers: 4-byte IPv4 + 2-byte port per peer, both big-endian
void append_compact_peers(const uint8_t* p, size_t n, std::vector<Peer>& out);
