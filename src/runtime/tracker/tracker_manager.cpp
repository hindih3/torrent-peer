#include "tracker_manager.hpp"

#include <fcntl.h>
#include <netdb.h>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <utility>
#include <vector>
#include <thread>
#include <algorithm>
#include <unistd.h>
#include <arpa/inet.h>

#include "core/log.hpp"
#include "metainfo/parser.hpp"

namespace {
    constexpr auto kResolvingDeadline = std::chrono::milliseconds(50);
    constexpr auto kMaxHttpResponse   = 64 * 1024;

    std::chrono::seconds response_timeout(const TrackerSession& t) {
        return std::chrono::seconds(15 << t.retries);   // BEP 15: 15 * 2^n
    }

    uint32_t read_be32(const uint8_t* p) {
        uint32_t v;
        std::memcpy(&v, p, 4);
        return ntohl(v);
    }


    std::string percent_encode(std::span<const uint8_t> bytes) {
        const char hex[] = "0123456789ABCDEF";

        std::string encoded;
        encoded.reserve(bytes.size() * 3);

        for (uint8_t byte : bytes) {
            if ((byte >= 'A' && byte <= 'Z') ||
                (byte >= 'a' && byte <= 'z') ||
                (byte >= '0' && byte <= '9') ||
                byte == '-' || byte == '.' ||
                byte == '_' || byte == '~') {
                encoded += static_cast<char>(byte);
                } else {
                    encoded += '%';
                    encoded += hex[byte >> 4];
                    encoded += hex[byte & 0x0F];
                }
        }

        return encoded;
    }

    // BEP 23 compact peers: 4-byte IPv4 + 2-byte port per peer, both big-endian
    void append_compact_peers(const uint8_t* p, size_t n, std::vector<Peer>& out) {
        for (size_t off = 0; off + 6 <= n; off += 6) {
            uint16_t port;
            std::memcpy(&port, p + off + 4, 2);
            port = ntohs(port);
            if (port == 0) continue;                     // garbage entry

            char ip[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, p + off, ip, sizeof ip);
            out.push_back({ip, std::to_string(port)});
        }
    }

