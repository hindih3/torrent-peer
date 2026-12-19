#include "wire_http.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <arpa/inet.h>

#include "tracker_manager.hpp"
#include "core/log.hpp"
#include "metainfo/parser.hpp"

namespace {
    constexpr int kNumWant = 200;
}

// BEP 23 started as an HTTP tracker extension; BEP 15 reuses its peer format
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

namespace http {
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

    // BEP 3 announce over HTTP: every field rides in the query string. HTTP/1.0
    // so the server closes the connection after replying, and EOF means done
    std::string build_announce(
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
        target += "&numwant="    + std::to_string(kNumWant);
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


    // HTTP/1.x response (status line, headers, bencoded body) -> AnnounceReply
    AnnounceReply parse_announce(const std::string& response) {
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

            // compact string (BEP 23), or a list of dicts if the tracker ignored compact=1
            if (const BencodeValue* p = field("peers"); p && p->is_string()) {
                const std::string& s = p->get_string();
                append_compact_peers(reinterpret_cast<const uint8_t*>(s.data()), s.size(), r.peers);
            } else if (p && p->is_list()) {               // tracker ignored compact=1
                for (const BencodeValue& e : p->get_list()) {
                    if (!e.is_dict()) continue;
                    const auto& d = e.get_dict();
                    const auto ip = d.find("ip"), port = d.find("port");
                    if (ip == d.end() || !ip->second.is_string() ||
                        port == d.end() || !port->second.is_int()) continue;
                    const int64_t n = port->second.get_int();
                    if (n <= 0 || n > 65535) continue;
                    in_addr a{};                            // IPv4 only, like the dialer
                    if (inet_pton(AF_INET, ip->second.get_string().c_str(), &a) != 1) {
                        log(LogLevel::Debug, "skipping tracker peer {}: not an IPv4 address",
                            ip->second.get_string());
                        continue;
                    }
                    r.peers.push_back({ip->second.get_string(), std::to_string(n)});
                }
            }
        } catch (const std::exception& e) {
            r = {};
            r.kind  = AnnounceReply::Error;
            r.error = std::string("bad bencode: ") + e.what();
        }
        return r;
    }
}
