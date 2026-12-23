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
#include <random>
#include <stdexcept>
#include <openssl/ssl.h>
#include <openssl/err.h>

#include "wire_http.hpp"
#include "wire_udp.hpp"
#include "core/log.hpp"

namespace {
    constexpr auto kResolvingDeadline = std::chrono::milliseconds(50);
    constexpr auto kMaxHttpResponse   = 64 * 1024;

    std::chrono::seconds response_timeout(const TrackerSession& t) {
        return std::chrono::seconds(15 << t.retries);   // BEP 15: 15 * 2^n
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
        } else if (kind == TrackerScheme::Https) {
            port = "443";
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

        if (int rc = getaddrinfo(host.c_str(), port.c_str(), &hints, &res); rc != 0)
            throw std::runtime_error("DNS resolution failed for " + host +
                                     ": " + gai_strerror(rc));

        sockaddr_in addr{};
        std::memcpy(&addr, res->ai_addr, sizeof addr);
        freeaddrinfo(res);
        return addr;
    }

    UniqueFd create_ipv4_socket(const int type) {
        UniqueFd sock(::socket(AF_INET, type, 0));
        if (!sock)
            throw std::runtime_error(std::string("socket: ") + strerror(errno));
        return sock;
    }

    // HTTP and HTTPS share the TCP path; WSS never gets past the constructor
    bool is_http(const TrackerScheme s) {
        return s == TrackerScheme::Http || s == TrackerScheme::Https;
    }

    const char* state_name(const TrackerState s) {
        switch (s) {
            using enum TrackerState;
            case Disconnected: return "disconnected";
            case Resolving:    return "resolving";
            case Connecting:   return "connecting";
            case Connected:    return "connected";
            case Announcing:   return "announcing";
            case Idle:         return "idle";
            case Stopped:      return "stopped";
        }
        return "?";
    }

    std::unique_ptr<SSL_CTX, SslCtxFree> create_client_context() {
        std::unique_ptr<SSL_CTX, SslCtxFree> ctx(SSL_CTX_new(TLS_client_method()));
        if (!ctx) {
            log(LogLevel::Error, "Failed to create SSL_CTX");
            return nullptr;
        }

        if (!SSL_CTX_set_min_proto_version(ctx.get(), TLS1_2_VERSION)) {
            log(LogLevel::Error, "Failed to set minimum TLS version");
            return nullptr;
        }

        if (!SSL_CTX_set_default_verify_paths(ctx.get())) {
            log(LogLevel::Error, "Failed to load default CA paths");
            return nullptr;
        }

        SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_PEER, nullptr);
        SSL_CTX_set_options(ctx.get(), SSL_OP_IGNORE_UNEXPECTED_EOF);

        return ctx;
    }

    // ssl first: it refers to the socket's fd, so it goes before the socket closes
    void close_connection(TrackerSession& t) {
        t.ssl.reset();
        t.sock.reset();
        t.response.clear();
        t.want = POLLOUT;     // the next connection starts by waiting for the TCP connect
    }

    // why the last OpenSSL call on 'ssl' failed: the certificate check if that
    // was it, otherwise the first entry in OpenSSL's error queue
    std::string tls_error(const SSL* ssl) {
        const long verify = SSL_get_verify_result(ssl);
        if (verify != X509_V_OK) return X509_verify_cert_error_string(verify);

        const unsigned long e = ERR_get_error();
        if (e == 0) return errno ? std::strerror(errno) : "connection closed";
        char buf[256];
        ERR_error_string_n(e, buf, sizeof buf);
        return buf;
    }
}

void SslCtxFree::operator()(SSL_CTX* c) const { SSL_CTX_free(c); }
void SslFree::operator()(SSL* s) const { SSL_free(s); }