    // pure function that only extracts meaning. Doesn't alter sockets or state
    AnnounceReply parse_announce_reply(const uint8_t* buf, size_t n, uint32_t expect_txn) {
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

    // HTTP/1.x response (status line, headers, bencoded body) -> AnnounceReply
    AnnounceReply parse_http_announce(const std::string& response) {
        AnnounceReply r;
        r.kind = AnnounceReply::Error;

        // status line: "HTTP/1.x 200 OK"
        const std::string status_line = response.substr(0, response.find("\r\n"));
        const size_t sp = status_line.find(' ');
        if (!status_line.starts_with("HTTP/1.") || sp == std::string::npos) {
            r.error = "not an HTTP response";
            return r;
        }
        const std::string status = status_line.substr(sp + 1, 3);
        if (status != "200") {
            r.error = "HTTP " + status;
            return r;
        }

        const size_t header_end = response.find("\r\n\r\n");
        if (header_end == std::string::npos) {
            r.error = "truncated HTTP response";
            return r;
        }
        const std::string body = response.substr(header_end + 4);   // named: the parser keeps a reference

        try {
            BencodeParser parser(body);
            const BencodeValue root = parser.parse();
            if (!root.is_dict()) {
                r.error = "response is not a dictionary";
                return r;
            }
            const auto& dict = root.get_dict();

            auto field = [&dict](const char* key) -> const BencodeValue* {
                const auto it = dict.find(key);
                return it == dict.end() ? nullptr : &it->second;
            };
            // missing, wrong type or out of range -> 0 (interval 0 means default later)
            auto to_u32 = [](const BencodeValue* v) -> uint32_t {
                if (!v || !v->is_int()) return 0;
                return static_cast<uint32_t>(std::clamp<int64_t>(v->get_int(), 0, UINT32_MAX));
            };

            if (const BencodeValue* f = field("failure reason")) {
                r.error = f->is_string() ? f->get_string() : "unspecified failure";
                return r;
            }

            r.kind     = AnnounceReply::Ok;
            r.interval = to_u32(field("interval"));
            r.seeders  = to_u32(field("complete"));
            r.leechers = to_u32(field("incomplete"));

            // a list of dicts here means the tracker ignored compact=1: treat as no peers
            if (const BencodeValue* p = field("peers"); p && p->is_string()) {
                const std::string& s = p->get_string();
                append_compact_peers(reinterpret_cast<const uint8_t*>(s.data()), s.size(), r.peers);
            }
        } catch (const std::exception& e) {
            r = {};
            r.kind  = AnnounceReply::Error;
            r.error = std::string("bad bencode: ") + e.what();
        }
        return r;
    }

    TrackerAddress parse_tracker_url(const std::string& url) {

        const size_t sep = url.find("://");
        if (sep == std::string::npos) throw std::runtime_error("no scheme");
        const std::string scheme = url.substr(0, sep);
        std::string rest = url.substr(sep + 3);

        TrackerScheme kind;
        if      (scheme == "udp")   kind = TrackerScheme::Udp;
        else if (scheme == "http")  kind = TrackerScheme::Http;
        else if (scheme == "https") kind = TrackerScheme::Https;
        else if (scheme == "wss")   kind = TrackerScheme::Wss;
        else throw std::runtime_error("unknown tracker scheme: " + url);

        const size_t slash_pos = rest.find('/');
        const std::string path = slash_pos == std::string::npos ? "/" : rest.substr(slash_pos);
        const std::string authority = rest.substr(0, slash_pos);

        const size_t colon = authority.rfind(':');
        std::string host = authority;
        std::string port;
        if (colon != std::string::npos) {
            host = authority.substr(0, colon);
            port = authority.substr(colon + 1);
        } else if (kind == TrackerScheme::Http) {
            port = "80";
        } else {
            throw std::runtime_error("No port in tracker URL: " + url);
        }

        return {
            .scheme = kind,
            .path   = path,
            .host   = host,
            .port   = port
        };
    }

    sockaddr_in resolve(const std::string& host, const std::string& port) {
        addrinfo hints{}, *res = nullptr;
        hints.ai_family   = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;

        if (int rc = getaddrinfo(host.c_str(), port.c_str(), &hints, &res); rc != 0)
            throw std::runtime_error("DNS resolution failed for " + host +
                                     ": " + gai_strerror(rc));

        sockaddr_in addr{};
        std::memcpy(&addr, res->ai_addr, sizeof addr);
        freeaddrinfo(res);
        return addr;
    }
    
    std::vector<uint8_t> build_announce_request(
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

    // BEP 3 announce over HTTP: every field rides in the query string. HTTP/1.0
    // so the server closes the connection after replying, and EOF means done
    std::string build_http_announce(
    const TrackerSession& t, const TrackerEvent e, const std::string& peer_id,
    const std::array<uint8_t, 20>& info_hash, const uint16_t port, const AnnounceParams& p) {

        if (peer_id.size() != 20)
            throw std::runtime_error("peer_id must be exactly 20 bytes");

        const char* event = nullptr;                 // EventNone: parameter left out
        switch (e) {
            case EventStarted:   event = "started";   break;
            case EventCompleted: event = "completed"; break;
            case EventStopped:   event = "stopped";   break;
            case EventNone:                           break;
        }

        const std::span<const uint8_t> id_bytes(
            reinterpret_cast<const uint8_t*>(peer_id.data()), peer_id.size());

        // the path may already carry a query (private tracker passkey)
        std::string target = t.address.path;
        target += target.find('?') == std::string::npos ? '?' : '&';
        target += "info_hash="   + percent_encode(info_hash);
        target += "&peer_id="    + percent_encode(id_bytes);
        target += "&port="       + std::to_string(port);
        target += "&uploaded="   + std::to_string(p.uploaded);
        target += "&downloaded=" + std::to_string(p.downloaded);
        target += "&left="       + std::to_string(p.left);
        target += "&compact=1";
        target += "&key="        + std::to_string(t.key);
        if (event) target += std::string("&event=") + event;

        log(LogLevel::Trace,
            "building HTTP announce for {}:{} (event={}, port={}, "
            "downloaded={}, left={}, uploaded={})",
            t.address.host, t.address.port, event ? event : "none",
            port, p.downloaded, p.left, p.uploaded);

        std::string request = "GET " + target + " HTTP/1.0\r\n";
        request += "Host: " + t.address.host + ":" + t.address.port + "\r\n";
        request += "\r\n";
        return request;
    }


    UniqueFd create_udp_ipv4_socket() {
        UniqueFd sock(::socket(AF_INET, SOCK_DGRAM, 0));
        if (!sock)
            throw std::runtime_error(std::string("socket: ") + strerror(errno));
        return sock;
    }

    UniqueFd create_tcp_ipv4_socket() {
        UniqueFd sock(::socket(AF_INET, SOCK_STREAM, 0));
        if (!sock)
            throw std::runtime_error(std::string("socket: ") + strerror(errno));
        return sock;
    }

    
}

TrackerManager::TrackerManager(const TorrentFile& torrent,
                               std::string peer_id, uint16_t listen_port)
    : torrent_(torrent),
      peer_id_(std::move(peer_id)),
      listen_port_(listen_port),
      key_(std::random_device{}())
{
    log(LogLevel::Debug, "initialising tracker manager (listen port {}, {} announce tier(s))",
        listen_port_, torrent.announce_list.size());

    for (auto& tier : torrent.announce_list) {
        for (auto& url : tier) {
            try {
                TrackerSession tracker;
                tracker.address = parse_tracker_url(url);
                if (tracker.address.scheme == TrackerScheme::Https ||
                    tracker.address.scheme == TrackerScheme::Wss)
                    throw std::runtime_error("HTTPS/WebSocket trackers not supported");

                tracker.key = key_;
                log(LogLevel::Debug, "added tracker {}:{}",
                    tracker.address.host, tracker.address.port);
                trackers_.push_back(std::move(tracker));
            } catch (const std::exception& e) {
                log(LogLevel::Debug, "skipping tracker {}: {}", url, e.what());
            }
        }
    }

    if (trackers_.empty())
        log(LogLevel::Warn, "no usable trackers found in torrent");
    else
        log(LogLevel::Info, "loaded {} tracker(s)", trackers_.size());
}

std::vector<pollfd> TrackerManager::build_fds() const {
    std::vector<pollfd> pfds;
    pfds.reserve(trackers_.size());

    for (const auto& t : trackers_) {
        short events = POLLIN;
        if (t.address.scheme == TrackerScheme::Http && t.state == TrackerState::Connecting)
            events = POLLOUT;

        pfds.push_back({.fd = t.sock.get(), .events = events, .revents = 0});
    }
    return pfds;
}

std::vector<Peer> TrackerManager::tick(const std::span<const pollfd> pfds, const AnnounceParams& stats) {
    std::vector<Peer> fresh;
    if (pfds.size() != trackers_.size()) {
        log(LogLevel::Error, "tick: got {} pollfds for {} trackers", pfds.size(), trackers_.size());
        return fresh;
    }
    const auto now = std::chrono::steady_clock::now();

    // Pass 1: packet-driven transitions
    for (size_t i = 0; i < trackers_.size(); ++i) {
        if (!(pfds[i].revents & (POLLIN | POLLOUT | POLLERR | POLLHUP))) continue;
        auto& t = trackers_[i];

        bool ok = true;
        using enum TrackerState;
        if (t.address.scheme == TrackerScheme::Http) {
            switch (t.state) {
                case Connecting: ok = finish_http_connect(t, stats); break;  // SO_ERROR, send GET → Announcing
                case Announcing: ok = recv_http_response(t, fresh); break;   // append; on EOF parse → handle_announce_reply
                default: break;                                              // no socket in any other state
            }
        } else {
            switch (t.state) {                                               // untouched
                case Connecting: ok = recv_connect(t); break;
                case Announcing: ok = recv_announce(t, fresh); break;
                default: drain(t); break;
            }
        }
        if (!ok) fail_backoff(t);
    }

    // Pass 2: timer-driven transitions, always runs
    for (auto& t : trackers_) advance(t, stats, now);

    return fresh;
}

std::chrono::milliseconds TrackerManager::until_next_action() const {
    using namespace std::chrono;
    const auto now = steady_clock::now();
    auto soonest = steady_clock::time_point::max();

    for (const auto& t : trackers_) {
        if (t.state == TrackerState::Stopped) continue;
        // A Resolving tracker has no deadline: its next_action is the stale time
        // that started the lookup, already in the past. Counting it would make us
        // return 0 and spin poll() until the lookup finishes, so check back in 50ms.
        if (t.state == TrackerState::Resolving) {
            soonest = std::min(soonest, now + kResolvingDeadline);
            continue;
        }
        soonest = std::min(soonest, t.next_action);
    }

    if (soonest == steady_clock::time_point::max()) return hours(1);  // no active trackers
    if (soonest <= now) return milliseconds(0);
    return ceil<milliseconds>(soonest - now);
}

std::vector<uint8_t> TrackerManager::build_connect_request(const uint32_t transaction_id) {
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

uint32_t TrackerManager::next_random() {
    static std::random_device rd;
    std::uniform_int_distribution<uint32_t> dist;
    return dist(rd);
}

void TrackerManager::open_udp_socket(TrackerSession& t, const sockaddr_in& addr) {
    UniqueFd sock = create_udp_ipv4_socket();
    fcntl(sock.get(), F_SETFL, fcntl(sock.get(), F_GETFL, 0) | O_NONBLOCK);

    if (connect(sock.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) < 0) {
        const int err = errno;
        throw std::runtime_error("connect failed for " + t.address.host +
                                 ": " + std::strerror(err));
    }
    t.sock = std::move(sock);
    log(LogLevel::Trace, "opened UDP socket fd={} to {}:{}", t.sock.get(), t.address.host, t.address.port);
}

void TrackerManager::open_tcp_socket(TrackerSession& t, const sockaddr_in& addr) {
    UniqueFd sock = create_tcp_ipv4_socket();
    fcntl(sock.get(), F_SETFL, fcntl(sock.get(), F_GETFL, 0) | O_NONBLOCK);

    if (::connect(sock.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) < 0
        && errno != EINPROGRESS) {
        const int err = errno;
        throw std::runtime_error("connect failed for " + t.address.host +
                                 ": " + std::strerror(err));
    }
    t.sock = std::move(sock);
    log(LogLevel::Trace, "opened TCP socket fd={} to {}:{}", t.sock.get(), t.address.host, t.address.port);
}

void TrackerManager::fail_backoff(TrackerSession& t) {
    if (t.address.scheme == TrackerScheme::Http) t.sock.reset();
    t.state = TrackerState::Disconnected;
    t.retries = std::min(t.retries + 1, 8);
    auto delay = response_timeout(t); // 15·2^n
    t.next_action = std::chrono::steady_clock::now() + delay;

    log(LogLevel::Debug, "{}:{} backing off for {}s (failure #{})",
        t.address.host, t.address.port, delay.count(), t.retries);
    if (t.retries >= 8)
        log(LogLevel::Warn, "{}:{} keeps failing, retrying only every {}s. Might be dead",
            t.address.host, t.address.port, delay.count());
}

// only reset a socket on a failed send. if the machine's own address
// changes, an old socket can keep sending from an address that no
// longer exists, so it's closed and recreated on retry
void TrackerManager::fail_send(TrackerSession& t, const char* what) {
    const int err = errno;
    log(LogLevel::Debug, "send {} to {}:{} failed: {}",
        what, t.address.host, t.address.port, std::strerror(err));
    t.sock.reset();
    fail_backoff(t);
}

void TrackerManager::begin_connect(TrackerSession& t) {
    if (t.sock) {
        send_connect_request(t);
        return;
    }

    log(LogLevel::Trace, "resolving {}:{}", t.address.host, t.address.port);

    std::promise<sockaddr_in> promise;
    t.lookup = promise.get_future();

    std::thread worker([host = t.address.host, port = t.address.port,
                        p = std::move(promise)]() mutable {
        try {
            p.set_value(resolve(host, port));
        } catch (...) {
            p.set_exception(std::current_exception());
        }
    });
    worker.detach();

    t.state = TrackerState::Resolving;
}

// The TCP handshake finished (or failed): check it, then send the GET.
// Returns false only when the caller must fail_backoff.
bool TrackerManager::finish_http_connect(TrackerSession& t, const AnnounceParams& stats) {
    int err = 0;
    socklen_t len = sizeof(err);
    if (getsockopt(t.sock.get(), SOL_SOCKET, SO_ERROR, &err, &len) < 0) err = errno;
    if (err != 0) {
        log(LogLevel::Debug, "connect to {}:{} failed: {}",
            t.address.host, t.address.port, std::strerror(err));
        return false;
    }

    const auto now = std::chrono::steady_clock::now();
    const auto rtt = std::chrono::duration_cast<std::chrono::milliseconds>(now - t.connected_at);
    log(LogLevel::Debug, "connected to tracker {}:{} over TCP ({}ms)",
        t.address.host, t.address.port, rtt.count());

    const TrackerEvent event = pending_event(t);
    t.in_flight = event;
    const std::string request = build_http_announce(t, event, peer_id_, torrent_.info_hash,
                                                    listen_port_, stats);

    // a few hundred bytes into a fresh send buffer: all of it goes, or it's a failure
    const ssize_t n = ::send(t.sock.get(), request.data(), request.size(), MSG_NOSIGNAL);
    if (n < 0 || static_cast<size_t>(n) != request.size()) {
        log(LogLevel::Debug, "send announce to {}:{} failed: {}",
            t.address.host, t.address.port, n < 0 ? std::strerror(errno) : "short write");
        return false;
    }

    t.response.clear();
    t.state       = TrackerState::Announcing;
    t.next_action = now + response_timeout(t);
    log(LogLevel::Debug, "sent HTTP announce to {}:{} (event={}, left={})",
        t.address.host, t.address.port, static_cast<uint32_t>(event), stats.left);
    return true;
}

// Append whatever arrived; at EOF the response is complete, so parse and apply it.
// Returns false only when the caller must fail_backoff.
bool TrackerManager::recv_http_response(TrackerSession& t, std::vector<Peer>& out) {
    while (true) {
        const ssize_t n = ::recv(t.sock.get(), buf_.data(), buf_.size(), 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return true;   // more comes later
            log(LogLevel::Debug, "recv from {}:{} failed: {}",
                t.address.host, t.address.port, std::strerror(errno));
            return false;
        }
        if (n == 0) break;                                // EOF: the server sent everything

        t.response.append(reinterpret_cast<const char*>(buf_.data()), static_cast<size_t>(n));
        if (t.response.size() > kMaxHttpResponse) {
            log(LogLevel::Debug, "{}:{} response over {} bytes, giving up",
                t.address.host, t.address.port, kMaxHttpResponse);
            return false;
        }
    }

    t.sock.reset();                       // EOF stays readable forever: close before poll() sees it
    AnnounceReply r = parse_http_announce(t.response);
    t.response.clear();
    return handle_announce_reply(t, std::move(r), out);
}

// Requires t.sock to be open.
void TrackerManager::send_connect_request(TrackerSession& t) {
    t.transaction_id = next_random();
    const auto packet = build_connect_request(t.transaction_id);
    if (::send(t.sock.get(), packet.data(), packet.size(), 0) < 0) {
        fail_send(t, "connect");
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    t.state        = TrackerState::Connecting;
    t.connected_at = now;                        // send time, for the RTT log
    t.next_action  = now + response_timeout(t);  // give up if no reply by then
    log(LogLevel::Debug, "sent connect request to {}:{} (txn={:#010x})",
        t.address.host, t.address.port, t.transaction_id);
}

// returns false only on a fatal socket error the caller must fail_backoff
// success and ignored-noise both return true (nothing for the caller to do)
bool TrackerManager::recv_connect(TrackerSession& t) {
    uint8_t buf[16];
    ssize_t n = ::recv(t.sock.get(), buf, sizeof(buf), 0);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
            return true;
        log(LogLevel::Debug, "recv from {}:{} failed: {}",
            t.address.host, t.address.port, std::strerror(errno));
        return false;
    }
    if (n < 16) {
        log(LogLevel::Trace, "ignoring short connect response from {}:{} ({} bytes)",
            t.address.host, t.address.port, n);
        return true;
    }
    uint32_t action, txn;
    memcpy(&action, buf,     4);   action = ntohl(action);
    memcpy(&txn,buf + 4, 4);   txn    = ntohl(txn);

    if (action != 0 || txn != t.transaction_id) {
        log(LogLevel::Trace,
            "ignoring unexpected connect response from {}:{} "
            "(action={}, txn={:#010x}, expected txn={:#010x})",
            t.address.host, t.address.port, action, txn, t.transaction_id);
        return true;
    }

    uint64_t cid; memcpy(&cid, buf + 8, 8);
    const auto now = std::chrono::steady_clock::now();
    const auto rtt = std::chrono::duration_cast<std::chrono::milliseconds>(
                         now - t.connected_at);

    t.connection_id = be64toh(cid);
    t.connected_at  = now;
    t.retries       = 0;
    t.state         = TrackerState::Connected;

    log(LogLevel::Debug, "connected to tracker {}:{} ({}ms)",
        t.address.host, t.address.port, rtt.count());
    log(LogLevel::Trace, "{}:{} connection_id={:#x}",
        t.address.host, t.address.port, t.connection_id);
    return true;
}

TrackerEvent TrackerManager::pending_event(const TrackerSession& t) const {
    if (stopping_) return EventStopped; // overrides everything below on shutdown
    switch (t.reported) {
        case ReportedNothing:   return EventStarted;
        case ReportedStarted:   return download_complete_ ? EventCompleted : EventNone;
        case ReportedCompleted: return EventNone;
    }
    return EventNone;
}

void TrackerManager::send_announce(TrackerSession& t, const AnnounceParams& stats) {
    const auto now = std::chrono::steady_clock::now();

    if (now - t.connected_at >= std::chrono::seconds(60)) {
        log(LogLevel::Debug, "{}:{} connection id expired, reconnecting",
            t.address.host, t.address.port);
        t.state       = TrackerState::Disconnected;
        t.next_action = now;
        return;
    }

    const TrackerEvent event = pending_event(t);
    t.transaction_id = next_random();
    t.in_flight      = event;

    auto packet = build_announce_request(t, event, peer_id_, torrent_.info_hash,
                                         listen_port_, stats);

    if (::send(t.sock.get(), packet.data(), packet.size(), 0) < 0) {
        fail_send(t, "announce");
        return;
    }

    t.state       = TrackerState::Announcing;
    t.next_action = now + response_timeout(t);

    log(LogLevel::Debug, "sent announce to {}:{} (event={}, txn={:#010x}, left={})",
    t.address.host, t.address.port, static_cast<uint32_t>(event),
    t.transaction_id, stats.left);
}

// Returns false only when the caller must fail_backoff.
bool TrackerManager::recv_announce(TrackerSession& t, std::vector<Peer>& out) {
    while (true) {
        ssize_t n = ::recv(t.sock.get(), buf_.data(), buf_.size(), 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return true;   // nothing left
            log(LogLevel::Debug, "recv from {}:{} failed: {}",
                t.address.host, t.address.port, std::strerror(errno));
            return false;
        }

        AnnounceReply r = parse_announce_reply(buf_.data(), static_cast<size_t>(n),
                                               t.transaction_id);
        if (r.kind == AnnounceReply::Ignore) {
            log(LogLevel::Trace, "ignoring {} byte datagram from {}:{}",
                n, t.address.host, t.address.port);
            continue;                                // keep draining
        }

        return handle_announce_reply(t, std::move(r), out);
    }
}

// Applies a reply that matched our transaction (never Ignore).
// Returns false only when the caller must fail_backoff.
bool TrackerManager::handle_announce_reply(TrackerSession& t, AnnounceReply&& r,
                                           std::vector<Peer>& out) {
    if (r.kind == AnnounceReply::Error) {
        log(LogLevel::Warn, "{}:{} tracker error: {}",
            t.address.host, t.address.port, r.error);
        return false;
    }
    if (t.in_flight == EventStopped) {
        log(LogLevel::Info, "{}:{} acknowledged stopped",
            t.address.host, t.address.port);
        t.state = TrackerState::Stopped;
        t.sock.reset();
        return true;
    }

    if (t.in_flight == EventStarted)   t.reported = ReportedStarted;
    if (t.in_flight == EventCompleted) t.reported = ReportedCompleted;

    const uint32_t interval = r.interval == 0 ? 1800u : r.interval;   // std::clamp needs all
    t.interval = std::clamp(interval, 300u, 86400u);        // 3 args the same type
    t.seeders  = r.seeders;
    t.leechers = r.leechers;
    t.retries  = 0;

    t.state       = TrackerState::Idle;
    t.next_action = std::chrono::steady_clock::now() + std::chrono::seconds(t.interval);

    log(LogLevel::Info, "{}:{}: {} peers, {} seeders, {} leechers, next announce in {}s",
        t.address.host, t.address.port, r.peers.size(),
        t.seeders, t.leechers, t.interval);

    out.insert(out.end(), std::make_move_iterator(r.peers.begin()),
                          std::make_move_iterator(r.peers.end()));
    return true;
}

void TrackerManager::drain(TrackerSession& t) {
    while (::recv(t.sock.get(), buf_.data(), buf_.size(), 0) >= 0) {}
}

void TrackerManager::on_timeout(TrackerSession& t, std::chrono::steady_clock::time_point now) {
    if (t.address.scheme == TrackerScheme::Http) t.sock.reset();
    t.retries     = std::min(t.retries + 1, 8);
    t.state       = TrackerState::Disconnected;
    t.next_action = now;
    log(LogLevel::Debug, "{}:{} timed out, retry #{} (next deadline {}s)",
        t.address.host, t.address.port, t.retries, response_timeout(t).count());
}

void TrackerManager::advance(TrackerSession& t, const AnnounceParams& stats,
    std::chrono::steady_clock::time_point now) {

    using enum TrackerState;
    switch (t.state) {
        case Disconnected:
            if (now >= t.next_action) begin_connect(t);
            return;

        case Resolving:
            if (t.lookup.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                return;   // still resolving, check again next tick
            try {
                if (t.address.scheme == TrackerScheme::Udp) {
                    open_udp_socket(t, t.lookup.get());
                } else {
                    open_tcp_socket(t, t.lookup.get());
                }
            } catch (const std::exception& e) {
                log(LogLevel::Debug, "connect failed for {}: {}", t.address.host, e.what());
                fail_backoff(t);
                return;
            }
            if (t.address.scheme == TrackerScheme::Udp) {
                send_connect_request(t);
            } else {
                const auto now = std::chrono::steady_clock::now();   // handshake started: wait for POLLOUT
                t.state        = TrackerState::Connecting;
                t.connected_at = now;
                t.next_action  = now + response_timeout(t);
            }

            return;

        case Connecting:
        case Announcing:
            if (now >= t.next_action) on_timeout(t, now);
            return;

        case Connected:
            send_announce(t, stats);
            return;

        case Idle:
            if (now >= t.next_action) t.state = Disconnected;
            return;

        case Stopped:
            return; // socket closed, nothing left to do
    }
    log(LogLevel::Error, "{}:{} unknown TrackerState: {}",
    t.address.host, t.address.port, static_cast<int>(t.state));
    on_timeout(t, now);
}

void TrackerManager::on_download_complete() {
    download_complete_ = true;
    const auto now = std::chrono::steady_clock::now();
    for (auto& t : trackers_)
        if (t.state == TrackerState::Idle && t.reported == ReportedStarted)
            t.next_action = now;
}

void TrackerManager::begin_shutdown() {
    stopping_ = true;
    const auto now = std::chrono::steady_clock::now();
    for (auto& t : trackers_) {
        if (t.reported == ReportedNothing) {
            t.state = TrackerState::Stopped;
            t.sock.reset();
            continue;        // never acknowledged us: nothing to withdraw
        }
        using enum TrackerState;
        switch (t.state) {
            case Disconnected:              // backing off: retry now
                t.next_action = now;
                break;
            case Idle:
            case Announcing:                // send_announce sends 'stopped', reconnecting if needed
                t.state = Connected;
                t.next_action = now;
                break;
            case Resolving:                 // lookup finishes → connect → 'stopped'
            case Connecting:                // reply leads to Connected, then 'stopped'
            case Connected:
            case Stopped:
                break;
        }
    }
}

bool TrackerManager::shutdown_done() const {
    return std::ranges::all_of(trackers_, [](const TrackerSession& t) {
        return t.state == TrackerState::Stopped;
    });
}

void TrackerManager::log_unfinished() const {
    for (const auto& t : trackers_)
        if (t.state != TrackerState::Stopped)
            log(LogLevel::Info, "{}:{} didn't acknowledge stopped", t.address.host, t.address.port);
}