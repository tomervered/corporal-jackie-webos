#include "HttpServer.h"

#include "Engine.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>

namespace cj {

namespace {

constexpr auto kMetadataWait = std::chrono::seconds(60);
constexpr auto kPieceWait = std::chrono::seconds(60);
constexpr int kMaxConnections = 16;

bool sendAll(int fd, const char* data, size_t len)
{
    while (len > 0) {
        const ssize_t n = ::send(fd, data, len, MSG_NOSIGNAL);
        if (n <= 0)
            return false;
        data += n;
        len -= size_t(n);
    }
    return true;
}

bool sendAll(int fd, const std::string& s) { return sendAll(fd, s.data(), s.size()); }

const char* reason(int code)
{
    switch (code) {
    case 200: return "OK";
    case 204: return "No Content";
    case 206: return "Partial Content";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 416: return "Range Not Satisfiable";
    case 503: return "Service Unavailable";
    case 504: return "Gateway Timeout";
    default: return "Error";
    }
}

// Any page may read the answers (the web app runs from file:// or another
// origin); the server only listens on 127.0.0.1, like Stremio's.
const char* kCors = "Access-Control-Allow-Origin: *\r\n"
                    "Access-Control-Allow-Headers: Range\r\n"
                    "Access-Control-Expose-Headers: Content-Length, Content-Range, Accept-Ranges\r\n";

void reply(int fd, int code, const std::string& type, const std::string& body)
{
    std::string head = "HTTP/1.1 " + std::to_string(code) + " " + reason(code) + "\r\n" + kCors +
                       "Content-Type: " + type + "\r\nContent-Length: " + std::to_string(body.size()) +
                       "\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n";
    sendAll(fd, head + body);
}

std::string jsonEscape(const std::string& s)
{
    std::string out;
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += char(c);
        } else if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\u%04x", c);
            out += buf;
        } else
            out += char(c);
    }
    return out;
}

std::vector<std::string> split(const std::string& s, char sep)
{
    std::vector<std::string> parts;
    std::string cur;
    for (char c : s) {
        if (c == sep) {
            parts.push_back(cur);
            cur.clear();
        } else
            cur += c;
    }
    parts.push_back(cur);
    return parts;
}

std::vector<std::string> values(const Request& r, const std::string& key)
{
    std::vector<std::string> out;
    auto [a, b] = r.query.equal_range(key);
    for (auto it = a; it != b; ++it)
        if (!it->second.empty())
            out.push_back(it->second);
    return out;
}

// Trackers come as "tracker:udp://…" or "dht:…" from add-ons, or bare.
std::vector<std::string> trackersOf(const Request& r)
{
    std::vector<std::string> out;
    for (std::string t : values(r, "tr")) {
        if (t.rfind("tracker:", 0) == 0)
            t = t.substr(8);
        if (t.rfind("dht:", 0) == 0)
            continue;
        out.push_back(t);
    }
    return out;
}

bool parseIdx(const std::string& s, int& idx)
{
    if (s.empty() || s.size() > 6)
        return false;
    size_t i = s[0] == '-' ? 1 : 0;
    if (i == s.size())
        return false;
    for (size_t j = i; j < s.size(); ++j)
        if (!std::isdigit(static_cast<unsigned char>(s[j])))
            return false;
    idx = std::stoi(s);
    return idx >= -1;
}

} // namespace

std::string urlDecode(const std::string& s)
{
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '+')
            out += ' ';
        else if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
                 std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            out += char(std::stoi(s.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else
            out += s[i];
    }
    return out;
}

bool parseRequest(const std::string& head, Request& out)
{
    const size_t lineEnd = head.find("\r\n");
    const std::string line = head.substr(0, lineEnd);
    const size_t a = line.find(' ');
    const size_t b = a == std::string::npos ? a : line.find(' ', a + 1);
    if (a == std::string::npos || b == std::string::npos)
        return false;
    out.method = line.substr(0, a);
    const std::string target = line.substr(a + 1, b - a - 1);
    if (target.empty() || target[0] != '/')
        return false;
    const size_t q = target.find('?');
    out.path = target.substr(0, q);
    if (q != std::string::npos) {
        for (const std::string& pair : split(target.substr(q + 1), '&')) {
            if (pair.empty())
                continue;
            const size_t eq = pair.find('=');
            out.query.emplace(urlDecode(pair.substr(0, eq)), eq == std::string::npos ? "" : urlDecode(pair.substr(eq + 1)));
        }
    }
    size_t pos = lineEnd == std::string::npos ? head.size() : lineEnd + 2;
    while (pos < head.size()) {
        const size_t end = head.find("\r\n", pos);
        const std::string h = head.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        if (h.empty())
            break;
        const size_t colon = h.find(':');
        if (colon != std::string::npos) {
            std::string name = h.substr(0, colon);
            for (char& c : name)
                c = char(std::tolower(static_cast<unsigned char>(c)));
            size_t v = colon + 1;
            while (v < h.size() && h[v] == ' ')
                ++v;
            out.headers[name] = h.substr(v);
        }
        if (end == std::string::npos)
            break;
        pos = end + 2;
    }
    return true;
}

