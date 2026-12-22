#include <signal.h>

#include <cstdio>
#include <exception>

#include "flags.h"
#include "router.h"

namespace {
Router* g_router = nullptr;
void onSignal(int) {
  g_router->stop();
}
}  // namespace

int main(int argc, char** argv) {
  try {
    RouterConfig cfg;
    parseFlags(argc, argv,
               {{"--bind", intoString(cfg.bind)},
                {"--port", intoPort(cfg.port)},
                {"--vnodes",
                 [&](const std::string& v) {
                   int64_t n;
                   if (!parseInt(v, n) || n < 1 || n > 10000) return false;
                   cfg.vnodes = static_cast<int>(n);
                   return true;
                 }},
                {"--nodes", [&](const std::string& v) {
                   for (size_t start = 0; start <= v.size();) {
                     size_t comma = std::min(v.find(',', start), v.size());
                     cfg.nodes.push_back(v.substr(start, comma - start));
                     start = comma + 1;
                   }
                   return true;
                 }}});
    Router router(cfg);
    g_router = &router;
    struct sigaction sa {};
    sa.sa_handler = onSignal;
    ::sigaction(SIGTERM, &sa, nullptr);
    ::sigaction(SIGINT, &sa, nullptr);
    router.run();
  } catch (const std::exception& e) {
    std::fprintf(stderr, "kvrouter: %s\n", e.what());
    return 1;
  }
  return 0;
}
