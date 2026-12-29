// Engine tests: the small parsers, then a real stream. A seeder session on
// 127.0.0.1 shares a made-up video; the engine fetches it and the test reads
// byte ranges over HTTP, as a TV's player would, and checks every byte.

#include "Engine.h"
#include "HttpServer.h"

#include <libtorrent/alert_types.hpp>
#include <libtorrent/create_torrent.hpp>
#include <libtorrent/session.hpp>
#include <libtorrent/torrent_info.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failed = 0;
int g_passed = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (cond)                                                                \
            ++g_passed;                                                          \
        else {                                                                   \
            ++g_failed;                                                          \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                        \
    } while (0)

void testPickFile()
{
    using Files = std::vector<std::pair<std::string, std::int64_t>>;
    const Files files = {{"Show/sample.mkv", 50}, {"Show/S01E01.mkv", 900}, {"Show/S01E02.mkv", 950}, {"Show/readme.txt", 5000}};
    CHECK(cj::pickFile(files, 1, {}) == 1);
    CHECK(cj::pickFile(files, -1, {}) == 2);            // biggest video, not the text file
    CHECK(cj::pickFile(files, -1, {"s01e01"}) == 1);    // case ignored
    CHECK(cj::pickFile(files, -1, {"S02"}) == -1);
    CHECK(cj::pickFile(files, 9, {}) == 2);             // index out of range: by size
    CHECK(cj::pickFile({{"a.txt", 1}}, -1, {}) == -1);
}

void testParsers()
{
    std::int64_t a = 0, b = 0;
    bool bad = false;
    CHECK(cj::parseRange("bytes=0-", 100, a, b, bad) && a == 0 && b == 99);
    CHECK(cj::parseRange("bytes=10-19", 100, a, b, bad) && a == 10 && b == 19);
    CHECK(cj::parseRange("bytes=90-500", 100, a, b, bad) && a == 90 && b == 99);
    CHECK(cj::parseRange("bytes=-10", 100, a, b, bad) && a == 90 && b == 99);
    CHECK(!cj::parseRange("bytes=100-", 100, a, b, bad) && bad);
    CHECK(!cj::parseRange("bytes=5-2", 100, a, b, bad) && bad);
    CHECK(!cj::parseRange("bytes=0-1,5-6", 100, a, b, bad) && !bad); // multi-range: whole body
    CHECK(!cj::parseRange("items=0-1", 100, a, b, bad) && !bad);

    CHECK(cj::urlDecode("udp%3A%2F%2Fx%3A80") == "udp://x:80");
    CHECK(cj::urlDecode("a+b%2") == "a b%2");

    cj::Request r;
    CHECK(cj::parseRequest("GET /abc/-1?tr=tracker%3Audp%3A%2F%2Fx&f=S01E02&tr=y HTTP/1.1\r\nRange: bytes=0-\r\nHost: h\r\n\r\n", r));
    CHECK(r.method == "GET" && r.path == "/abc/-1");
    CHECK(r.query.count("tr") == 2 && r.query.find("f")->second == "S01E02");
    CHECK(r.headers["range"] == "bytes=0-" && r.headers["host"] == "h");
    CHECK(!cj::parseRequest("GARBAGE\r\n\r\n", r));

    CHECK(cj::contentTypeFor("A.MKV") == "video/x-matroska");
    CHECK(cj::contentTypeFor("a.mp4") == "video/mp4");
}

// --- the end-to-end stream ---

struct Http
{
    int status = 0;
    std::string head;
    std::string body;
};

Http get(int port, const std::string& path, const std::string& extra = "", const std::string& method = "GET")
{
    Http out;
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(uint16_t(port));
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
        ::close(fd);
        return out;
    }
    const std::string req = method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + extra + "\r\n";
    ::send(fd, req.data(), req.size(), MSG_NOSIGNAL);
    std::string all;
    char buf[65536];
    ssize_t n;
    while ((n = ::recv(fd, buf, sizeof buf, 0)) > 0)
        all.append(buf, size_t(n));
    ::close(fd);
    const size_t end = all.find("\r\n\r\n");
    if (end == std::string::npos)
        return out;
    out.head = all.substr(0, end);
    out.body = all.substr(end + 4);
    if (out.head.size() > 12)
        out.status = std::atoi(out.head.c_str() + 9);
    return out;
}

