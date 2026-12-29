// cj-engine: the torrent engine as its own program. On the TV it runs next
// to the app (started by it); on a computer it is handy for tests.
//   cj-engine [--port 11470] [--host 127.0.0.1] [--cache DIR] [--upload]

#include "Engine.h"
#include "HttpServer.h"

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

namespace {
volatile std::sig_atomic_t g_quit = 0;
void onSignal(int) { g_quit = 1; }
} // namespace

int main(int argc, char** argv)
{
    cj::EngineSettings settings;
    std::string host = "127.0.0.1";
    int port = 11470;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const bool hasValue = i + 1 < argc;
        if (a == "--port" && hasValue)
            port = std::atoi(argv[++i]);
        else if (a == "--host" && hasValue)
            host = argv[++i];
        else if (a == "--cache" && hasValue)
            settings.cacheDir = argv[++i];
        else if (a == "--upload")
            settings.upload = true;
        else if (a == "--no-dht")
            settings.dht = false;
        else {
            std::fprintf(stderr, "usage: %s [--port N] [--host IP] [--cache DIR] [--upload] [--no-dht]\n", argv[0]);
            return 2;
        }
    }
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
    std::signal(SIGPIPE, SIG_IGN);

    cj::Engine engine(settings);
    cj::HttpServer server(engine, host, port);
    if (!server.start()) {
        std::fprintf(stderr, "cj-engine: cannot listen on %s:%d\n", host.c_str(), port);
        return 1;
    }
    std::printf("cj-engine listening on http://%s:%d\n", host.c_str(), server.port());
    std::fflush(stdout);
    while (!g_quit)
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    server.stop();
    return 0;
}
