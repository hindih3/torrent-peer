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
./build/torrent-peer <file.torrent> | <'magnet link'> [download-dir] [options]
```

> [!IMPORTANT]
> Always quote magnet links. They contain `&`, which the shell otherwise treats as
> "run in the background", so the client starts with a truncated link and *won't* work.
> A magnet link also needs a tracker (`tr=`), a peer (`x.pe=`) or a `--peer`:
> without DHT, a link with none of these waits at "fetching metadata" forever.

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

* **One Session, many managers.** Most of the program runs through Session, an
  orchestrator that owns five narrowly scoped managers. Three of them live for
  the whole run:
  - `TrackerManager`: UDP and HTTP(S) tracker communication
  - `PeerManager`: peer connections and the wire protocol
  - `BanManager`: bad-data attribution and bans

  The other two need the torrent's info dict, which a magnet link doesn't
  carry, so they're only built once it's known:
  - `PieceManager`: piece selection and verification
  - `DiskManager`: file layout and disk I/O

  So a Session is always in one of two phases, fetching the metadata or
  downloading, each held in its own `std::optional` with exactly one ever set.
  `start_download()` is the only place the phase changes. A `.torrent` starts
  straight in the download phase. After a magnet fetch, the peer connections
  and tracker state carry over as they are.

---

* **Managers never call each other.** Session is the only code that touches more
  than one, so every interaction between them lives in one file, `session.cpp`.
  Take an arriving block: Session's `on_piece()` passes it to
  `PieceManager::on_block()` and records the sender with `BanManager`. If the
  block completed a piece and the piece verifies, Session hands it to
  `DiskManager::write_piece()`, announces it through `PeerManager::broadcast_have()`,
  and asks `BanManager` whether an earlier failed copy of that piece can now be
  blamed on someone. None of the four managers knows the others exist.

---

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

---

* **One architecture for `.torrent` files and magnet links.** A magnet link
  carries only the info hash, so the info dict has to come from peers first,
  over the extension protocol (BEP 10) and its `ut_metadata` messages (BEP 9).
  Rather than a separate fetcher with its own connections, Session and PeerManager both gained
  a fetching phase. In it, PeerManager speaks `ut_metadata`, unchokes nobody, and
  holds on to bitfields and haves unchecked, since the piece count isn't known
  yet. Session routes peer events to the fetch logic instead of the download
  logic and keeps one source peer working: 16 KiB chunks, 8 requests in flight,
  and the next untried peer takes over from scratch if the source rejects,
  disconnects, or goes quiet for 15 s. Once the chunks hash to the info hash,
  `start_download()` builds the missing managers and calls
  `PeerManager::attach_metadata()`, which range-checks the held bitfields and
  haves, counts them toward piece rarity, and re-sends the extended handshake
  with `ut_metadata` switched off. From there, after an `interested` to each
  peer, the same connections carry on as a normal download. In a real run,
  374,926 bytes of metadata (23 chunks) arrived in under a second, and the
  download began without reconnecting to anyone.

---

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

---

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
  choking a peer drops the pieces still queued for it. None of this runs while a
  magnet link's metadata is still being fetched, since there's nothing to upload
  yet. In the `choking` test (7 slow leechers holding every slot, 3 fast ones
  waiting), the optimistic pick lets a fast leecher in at 30 s, and the rechoke at
  40 s keeps it and chokes the slowest one.

---

* **Tracker state machine.** Each tracker runs its own connect/announce cycle with
  exponential backoff and periodic re-announce, all non-blocking inside the same
  loop. UDP (BEP 15) and HTTP(S) (BEP 3) trackers share the scheduling, backoff,
  events and shutdown; only the exchange differs: a UDP tracker gets a connect
  packet and a connection ID that expires, while an HTTP tracker gets a fresh
  non-blocking TCP connection per announce, read until the server closes it.
  HTTPS adds a non-blocking TLS handshake (OpenSSL, with certificate and hostname
  verification) on top of that same connection. Announces carry live progress
  (`downloaded`, `uploaded`, `left`), and `completed` is sent as soon as the
  download finishes, but never when resuming an already-complete download. While
  a magnet link's metadata is being fetched the size isn't known yet, so `left`
  is a non-zero placeholder: a tracker that saw `left=0` would take the client
  for a seeder and could leave other seeders out of its reply. There is also a
  shutdown period where the client attempts to send `stopped` to connected
  trackers for up to 5 seconds.

---

* **Layered input validation.** Three kinds of untrusted input reach the client: a
  `.torrent` file, a magnet link, and bencode from peers. Each layer asks one
  question:
  - BencodeParser's `parse()` only asks "is this valid bencode?" It rejects
    non-canonical integers (`i03e`, `i-0e`), unsorted or duplicate keys,
    string lengths past the end of the input, trailing data, and nesting
    deeper than 100 levels. Also fuzzed with libFuzzer under ASan and UBSan.
    Bencoded peer messages (extended handshakes, `ut_metadata` headers) go
    through the same parser.
  - `parse_torrent()` then asks "can this be a real torrent?" It rejects unsafe
    paths (`..`, separators, NUL), piece counts that don't match the total
    length, and lengths that overflow.
  - `parse_magnet()` asks "does this name exactly one torrent?" It rejects links
    with no v1 info hash, hashes of the wrong length or alphabet (40 hex or 32
    base32), conflicting hashes, and bad percent escapes.
  - Metadata fetched from peers is hashed *before* it's parsed. Only bytes that
    match the magnet link's info hash reach the parser, and from there they go
    through the same checks as a `.torrent`'s info dict.

---

* **Bans peers that send bad data, without punishing the honest ones.** A piece's
  hash only says the whole piece is wrong, not which block, so every block is
  recorded with the peer that sent it. If one peer sent all of a failing piece, it's
  banned by IP on the spot. Otherwise the failed copy is kept as evidence, and once
  a good copy of that piece verifies, it's compared block by block: only the peers
  whose blocks don't match are banned. Good peers that happened to share a piece with
  a bad one are never caught in the crossfire. Magnet metadata is simpler: all of it
  comes from one peer at a time, so if it fails the info hash there's no doubt who
  sent it, and that peer is banned. In the `bad-data` test (one honest seeder, one
  peer sending corrupt blocks), the client used to finish 1 of 17 pieces in 30 s
  while transferring about 4 GiB for a 4 MiB file; it now bans the bad peer and
  finishes in under a second.

---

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

---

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

---

* **RAII resource ownership.** Every socket and file descriptor is wrapped in
  move-only `UniqueFd`, so nothing can leak or be closed twice. Managers
  have sole ownership of their `UniqueFds`; Session only takes their raw values
  for polling.

## Limitations

**Not supported**

- WebSocket trackers and web seeds; UDP (BEP 15) and HTTP(S) (BEP 3) trackers only
- DHT, PEX, and the fast extension (BEP 6)
- Serving metadata to other peers; `ut_metadata` is only used to fetch it
- BitTorrent v2 (BEP 52); a magnet link needs a v1 (`urn:btih`) info hash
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
- The bencode parser is just as strict with peers as with `.torrent` files, so a
  peer whose extended handshake has unsorted keys is dropped, which turns away
  some real clients
- The info dict fetched from a magnet link isn't saved, so every restart fetches
  it again (fast resume still skips the recheck)
- From a magnet link, the recheck runs after peers are already connected, and it
  blocks the loop: on a large torrent, those peers get no replies until it ends

## References

- [BEP 3 : The BitTorrent Protocol Specification](https://www.bittorrent.org/beps/bep_0003.html)
- [BEP 15 : UDP Tracker Protocol](https://www.bittorrent.org/beps/bep_0015.html)
- [BEP 9 : Extension for Peers to Send Metadata Files](https://www.bittorrent.org/beps/bep_0009.html)
- [BEP 10 : Extension Protocol](https://www.bittorrent.org/beps/bep_0010.html)
- [BEP 12 : Multitracker Metadata Extension](https://www.bittorrent.org/beps/bep_0012.html)
- [BEP 23 : Tracker Returns Compact Peer Lists](https://www.bittorrent.org/beps/bep_0023.html)