std::string makeTempDir(const char* name)
{
    std::string t = std::string(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") + "/" + name + "-XXXXXX";
    std::vector<char> buf(t.begin(), t.end());
    buf.push_back('\0');
    return ::mkdtemp(buf.data());
}

void testStream()
{
    // A 6 MB "video" and a small text file, in one torrent.
    const std::string seedDir = makeTempDir("cj-seed");
    ::mkdir((seedDir + "/Film").c_str(), 0700);
    std::string video(6 * 1024 * 1024 + 12345, '\0');
    std::mt19937 rng(7);
    for (char& c : video)
        c = char(rng());
    std::ofstream(seedDir + "/Film/film.mp4", std::ios::binary).write(video.data(), std::streamsize(video.size()));
    std::ofstream(seedDir + "/Film/notes.txt") << "not the video";

    lt::file_storage fs;
    lt::add_files(fs, seedDir + "/Film");
    lt::create_torrent ct(fs, 64 * 1024);
    lt::set_piece_hashes(ct, seedDir);
    std::vector<char> encoded;
    lt::bencode(std::back_inserter(encoded), ct.generate());
    auto info = std::make_shared<lt::torrent_info>(encoded, lt::from_span);
    std::ostringstream hex;
    hex << info->info_hashes().get_best();
    const std::string hash = hex.str();

    lt::settings_pack sp;
    sp.set_str(lt::settings_pack::listen_interfaces, "127.0.0.1:0");
    sp.set_bool(lt::settings_pack::enable_dht, false);
    sp.set_bool(lt::settings_pack::enable_lsd, false);
    sp.set_bool(lt::settings_pack::enable_upnp, false);
    sp.set_bool(lt::settings_pack::enable_natpmp, false);
    sp.set_int(lt::settings_pack::alert_mask, 0);
    lt::session seeder(sp);
    lt::add_torrent_params p;
    p.ti = info;
    p.save_path = seedDir;
    p.flags |= lt::torrent_flags::seed_mode;
    seeder.add_torrent(p);
    const int seedPort = seeder.listen_port();

    cj::EngineSettings es;
    es.cacheDir = makeTempDir("cj-cache");
    es.dht = false;
    cj::Engine engine(es);
    cj::HttpServer server(engine, "127.0.0.1", 0);
    CHECK(server.start());
    const int port = server.port();

    CHECK(get(port, "/health").body == "ok");
    CHECK(get(port, "/nothex/0").status == 400);
    CHECK(get(port, "/" + hash + "/0", "", "POST").status == 405);

    CHECK(engine.open(hash, {}));
    CHECK(engine.connectPeer(hash, "127.0.0.1", seedPort));

    // The player's first request: a range from the middle, then the start.
    const std::int64_t from = 3 * 1024 * 1024 + 777;
    Http mid = get(port, "/" + hash + "/-1?f=film", "Range: bytes=" + std::to_string(from) + "-" + std::to_string(from + 199999) + "\r\n");
    CHECK(mid.status == 206);
    CHECK(mid.head.find("Content-Type: video/mp4") != std::string::npos);
    CHECK(mid.head.find("Content-Range: bytes " + std::to_string(from) + "-" + std::to_string(from + 199999) + "/" +
                        std::to_string(video.size())) != std::string::npos);
    CHECK(mid.body == video.substr(size_t(from), 200000));

    Http whole = get(port, "/" + hash + "/-1");
    CHECK(whole.status == 200);
    CHECK(whole.body.size() == video.size() && whole.body == video);

    Http tail = get(port, "/" + hash + "/-1", "Range: bytes=-100\r\n");
    CHECK(tail.status == 206 && tail.body == video.substr(video.size() - 100));

    Http head = get(port, "/" + hash + "/-1", "Range: bytes=0-9\r\n", "HEAD");
    CHECK(head.status == 206 && head.body.empty());

    CHECK(get(port, "/" + hash + "/-1", "Range: bytes=999999999-\r\n").status == 416);

    Http stats = get(port, "/" + hash + "/-1/stats.json");
    CHECK(stats.status == 200);
    CHECK(stats.body.find("\"streamName\":\"Film/film.mp4\"") != std::string::npos);
    CHECK(stats.body.find("\"hasMetadata\":true") != std::string::npos);
    CHECK(stats.head.find("Access-Control-Allow-Origin: *") != std::string::npos);

    // Uploads stay off: the seeder got nothing from us.
    cj::TorrentStats st;
    CHECK(engine.stats(hash, st) && st.uploadSpeed == 0);
    CHECK(get(port, "/settings").body == "{\"upload\":false}");
    CHECK(get(port, "/settings?upload=1", "", "POST").body == "{\"upload\":true}");
    CHECK(get(port, "/settings?upload=0", "", "POST").body == "{\"upload\":false}");

    server.stop();
    if (std::system(("rm -rf '" + seedDir + "' '" + es.cacheDir + "'").c_str()) != 0)
        std::fprintf(stderr, "could not remove test folders\n");
}

} // namespace

int main()
{
    testPickFile();
    testParsers();
    testStream();
    std::printf("%d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