bool parseRange(const std::string& value, std::int64_t size, std::int64_t& from, std::int64_t& to, bool& bad)
{
    bad = false;
    if (value.rfind("bytes=", 0) != 0 || value.find(',') != std::string::npos)
        return false;
    const std::string spec = value.substr(6);
    const size_t dash = spec.find('-');
    if (dash == std::string::npos)
        return false;
    const std::string a = spec.substr(0, dash), b = spec.substr(dash + 1);
    auto num = [](const std::string& s, std::int64_t& n) {
        if (s.empty() || s.size() > 18)
            return false;
        for (char c : s)
            if (!std::isdigit(static_cast<unsigned char>(c)))
                return false;
        n = std::stoll(s);
        return true;
    };
    std::int64_t x = 0, y = 0;
    if (a.empty()) { // last y bytes
        if (!num(b, y) || y == 0) {
            bad = true;
            return false;
        }
        from = std::max<std::int64_t>(0, size - y);
        to = size - 1;
        return true;
    }
    if (!num(a, x))
        return false;
    if (x >= size) {
        bad = true;
        return false;
    }
    from = x;
    to = b.empty() || !num(b, y) ? size - 1 : std::min(y, size - 1);
    if (to < from) {
        bad = true;
        return false;
    }
    return true;
}

std::string contentTypeFor(const std::string& fileName)
{
    std::string n = fileName;
    for (char& c : n)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    auto ends = [&](const char* ext) {
        const size_t l = std::strlen(ext);
        return n.size() >= l && n.compare(n.size() - l, l, ext) == 0;
    };
    if (ends(".mp4") || ends(".m4v")) return "video/mp4";
    if (ends(".mkv")) return "video/x-matroska";
    if (ends(".webm")) return "video/webm";
    if (ends(".mov")) return "video/quicktime";
    if (ends(".avi")) return "video/x-msvideo";
    if (ends(".ts") || ends(".m2ts")) return "video/mp2t";
    if (ends(".wmv")) return "video/x-ms-wmv";
    if (ends(".mpg") || ends(".mpeg")) return "video/mpeg";
    return "application/octet-stream";
}

HttpServer::HttpServer(Engine& engine, std::string host, int port) : m_engine(engine), m_host(std::move(host)), m_port(port) {}

HttpServer::~HttpServer() { stop(); }

