#include "torrent.hpp"

#include <algorithm>
#include <iostream>
#include <iomanip>
#include <stdexcept>

#include "parser.hpp"
#include "core/sha1.hpp"

namespace {
    constexpr int64_t kPieceLengthCap = 64 * 1024 * 1024;
    constexpr int64_t kLimit = INT64_MAX;
    void check_component(const std::string& c) {
        const bool invalid =
            c.empty() ||
            c == "."  ||
            c == ".." ||
            c.find('/')  != std::string::npos ||
            c.find('\\') != std::string::npos ||
            c.find('\0') != std::string::npos;

        if (invalid)
            throw std::runtime_error("unsafe path component in torrent: '" + c + "'");
    }

    void validate_layout(const TorrentFile& t) {
        if (t.length.has_value() == t.files.has_value())
            throw std::runtime_error("info needs exactly one of 'length' or 'files'");
        if (t.length && *t.length < 0)
            throw std::runtime_error("negative length");

        check_component(t.name);
        if (t.files) {
            for (const auto&[length, path] : *t.files) {
                if (length < 0)      throw std::runtime_error("negative file length");
                if (path.empty())    throw std::runtime_error("file with empty path");

                for (const auto& c : path) check_component(c);
            }

            std::vector<std::vector<std::string>> paths;
            for (const auto&[length, path] : *t.files) paths.push_back(path);
            std::ranges::sort(paths);

            for (size_t i = 0; i + 1 < paths.size(); ++i) {
                const auto& curr = paths[i];
                const auto& next = paths[i + 1];
                if (next.size() >= curr.size() && std::equal(curr.begin(), curr.end(), next.begin()))
                    throw std::runtime_error(curr.size() == next.size()
                        ? "duplicate file path in torrent"
                        : "file path is also used as a directory in torrent");
            }
        }
    }

    void fill_from_info(const BencodeValue::Dict& info, TorrentFile& torrent) {
        if (auto it = info.find("length"); it != info.end())
            torrent.length = it->second.get_int();

        if (auto it = info.find("files"); it != info.end()) {
            std::vector<FileInfo> files;
            for (const auto& f : it->second.get_list()) {
                FileInfo file;
                file.length = f.get_dict().at("length").get_int();
                for (const auto& p : f.get_dict().at("path").get_list())
                    file.path.push_back(p.get_string());
                files.push_back(std::move(file));
            }
            torrent.files = std::move(files);
        }

        torrent.name         = info.at("name").get_string();
        torrent.piece_length = info.at("piece length").get_int();
        torrent.pieces       = generate_pieces(info.at("pieces").get_string());

        if (torrent.piece_length <= 0 || torrent.piece_length > kPieceLengthCap)
            throw std::runtime_error("piece length out of range");
        validate_layout(torrent);
        torrent.total_length = calculate_total_length(torrent);

        const uint64_t pl = torrent.piece_length;
        const uint64_t expected = torrent.total_length / pl + (torrent.total_length % pl != 0);
        if (torrent.pieces.size() != expected)
            throw std::runtime_error("piece count doesn't match total length");
    }
}

bool is_multifile(const TorrentFile& t) {
    return t.files.has_value();
}

std::vector<std::string> generate_pieces(const std::string& raw) {
    std::vector<std::string> pieces;
    if (raw.size() % 20 != 0)
        throw std::runtime_error("Pieces aren't a multiple of 20");
    for (size_t i = 0; i < raw.size(); i += 20)
        pieces.push_back(raw.substr(i, 20));
    return pieces;
}

uint64_t calculate_total_length(const TorrentFile& t) {
    if (t.length.has_value())
        return t.length.value();

    uint64_t total = 0;
    for (const auto& f : t.files.value()) {
        // safe: negatives already rejected
        if (f.length + total > kLimit) throw std::runtime_error("total length overflows");
        total += f.length;
    }
    return total;
}

uint64_t piece_size(const TorrentFile& t, size_t piece_index) {
    if (piece_index == t.pieces.size() - 1)
        return t.total_length - (piece_index * t.piece_length);
    return t.piece_length;
}

