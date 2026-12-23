# torrent-peer
![CI](https://github.com/hindih3/torrent-peer/actions/workflows/ci.yml/badge.svg)

**torrent-peer** is a BitTorrent client written in C++20,
with no dependencies beyond OpenSSL for TLS and SHA-1. Works end-to-end, 
downloading and seeding on live swarms.

![Big Buck Bunny download](logs/gifs/demo.gif)

## Building

Requires CMake 3.16+, GCC 13+ or Clang 17+ (for `std::format`), and the
OpenSSL 3.0+ development headers.

```sh
# Debian/Ubuntu
sudo apt install cmake g++ libssl-dev

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

This builds the client at `build/torrent-peer`, plus two diagnostic tools,
`tracker-probe` and `peer-probe`. Without `CMAKE_BUILD_TYPE`, the build
defaults to Debug.

Developed on Ubuntu 24.04; also works under WSL2.

## Usage

```sh
./build/torrent-peer <file.torrent> [download-dir] [options]
```

`download-dir` defaults to `./downloads`.

| Option | Description |
| --- | --- |
| `--port N` | Port to listen on for inbound peers (1024–65535, also advertised to trackers). Default 51413. |
| `--max-peers N` | Maximum peers, connected or mid-handshake. Default 60. |
| `--pick STRATEGY` | `rarest-first` (default) or `sequential`. Sequential downloads pieces in order, so files can be used before the download finishes. |
| `--peer host:port` | Add a peer manually. May be repeated. Combines with tracker-discovered peers. |
| `--no-tracker` | Skip tracker contact and use only `--peer` addresses. |
| `--log-level LEVEL` | `trace`, `debug`, `info` (default), `warn`, `error`, or `off`. |

`trace` prints every wire message in both
directions and is very high volume, so redirect it to a file:

```sh
./build/torrent-peer file.torrent --log-level trace 2> trace.log
```

## Testing

Tests run under AddressSanitizer, UndefinedBehaviorSanitizer, and libstdc++'s
bounds checks:

```sh
cmake -B build-debug -DTP_SANITIZE=ON -DTP_ASSERTIONS=ON
cmake --build build-debug
ctest --test-dir build-debug --output-on-failure
```

The `choking` scenario runs on the client's real 10 s and 30 s choke intervals,
so it takes about 40 s on its own. Skip it with `-E choking`.

The `write-flood` scenario measures the client's memory, which ASan inflates a lot
(shadow memory, redzones, and its fake stack for many small allocations). For real
numbers, run it in a plain Release build. Pass `-DTP_SANITIZE=OFF` explicitly,
since CMake keeps the cached value otherwise:

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release -DTP_SANITIZE=OFF
cmake --build build
ctest --test-dir build -R write-flood -V
```

The bencode parser also has a libFuzzer harness (requires clang). The corpus in
`tests/corpus/parser/` holds the inputs found so far:

```sh
CXX=clang++ cmake -B build-fuzz -DTP_FUZZ=ON
cmake --build build-fuzz --target fuzz-parser
./build-fuzz/fuzz-parser -max_total_time=300 tests/corpus/parser/
```

## Development

Naming conventions are enforced with clang-tidy's `readability-identifier-naming`
check, configured in `.clang-tidy`. CI runs it with warnings treated as errors.

```sh
cmake -B build
run-clang-tidy -p build -header-filter='src/.*'
```

Add `-fix` to rename offending identifiers in place. Names fixed by outside
tools, such as `LLVMFuzzerTestOneInput`, are excluded in `.clang-tidy`.

## Highlights

* **One Session, many managers.** The bulk of the program is accessed through
  session, an orchestrator class that controls five narrowly scoped managers:
  - `TrackerManager` UDP and HTTP(S) tracker communication
  - `PeerManager`    peer connections / wire protocol
  - `PieceManager`   piece selection and verification
  - `BanManager`     bad-data attribution and bans
  - `DiskManager`    file layout and disk I/O


* **Managers never call each other.** Session is the only code that touches more
  than one, so every interaction between the managers is written in about 280 lines.
  Take an arriving block: Session's `on_piece()` passes it to `pieces_.on_block()`, which
  returns a verified piece if that block completed one. Session hands the piece
  to `disk_.write_piece()`, then calls `peers_.broadcast_have()`.


* **Single-threaded.** All sockets and timers are handled in one `poll()` loop
  on a single thread. Multithreading doesn't make much sense in a client like
  this because most of its operations aren't CPU intensive. To demonstrate,
  downloading Sintel (about 129 MB) used 2.1s of CPU over a 35s
  download, about 6% of one core, with 18 MB peak memory. One thread means no
  locking, synchronization and other overheads that come with multithreading.
  The one exception is tracker DNS lookups: `getaddrinfo()` has no non-blocking
  form, so each lookup runs on a short-lived worker thread and hands its result
  back through a `std::promise`. The worker shares nothing with the loop, so
  there's still no locking. A slow disk write, however, still holds the entire
  client until finished.


* **Download algorithm.** By default, pieces are picked rarest-first: piece
  rarity is calculated by summing the bitfields of connected peers into a
  frequency array, and ties are broken at random. `--pick sequential` picks
  the lowest-numbered piece a peer has instead, so files can be used before
  the download finishes, at the cost of spreading rare pieces less well
  through the swarm. Either way, pieces already in progress are finished
  before new ones are started. Unchoked peers receive up to 32 pipelined
  block requests each. Pipelining shifts performance from latency-bound to
  bandwidth-bound, reducing a file's download time from 154s with one
  request to 34s with 32 (~4.5× faster).


* **Tit-for-tat choking.** Uploading to every peer at once splits the upload into
  slivers and serves a peer that never sends anything back as well as the best
  partner. Every 10 s the client ranks the interested peers by how much they
  exchanged with it that round and unchokes the top 7: while downloading, by what
  each peer sent it; while seeding, when nobody sends anything, by what each peer
  took from it. Bytes are counted when they reach the kernel, not when they're
  queued, so a slow reader can't look fast just because its queue is full. Every
  30 s one random choked peer gets an optimistic unchoke. A seeder can only measure
  peers it's already sending to, so this is how a new peer gets the chance to prove
  itself. A newly interested peer is unchoked straight away if a slot is free, and
  choking a peer drops the pieces still queued for it. In the `choking` test (7 slow
  leechers holding every slot, 3 fast ones waiting), the optimistic pick lets a fast
  leecher in at 30 s, and the rechoke at 40 s keeps it and chokes the slowest one.


* **Tracker state machine.** Each tracker runs its own connect/announce cycle with
  exponential backoff and periodic re-announce, all non-blocking inside the same
  loop. UDP (BEP 15) and HTTP(S) (BEP 3) trackers share the scheduling, backoff,
  events and shutdown; only the exchange differs: a UDP tracker gets a connect
  packet and a connection ID that expires, while an HTTP tracker gets a fresh
  non-blocking TCP connection per announce, read until the server closes it.
  HTTPS adds a non-blocking TLS handshake (OpenSSL, with certificate and hostname
  verification) on top of that same connection. Announces carry live progress
  (`downloaded`, `uploaded`, `left`), and `completed` is sent as soon as the
  download finishes, but never when resuming an already-complete download. There
  is also a shutdown period where the client attempts to send `stopped` to
  connected trackers for up to 5 seconds.


* **Layered input validation.** A given file is validated in two passes:
  - BencodeParser's `parse()` only asks "is this valid bencode?" It rejects
    non-canonical integers (`i03e`, `i-0e`), unsorted or duplicate keys,
    string lengths past the end of the input, trailing data, and nesting
    deeper than 100 levels. Also fuzzed with libFuzzer under ASan and UBSan.
  - `parse_torrent()` then asks "can this be a real torrent?" It rejects unsafe
    paths (`..`, separators, NUL), piece counts that don't match the total
    length, and lengths that overflow.


* **Bans peers that send bad data, without punishing the honest ones.** A piece's
  hash only says the whole piece is wrong, not which block, so every block is
  recorded with the peer that sent it. If one peer sent all of a failing piece, it's
  banned by IP on the spot. Otherwise the failed copy is kept as evidence, and once
  a good copy of that piece verifies, it's compared block by block: only the peers
  whose blocks don't match are banned. Good peers that happened to share a piece with
  a bad one are never caught in the crossfire. In the `bad-data` test (one honest
  seeder, one peer sending corrupt blocks), the client used to finish 1 of 17 pieces
  in 30 s while transferring about 4 GiB for a 4 MiB file; it now bans the bad peer
  and finishes in under a second.


* **Bounded memory per peer, even when it never reads.** A request is 17 bytes on
  the wire but asks for a 16 KiB block, so a peer that keeps requesting and never
  reads could make the client queue as much as it liked. Outgoing messages now sit
  in a per-peer deque with a running byte count, and once 4 MiB is queued, further
  requests are ignored before the block is read from disk; the peer re-requests
  after its timeout. The check runs when Session serves a request, not when it's
  parsed, because a whole `recv()` of requests (up to ~960) is parsed before any is
  served. A partial `send()` only moves a cursor into the front message, where it
  used to erase the sent bytes from the front of one flat buffer and shift
  everything behind them. In the `write-flood` test (one leecher pipelining 4000
  requests, 62.5 MiB of blocks, and never reading), the client's memory used to
  grow by about 64 MiB; it now grows by 4.2 MiB. Across all peers, only the
  unchoked ones can have pieces queued: 8 at a time (briefly 9 while the
  optimistic slot changes hands), so about 32 MiB at worst rather than 60 × 4 MiB.


* **Fast resume.** Without it, every start rehashes every piece on disk, even when
  this client wrote them. On shutdown, the client saves the verified bitfield, the
  canonical download path, and each file's size and mtime to
  `~/.local/share/torrent-peer/resume/<infohash>.fastresume`. On the next start, if
  the path and every file still match, the bitfield is adopted and the recheck is
  skipped. Anything else (missing, corrupt, or stale cache) falls back to the full
  recheck, so a bad cache can't make the client trust data it shouldn't. The cache
  is written to a temp file and renamed into place, so a crash mid-write can't leave
  a half-written one. The same constructor used to bump every file's mtime on each
  launch, because `posix_fallocate` updates it even on a file that's already full
  size, so it now only reserves files that aren't.


* **RAII resource ownership.** Every socket and file descriptor is wrapped in
  move-only `UniqueFd`, so nothing can leak or be closed twice. Managers
  have sole ownership of their `UniqueFds`; Session only takes their raw values
  for polling.

## Limitations

**Not supported**

- WebSocket trackers and web seeds; UDP (BEP 15) and HTTP(S) (BEP 3) trackers only
- Magnet links (BEP 9); a `.torrent` file is required
- DHT, PEX, the fast extension (BEP 6), and the extension protocol (BEP 10)
- Protocol encryption (MSE/PE)
- IPv6
- One torrent per process
- Bandwidth limits
- POSIX only (`poll`, `pwrite`, `posix_fallocate`); works under WSL

**Known issues**
- A peer that stops sending without choking holds its pipelined requests (up to
  32 blocks) until the 15 s request timeout. Endgame mode only re-requests them
  at the end of the download, so with `--pick sequential` this can still leave a
  gap mid-file until the timeout
- Requests that arrive while a peer's write queue is full (4 MiB) are dropped
  rather than deferred, so that peer has to wait for its own timeout to ask again
- One fd per file for huge torrents can potentially trigger the per-process soft limit
- Setting `--max-peers` above the system's open-file limit (often 1024) makes
  connections fail with `EMFILE` instead of being capped
- Fast resume is all or nothing: if the download directory changed or any file's size
  or mtime differs, the whole cache is discarded and every piece is rehashed, not just
  the pieces in the changed file
- Fast resume trusts size and mtime, so a change that keeps both (`touch -r`,
  `rsync -t`) goes undetected. The cache is also only written on a clean shutdown;
  after a `kill -9` the old cache stays but no longer matches the files, so the next
  start rechecks everything
- In endgame, a duplicate block that arrives before its cancel is still counted
  in the `downloaded` total reported to trackers

## References

- [BEP 3 : The BitTorrent Protocol Specification](https://www.bittorrent.org/beps/bep_0003.html)
- [BEP 15 : UDP Tracker Protocol](https://www.bittorrent.org/beps/bep_0015.html)
- [BEP 12 : Multitracker Metadata Extension](https://www.bittorrent.org/beps/bep_0012.html)
- [BEP 23 : Tracker Returns Compact Peer Lists](https://www.bittorrent.org/beps/bep_0023.html)