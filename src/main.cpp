#include <atomic>
#include <csignal>
#include <iostream>
#include <fstream>

#include "cli/args.hpp"
#include "core/log.hpp"
#include "runtime/session.hpp"

static std::atomic<bool> g_shutdown{false};
extern "C" void handle_sigint(int) { g_shutdown.store(true); }

int main(int argc, char** argv) {
    Args args;
    try {
        args = parse_args(argc, argv);
    } catch (const std::invalid_argument& e) {
        std::cerr << e.what() << '\n' << kUsage;
        return 1;
    }

    try {
        // takes a MagnetLink or a TorrentFile; overload resolution picks the
        // matching Session constructor. Called after parsing, so bad input
        // fails before anything is set up
        auto start = [&](auto source) {
            std::signal(SIGPIPE, SIG_IGN);
            std::signal(SIGINT, handle_sigint);
            log(LogLevel::Info, "saving to {}", std::filesystem::absolute(args.out_dir).string());

            Session session(std::move(source), args.manual_peers, args.out_dir, args.max_peers,
                            args.port, args.strategy, args.use_tracker);
            session.run(g_shutdown);
        };

        if (!args.magnet.empty()) start(parse_magnet(args.magnet));
        else                      start(parse_torrent(read_file(args.torrent_path)));
    } catch (const std::exception& e) {
        std::cerr << "fatal: " << e.what() << '\n';
        return 1;
    }
}