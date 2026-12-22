#include <signal.h>

#include <cstdio>
#include <exception>

#include "flags.h"
#include "server.h"

namespace {

Server* g_server = nullptr;
void onSignal(int) {
  g_server->stop();
}

// "1048576", "64kb", "100mb", "2gb"
template <class T>
FlagHandlers::mapped_type intoBytes(T& out) {
  return [&out](const std::string& v) {
    std::string s = lower(v);
    int64_t unit = 1;
    const std::pair<const char*, int64_t> units[] = {
        {"kb", 1 << 10}, {"mb", 1 << 20}, {"gb", 1 << 30}};
    for (auto& [suffix, size] : units) {
      if (s.size() > 2 && s.compare(s.size() - 2, 2, suffix) == 0) {
        unit = size;
        s.resize(s.size() - 2);
        break;
      }
    }
    int64_t n;
    if (!parseInt(s, n) || n < 0 || n > INT64_MAX / unit) return false;
    out = static_cast<T>(n * unit);
    return true;
  };
}

}  // namespace

int main(int argc, char** argv) {
  try {
    Config cfg;
    parseFlags(argc, argv,
               {{"--bind", intoString(cfg.bind)},
                {"--port", intoPort(cfg.port)},
                {"--dir", intoString(cfg.dir)},
                {"--maxmemory", intoBytes(cfg.max_memory)},
                {"--aof-rewrite-min-size", intoBytes(cfg.aof_rewrite_min_size)},
                {"--replica-output-limit", intoBytes(cfg.replica_output_limit)},
                {"--repl-backlog-size",
                 [&](const std::string& v) {
                   return intoBytes(cfg.backlog_size)(v) && cfg.backlog_size > 0;
                 }},
                {"--appendonly",
                 [&](const std::string& v) {
                   cfg.aof = v == "yes";
                   return v == "yes" || v == "no";
                 }},
                {"--appendfsync",
                 [&](const std::string& v) {
                   if (v == "always")
                     cfg.fsync = FsyncPolicy::Always;
                   else if (v == "everysec")
                     cfg.fsync = FsyncPolicy::EverySec;
                   else if (v == "no")
                     cfg.fsync = FsyncPolicy::No;
                   else
                     return false;
                   return true;
                 }},
                {"--replicaof", [&](const std::string& v) {
                   return splitHostPort(v, cfg.leader_host, cfg.leader_port);
                 }}});

    Server server(cfg);
    g_server = &server;
    struct sigaction sa {};
    sa.sa_handler = onSignal;
    ::sigaction(SIGTERM, &sa, nullptr);
    ::sigaction(SIGINT, &sa, nullptr);
    server.run();
  } catch (const std::exception& e) {
    std::fprintf(stderr, "kvserver: %s\n", e.what());
    return 1;
  }
  return 0;
}
