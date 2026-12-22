#pragma once
#include <functional>
#include <map>
#include <string>

// Parses "--name value" pairs. Each handler returns false if it rejects the value.
using FlagHandlers = std::map<std::string, std::function<bool(const std::string&)>>;

// Throws std::runtime_error on an unknown flag, a missing value or a bad value.
void parseFlags(int argc, char** argv, const FlagHandlers& handlers);

FlagHandlers::mapped_type intoString(std::string& out);
FlagHandlers::mapped_type intoPort(int& out);