TorrentFile parse_torrent(const std::string& data) {
    TorrentFile torrent;
    BencodeParser parser(data);
    BencodeValue root = parser.parse();

    if (!root.is_dict())
        throw std::runtime_error("Root is not a dict");

    const BencodeValue::Dict& dict = root.get_dict();

    auto info_it = dict.find("info");
    if (info_it == dict.end())
        throw std::runtime_error("Missing info dict");
    const BencodeValue::Dict& info = info_it->second.get_dict();

    if (auto it = dict.find("announce"); it != dict.end())
        torrent.announce = it->second.get_string();

    if (auto it = dict.find("announce-list"); it != dict.end()) {
        for (const auto& tier : it->second.get_list()) {
            std::vector<std::string> t;
            for (const auto& url : tier.get_list())
                t.push_back(url.get_string());
            torrent.announce_list.push_back(std::move(t));
        }
    }
    if (torrent.announce_list.empty() && !torrent.announce.empty())
        torrent.announce_list.push_back({ torrent.announce });

    if (auto it = dict.find("url-list"); it != dict.end())
        for (const auto& url : it->second.get_list())
            torrent.url_list.push_back(url.get_string());

    if (auto it = dict.find("comment"); it != dict.end())
        torrent.comment = it->second.get_string();
    if (auto it = dict.find("created by"); it != dict.end())
        torrent.created_by = it->second.get_string();
    if (auto it = dict.find("creation date"); it != dict.end())
        torrent.creation_date = it->second.get_int();
    if (auto it = dict.find("encoding"); it != dict.end())
        torrent.encoding = it->second.get_string();

    auto [info_start, info_end] = parser.get_info_range();
    torrent.info_hash = sha1(data, info_start, info_end - info_start);

    fill_from_info(info, torrent);

    return torrent;
}

// For a bare info dict, such as metadata fetched from peers
std::optional<TorrentFile> parse_info(const std::string& raw_info,
                       const std::array<uint8_t, 20>& expected_hash) {
    if (sha1(raw_info, 0, raw_info.size()) != expected_hash)
        return std::nullopt;

    BencodeParser parser(raw_info);
    BencodeValue root = parser.parse();
    if (!root.is_dict())
        throw std::runtime_error("Info is not a dict");

    TorrentFile torrent;
    torrent.info_hash = expected_hash;
    fill_from_info(root.get_dict(), torrent);
    return torrent;
}

void print_torrent(const TorrentFile& t, bool flag) {
    std::cout << "Name: " << t.name << "\n";
    std::cout << "Announce: " << t.announce << "\n";
    std::cout << "Piece length: " << t.piece_length << "\n";
    std::cout << "Number of pieces: " << t.pieces.size() << "\n";

    if (t.length) std::cout << "Length: " << *t.length << "\n";
    else          std::cout << "Length: (none)\n";

    if (t.files && flag) {
        std::cout << "Files:\n";
        for (const auto& f : *t.files) {
            std::cout << "  - path: ";
            for (const auto& p : f.path)
                std::cout << p << "/";
            std::cout << " length: " << f.length << "\n";
        }
    } else {
        std::cout << "Files: (none / not shown)\n";
    }

    if (t.comment) std::cout << "Comment: " << *t.comment << "\n";
    else           std::cout << "Comment: (none)\n";

    if (t.created_by) std::cout << "Created by: " << *t.created_by << "\n";
    else              std::cout << "Created by: (none)\n";

    if (t.creation_date) std::cout << "Creation date: " << *t.creation_date << "\n";
    else                 std::cout << "Creation date: (none)\n";

    if (t.encoding) std::cout << "Encoding: " << *t.encoding << "\n";
    else            std::cout << "Encoding: (none)\n";

    std::cout << "Announce list:\n";
    if (t.announce_list.empty()) {
        std::cout << "  (none)\n";
    } else {
        for (const auto& tier : t.announce_list) {
            std::cout << "  tier: ";
            for (const auto& url : tier)
                std::cout << url << " ";
            std::cout << "\n";
        }
    }

    std::cout << "URL list:\n";
    if (t.url_list.empty()) {
        std::cout << "  (none)\n";
    } else {
        for (const auto& url : t.url_list)
            std::cout << "  " << url << "\n";
    }

    std::cout << "Info hash: ";
    for (uint8_t b : t.info_hash)
        std::cout << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(b);
    std::cout << std::dec << "\n";

    std::cout << "Total length: " << t.total_length << "\n";
}