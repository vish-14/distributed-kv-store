#include "flags.h"

#include <stdexcept>

#include "resp.h"

void parseFlags(int argc, char** argv, const FlagHandlers& handlers) {
  for (int i = 1; i < argc; i += 2) {
    std::string flag = argv[i];
    auto it = handlers.find(flag);
    if (it == handlers.end()) {
      std::string known;
      for (auto& [name, fn] : handlers) known += "\n  " + name;
      throw std::runtime_error("unknown flag '" + flag + "'. Known flags:" + known);
    }
    if (i + 1 >= argc) throw std::runtime_error(flag + " needs a value");
    if (!it->second(argv[i + 1])) {
      throw std::runtime_error("bad value for " + flag + ": " + argv[i + 1]);
    }
  }
}

FlagHandlers::mapped_type intoString(std::string& out) {
  return [&out](const std::string& v) {
    out = v;
    return true;
  };
}

FlagHandlers::mapped_type intoPort(int& out) {
  return [&out](const std::string& v) {
    int64_t n;
    if (!parseInt(v, n) || n < 1 || n > 65535) return false;
    out = static_cast<int>(n);
    return true;
  };
}
