#pragma once
// The torrent engine: one libtorrent session that fetches the pieces a
// player is about to read, first. Readers ask for bytes of one file; the
// engine raises those pieces to the front (piece deadlines) and blocks until
// they arrive. No Qt, so it builds with the webOS toolchain as it is.

#include <libtorrent/session.hpp>
#include <libtorrent/torrent_handle.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace cj {

class UploadGuard;

struct EngineSettings
{
    std::string cacheDir = "/tmp/cj-engine"; // where pieces are written
    int listenPort = 0;                      // 0 = any free port
    bool upload = false;                     // uploads to peers, off until turned on
    bool dht = true;
    int connectionsLimit = 100;
    std::int64_t readAheadBytes = 24 << 20; // bytes asked for first, past the reader
    std::chrono::seconds idleRemove{300};   // a torrent nobody reads is removed (and its files)
};

struct TorrentStats
{
    int peers = 0;
    int seeds = 0;
    std::int64_t downloadSpeed = 0; // bytes per second
    std::int64_t uploadSpeed = 0;
    std::int64_t downloaded = 0;
    double progress = 0;
    bool hasMetadata = false;
    std::string name;
    int fileIdx = -1;
    std::string fileName;
    std::int64_t fileSize = 0;
};

// Picks the file a stream means: the add-on's index, else the biggest video
// whose path holds every `mustInclude` text (case ignored). -1 if none.
int pickFile(const std::vector<std::pair<std::string, std::int64_t>>& files, int fileIdx,
             const std::vector<std::string>& mustInclude);

class Engine
{
public:
    explicit Engine(EngineSettings s);
    ~Engine();
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    // Starts (or finds) the torrent. infoHash is 40 hex digits.
    // Returns false for a malformed hash.
    bool open(const std::string& infoHash, const std::vector<std::string>& trackers);

    // Waits for the metadata and chooses the file. Fills `idx` (the chosen
    // file), `size` and `name`. False on timeout or when there is no video.
    bool resolveFile(const std::string& infoHash, int wantIdx, const std::vector<std::string>& mustInclude,
                     std::chrono::milliseconds timeout, int& idx, std::int64_t& size, std::string& name);

    // Reads up to `len` bytes of file `idx` at `offset` into `out`, waiting
    // for the pieces. Returns the bytes read, 0 at the end, -1 on timeout or
    // when the torrent went away. `stop` aborts the wait (client left).
    long read(const std::string& infoHash, int idx, std::int64_t offset, char* out, long len,
              std::chrono::milliseconds timeout, const std::atomic<bool>* stop = nullptr);

    // A reader holds the torrent open; when the last one leaves the idle clock starts.
    void addReader(const std::string& infoHash);
    void removeReader(const std::string& infoHash);

    // Calls one peer directly (tests; a peer the person typed).
    bool connectPeer(const std::string& infoHash, const std::string& ip, int port);

    bool stats(const std::string& infoHash, TorrentStats& out);
    int listenPort() const;
    void setUpload(bool on);
    bool uploadAllowed() const;

private:
    struct Torrent
    {
        lt::torrent_handle handle;
        int fileIdx = -1;
        int readers = 0;
        std::chrono::steady_clock::time_point idleSince = std::chrono::steady_clock::now();
    };

    std::shared_ptr<Torrent> find(const std::string& infoHash);
    void alertLoop();
    void upkeepLoop();
    void prioritise(Torrent& t, int firstPiece, int lastPiece);

    EngineSettings m_settings;
    std::shared_ptr<UploadGuard> m_guard;
    std::unique_ptr<lt::session> m_session;
    std::mutex m_mutex;
    std::condition_variable m_changed; // a piece or metadata arrived
    std::map<std::string, std::shared_ptr<Torrent>> m_torrents;
    std::atomic<bool> m_quit{false};
    std::thread m_alerts;
    std::thread m_upkeep;
};

} // namespace cj
