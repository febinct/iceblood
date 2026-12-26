#pragma once
#include "abi.hpp"
#include <functional>
#include <unordered_map>

namespace ibcpp::http {
using String = std::string;

// HTTPParams added throttle controls in 2.0.1, before the transport flags.
// Keep the manager's borrowed session snapshot in the common suffix.
struct Settings {
    String access_path, proxy;
    uint64_t proxy_port = 0;
    String proxy_user, proxy_password;
    std::unordered_map<String, String> extras;
    void *provider = nullptr;
    std::shared_ptr<void> logger;
    void *db = nullptr, *manager = nullptr, *state = nullptr;
    uint64_t session = UINT64_MAX, domain = 0;
};
struct Flags {
    bool keep_alive = true, follow = true, override_verify = false, verify = true, skip_access_check = false;
};
struct Params {
    virtual ~Params() = default;
    uint64_t timeout = 30, usec = 0, retries = 3, wait_ms = 100;
    float backoff = 4;
    Flags &flags(bool legacy);
    Settings &settings(bool legacy);
};
struct LegacyParams : Params {
    Flags transport;
    Settings options;
};
struct CurrentParams : Params {
    bool quota_throttled = true;
    uint64_t throttled_wait_ms = 0;
    Flags transport;
    Settings options;
};
inline Flags &Params::flags(bool legacy) {
    return legacy ? static_cast<LegacyParams *>(this)->transport : static_cast<CurrentParams *>(this)->transport;
}
inline Settings &Params::settings(bool legacy) {
    return legacy ? static_cast<LegacyParams *>(this)->options : static_cast<CurrentParams *>(this)->options;
}

// Package code can look up response headers in place, including a repeated
// field read through GetHeaderValues. Both maps cache the folded hash.
struct HeaderHash { size_t operator()(const String &) const; };
struct HeaderEqual { bool operator()(const String &, const String &) const; };
template<class T> using HeaderMap = std::unordered_map<String, T, HeaderHash, HeaderEqual>;
struct Headers {
    HeaderMap<String> first;
    HeaderMap<std::vector<String>> repeated;
    void append(String key, String value);
};
struct Response {
    uint16_t status = 0;
    String url, body, error, reason;
    Headers headers;
    bool success = false;
};

enum class Method : uint8_t { Get, Put, Head, Delete, Post, Options };
struct Request {
    Method type;
    String url, path, origin;
    Headers headers;
    Params *params = nullptr;
    bool try_request = false;
    void *budget = nullptr;
    bool timed = false;
    int64_t system_start = 0, start = 0, end = 0;
    uint64_t length = 0;
    bool measured = false;
    double time_to_first_byte = 0;
    uint64_t bytes = 0;
};
struct Get : Request {
    std::function<bool(const uint8_t *, uint64_t)> content;
    std::function<bool(const Response &)> response;
};
template<class ContentType> struct Put : Request {
    const uint8_t *input;
    uint64_t size;
    ContentType content_type;
};
using LegacyPut = Put<const String &>;
using CurrentPut = Put<String>;
struct Post : Request {
    const uint8_t *input;
    uint64_t size;
    String output;
    bool as_get = false;
};
using Result = std::unique_ptr<Response>;
struct Client {
    explicit Client(const String &origin) : origin(origin) {}
    virtual ~Client() = default;
    virtual void initialize(Params &) = 0;
    virtual bool reusable(const Params &) const { return false; }
    virtual Result get(Get &) = 0;
    virtual Result put(Request &) = 0;
    virtual Result head(Request &) = 0;
    virtual Result remove(Request &) = 0;
    virtual Result post(Post &) = 0;
    virtual Result options(Request &) = 0;
    virtual void cleanup() {}
    const String origin;
};

std::shared_ptr<void> make_provider(Module &);
static_assert(sizeof(LegacyParams) == 312 && sizeof(CurrentParams) == 320);
static_assert(sizeof(Headers) == 112 && sizeof(Response) == 256);
static_assert(sizeof(Request) == 304 && offsetof(Request, params) == 216);
static_assert(sizeof(LegacyPut) == 328 && sizeof(CurrentPut) == 352 && sizeof(Post) == 360);
static_assert(sizeof(Get) == 368 && sizeof(Client) == 40);
}
