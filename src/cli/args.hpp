#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "core/types.hpp"

struct Args {
    std::filesystem::path torrent_path;   // exactly one of these two is set
    std::string magnet;

    std::filesystem::path out_dir = "downloads";
    uint16_t port = 51413;
    size_t max_peers = 60;
    PickStrategy strategy = PickStrategy::RarestFirst;
    bool use_tracker = true;
    std::vector<Peer> manual_peers;
};

Args parse_args(int argc, char* argv[]);

std::string read_file(const std::filesystem::path& p);

inline constexpr const char* kUsage =
    "usage: torrent-peer <file.torrent | 'magnet-link'> [download-dir] "
    "[--port N] [--max-peers N] [--pick rarest-first|sequential] "
    "[--peer host:port] [--no-tracker] "
    "[--log-level trace|debug|info|warn|error|off]\n";