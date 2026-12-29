#include "Engine.h"

#include "UploadGuard.h"

#include <libtorrent/address.hpp>
#include <libtorrent/alert_types.hpp>
#include <libtorrent/magnet_uri.hpp>
#include <libtorrent/torrent_info.hpp>
#include <libtorrent/torrent_status.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace cj {

namespace {

bool isHex40(const std::string& s)
{
    if (s.size() != 40)
        return false;
    for (char c : s)
        if (!std::isxdigit(static_cast<unsigned char>(c)))
            return false;
    return true;
}

std::string lower(std::string s)
{
    for (char& c : s)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool isVideo(const std::string& path)
{
    static const char* kinds[] = {".mp4", ".m4v", ".mkv", ".webm", ".mov", ".avi", ".ts", ".m2ts", ".wmv", ".flv", ".mpg", ".mpeg"};
    const std::string p = lower(path);
    for (const char* k : kinds) {
        const std::string ext(k);
        if (p.size() >= ext.size() && p.compare(p.size() - ext.size(), ext.size(), ext) == 0)
            return true;
    }
    return false;
}

std::string uri(const std::string& s)
{
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
            out += char(c);
        else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

} // namespace

int pickFile(const std::vector<std::pair<std::string, std::int64_t>>& files, int fileIdx,
             const std::vector<std::string>& mustInclude)
{
    if (fileIdx >= 0 && fileIdx < int(files.size()))
        return fileIdx;
    int best = -1;
    for (int i = 0; i < int(files.size()); ++i) {
        const std::string path = lower(files[i].first);
        if (!isVideo(path))
            continue;
        bool all = true;
        for (const std::string& m : mustInclude)
            all = all && path.find(lower(m)) != std::string::npos;
        if (!all)
            continue;
        if (best < 0 || files[i].second > files[best].second)
            best = i;
    }
    return best;
}

Engine::Engine(EngineSettings s) : m_settings(std::move(s)), m_guard(std::make_shared<UploadGuard>(m_settings.upload))
{
    ::mkdir(m_settings.cacheDir.c_str(), 0700);
    lt::settings_pack pack;
    pack.set_str(lt::settings_pack::user_agent, "CorporalJackie-webOS/0.1 libtorrent/" LIBTORRENT_VERSION);
    const std::string port = std::to_string(m_settings.listenPort);
    pack.set_str(lt::settings_pack::listen_interfaces, "0.0.0.0:" + port + ",[::]:" + port);
    pack.set_bool(lt::settings_pack::enable_dht, m_settings.dht);
    pack.set_bool(lt::settings_pack::enable_lsd, true);
    pack.set_bool(lt::settings_pack::enable_upnp, false);
    pack.set_bool(lt::settings_pack::enable_natpmp, false);
    // Like the desktop engine: call peers over TCP; outgoing uTP stalled more
    // in the desktop benchmark. Peers may still call us over uTP.
    pack.set_bool(lt::settings_pack::enable_outgoing_utp, false);
    pack.set_int(lt::settings_pack::connections_limit, m_settings.connectionsLimit);
    pack.set_int(lt::settings_pack::alert_mask, lt::alert_category::status | lt::alert_category::error | lt::alert_category::piece_progress);
    // A TV has little memory: keep libtorrent's own buffers small.
    pack.set_int(lt::settings_pack::max_queued_disk_bytes, 4 << 20);
    pack.set_int(lt::settings_pack::send_buffer_watermark, 1 << 20);
    UploadGuard::apply(pack, m_settings.upload);
    lt::session_params params(std::move(pack));
    m_session = std::make_unique<lt::session>(std::move(params));
    m_session->add_extension(m_guard);
    m_alerts = std::thread([this] { alertLoop(); });
    m_upkeep = std::thread([this] { upkeepLoop(); });
}

Engine::~Engine()
{
    m_quit = true;
    m_changed.notify_all();
    if (m_alerts.joinable())
        m_alerts.join();
    if (m_upkeep.joinable())
        m_upkeep.join();
    std::lock_guard lock(m_mutex);
    for (auto& [hash, t] : m_torrents)
        m_session->remove_torrent(t->handle, lt::session::delete_files);
    m_torrents.clear();
}

std::shared_ptr<Engine::Torrent> Engine::find(const std::string& infoHash)
{
    std::lock_guard lock(m_mutex);
    auto it = m_torrents.find(lower(infoHash));
    return it == m_torrents.end() ? nullptr : it->second;
}

bool Engine::open(const std::string& infoHashIn, const std::vector<std::string>& trackers)
{
    if (!isHex40(infoHashIn))
        return false;
    const std::string infoHash = lower(infoHashIn);
    {
        std::lock_guard lock(m_mutex);
        if (m_torrents.count(infoHash))
            return true;
    }
    std::string magnet = "magnet:?xt=urn:btih:" + infoHash;
    for (const std::string& t : trackers)
        magnet += "&tr=" + uri(t);
    lt::error_code ec;
    lt::add_torrent_params p = lt::parse_magnet_uri(magnet, ec);
    if (ec)
        return false;
    p.save_path = m_settings.cacheDir;
    // Nothing is fetched until a file is chosen.
    p.flags |= lt::torrent_flags::default_dont_download;
    // Not queued: a stream starts at once.
    p.flags &= ~(lt::torrent_flags::auto_managed | lt::torrent_flags::paused);
    auto t = std::make_shared<Torrent>();
    t->handle = m_session->add_torrent(std::move(p), ec);
    if (ec)
        return false;
    std::lock_guard lock(m_mutex);
    m_torrents[infoHash] = t;
    return true;
}

bool Engine::resolveFile(const std::string& infoHash, int wantIdx, const std::vector<std::string>& mustInclude,
                         std::chrono::milliseconds timeout, int& idx, std::int64_t& size, std::string& name)
{
    auto t = find(infoHash);
    if (!t)
        return false;
    const auto until = std::chrono::steady_clock::now() + timeout;
    std::shared_ptr<const lt::torrent_info> info;
    {
        std::unique_lock lock(m_mutex);
        while (!(info = t->handle.torrent_file())) {
            if (m_quit || std::chrono::steady_clock::now() >= until)
                return false;
            m_changed.wait_for(lock, std::chrono::milliseconds(250));
        }
    }
    const lt::file_storage& fs = info->files();
    std::vector<std::pair<std::string, std::int64_t>> files;
    for (lt::file_index_t i{0}; i < fs.end_file(); ++i)
        files.emplace_back(fs.file_path(i), fs.file_size(i));
    const int chosen = pickFile(files, wantIdx, mustInclude);
    if (chosen < 0)
        return false;
    idx = chosen;
    size = files[chosen].second;
    name = files[chosen].first;
    std::lock_guard lock(m_mutex);
    if (t->fileIdx != chosen) {
        t->fileIdx = chosen;
        std::vector<lt::download_priority_t> prio(files.size(), lt::dont_download);
        prio[chosen] = lt::default_priority;
        t->handle.prioritize_files(prio);
    }
    return true;
}

// The pieces right after the reader get deadlines, nearest first; the rest
// of the file keeps normal priority so the download never idles.
void Engine::prioritise(Torrent& t, int firstPiece, int lastPiece)
{
    for (int p = firstPiece, n = 0; p <= lastPiece; ++p, ++n) {
        const lt::piece_index_t pi{p};
        if (!t.handle.have_piece(pi))
            t.handle.set_piece_deadline(pi, 400 + 150 * n);
    }
}

long Engine::read(const std::string& infoHash, int idx, std::int64_t offset, char* out, long len,
                  std::chrono::milliseconds timeout, const std::atomic<bool>* stop)
{
    auto t = find(infoHash);
    if (!t)
        return -1;
    auto info = t->handle.torrent_file();
    if (!info || idx < 0 || idx >= info->num_files())
        return -1;
    const lt::file_storage& fs = info->files();
    const lt::file_index_t fi{idx};
    const std::int64_t fileSize = fs.file_size(fi);
    if (offset >= fileSize)
        return 0;
    const int pieceLen = info->piece_length();
    // Read at most to the end of the piece that holds `offset`.
    const lt::peer_request at = info->map_file(fi, offset, 1);
    const std::int64_t leftInPiece = std::int64_t(pieceLen) - at.start;
    const long want = long(std::min<std::int64_t>({std::int64_t(len), leftInPiece, fileSize - offset}));
    const int piece = int(static_cast<int>(at.piece));
    const lt::peer_request last = info->map_file(fi, fileSize - 1, 1);
    const int fileLast = int(static_cast<int>(last.piece));
    const int ahead = int(std::max<std::int64_t>(4, m_settings.readAheadBytes / pieceLen));
    prioritise(*t, piece, std::min(fileLast, piece + ahead));

    const auto until = std::chrono::steady_clock::now() + timeout;
    {
        std::unique_lock lock(m_mutex);
        while (!t->handle.have_piece(lt::piece_index_t{piece})) {
            if (m_quit || (stop && stop->load()))
                return -1;
            m_changed.wait_for(lock, std::chrono::milliseconds(250));
            if (std::chrono::steady_clock::now() >= until)
                return -1;
        }
    }
    const std::string path = m_settings.cacheDir + "/" + fs.file_path(fi);
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0)
        return -1;
    const long got = long(::pread(fd, out, size_t(want), off_t(offset)));
    ::close(fd);
    return got;
}

bool Engine::connectPeer(const std::string& infoHash, const std::string& ip, int port)
{
    auto t = find(infoHash);
    if (!t)
        return false;
    lt::error_code ec;
    const auto addr = lt::make_address(ip, ec);
    if (ec)
        return false;
    t->handle.connect_peer(lt::tcp::endpoint(addr, std::uint16_t(port)));
    return true;
}

void Engine::addReader(const std::string& infoHash)
{
    if (auto t = find(infoHash)) {
        std::lock_guard lock(m_mutex);
        ++t->readers;
    }
}

void Engine::removeReader(const std::string& infoHash)
{
    if (auto t = find(infoHash)) {
        std::lock_guard lock(m_mutex);
        if (--t->readers <= 0) {
            t->readers = 0;
            t->idleSince = std::chrono::steady_clock::now();
        }
    }
}

bool Engine::stats(const std::string& infoHash, TorrentStats& out)
{
    auto t = find(infoHash);
    if (!t)
        return false;
    const lt::torrent_status st = t->handle.status();
    out.peers = st.num_peers;
    out.seeds = st.num_seeds;
    out.downloadSpeed = st.download_payload_rate;
    out.uploadSpeed = st.upload_payload_rate;
    out.downloaded = st.total_wanted_done;
    out.progress = st.progress;
    out.hasMetadata = st.has_metadata;
    out.name = st.name;
    std::lock_guard lock(m_mutex);
    out.fileIdx = t->fileIdx;
    if (auto info = t->handle.torrent_file(); info && t->fileIdx >= 0) {
        out.fileName = info->files().file_path(lt::file_index_t{t->fileIdx});
        out.fileSize = info->files().file_size(lt::file_index_t{t->fileIdx});
    }
    return true;
}

int Engine::listenPort() const
{
    return m_session->listen_port();
}

void Engine::setUpload(bool on)
{
    if (!on)
        m_guard->setAllowed(false);
    lt::settings_pack pack;
    UploadGuard::apply(pack, on);
    m_session->apply_settings(std::move(pack));
    m_guard->setAllowed(on);
}

bool Engine::uploadAllowed() const
{
    return m_guard->allowed();
}

void Engine::alertLoop()
{
    std::vector<lt::alert*> alerts;
    while (!m_quit) {
        m_session->wait_for_alert(std::chrono::milliseconds(250));
        m_session->pop_alerts(&alerts);
        bool changed = false;
        for (lt::alert* a : alerts) {
            if (lt::alert_cast<lt::piece_finished_alert>(a) || lt::alert_cast<lt::metadata_received_alert>(a) ||
                lt::alert_cast<lt::torrent_finished_alert>(a) || lt::alert_cast<lt::add_torrent_alert>(a))
                changed = true;
            else if (auto* e = lt::alert_cast<lt::torrent_error_alert>(a))
                std::fprintf(stderr, "torrent error: %s\n", e->message().c_str());
        }
        if (changed) {
            std::lock_guard lock(m_mutex);
            m_changed.notify_all();
        }
    }
}

// Removes torrents nobody has read for a while, with their files: the TV's
// storage is small, and nothing is kept after watching.
void Engine::upkeepLoop()
{
    while (!m_quit) {
        std::unique_lock lock(m_mutex);
        m_changed.wait_for(lock, std::chrono::seconds(5));
        const auto now = std::chrono::steady_clock::now();
        for (auto it = m_torrents.begin(); it != m_torrents.end();) {
            if (it->second->readers == 0 && now - it->second->idleSince > m_settings.idleRemove) {
                m_session->remove_torrent(it->second->handle, lt::session::delete_files);
                it = m_torrents.erase(it);
            } else
                ++it;
        }
    }
}

} // namespace cj
