#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include <string_view>

#include "core/types.hpp"

struct MagnetLink {
    std::array<uint8_t, 20> info_hash{};

    std::optional<std::string> display_name;

    std::vector<std::string> trackers;
    std::vector<std::string> web_seeds;
    std::vector<Peer> peers;
};

MagnetLink parse_magnet(std::string_view uri);