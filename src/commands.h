#pragma once
#include <cstdint>
#include <string>

#include "resp.h"
#include "store.h"

struct Command {
  const char* name;
  int arity;  // argument count including the name; negative = at least that many
  bool write;
  void (*run)(struct CommandContext& ctx);
};

struct CommandContext {
  Store& store;
  Args& args;
  int64_t now_ms;
  std::string& out;
  // What a write command did, in a form that gives the same result whenever it
  // is replayed (absolute times, no conditions). Empty = nothing changed. This
  // is what goes to the log and to the followers, not the client's own command.
  Args effect;
};

const Command* findCommand(const std::string& name);
bool arityOk(const Command& cmd, size_t argc);
std::string lower(std::string s);

// Runs one command from the log or from the leader. Throws if it is not a
// known write command, or if it fails.
void applyEffect(Store& store, Args& args);
