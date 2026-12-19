#pragma once
// HTTP(S) requests for RetroAchievements (http.cpp): WinHTTP on Windows, the system's libcurl (loaded when first needed)
// on Linux and macOS, Java's HttpURLConnection on Android. Blocking: call from a worker thread.
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace Http {

struct Request {
    std::string url;
    std::string post, contentType;  // a POST with this body when not empty
    std::string userAgent;
    std::vector<std::string> headers;  // more request headers, "Name: value"
    // the transfer may take this long at most (0: as long as data keeps coming: downloads)
    int timeoutSeconds = 30;
    int connectTimeoutSeconds = 10;  // reaching the server may take this long 
    FILE* file = nullptr;  // the body goes here instead of Response::body
    // as data arrives: bytes so far and the total (0 when unknown); false cancels the transfer
    std::function<bool(uint64_t got, uint64_t total)> progress;
};

struct Response {
    bool ok = false;  // a response came (any status)
    int status = 0;
    std::string body;
};

Response Fetch(const Request& r);

}  // namespace Http
