// Tiny static HTTP/1.1 server that serves the embedded site (see tools/embed.py).
// Everything is precompressed at build time, so a request is a table lookup plus a write.
// Uploaded games and shared saves are handled by store.cpp.
#include "assets.h"
#include "auth.h"
#include "http.h"
#include "store.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <grp.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>

namespace {

constexpr int kMaxConnections = 2048;
constexpr size_t kMaxHeader = 16 * 1024;
constexpr int kIdleTimeoutSec = 15;
constexpr int kMaxConcurrentBodies = 32; // bounds the memory used by uploads

std::atomic<int> g_connections{0};
std::atomic<int> g_bodies{0};

bool ieq(std::string_view a, std::string_view b) {
	if(a.size() != b.size()) return false;
	for(size_t i = 0; i < a.size(); i++) {
		if((a[i] | 0x20) != (b[i] | 0x20)) return false;
	}
	return true;
}

std::string_view trim(std::string_view s) {
	while(!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
	while(!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
	return s;
}

// True if the Accept-Encoding header allows `coding` (listed and q != 0).
bool accepts(std::string_view header, std::string_view coding) {
	while(!header.empty()) {
		size_t comma = header.find(',');
		std::string_view item = header.substr(0, comma);
		header = comma == std::string_view::npos ? std::string_view() : header.substr(comma + 1);
		size_t semi = item.find(';');
		if(ieq(trim(item.substr(0, semi)), coding)) {
			if(semi == std::string_view::npos) return true;
			std::string_view params = trim(item.substr(semi + 1));
			if(params.size() >= 2 && (params[0] | 0x20) == 'q' && params[1] == '=') {
				return std::strtod(std::string(params.substr(2)).c_str(), nullptr) > 0;
			}
			return true;
		}
	}
	return false;
}

// True if the If-None-Match header contains `etag` (or "*").
bool etagMatches(std::string_view header, std::string_view etag) {
	while(!header.empty()) {
		size_t comma = header.find(',');
		std::string_view tag = trim(header.substr(0, comma));
		header = comma == std::string_view::npos ? std::string_view() : header.substr(comma + 1);
		if(tag.substr(0, 2) == "W/") tag.remove_prefix(2);
		if(tag == "*" || tag == etag) return true;
	}
	return false;
}

bool sendAll(int fd, const char* head, size_t headLen, const unsigned char* body, size_t bodyLen) {
	iovec iov[2] = {{const_cast<char*>(head), headLen}, {const_cast<unsigned char*>(body), bodyLen}};
	int count = bodyLen ? 2 : 1;
	iovec* v = iov;
	while(count > 0) {
		msghdr msg{};
		msg.msg_iov = v;
		msg.msg_iovlen = count;
		ssize_t n = sendmsg(fd, &msg, MSG_NOSIGNAL);
		if(n < 0) {
			if(errno == EINTR) continue;
			return false;
		}
		while(count > 0 && static_cast<size_t>(n) >= v->iov_len) {
			n -= v->iov_len;
			v++;
			count--;
		}
		if(count > 0) {
			v->iov_base = static_cast<char*>(v->iov_base) + n;
			v->iov_len -= n;
		}
	}
	return true;
}

bool sendSimple(int fd, const char* status, bool keepAlive) {
	char head[256];
	int len = std::snprintf(head, sizeof(head),
		"HTTP/1.1 %s\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\n%s\r\n%s\n",
		status, std::strlen(status) + 1, keepAlive ? "" : "Connection: close\r\n", status);
	return sendAll(fd, head, len, nullptr, 0);
}

bool parseRequest(std::string_view raw, Request& req) {
	size_t eol = raw.find("\r\n");
	std::string_view line = raw.substr(0, eol);
	size_t s1 = line.find(' ');
	size_t s2 = line.rfind(' ');
	if(s1 == std::string_view::npos || s2 == s1) return false;
	req.method = line.substr(0, s1);
	req.target = line.substr(s1 + 1, s2 - s1 - 1);
	req.version = line.substr(s2 + 1);
	if(req.version.substr(0, 5) != "HTTP/") return false;

	raw.remove_prefix(eol + 2);
	while(!raw.empty()) {
		eol = raw.find("\r\n");
		std::string_view h = raw.substr(0, eol);
		raw = eol == std::string_view::npos ? std::string_view() : raw.substr(eol + 2);
		size_t colon = h.find(':');
		if(colon == std::string_view::npos) continue;
		std::string_view name = h.substr(0, colon), value = trim(h.substr(colon + 1));
		if(ieq(name, "accept-encoding")) req.acceptEncoding = value;
		else if(ieq(name, "if-none-match")) req.ifNoneMatch = value;
		else if(ieq(name, "connection")) req.connection = value;
		else if(ieq(name, "content-length")) req.contentLength = value;
		else if(ieq(name, "transfer-encoding")) req.transferEncoding = value;
		else if(ieq(name, "expect")) req.expect = value;
		else if(ieq(name, "cookie")) req.cookie = value;
	}
	return true;
}

bool sendResponse(int fd, const Request& req, bool keepAlive, const Response& res) {
	bool notModified = !res.etag.empty() && !req.ifNoneMatch.empty() && std::strncmp(res.status, "200", 3) == 0 &&
		etagMatches(req.ifNoneMatch, res.etag);
	bool noBody = notModified || std::strncmp(res.status, "204", 3) == 0;

	std::string head = "HTTP/1.1 ";
	head += notModified ? "304 Not Modified" : res.status;
	head += "\r\n";
	if(!noBody) {
		head += "Content-Type: ";
		head += res.contentType;
		head += "\r\nContent-Length: ";
		head += std::to_string(res.body.size());
		head += "\r\n";
	}
	if(!res.etag.empty()) {
		head += "ETag: " + res.etag + "\r\n";
	}
	head += res.headers;
	head += "X-Content-Type-Options: nosniff\r\n";
	if(!keepAlive) head += "Connection: close\r\n";
	head += "\r\n";
	bool sendBody = !noBody && req.method != "HEAD";
	return sendAll(fd, head.data(), head.size(), reinterpret_cast<const unsigned char*>(res.body.data()), sendBody ? res.body.size() : 0);
}

// Returns false when the connection must be closed.
bool handle(int fd, const Request& req) {
	bool keepAlive = req.version == "HTTP/1.1" ? !ieq(req.connection, "close") : ieq(req.connection, "keep-alive");
	std::string_view path = req.target.substr(0, req.target.find_first_of("?#"));

	Response res;
	AuthResult auth = checkAuth(req, path, res);
	if(auth == AuthResult::Handled) {
		return sendResponse(fd, req, keepAlive, res) && keepAlive;
	}
	if(auth == AuthResult::Allowed && handleStore(req, path, res)) {
		return sendResponse(fd, req, keepAlive, res) && keepAlive;
	}

	bool head = req.method == "HEAD";
	if(!head && req.method != "GET") {
		return sendSimple(fd, "405 Method Not Allowed", keepAlive) && keepAlive;
	}

	// The login pages are only reachable through ShowLogin
	const Asset* asset;
	if(auth == AuthResult::ShowLogin) {
		asset = findAsset(req.target.substr(path.size()) == "?bad" ? "/login-bad" : "/login");
	} else {
		asset = path.substr(0, 6) == "/login" ? nullptr : findAsset(path);
	}
	if(!asset) {
		return sendSimple(fd, "404 Not Found", keepAlive) && keepAlive;
	}

	std::string response;
	response.reserve(1024);
	auto commonHeaders = [&]() {
		response += "ETag: ";
		response += asset->etag;
		response += "\r\nCache-Control: ";
		response += asset->cacheControl;
		response += "\r\nVary: Accept-Encoding\r\nX-Content-Type-Options: nosniff\r\nReferrer-Policy: no-referrer\r\n";
		if(asset->csp) {
			response += "Content-Security-Policy: ";
			response += asset->csp;
			response += "\r\n";
		}
		if(!keepAlive) response += "Connection: close\r\n";
	};

	if(!req.ifNoneMatch.empty() && etagMatches(req.ifNoneMatch, asset->etag)) {
		response += "HTTP/1.1 304 Not Modified\r\n";
		commonHeaders();
		response += "\r\n";
		return sendAll(fd, response.data(), response.size(), nullptr, 0) && keepAlive;
	}

	const Blob* body = &asset->raw;
	const char* encoding = nullptr;
	if(asset->br.size && accepts(req.acceptEncoding, "br")) {
		body = &asset->br;
		encoding = "br";
	} else if(asset->gzip.size && accepts(req.acceptEncoding, "gzip")) {
		body = &asset->gzip;
		encoding = "gzip";
	}

	response += "HTTP/1.1 200 OK\r\nContent-Type: ";
	response += asset->contentType;
	response += "\r\nContent-Length: ";
	response += std::to_string(body->size);
	response += "\r\n";
	if(encoding) {
		response += "Content-Encoding: ";
		response += encoding;
		response += "\r\n";
	}
	commonHeaders();
	response += "\r\n";
	return sendAll(fd, response.data(), response.size(), body->data, head ? 0 : body->size) && keepAlive;
}

void serveConnection(int fd) {
	timeval tv{kIdleTimeoutSec, 0};
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	int one = 1;
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

	std::string buf;
	buf.reserve(4096);
	char chunk[4096];
	for(;;) {
		size_t end;
		bool ok = true;
		while((end = buf.find("\r\n\r\n")) == std::string::npos) {
			if(buf.size() > kMaxHeader) {
				sendSimple(fd, "431 Request Header Fields Too Large", false);
				ok = false;
				break;
			}
			ssize_t n = recv(fd, chunk, sizeof(chunk), 0);
			if(n < 0 && errno == EINTR) continue;
			if(n <= 0) {
				ok = false;
				break;
			}
			buf.append(chunk, n);
		}
		if(!ok) break;

		Request req;
		if(!parseRequest(std::string_view(buf).substr(0, end + 2), req)) {
			sendSimple(fd, "400 Bad Request", false);
			break;
		}

		// Request body (only Content-Length is supported, which is what browsers send)
		size_t bodyLen = 0;
		if(!req.transferEncoding.empty()) {
			sendSimple(fd, "411 Length Required", false);
			break;
		}
		if(!req.contentLength.empty()) {
			if(req.contentLength.size() > 9 || req.contentLength.find_first_not_of("0123456789") != std::string_view::npos) {
				sendSimple(fd, "400 Bad Request", false);
				break;
			}
			bodyLen = std::stoul(std::string(req.contentLength));
		}
		if(bodyLen > kMaxBody) {
			sendSimple(fd, "413 Payload Too Large", false);
			break;
		}
		size_t consumed = end + 4;
		if(bodyLen > 0) {
			if(++g_bodies > kMaxConcurrentBodies) {
				g_bodies--;
				sendSimple(fd, "503 Service Unavailable", false);
				break;
			}
			size_t fromBuf = std::min(bodyLen, buf.size() - consumed);
			req.body.assign(buf, consumed, fromBuf);
			consumed += fromBuf;
			if(req.body.size() < bodyLen && ieq(req.expect, "100-continue")) {
				static const char kContinue[] = "HTTP/1.1 100 Continue\r\n\r\n";
				sendAll(fd, kContinue, sizeof(kContinue) - 1, nullptr, 0);
			}
			while(req.body.size() < bodyLen) {
				ssize_t n = recv(fd, chunk, std::min(sizeof(chunk), bodyLen - req.body.size()), 0);
				if(n < 0 && errno == EINTR) continue;
				if(n <= 0) break;
				req.body.append(chunk, n);
			}
			bool complete = req.body.size() == bodyLen;
			bool handled = complete && handle(fd, req);
			g_bodies--;
			if(!handled) break;
		} else if(!handle(fd, req)) {
			break;
		}
		buf.erase(0, consumed);
	}
	close(fd);
	g_connections--;
}

int listenOn(const char* addr, int port) {
	sockaddr_storage ss{};
	socklen_t len;
	int family;
	auto* s6 = reinterpret_cast<sockaddr_in6*>(&ss);
	auto* s4 = reinterpret_cast<sockaddr_in*>(&ss);
	if(inet_pton(AF_INET6, addr, &s6->sin6_addr) == 1) {
		family = s6->sin6_family = AF_INET6;
		s6->sin6_port = htons(port);
		len = sizeof(*s6);
	} else if(inet_pton(AF_INET, addr, &s4->sin_addr) == 1) {
		family = s4->sin_family = AF_INET;
		s4->sin_port = htons(port);
		len = sizeof(*s4);
	} else {
		errno = EINVAL;
		return -1;
	}

	int fd = socket(family, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if(fd < 0) return -1;
	int one = 1, zero = 0;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if(family == AF_INET6) setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof(zero));
	if(bind(fd, reinterpret_cast<sockaddr*>(&ss), len) < 0 || listen(fd, 1024) < 0) {
		int err = errno;
		close(fd);
		errno = err;
		return -1;
	}
	return fd;
}

void usage(const char* name) {
	std::fprintf(stderr,
		"Usage: %s [-a ADDRESS] [-p PORT] [-d DATA_DIR]\n"
		"  -a ADDRESS  address to listen on (default: :: = all IPv4 and IPv6 addresses)\n"
		"  -p PORT     port to listen on (default: $PORT or 8080)\n"
		"  -d DIR      where uploaded games and saves are stored (default: data)\n"
		"Set SITE_PASSWORD in the environment to require a password.\n", name);
}

} // namespace

int main(int argc, char** argv) {
	const char* addr = "::";
	const char* envPort = std::getenv("PORT");
	int port = envPort ? std::atoi(envPort) : 8080;
	std::string dataDir = "data";

	for(int i = 1; i < argc; i++) {
		std::string_view arg = argv[i];
		if(arg == "-p" && i + 1 < argc) {
			port = std::atoi(argv[++i]);
		} else if(arg == "-a" && i + 1 < argc) {
			addr = argv[++i];
		} else if(arg == "-d" && i + 1 < argc) {
			dataDir = argv[++i];
		} else {
			usage(argv[0]);
			return arg == "-h" || arg == "--help" ? 0 : 2;
		}
	}
	if(port <= 0 || port > 65535) {
		std::fprintf(stderr, "Invalid port\n");
		return 2;
	}

	signal(SIGPIPE, SIG_IGN);
	// Exit right away on docker stop / Ctrl+C (files are written atomically, nothing to flush)
	signal(SIGTERM, [](int) { _exit(0); });
	signal(SIGINT, [](int) { _exit(0); });

	// Started as root (e.g. in Docker): run as the owner of the data folder, so that its files belong to them
	if(getuid() == 0) {
		mkdir(dataDir.c_str(), 0755);
		struct stat st;
		if(stat(dataDir.c_str(), &st) == 0 && st.st_uid != 0) {
			if(setgroups(0, nullptr) != 0 || setgid(st.st_gid) != 0 || setuid(st.st_uid) != 0) {
				std::fprintf(stderr, "Can't switch to the owner of %s (uid %u): %s\n", dataDir.c_str(), st.st_uid, std::strerror(errno));
				return 1;
			}
		}
	}

	const char* password = std::getenv("SITE_PASSWORD");
	initAuth(password);

	std::string failed;
	if(!initStore(dataDir, failed)) {
		std::fprintf(stderr, "Can't use the data folder %s (running as uid %u, gid %u): %s\n",
			failed.c_str(), getuid(), getgid(), std::strerror(errno));
		return 1;
	}

	int server = listenOn(addr, port);
	if(server < 0 && errno == EAFNOSUPPORT && std::strcmp(addr, "::") == 0) {
		addr = "0.0.0.0"; // Host without IPv6
		server = listenOn(addr, port);
	}
	if(server < 0) {
		std::fprintf(stderr, "Can't listen on %s port %d: %s\n", addr, port, std::strerror(errno));
		return 1;
	}
	bool v6 = std::strchr(addr, ':') != nullptr;
	std::printf("Serving on http://%s%s%s:%d/ (data: %s%s)\n", v6 ? "[" : "", addr, v6 ? "]" : "", port, dataDir.c_str(),
		authEnabled() ? ", password protected" : "");
	std::fflush(stdout);

	for(;;) {
		int fd = accept4(server, nullptr, nullptr, SOCK_CLOEXEC);
		if(fd < 0) {
			if(errno == EMFILE || errno == ENFILE) usleep(10000);
			continue;
		}
		if(g_connections >= kMaxConnections) {
			close(fd);
			continue;
		}
		g_connections++;
		try {
			std::thread(serveConnection, fd).detach();
		} catch(...) {
			close(fd);
			g_connections--;
		}
	}
}
