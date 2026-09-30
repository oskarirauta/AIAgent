#pragma once

#include <string>
#include <optional>
#include <functional>
#include <atomic>
#include <vector>
#include <utility>

namespace agent::api {

class Client {
public:
    Client();
    ~Client();

    std::string post(const std::string& url, const std::string& api_key, const std::string& body, std::atomic<bool>* abort_flag = nullptr);
    std::string post(const std::string& url, const std::string& auth_header, const std::string& auth_value, const std::string& body, std::atomic<bool>* abort_flag = nullptr);
    std::string post(const std::string& url, const std::string& auth_header, const std::string& auth_value,
                     const std::vector<std::pair<std::string, std::string>>& extra_headers,
                     const std::string& body, std::atomic<bool>* abort_flag = nullptr);
    // Plain HTTP GET (follows redirects). Used by tools like web_search; not for
    // the provider APIs. Returns the response body; throws on a non-2xx status.
    //  - ssrf_guard: refuse to connect to a link-local address on ANY hop
    //    (169.254.0.0/16, fe80::/10), so a redirect can't be used to reach cloud
    //    metadata / link-local services (SSRF). loopback/private are allowed.
    //  - max_bytes: stop downloading once the body exceeds this (0 = unlimited),
    //    so a huge response can't be buffered without bound.
    std::string get(const std::string& url,
                    const std::vector<std::pair<std::string, std::string>>& extra_headers = {},
                    std::atomic<bool>* abort_flag = nullptr,
                    bool ssrf_guard = false,
                    size_t max_bytes = 0,
                    long timeout_s = 30);

    std::string post_form(const std::string& url, const std::string& body, std::atomic<bool>* abort_flag = nullptr);
    std::string post_form(const std::string& url,
                          const std::vector<std::pair<std::string, std::string>>& extra_headers,
                          const std::string& body, std::atomic<bool>* abort_flag = nullptr);
    // Returns the raw body regardless of HTTP status (no throw on non-2xx). For
    // OAuth device-token polling, where RFC 8628 returns error states as 400 + JSON.
    std::string post_form_raw(const std::string& url,
                              const std::vector<std::pair<std::string, std::string>>& extra_headers,
                              const std::string& body);
    // JSON counterpart used by OAuth device polling, whose pending state is a
    // non-2xx JSON response that the caller must inspect rather than throw away.
    std::string post_json_raw(const std::string& url, const std::string& body);
    void post_stream(const std::string& url, const std::string& auth_header, const std::string& auth_value, const std::string& body, std::function<void(const std::string&)> callback, std::atomic<bool>* abort_flag = nullptr);
    void post_stream(const std::string& url, const std::string& auth_header, const std::string& auth_value,
                     const std::vector<std::pair<std::string, std::string>>& extra_headers,
                     const std::string& body, std::function<void(const std::string&)> callback, std::atomic<bool>* abort_flag = nullptr);

    // Response headers (lowercased keys) captured from the most recent post /
    // post_stream — used by /limits to surface rate-limit / quota headers.
    const std::vector<std::pair<std::string, std::string>>& last_headers() const { return _headers; }

// Streaming stall timeout (seconds): abort only if no bytes arrive for this
    // long. Default 300s; override via Config::stream_stall_timeout before calling
    // post_stream so slow gateways (e.g. ghostcli.dev during extended thinking)
    // do not drop mid-stream.
    size_t stream_stall_timeout = 300;

private:
    void* curl = nullptr;
    std::vector<std::pair<std::string, std::string>> _headers;
};

} // namespace agent::api
