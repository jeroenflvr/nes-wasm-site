#pragma once
#include "http.h"

#include <string_view>

// Optional site-wide password (SITE_PASSWORD). Light protection: a login form sets a cookie that holds a
// hash of the password, and every request must carry it.
void initAuth(const char* password); // null or empty: no password
bool authEnabled();

enum class AuthResult {
	Allowed,   // carry on with the request
	ShowLogin, // answer with the login page (the "/login" asset, or "/login-bad" after a wrong password)
	Handled,   // `res` holds the answer (redirect after login, 401...)
};
AuthResult checkAuth(const Request& req, std::string_view path, Response& res);
