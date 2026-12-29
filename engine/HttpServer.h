#pragma once
// A small HTTP/1.1 server on 127.0.0.1 that speaks the Stremio streaming
// server's torrent API, so any Stremio-style client (our web TV app too)
// can play from it:
//   GET|HEAD /{infoHash}/{fileIdx or -1}?tr=<tracker>&f=<must include>  bytes, Range
//   GET      /{infoHash}/{fileIdx or -1}/stats.json                      progress
//   GET      /settings, POST /settings?upload=0|1                        upload switch
//   GET      /health                                                      "ok"
// One thread per connection; a TV player opens a handful at a time.

#include <atomic>
#include <cstdint>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace cj {

class Engine;

struct Request
{
    std::string method;
    std::string path;                                  // without the query
    std::multimap<std::string, std::string> query;     // decoded
    std::map<std::string, std::string> headers;        // names lower-cased
};

// Parses the request line and headers of `head` (up to the blank line).
bool parseRequest(const std::string& head, Request& out);
std::string urlDecode(const std::string& s);
// "bytes=a-b" against a body of `size` bytes. False if absent or unusable;
// `bad` is set when present but out of range (416).
bool parseRange(const std::string& value, std::int64_t size, std::int64_t& from, std::int64_t& to, bool& bad);
std::string contentTypeFor(const std::string& fileName);

class HttpServer
{
public:
    HttpServer(Engine& engine, std::string host, int port);
    ~HttpServer();

    bool start(); // binds and starts accepting; false if the port is taken
    void stop();
    int port() const { return m_port; }

private:
    void acceptLoop();
    void serve(int fd);
    void serveStream(int fd, const Request& r, const std::string& hash, int idx, bool headOnly);
    void serveStats(int fd, const std::string& hash, int idx, const Request& r);

    Engine& m_engine;
    std::string m_host;
    int m_port;
    int m_listen = -1;
    std::atomic<bool> m_quit{false};
    std::atomic<int> m_open{0};
    std::thread m_accept;
};

} // namespace cj
