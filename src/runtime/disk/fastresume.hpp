#pragma once
#include <filesystem>
#include <format>
#include <optional>
#include <vector>
#include <array>
#include <string>



#include "core/bitfield.hpp"

struct FileStat {
    uint64_t size;
    uint64_t mtime;
};

struct ResumeData {
    std::string version_tag = std::format("v{}.{}.{}", TP_VERSION_MAJOR, TP_VERSION_MINOR, TP_VERSION_PATCH);
    std::filesystem::path download_path;
    std::vector<FileStat> file_stats;
    Bitfield bitfield;
};

class FastResume {
public:
    explicit FastResume(const std::array<uint8_t, 20>& info_hash,
                    std::filesystem::path cache_dir = default_cache_dir());

    void save(const ResumeData& data) const;
    [[nodiscard]] std::optional<ResumeData> load(uint32_t piece_count) const;
private:
    std::array<uint8_t, 20> info_hash_;
    std::filesystem::path   cache_dir_;

    static std::filesystem::path default_cache_dir();
};