bool HttpServer::start()
{
    m_listen = ::socket(AF_INET, SOCK_STREAM, 0);
    if (m_listen < 0)
        return false;
    int yes = 1;
    ::setsockopt(m_listen, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(uint16_t(m_port));
    if (::inet_pton(AF_INET, m_host.c_str(), &addr.sin_addr) != 1 ||
        ::bind(m_listen, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || ::listen(m_listen, 16) != 0) {
        ::close(m_listen);
        m_listen = -1;
        return false;
    }
    socklen_t len = sizeof addr;
    ::getsockname(m_listen, reinterpret_cast<sockaddr*>(&addr), &len);
    m_port = ntohs(addr.sin_port);
    m_accept = std::thread([this] { acceptLoop(); });
    return true;
}

void HttpServer::stop()
{
    if (m_quit.exchange(true))
        return;
    if (m_listen >= 0) {
        ::shutdown(m_listen, SHUT_RDWR);
        ::close(m_listen);
    }
    if (m_accept.joinable())
        m_accept.join();
    while (m_open.load() > 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
}

void HttpServer::acceptLoop()
{
    while (!m_quit) {
        const int fd = ::accept(m_listen, nullptr, nullptr);
        if (fd < 0) {
            if (m_quit)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }
        if (m_open.load() >= kMaxConnections) {
            reply(fd, 503, "text/plain", "busy");
            ::close(fd);
            continue;
        }
        ++m_open;
        std::thread([this, fd] {
            serve(fd);
            ::close(fd);
            --m_open;
        }).detach();
    }
}

void HttpServer::serve(int fd)
{
    timeval tv{15, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    std::string head;
    char buf[2048];
    while (head.find("\r\n\r\n") == std::string::npos) {
        const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
        if (n <= 0 || head.size() > 16384)
            return;
        head.append(buf, size_t(n));
    }
    Request r;
    if (!parseRequest(head, r)) {
        reply(fd, 400, "text/plain", "bad request");
        return;
    }
    if (r.method == "OPTIONS") {
        reply(fd, 204, "text/plain", "");
        return;
    }
    if (r.path == "/health") {
        reply(fd, 200, "text/plain", "ok");
        return;
    }
    if (r.path == "/settings") {
        if (r.method == "POST") {
            const auto up = values(r, "upload");
            if (!up.empty())
                m_engine.setUpload(up.back() == "1" || up.back() == "true");
        }
        reply(fd, 200, "application/json", std::string("{\"upload\":") + (m_engine.uploadAllowed() ? "true" : "false") + "}");
        return;
    }
    std::vector<std::string> parts = split(r.path.substr(1), '/');
    int idx = -1;
    if (parts.size() >= 2 && parseIdx(parts[1], idx)) {
        const std::string& hash = parts[0];
        if (parts.size() == 3 && parts[2] == "stats.json")
            return serveStats(fd, hash, idx, r);
        if (parts.size() == 2) {
            if (r.method != "GET" && r.method != "HEAD") {
                reply(fd, 405, "text/plain", "method not allowed");
                return;
            }
            return serveStream(fd, r, hash, idx, r.method == "HEAD");
        }
    }
    reply(fd, 404, "text/plain", "not found");
}

void HttpServer::serveStats(int fd, const std::string& hash, int idx, const Request& r)
{
    TorrentStats st;
    if (!m_engine.stats(hash, st)) {
        // Not opened yet (stats asked before the video): open it now, as Stremio does.
        if (!m_engine.open(hash, trackersOf(r))) {
            reply(fd, 404, "application/json", "{}");
            return;
        }
        m_engine.stats(hash, st);
    }
    (void)idx;
    std::string body = "{\"name\":\"" + jsonEscape(st.name) + "\",\"peers\":" + std::to_string(st.peers) +
                       ",\"unchoked\":" + std::to_string(st.seeds) + ",\"downloadSpeed\":" + std::to_string(st.downloadSpeed) +
                       ",\"uploadSpeed\":" + std::to_string(st.uploadSpeed) + ",\"downloaded\":" + std::to_string(st.downloaded) +
                       ",\"streamProgress\":" + std::to_string(st.progress) + ",\"hasMetadata\":" + (st.hasMetadata ? "true" : "false") +
                       ",\"streamName\":\"" + jsonEscape(st.fileName) + "\",\"streamLen\":" + std::to_string(st.fileSize) +
                       ",\"fileIdx\":" + std::to_string(st.fileIdx) + "}";
    reply(fd, 200, "application/json", body);
}

void HttpServer::serveStream(int fd, const Request& r, const std::string& hash, int wantIdx, bool headOnly)
{
    if (!m_engine.open(hash, trackersOf(r))) {
        reply(fd, 400, "text/plain", "bad info hash");
        return;
    }
    // Holds the torrent open while this reply runs.
    struct Reader
    {
        Engine& e;
        std::string h;
        Reader(Engine& en, std::string ha) : e(en), h(std::move(ha)) { e.addReader(h); }
        ~Reader() { e.removeReader(h); }
    } reader(m_engine, hash);

    int idx = -1;
    std::int64_t size = 0;
    std::string name;
    if (!m_engine.resolveFile(hash, wantIdx, values(r, "f"), kMetadataWait, idx, size, name)) {
        reply(fd, 504, "text/plain", "no metadata or no video file");
        return;
    }
    std::int64_t from = 0, to = size - 1;
    bool bad = false;
    const auto range = r.headers.find("range");
    const bool partial = range != r.headers.end() && parseRange(range->second, size, from, to, bad);
    if (bad) {
        sendAll(fd, std::string("HTTP/1.1 416 Range Not Satisfiable\r\n") + kCors + "Content-Range: bytes */" +
                        std::to_string(size) + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        return;
    }
    const std::int64_t length = size == 0 ? 0 : to - from + 1;
    std::string head = std::string("HTTP/1.1 ") + (partial ? "206 Partial Content" : "200 OK") + "\r\n" + kCors +
                       "Content-Type: " + contentTypeFor(name) + "\r\nAccept-Ranges: bytes\r\nContent-Length: " +
                       std::to_string(length) + "\r\n";
    if (partial)
        head += "Content-Range: bytes " + std::to_string(from) + "-" + std::to_string(to) + "/" + std::to_string(size) + "\r\n";
    head += "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
    if (!sendAll(fd, head) || headOnly || length == 0)
        return;

    // A client that hangs up (seek) is seen at the next send.
    std::atomic<bool> gone{false};
    std::vector<char> chunk(256 * 1024);
    std::int64_t at = from;
    while (at <= to && !m_quit) {
        const long want = long(std::min<std::int64_t>(std::int64_t(chunk.size()), to - at + 1));
        const long got = m_engine.read(hash, idx, at, chunk.data(), want, kPieceWait, &gone);
        if (got <= 0)
            return; // timeout or gone: the client sees a short body and retries
        if (!sendAll(fd, chunk.data(), size_t(got)))
            return;
        at += got;
    }
}

} // namespace cj
