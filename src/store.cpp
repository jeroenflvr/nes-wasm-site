// Uploaded games (<data>/games/<slug>.<ext>) and shared battery saves (<data>/saves/<slug>.sav).
//
//   GET  /api/games          uploaded games' file names, one per line
//   PUT  /api/games/<name>   uploads a game; the name is turned into a unique slug (409 if taken)
//   GET  /u/<file>           an uploaded game
//   GET  /api/saves/<game>   the game's save data (204 when there is none yet)
//   PUT  /api/saves/<game>   replaces the game's save data
//
// Nothing can be deleted through HTTP: remove the files from the data folder instead.
#include "store.h"
#include "assets.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

namespace {

constexpr size_t kMaxGames = 1000;
constexpr const char* kExtensions[] = {"nes", "fds", "nsf", "nsfe", "unf", "unif", "zip", "7z"};

std::string g_gamesDir, g_savesDir;
std::mutex g_uploadMutex;
std::atomic<unsigned> g_tmpCounter{0};

int hexValue(char c) {
	if(c >= '0' && c <= '9') return c - '0';
	if(c >= 'a' && c <= 'f') return c - 'a' + 10;
	if(c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

bool urlDecode(std::string_view in, std::string& out) {
	out.clear();
	for(size_t i = 0; i < in.size(); i++) {
		if(in[i] == '%') {
			if(i + 2 >= in.size()) return false;
			int hi = hexValue(in[i + 1]), lo = hexValue(in[i + 2]);
			if(hi < 0 || lo < 0) return false;
			out += static_cast<char>(hi * 16 + lo);
			i += 2;
		} else {
			out += in[i];
		}
	}
	return out.find('\0') == std::string::npos;
}

bool isKnownExtension(std::string_view ext) {
	return std::find(std::begin(kExtensions), std::end(kExtensions), ext) != std::end(kExtensions);
}

// Splits "name.ext" into a slug and a lowercase extension. Returns false if it isn't a valid game file name.
bool splitName(std::string_view name, std::string& slug, std::string& ext) {
	size_t dot = name.rfind('.');
	if(dot == std::string_view::npos || name.find('/') != std::string_view::npos) return false;
	ext.assign(name.substr(dot + 1));
	for(char& c : ext) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
	slug = slugify(name.substr(0, dot));
	return !slug.empty() && isKnownExtension(ext);
}

// True if `name` is exactly the file name of a stored game ("<slug>.<ext>").
bool isStoredName(std::string_view name) {
	std::string slug, ext;
	return splitName(name, slug, ext) && name == slug + "." + ext;
}

bool startsWith(std::string_view data, std::string_view magic) {
	return data.substr(0, magic.size()) == magic;
}

// Checks the file's signature, so that only games can be uploaded.
bool looksLikeGame(std::string_view ext, std::string_view data) {
	using namespace std::string_view_literals;
	if(ext == "nes") return startsWith(data, "NES\x1a"sv);
	if(ext == "fds") return startsWith(data, "FDS\x1a"sv) || startsWith(data, "\x01*NINTENDO-HVC*"sv);
	if(ext == "nsf") return startsWith(data, "NESM\x1a"sv);
	if(ext == "nsfe") return startsWith(data, "NSFE"sv);
	if(ext == "unf" || ext == "unif") return startsWith(data, "UNIF"sv);
	if(ext == "zip") return startsWith(data, "PK\x03\x04"sv);
	if(ext == "7z") return startsWith(data, "7z\xbc\xaf\x27\x1c"sv);
	return false;
}

std::vector<std::string> listGames() {
	std::vector<std::string> names;
	if(DIR* dir = opendir(g_gamesDir.c_str())) {
		while(dirent* e = readdir(dir)) {
			if(isStoredName(e->d_name)) names.emplace_back(e->d_name);
		}
		closedir(dir);
	}
	std::sort(names.begin(), names.end());
	return names;
}

// File name of the uploaded game with this slug, or "".
std::string findGame(std::string_view slug) {
	for(std::string& name : listGames()) {
		if(std::string_view(name).substr(0, name.rfind('.')) == slug) return name;
	}
	return "";
}

bool gameExists(std::string_view slug) {
	return isEmbeddedGame(slug) || !findGame(slug).empty();
}

bool readFile(const std::string& path, std::string& data, struct stat& st) {
	int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
	if(fd < 0) return false;
	bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
	if(ok) {
		data.resize(st.st_size);
		size_t done = 0;
		while(ok && done < data.size()) {
			ssize_t n = read(fd, data.data() + done, data.size() - done);
			if(n < 0 && errno == EINTR) continue;
			ok = n > 0;
			if(ok) done += n;
		}
	}
	close(fd);
	return ok;
}

// Writes to a temporary file (ignored by listGames because of its leading dot), then renames it.
bool writeFileAtomic(const std::string& dir, const std::string& name, std::string_view data) {
	std::string tmp = dir + "/." + name + ".tmp" + std::to_string(g_tmpCounter++);
	int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
	if(fd < 0) return false;
	size_t done = 0;
	bool ok = true;
	while(ok && done < data.size()) {
		ssize_t n = write(fd, data.data() + done, data.size() - done);
		if(n < 0 && errno == EINTR) continue;
		ok = n > 0;
		if(ok) done += n;
	}
	ok = fsync(fd) == 0 && ok;
	ok = close(fd) == 0 && ok;
	ok = ok && rename(tmp.c_str(), (dir + "/" + name).c_str()) == 0;
	if(!ok) unlink(tmp.c_str());
	return ok;
}

void setText(Response& res, const char* status, std::string body) {
	res.status = status;
	res.body = std::move(body) + "\n";
	res.headers = "Cache-Control: no-store\r\n";
}

void uploadGame(const Request& req, std::string_view encodedName, Response& res) {
	std::string name, slug, ext;
	if(!urlDecode(encodedName, name) || !splitName(name, slug, ext)) {
		return setText(res, "400 Bad Request", "NAME OR FILE TYPE NOT VALID");
	}
	if(req.body.empty() || !looksLikeGame(ext, req.body)) {
		return setText(res, "400 Bad Request", "NOT A VALID ." + ext + " FILE");
	}

	std::lock_guard<std::mutex> lock(g_uploadMutex);
	if(gameExists(slug)) {
		return setText(res, "409 Conflict", "NAME TAKEN: " + slug);
	}
	if(listGames().size() >= kMaxGames) {
		return setText(res, "507 Insufficient Storage", "STORAGE FULL");
	}
	std::string fileName = slug + "." + ext;
	if(!writeFileAtomic(g_gamesDir, fileName, req.body)) {
		std::fprintf(stderr, "Can't write %s/%s: %s\n", g_gamesDir.c_str(), fileName.c_str(), std::strerror(errno));
		return setText(res, "500 Internal Server Error", "COULD NOT STORE THE GAME");
	}
	std::printf("Uploaded game: %s (%zu bytes)\n", fileName.c_str(), req.body.size());
	std::fflush(stdout);
	setText(res, "201 Created", fileName);
	res.body.pop_back(); // the client uses the body as the file name
}

void serveGame(std::string_view encodedName, Response& res) {
	std::string name, data;
	struct stat st;
	if(!urlDecode(encodedName, name) || !isStoredName(name) || !readFile(g_gamesDir + "/" + name, data, st)) {
		return setText(res, "404 Not Found", "404 Not Found");
	}
	char etag[64];
	std::snprintf(etag, sizeof(etag), "\"%llx-%llx\"", static_cast<unsigned long long>(st.st_mtime), static_cast<unsigned long long>(st.st_size));
	res.contentType = "application/octet-stream";
	res.body = std::move(data);
	res.etag = etag;
	res.headers = "Cache-Control: no-cache\r\n";
}

void handleSave(const Request& req, std::string_view encodedName, Response& res) {
	std::string name;
	if(!urlDecode(encodedName, name)) {
		return setText(res, "400 Bad Request", "BAD NAME");
	}
	std::string slug = slugify(name);
	if(slug.empty() || !gameExists(slug)) {
		return setText(res, "404 Not Found", "UNKNOWN GAME");
	}
	std::string file = slug + ".sav";

	if(req.method == "PUT") {
		if(req.body.empty()) return setText(res, "400 Bad Request", "EMPTY SAVE");
		if(!writeFileAtomic(g_savesDir, file, req.body)) {
			std::fprintf(stderr, "Can't write %s/%s: %s\n", g_savesDir.c_str(), file.c_str(), std::strerror(errno));
			return setText(res, "500 Internal Server Error", "COULD NOT STORE THE SAVE");
		}
		res.status = "204 No Content";
		return;
	}

	struct stat st;
	if(!readFile(g_savesDir + "/" + file, res.body, st)) {
		res.status = "204 No Content";
		res.body.clear();
	} else {
		res.contentType = "application/octet-stream";
	}
	res.headers = "Cache-Control: no-store\r\n";
}

} // namespace

std::string slugify(std::string_view name) {
	std::string out;
	bool dash = false;
	for(char c : name) {
		if(c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
		if((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
			if(dash && !out.empty()) out += '-';
			out += c;
			dash = false;
		} else {
			dash = true;
		}
	}
	if(out.size() > 64) {
		out.resize(64);
		while(!out.empty() && out.back() == '-') out.pop_back();
	}
	return out;
}

bool initStore(const std::string& dataDir, std::string& failed) {
	g_gamesDir = dataDir + "/games";
	g_savesDir = dataDir + "/saves";
	for(const std::string& dir : {dataDir, g_gamesDir, g_savesDir}) {
		if(mkdir(dir.c_str(), 0755) != 0 && errno != EEXIST) {
			failed = dir;
			return false;
		}
		if(access(dir.c_str(), W_OK | X_OK) != 0) {
			failed = dir;
			return false;
		}
	}
	return true;
}

bool handleStore(const Request& req, std::string_view path, Response& res) {
	bool read = req.method == "GET" || req.method == "HEAD";
	bool write = req.method == "PUT";
	auto notAllowed = [&](const char* allow) {
		setText(res, "405 Method Not Allowed", "405 Method Not Allowed");
		res.headers += std::string("Allow: ") + allow + "\r\n";
	};

	if(path == "/api/games") {
		if(!read) return notAllowed("GET, HEAD"), true;
		std::string list;
		for(const std::string& name : listGames()) list += name + "\n";
		setText(res, "200 OK", "");
		res.body = std::move(list);
	} else if(path.substr(0, 11) == "/api/games/") {
		if(!write) return notAllowed("PUT"), true;
		uploadGame(req, path.substr(11), res);
	} else if(path.substr(0, 3) == "/u/") {
		if(!read) return notAllowed("GET, HEAD"), true;
		serveGame(path.substr(3), res);
	} else if(path.substr(0, 11) == "/api/saves/") {
		if(!read && !write) return notAllowed("GET, HEAD, PUT"), true;
		handleSave(req, path.substr(11), res);
	} else if(path.substr(0, 5) == "/api/") {
		setText(res, "404 Not Found", "404 Not Found");
	} else {
		return false;
	}
	return true;
}
