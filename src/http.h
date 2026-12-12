#pragma once
#include <string>
#include <string_view>

struct Request {
	std::string_view method, target, version;
	std::string_view acceptEncoding, ifNoneMatch, connection, contentLength, transferEncoding, expect, cookie;
	std::string body;
};

struct Response {
	const char* status = "200 OK";
	const char* contentType = "text/plain; charset=utf-8";
	std::string body;
	std::string etag;    // when set, the server answers 304 to a matching If-None-Match
	std::string headers; // extra header lines, each ending with \r\n
};
