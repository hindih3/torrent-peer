#include "fastresume.hpp"

#include <fstream>
#include <utility>

#include "core/types.hpp"

namespace fs = std::filesystem;

std::filesystem::path FastResume::default_cache_dir() {
    if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && *xdg)
        return std::filesystem::path(xdg) / "torrent-peer" / "resume";
    if (const char* home = std::getenv("HOME"); home && *home)
        return std::filesystem::path(home) / ".local" / "share" / "torrent-peer" / "resume";
    return std::filesystem::current_path();
}

FastResume::FastResume(const std::array<uint8_t, 20>& info_hash,
                       std::filesystem::path cache_dir)
    : info_hash_(info_hash), cache_dir_(std::move(cache_dir)) {}

void FastResume::save(const ResumeData& data) const {
    fs::create_directories(cache_dir_);

    fs::path file_path = cache_dir_ / (to_hex(info_hash_) + ".tmp");
    std::ofstream f(file_path, std::ios::binary);

    if (!f) {
        throw_errno("open " + file_path.string());
    }

    f << data.version_tag << '\n';
    f << data.download_path.string() << '\n';

    f << data.file_stats.size() << '\n';
    for (const FileStat& s : data.file_stats)
        f << s.size << ' ' << s.mtime << '\n';

    auto& b = data.bitfield.bytes();
    f.write(reinterpret_cast<const char*>(b.data()), b.size());

    fs::path final_path = cache_dir_ / (to_hex(info_hash_) + ".fastresume");

    f.close();
    if (!f) {
        const int err = errno;
        fs::remove(file_path);
        throw_errno("write " + file_path.string(), err);
    }
    fs::rename(file_path, final_path);
}


std::optional<ResumeData> FastResume::load(uint32_t piece_count) const {
    const fs::path file_path = cache_dir_ / (to_hex(info_hash_) + ".fastresume");
    std::ifstream f(file_path, std::ios::binary);
    if (!f) return std::nullopt;

    ResumeData data;
    std::getline(f, data.version_tag);

    std::string download_path;
    std::getline(f, download_path);
    data.download_path = download_path;

    size_t file_count;
    if (!(f >> file_count)) return std::nullopt;

    for (size_t i = 0; i < file_count; ++i) {
        FileStat s{};
        if (!(f >> s.size >> s.mtime)) return std::nullopt;
        data.file_stats.push_back(s);
    }
    f.ignore();

    const size_t byte_count = (piece_count + 7) / 8;
    std::vector<uint8_t> bytes(byte_count);
    f.read(reinterpret_cast<char*>(bytes.data()),
           static_cast<std::streamsize>(bytes.size()));
    if (!f) return std::nullopt;

    try {
        data.bitfield = Bitfield::from_bytes(bytes, piece_count);
    } catch (const std::runtime_error&) {
        return std::nullopt;
    }

    if (f.peek() != EOF) return std::nullopt;
    return data;
}


/*
    <info_hash>.fastresume
    v0.1.0
    /home/hamza/downloads
    3
    1048576 1797241325
    524288 1797241305
    88 1797241341
    <raw bitfield bytes>
 */