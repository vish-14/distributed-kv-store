#include "commands.h"

#include <climits>
#include <stdexcept>
#include <unordered_map>

namespace {

constexpr const char* kNotInt = "ERR value is not an integer or out of range";
constexpr const char* kSyntax = "ERR syntax error";

// Turns "<n> seconds from now" and friends into an absolute time in ms.
bool absoluteTime(int64_t n, bool seconds, int64_t base_ms, int64_t& at_ms) {
  return !(seconds && __builtin_mul_overflow(n, int64_t{1000}, &n)) &&
         !__builtin_add_overflow(n, base_ms, &at_ms);
}

void ping(CommandContext& c) {
  if (c.args.size() > 2)
    return replyError(c.out, "ERR wrong number of arguments for 'ping' command");
  if (c.args.size() == 2) return replyBulk(c.out, c.args[1]);
  replySimple(c.out, "PONG");
}

void echo(CommandContext& c) {
  replyBulk(c.out, c.args[1]);
}

void get(CommandContext& c) {
  Entry* e = c.store.lookup(c.args[1], c.now_ms);
  if (!e) return replyNil(c.out);
  c.store.touch(e);
  replyBulk(c.out, e->value);
}

// SET key value [NX|XX] [EX s|PX ms|EXAT s|PXAT ms]
void set(CommandContext& c) {
  bool nx = false, xx = false;
  int64_t expire_at = 0;
  for (size_t i = 3; i < c.args.size(); ++i) {
    std::string opt = lower(c.args[i]);
    if (opt == "nx" && !xx) {
      nx = true;
    } else if (opt == "xx" && !nx) {
      xx = true;
    } else if ((opt == "ex" || opt == "px" || opt == "exat" || opt == "pxat") && expire_at == 0 &&
               i + 1 < c.args.size()) {
      int64_t n;
      if (!parseInt(c.args[++i], n)) return replyError(c.out, kNotInt);
      bool seconds = opt[0] == 'e';
      int64_t base = opt.size() == 2 ? c.now_ms : 0;
      if (n <= 0 || !absoluteTime(n, seconds, base, expire_at)) {
        return replyError(c.out, "ERR invalid expire time in 'set' command");
      }
    } else {
      return replyError(c.out, kSyntax);
    }
  }

  const std::string& key = c.args[1];
  // Replayed writes (now_ms = 0) were already accepted once, so the limit does not apply.
  if (c.now_ms != 0 && !c.store.canFit(key, c.args[2])) {
    return replyError(c.out, "OOM command not allowed when used memory > 'maxmemory'.");
  }
  if (nx || xx) {
    bool exists = c.store.lookup(key, c.now_ms) != nullptr;
    if (exists == nx) return replyNil(c.out);
  }
  Entry* e = c.store.set(key, c.args[2]);
  c.effect = {"SET", key, c.args[2]};
  if (expire_at != 0) {
    c.store.setExpiry(e, expire_at);
    c.effect.push_back("PXAT");
    c.effect.push_back(std::to_string(expire_at));
  }
  replySimple(c.out, "OK");
}

void del(CommandContext& c) {
  c.effect = {"DEL"};
  for (size_t i = 1; i < c.args.size(); ++i) {
    if (Entry* e = c.store.lookup(c.args[i], c.now_ms)) {
      c.store.remove(e);
      c.effect.push_back(c.args[i]);
    }
  }
  replyInt(c.out, static_cast<int64_t>(c.effect.size()) - 1);
  if (c.effect.size() == 1) c.effect.clear();
}

void exists(CommandContext& c) {
  int64_t n = 0;
  for (size_t i = 1; i < c.args.size(); ++i) n += c.store.lookup(c.args[i], c.now_ms) != nullptr;
  replyInt(c.out, n);
}

void incr(CommandContext& c) {
  Entry* e = c.store.lookup(c.args[1], c.now_ms);
  int64_t n = 0;
  if (e && !parseInt(e->value, n)) return replyError(c.out, kNotInt);
  if (n == INT64_MAX) return replyError(c.out, "ERR increment or decrement would overflow");
  ++n;
  if (e) {
    c.store.setValue(e, std::to_string(n));  // keeps the expiry, unlike SET
    c.store.touch(e);
  } else {
    c.store.set(c.args[1], std::to_string(n));
  }
  c.effect = {"INCR", c.args[1]};
  replyInt(c.out, n);
}

void expireGeneric(CommandContext& c, bool seconds, int64_t base_ms) {
  int64_t n, at_ms;
  if (!parseInt(c.args[2], n)) return replyError(c.out, kNotInt);
  if (!absoluteTime(n, seconds, base_ms, at_ms)) {
    return replyError(c.out, "ERR invalid expire time in '" + lower(c.args[0]) + "' command");
  }
  Entry* e = c.store.lookup(c.args[1], c.now_ms);
  if (!e) return replyInt(c.out, 0);
  if (at_ms <= c.now_ms) {
    c.store.remove(e);
    c.effect = {"DEL", c.args[1]};
  } else {
    c.store.setExpiry(e, at_ms);
    c.effect = {"PEXPIREAT", c.args[1], std::to_string(at_ms)};
  }
  replyInt(c.out, 1);
}

void expire(CommandContext& c) {
  expireGeneric(c, true, c.now_ms);
}
void pexpire(CommandContext& c) {
  expireGeneric(c, false, c.now_ms);
}
void pexpireat(CommandContext& c) {
  expireGeneric(c, false, 0);
}

void ttlGeneric(CommandContext& c, bool seconds) {
  Entry* e = c.store.lookup(c.args[1], c.now_ms);
  if (!e) return replyInt(c.out, -2);
  if (e->expire_at == 0) return replyInt(c.out, -1);
  int64_t left = e->expire_at - c.now_ms;
  replyInt(c.out, seconds ? (left + 500) / 1000 : left);  // rounds to nearest, like Redis
}

void ttl(CommandContext& c) {
  ttlGeneric(c, true);
}
void pttl(CommandContext& c) {
  ttlGeneric(c, false);
}
void dbsize(CommandContext& c) {
  replyInt(c.out, static_cast<int64_t>(c.store.size()));
}

const Command kCommands[] = {
    {"ping", -1, false, ping},     {"echo", 2, false, echo},
    {"get", 2, false, get},        {"set", -3, true, set},
    {"del", -2, true, del},        {"exists", -2, false, exists},
    {"incr", 2, true, incr},       {"expire", 3, true, expire},
    {"pexpire", 3, true, pexpire}, {"pexpireat", 3, true, pexpireat},
    {"ttl", 2, false, ttl},        {"pttl", 2, false, pttl},
    {"dbsize", 1, false, dbsize},
};

}  // namespace

std::string lower(std::string s) {
  for (char& ch : s) {
    if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
  }
  return s;
}

const Command* findCommand(const std::string& name) {
  static const auto table = [] {
    std::unordered_map<std::string, const Command*> t;
    for (const Command& c : kCommands) t[c.name] = &c;
    return t;
  }();
  auto it = table.find(lower(name));
  return it == table.end() ? nullptr : it->second;
}

bool arityOk(const Command& cmd, size_t argc) {
  int n = static_cast<int>(argc);
  return cmd.arity >= 0 ? n == cmd.arity : n >= -cmd.arity;
}

void applyEffect(Store& store, Args& args) {
  const Command* cmd = findCommand(args[0]);
  if (!cmd || !cmd->write || !arityOk(*cmd, args.size())) {
    throw std::runtime_error("unexpected command '" + args[0] +
                             "' in the replicated stream or log");
  }
  std::string reply;
  CommandContext ctx{store, args, /*now_ms=*/0, reply, {}};
  cmd->run(ctx);
  if (reply[0] == '-') throw std::runtime_error("replayed command failed: " + reply);
}
