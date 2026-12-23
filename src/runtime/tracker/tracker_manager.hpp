#pragma once
#include <chrono>
#include <string>
#include <vector>
#include <netinet/in.h>
#include <future>
#include <poll.h>
#include <span>
#include <memory>
#include <openssl/types.h>

#include "announce.hpp"
#include "metainfo/torrent.hpp"
#include "core/types.hpp"
#include "core/unique_fd.hpp"

struct SslCtxFree { void operator()(SSL_CTX* c) const; };
struct SslFree { void operator()(SSL* s) const; };

enum Reported : uint8_t { ReportedNothing, ReportedStarted, ReportedCompleted };

enum class TrackerScheme : uint8_t { Udp, Http, Https, Wss };

struct TrackerAddress {
    TrackerScheme scheme;

    std::string path;
    std::string host;
    std::string port;
};

enum class TrackerState {
    Disconnected,   // no connection; next_action is when to (re)connect
    Resolving,      // DNS lookup running on a worker thread
    Connecting,     // UDP: connect sent, awaiting connection_id; HTTP: TCP handshake in progress
    Connected,      // have connection_id, ready to announce
    Announcing,     // announce sent, awaiting response
    Idle,           // announced; next announce due at next_action
    Stopped,        // activated on shutdown
};

struct TrackerSession {
    TrackerAddress address;
    TrackerState state = TrackerState::Disconnected;

    UniqueFd sock;
    std::unique_ptr<SSL, SslFree> ssl;  // HTTPS only
    short want = POLLOUT;               // HTTP(S) while Connecting: the event the TCP connect or TLS handshake waits on
    std::future<sockaddr_in> lookup;    // valid only while state == Resolving
    uint64_t connection_id = 0;
    uint32_t transaction_id = 0;
    uint32_t key = 0;

    std::string response;   // HTTP only: bytes received so far, complete at EOF

    // connected_at has a dual-purpose. send_connect_request sets it to the send time
    // so recv_connect can log the round-trip time, then recv_connect overwrites it
    // with the time the connection ID arrived, for the 60-second expiry. They
    // never conflict because the former expires the moment the latter begins.
    // HTTP sets it when the TCP connect starts, for the handshake RTT log
    std::chrono::steady_clock::time_point connected_at;
    // Idle: next announce; Connecting/Announcing: reply deadline; Disconnected: retry time
    std::chrono::steady_clock::time_point next_action;
    int retries = 0;

    TrackerEvent in_flight = EventNone;
    Reported     reported  = ReportedNothing;

    uint32_t interval = 0;
    uint32_t seeders  = 0;
    uint32_t leechers = 0;
};

class TrackerManager {
public:
    TrackerManager(const TorrentFile& torrent,
                   std::string  peer_id, uint16_t listen_port);

    [[nodiscard]] std::vector<pollfd> build_fds() const;

    [[nodiscard]] std::vector<Peer> tick(std::span<const pollfd> pfds, const AnnounceParams& stats);
    [[nodiscard]] std::chrono::milliseconds until_next_action() const;

    void on_download_complete();

    void begin_shutdown();
    [[nodiscard]] bool shutdown_done() const;

    void log_unfinished() const;

private:
    static uint32_t next_random();

    static void open_udp_socket(TrackerSession& t, const sockaddr_in& addr);

    void open_tcp_socket(TrackerSession& t, const sockaddr_in& addr);

    static void fail_backoff(TrackerSession& t);

    static void begin_connect(TrackerSession& t);

    static void send_connect_request(TrackerSession& t);

    [[nodiscard]] bool finish_http_connect(TrackerSession& t, const AnnounceParams& stats);
    [[nodiscard]] bool recv_http_response(TrackerSession& t, std::vector<Peer>& out);

    [[nodiscard]] static bool recv_connect(TrackerSession& t);

    [[nodiscard]] TrackerEvent pending_event(const TrackerSession& t) const;

    void send_announce(TrackerSession& t, const AnnounceParams& stats);
    [[nodiscard]] bool recv_announce(TrackerSession& t, std::vector<Peer>& out);
    [[nodiscard]] static bool handle_announce_reply(TrackerSession& t, AnnounceReply&& r, std::vector<Peer>& out);

    void advance(TrackerSession& t, const AnnounceParams& stats,std::chrono::steady_clock::time_point now);

    static void fail_send(TrackerSession& t, const char* what);
    static void on_timeout(TrackerSession& t, std::chrono::steady_clock::time_point now);
    void drain(TrackerSession& t);

    std::unique_ptr<SSL_CTX, SslCtxFree> ssl_ctx_;
    std::vector<TrackerSession> trackers_;
    const TorrentFile& torrent_;
    std::string peer_id_;
    uint16_t listen_port_;
    std::vector<uint8_t> buf_ = std::vector<uint8_t>(65536);
    bool download_complete_ = false;
    uint32_t key_;
    bool stopping_ = false;
};