TrackerManager::TrackerManager(const TorrentFile& torrent,
                               std::string peer_id, uint16_t listen_port)
    : ssl_ctx_(create_client_context()),
      torrent_(torrent),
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
                if (tracker.address.scheme == TrackerScheme::Wss)
                    throw std::runtime_error("WebSocket tracker not supported");
                if (ssl_ctx_ == nullptr && tracker.address.scheme == TrackerScheme::Https)
                    throw std::runtime_error("TLS unavailable");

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
        if (is_http(t.address.scheme) && t.state == TrackerState::Connecting)
            events = t.want;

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
        if (is_http(t.address.scheme)) {
            switch (t.state) {
                case Connecting: ok = finish_http_connect(t, stats); break;  // SO_ERROR, TLS handshake (HTTPS), send GET → Announcing
                case Announcing: ok = recv_http_response(t, fresh); break;   // append; on EOF parse → handle_announce_reply
                default: break;                                              // no socket in any other state
            }
        } else {
            switch (t.state) {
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

uint32_t TrackerManager::next_random() {
    static std::random_device rd;
    std::uniform_int_distribution<uint32_t> dist;
    return dist(rd);
}

void TrackerManager::open_udp_socket(TrackerSession& t, const sockaddr_in& addr) {
    UniqueFd sock = create_ipv4_socket(SOCK_DGRAM);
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
    UniqueFd sock = create_ipv4_socket(SOCK_STREAM);
    fcntl(sock.get(), F_SETFL, fcntl(sock.get(), F_GETFL, 0) | O_NONBLOCK);

    if (::connect(sock.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) < 0
        && errno != EINPROGRESS) {
        const int err = errno;
        throw std::runtime_error("connect failed for " + t.address.host +
                                 ": " + std::strerror(err));
    }
    t.sock = std::move(sock);

    if (t.address.scheme == TrackerScheme::Https) {
        t.ssl.reset(SSL_new(ssl_ctx_.get()));
        if (!t.ssl)
            throw std::runtime_error("SSL_new failed for " + t.address.host);

        // fd: OpenSSL reads/writes through the socket but doesn't own it
        // tlsext_host_name: SNI, so the server knows which certificate to send
        // set1_host: the name the certificate has to match
        SSL* ssl = t.ssl.get();
        if (SSL_set_fd(ssl, t.sock.get()) != 1 ||
            SSL_set_tlsext_host_name(ssl, t.address.host.c_str()) != 1 ||
            SSL_set1_host(ssl, t.address.host.c_str()) != 1)
            throw std::runtime_error("TLS setup failed for " + t.address.host);
    }

    log(LogLevel::Trace, "opened TCP socket fd={} to {}:{}", t.sock.get(), t.address.host, t.address.port);
}

void TrackerManager::fail_backoff(TrackerSession& t) {
    if (is_http(t.address.scheme)) close_connection(t);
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
        if (t.address.scheme == TrackerScheme::Udp) {
            send_connect_request(t);
            return;
        }
        log(LogLevel::Error, "{}:{} HTTP socket still open on reconnect, closing it",
            t.address.host, t.address.port);
        close_connection(t);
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

// The TCP connect finished (or failed): check it, run the TLS handshake for
// HTTPS (usually over several wakeups), then send the GET.
// Returns false only when the caller must fail_backoff.
bool TrackerManager::finish_http_connect(TrackerSession& t, const AnnounceParams& stats) {
    const auto now = std::chrono::steady_clock::now();
    const auto rtt = std::chrono::duration_cast<std::chrono::milliseconds>(now - t.connected_at);

    // first wakeup: the TCP connect itself is what finished. Later wakeups
    // only happen mid-handshake, once SSL_connect has started
    if (!t.ssl || SSL_in_before(t.ssl.get())) {
        int err = 0;
        socklen_t len = sizeof(err);
        if (getsockopt(t.sock.get(), SOL_SOCKET, SO_ERROR, &err, &len) < 0) err = errno;
        if (err != 0) {
            log(LogLevel::Debug, "connect to {}:{} failed: {}",
                t.address.host, t.address.port, std::strerror(err));
            return false;
        }
        log(LogLevel::Debug, "connected to tracker {}:{} over TCP ({}ms)",
            t.address.host, t.address.port, rtt.count());
    }

    if (t.ssl && !SSL_is_init_finished(t.ssl.get())) {
        ERR_clear_error();                       // SSL_get_error needs an empty queue to be reliable
        const int rc = SSL_connect(t.ssl.get());
        if (rc != 1) {
            switch (SSL_get_error(t.ssl.get(), rc)) {
                case SSL_ERROR_WANT_READ:  t.want = POLLIN;  return true;   // waiting on the server
                case SSL_ERROR_WANT_WRITE: t.want = POLLOUT; return true;   // send buffer was full
                default:
                    log(LogLevel::Debug, "TLS handshake with {}:{} failed: {}",
                        t.address.host, t.address.port, tls_error(t.ssl.get()));
                    return false;
            }
        }
        log(LogLevel::Debug, "TLS handshake with {}:{} done ({}, {}ms since connect)",
            t.address.host, t.address.port, SSL_get_version(t.ssl.get()), rtt.count());
    }

    const TrackerEvent event = pending_event(t);
    t.in_flight = event;
    const std::string request = http::build_announce(t, event, peer_id_, torrent_.info_hash,
                                                    listen_port_, stats);

    // a few hundred bytes into a fresh send buffer: all of it goes, or it's a failure.
    // SSL_write follows the same rule by default: the whole request or an error
    if (t.ssl) {
        ERR_clear_error();
        if (SSL_write(t.ssl.get(), request.data(), static_cast<int>(request.size())) <= 0) {
            log(LogLevel::Debug, "send announce to {}:{} failed: {}",
                t.address.host, t.address.port, tls_error(t.ssl.get()));
            return false;
        }
    } else {
        const ssize_t n = ::send(t.sock.get(), request.data(), request.size(), MSG_NOSIGNAL);
        if (n < 0 || static_cast<size_t>(n) != request.size()) {
            log(LogLevel::Debug, "send announce to {}:{} failed: {}",
                t.address.host, t.address.port, n < 0 ? std::strerror(errno) : "short write");
            return false;
        }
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
    // keep reading until it would block: OpenSSL can hold decrypted bytes
    // that poll() can't see, so stopping early could strand them
    while (true) {
        size_t n;
        if (t.ssl) {
            ERR_clear_error();
            const int rc = SSL_read(t.ssl.get(), buf_.data(), static_cast<int>(buf_.size()));
            if (rc <= 0) {
                const int e = SSL_get_error(t.ssl.get(), rc);
                if (e == SSL_ERROR_WANT_READ)   return true;   // more comes later
                if (e == SSL_ERROR_ZERO_RETURN) break;         // EOF: the server sent everything
                log(LogLevel::Debug, "recv from {}:{} failed: {}",
                    t.address.host, t.address.port, tls_error(t.ssl.get()));
                return false;
            }
            n = static_cast<size_t>(rc);
        } else {
            const ssize_t rc = ::recv(t.sock.get(), buf_.data(), buf_.size(), 0);
            if (rc < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) return true;   // more comes later
                log(LogLevel::Debug, "recv from {}:{} failed: {}",
                    t.address.host, t.address.port, std::strerror(errno));
                return false;
            }
            if (rc == 0) break;                           // EOF: the server sent everything
            n = static_cast<size_t>(rc);
        }

        t.response.append(reinterpret_cast<const char*>(buf_.data()), n);
        if (t.response.size() > kMaxHttpResponse) {
            log(LogLevel::Debug, "{}:{} response over {} bytes, giving up",
                t.address.host, t.address.port, kMaxHttpResponse);
            return false;
        }
    }

    AnnounceReply r = http::parse_announce(t.response);
    close_connection(t);                  // EOF stays readable forever: close before poll() sees it
    return handle_announce_reply(t, std::move(r), out);
}

// Requires t.sock to be open.
void TrackerManager::send_connect_request(TrackerSession& t) {
    t.transaction_id = next_random();
    const auto packet = udp::build_connect(t.transaction_id);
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
    const ssize_t n = ::recv(t.sock.get(), buf, sizeof(buf), 0);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
            return true;
        log(LogLevel::Debug, "recv from {}:{} failed: {}",
            t.address.host, t.address.port, std::strerror(errno));
        return false;
    }

    const auto connection_id =
        udp::parse_connect(buf, static_cast<size_t>(n), t.transaction_id);
    if (!connection_id) {
        log(LogLevel::Trace,
            "ignoring invalid connect response from {}:{} ({} bytes, expected txn={:#010x})",
            t.address.host, t.address.port, n, t.transaction_id);
        return true;
    }

    const auto now = std::chrono::steady_clock::now();
    const auto rtt = std::chrono::duration_cast<std::chrono::milliseconds>(
                         now - t.connected_at);

    t.connection_id = *connection_id;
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

    auto packet = udp::build_announce(t, event, peer_id_, torrent_.info_hash,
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

        AnnounceReply r = udp::parse_announce(buf_.data(), static_cast<size_t>(n),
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
        close_connection(t);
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
    if (is_http(t.address.scheme)) close_connection(t);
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
                now = std::chrono::steady_clock::now();   // handshake started: wait for POLLOUT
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
            close_connection(t);
            continue;        // never acknowledged us: nothing to withdraw
        }
        using enum TrackerState;
        switch (t.state) {
            case Disconnected:              // backing off: retry now
                t.next_action = now;
                break;
            case Idle:
            case Announcing:
                if (is_http(t.address.scheme)) {
                    close_connection(t);        // drop any half-read reply; a fresh connection carries 'stopped'
                    t.state = Disconnected;
                } else {
                    t.state = Connected;        // send_announce sends 'stopped', reconnecting if needed
                }
                t.next_action = now;
                break;
            case Resolving:        // lookup finishes → connect → 'stopped'
            case Connecting:       // UDP: reply → Connected → 'stopped'; HTTP: handshake → GET carries 'stopped'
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
            log(LogLevel::Info, "{}://{}:{} didn't acknowledge stopped (still {})",
                t.address.scheme == TrackerScheme::Udp ? "udp" :
                t.address.scheme == TrackerScheme::Https ? "https" : "http",
                t.address.host, t.address.port, state_name(t.state));
}
