#pragma once
#include "http.h"

#include <cstddef>
#include <string>
#include <string_view>

// Largest request body accepted (uploaded games and save data)
constexpr size_t kMaxBody = 1024 * 1024;

// Creates <dataDir>/games and <dataDir>/saves. On failure, returns false with errno set and the folder in `failed`.
bool initStore(const std::string& dataDir, std::string& failed);

// Handles /api/... and /u/... (uploaded games). Returns false if `path` isn't one of these.
bool handleStore(const Request& req, std::string_view path, Response& res);

// Game names are "slugs": lowercase a-z, 0-9 and single dashes, at most 64 characters.
// Must match slug() in tools/embed.py.
std::string slugify(std::string_view name);
