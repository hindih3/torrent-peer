#include "magnet.hpp"

#include <charconv>
#include <stdexcept>

namespace {
    int hex_value(char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    }

    int base32_value(char c) {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a';
        if (c >= '2' && c <= '7') return c - '2' + 26;
        return -1;
    }

    // '+' is left alone here; only the display name treats it as a space.
    // nullopt on a truncated or non-hex escape, so the caller picks how strict to be
    std::optional<std::string> percent_decode(std::string_view in) {
        std::string out;
        out.reserve(in.size());
        for (size_t i = 0; i < in.size(); ++i) {
            if (in[i] != '%') {
                out.push_back(in[i]);
                continue;
            }
            if (i + 2 >= in.size()) return std::nullopt;
            const int hi = hex_value(in[i + 1]);
            const int lo = hex_value(in[i + 2]);
            if (hi < 0 || lo < 0) return std::nullopt;
            out.push_back(static_cast<char>(hi * 16 + lo));
            i += 2;
        }
        return out;
    }

    std::array<uint8_t, 20> decode_info_hash(std::string_view s) {
        std::array<uint8_t, 20> hash{};

        if (s.size() == 40) {
            for (size_t i = 0; i < 20; ++i) {
                const int hi = hex_value(s[2 * i]);
                const int lo = hex_value(s[2 * i + 1]);
                if (hi < 0 || lo < 0)
                    throw std::runtime_error("bad hex info hash");
                hash[i] = static_cast<uint8_t>(hi * 16 + lo);
            }
        } else if (s.size() == 32) {
            uint32_t buffer = 0;
            int bits = 0;
            size_t out = 0;
            for (char c : s) {
                const int v = base32_value(c);
                if (v < 0)
                    throw std::runtime_error("bad base32 info hash");
                buffer = (buffer << 5) | static_cast<uint32_t>(v);
                bits += 5;
                if (bits >= 8) {
                    bits -= 8;
                    hash[out++] = static_cast<uint8_t>(buffer >> bits);
                }
            }
        } else {
            throw std::runtime_error("info hash must be 40 hex or 32 base32 characters");
        }
        return hash;
    }

    // repeated keys may be numbered ("tr.1", "xt.2"); only a digit suffix is
    // stripped, since "x.pe" has a dot of its own
    std::string_view strip_index(std::string_view key) {
        const size_t dot = key.rfind('.');
        if (dot == std::string_view::npos || dot + 1 == key.size()) return key;
        for (const char c : key.substr(dot + 1))
            if (c < '0' || c > '9') return key;
        return key.substr(0, dot);
    }

    // host:port or ipv4:port (IPv6 peers are skipped)
    std::optional<Peer> parse_peer(std::string_view s) {
        const size_t colon = s.find(':');
        if (colon == 0 || colon == std::string_view::npos) return std::nullopt;

        const std::string_view host = s.substr(0, colon);
        const std::string_view port_text = s.substr(colon + 1);

        uint16_t port = 0;
        const char* end = port_text.data() + port_text.size();
        const auto [ptr, ec] = std::from_chars(port_text.data(), end, port);
        if (ec != std::errc{} || ptr != end || port == 0) return std::nullopt;

        return Peer{std::string(host), std::to_string(port)};
    }
}

MagnetLink parse_magnet(std::string_view uri) {
    constexpr std::string_view kScheme = "magnet:?";
    constexpr std::string_view kBtih = "urn:btih:";

    if (!uri.starts_with(kScheme))
        throw std::runtime_error("not a magnet link");
    uri.remove_prefix(kScheme.size());

    MagnetLink link;
    bool have_hash = false;

    while (!uri.empty()) {
        const size_t amp = uri.find('&');
        const std::string_view param = uri.substr(0, amp);
        uri.remove_prefix(amp == std::string_view::npos ? uri.size() : amp + 1);

        const size_t eq = param.find('=');
        if (eq == std::string_view::npos) continue;

        const std::string_view key = strip_index(param.substr(0, eq));
        std::string_view raw = param.substr(eq + 1);
        if (raw.empty()) continue;

        if (key == "dn") {
            std::string name(raw);
            for (char& c : name)
                if (c == '+') c = ' ';
            if (auto decoded = percent_decode(name))
                link.display_name = std::move(*decoded);
            continue;
        }

        auto decoded = percent_decode(raw);
        if (!decoded) {
            // only the info hash has to be readable; a bad hint is skipped
            if (key == "xt") throw std::runtime_error("bad percent escape in info hash");
            continue;
        }
        std::string value = std::move(*decoded);

        if (key == "xt") {
            // other xt types, such as v2's btmh, are skipped
            if (!value.starts_with(kBtih)) continue;
            const auto hash = decode_info_hash(std::string_view(value).substr(kBtih.size()));
            if (have_hash && hash != link.info_hash)
                throw std::runtime_error("conflicting info hashes");
            link.info_hash = hash;
            have_hash = true;
        } else if (key == "tr") {
            link.trackers.push_back(std::move(value));
        } else if (key == "ws") {
            link.web_seeds.push_back(std::move(value));
        } else if (key == "x.pe") {
            // a bad peer hint shouldn't sink the whole link
            if (auto peer = parse_peer(value))
                link.peers.push_back(std::move(*peer));
        }
    }

    if (!have_hash)
        throw std::runtime_error("magnet link has no v1 info hash");
    return link;
}