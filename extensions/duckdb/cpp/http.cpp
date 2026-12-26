#include "http.hpp"
#include "client_services.hpp"
#include "config_services.hpp"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <climits>
#include <cmath>
#include <ctime>
#include <curl/curl.h>
#include <dlfcn.h>
#include <string_view>
#include <thread>

namespace ibcpp::http {
static unsigned char lower(unsigned char c) {
    return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

size_t HeaderHash::operator()(const String &key) const {
    // Jenkins one-at-a-time, with the same ASCII folding as StringUtil::CIHash.
    uint32_t h = 0;
    for (auto c : key) {
        h += lower(c);
        h += h << 10;
        h ^= h >> 6;
    }
    h += h << 3;
    h ^= h >> 11;
    h += h << 15;
    return h;
}
bool HeaderEqual::operator()(const String &a, const String &b) const {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](char x, char y) { return lower(x) == lower(y); });
}
void Headers::append(String key, String value) {
    auto [it, inserted] = first.try_emplace(key, std::move(value));
    if (!inserted) {
        auto &values = repeated[key];
        if (values.empty()) values.push_back(it->second);
        values.push_back(std::move(value));
    }
}

namespace {
// Only workers that actually perform a built-in request need the runtime.
// Keep it loaded through worker exit: extension code can use libcurl too.
struct Curl {
    void *library = dlopen("libcurl.so.4", RTLD_NOW | RTLD_LOCAL);
    template<class T> T symbol(const char *name) {
        auto address = library ? dlsym(library, name) : nullptr;
        if (!address) throw std::runtime_error(String("HTTP requires libcurl.so.4: missing ") + name);
        return reinterpret_cast<T>(address);
    }
    decltype(&curl_getdate) date = symbol<decltype(date)>("curl_getdate");
    decltype(&curl_easy_init) init = symbol<decltype(init)>("curl_easy_init");
    decltype(&curl_easy_setopt) set = symbol<decltype(set)>("curl_easy_setopt");
    decltype(&curl_easy_getinfo) info = symbol<decltype(info)>("curl_easy_getinfo");
    decltype(&curl_easy_perform) perform = symbol<decltype(perform)>("curl_easy_perform");
    decltype(&curl_easy_cleanup) cleanup = symbol<decltype(cleanup)>("curl_easy_cleanup");
    decltype(&curl_easy_strerror) error = symbol<decltype(error)>("curl_easy_strerror");
    decltype(&curl_slist_append) append = symbol<decltype(append)>("curl_slist_append");
    decltype(&curl_slist_free_all) free_headers = symbol<decltype(free_headers)>("curl_slist_free_all");
    Curl() {
        auto start = symbol<decltype(&curl_global_init)>("curl_global_init");
        if (start(CURL_GLOBAL_DEFAULT) != CURLE_OK) throw std::runtime_error("cannot initialize libcurl");
    }
};

const Curl &runtime() {
    static const Curl curl;
    return curl;
}

bool succeeded(uint16_t code) {
    return (code >= 200 && code < 300) || code == 304;
}

bool retryable(const Response &r) {
    auto code = r.status;
    return !r.error.empty() || code == 408 || code == 418 || code == 429 ||
           (code >= 500 && code < 600 && code != 501 && code != 505 && code != 511);
}

std::string_view trim(std::string_view text) {
    auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == text.npos) return {};
    return text.substr(begin, text.find_last_not_of(" \t\r\n") - begin + 1);
}

struct Transfer {
    Response &result;
    Get *get;
    bool follow, redirect = false;
    std::exception_ptr exception;

    bool header(std::string_view line) {
        line = trim(line);
        if (line.substr(0, 5) == "HTTP/") {
            // Discard interim response fields (e.g. 100 Continue).
            result.headers = {};
            auto pos = line.find(' ');
            if (pos == line.npos) return false;
            auto end = line.data() + line.size();
            auto code = std::from_chars(line.data() + pos + 1, end, result.status);
            if (code.ec != std::errc{}) return false;
            result.reason = trim({code.ptr, static_cast<size_t>(end - code.ptr)});
            result.success = succeeded(result.status);
        } else if (!line.empty()) {
            auto colon = line.find(':');
            if (colon != line.npos)
                result.headers.append(String(trim(line.substr(0, colon))), String(trim(line.substr(colon + 1))));
        } else if (result.status >= 200) {
            redirect = follow && (result.status == 301 || result.status == 302 || result.status == 303 ||
                                  result.status == 307 || result.status == 308) &&
                       result.headers.first.count("location");
            if (!redirect && get && get->response) return get->response(result);
        }
        return true;
    }

    bool body(const char *data, size_t size) {
        if (redirect) return true;
        if (get && get->content) return get->content(reinterpret_cast<const uint8_t *>(data), size);
        if (size > (512u << 20) - result.body.size()) throw std::runtime_error("HTTP response exceeds 512 MiB");
        result.body.append(data, size);
        return true;
    }

    // Never unwind an extension callback through libcurl.
    template<bool is_header> static size_t receive(char *data, size_t n, size_t count, void *arg) noexcept {
        auto &self = *static_cast<Transfer *>(arg);
        auto size = n * count;
        try {
            bool ok = is_header ? self.header({data, size}) : self.body(data, size);
            if (ok) return size;
            self.result.error = "HTTP callback cancelled the request";
        } catch (...) {
            self.exception = std::current_exception();
        }
        // A zero-length callback accepts 0 as a successful write.
        return size ? 0 : 1;
    }
};

struct Easy {
    const Curl &curl;
    std::unique_ptr<curl_slist, decltype(curl.free_headers)> headers{nullptr, curl.free_headers};
    std::unique_ptr<CURL, decltype(curl.cleanup)> handle{curl.init(), curl.cleanup};

    explicit Easy(const Curl &curl) : curl(curl) {
        if (!handle) throw std::runtime_error("cannot create HTTP client");
    }
    void check(CURLcode code) {
        if (code != CURLE_OK) throw std::runtime_error(String("HTTP client: ") + curl.error(code));
    }
    template<class T> void set(CURLoption option, T value) { check(curl.set(handle.get(), option, value)); }
    template<class T> void info(CURLINFO option, T &value) { check(curl.info(handle.get(), option, &value)); }

    void header(const String &name, const String &value) {
        if (name.empty() || name.find_first_of(" \t:\r\n\0", 0, 6) != String::npos ||
            value.find_first_of("\r\n\0", 0, 3) != String::npos)
            throw std::runtime_error("invalid HTTP header");
        auto field = name + (value.empty() ? ";" : ": " + value);
        auto updated = curl.append(headers.get(), field.c_str());
        if (!updated) throw std::bad_alloc();
        headers.release();
        headers.reset(updated);
    }

    void upload(const uint8_t *input, uint64_t size) {
        if ((!input && size) || size > INT64_MAX) throw std::runtime_error("invalid HTTP request body");
        set(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(size));
        set(CURLOPT_POSTFIELDS, input ? reinterpret_cast<const char *>(input) : "");
    }

    template<class P> void put(P &request) {
        upload(request.input, request.size);
        set(CURLOPT_CUSTOMREQUEST, "PUT");
        if (!request.content_type.empty() && !request.headers.first.count("Content-Type"))
            header("Content-Type", request.content_type);
    }
};

long timeout_ms(const Params &params) {
    auto sub = params.usec / 1000 + (params.usec % 1000 != 0);
    if (sub > LONG_MAX || params.timeout > (LONG_MAX - sub) / 1000)
        throw std::runtime_error("invalid HTTP timeout");
    return static_cast<long>(params.timeout * 1000 + sub);
}

struct BuiltinClient final : Client {
    Module &module;
    bool legacy;
    BuiltinClient(Module &m, const String &origin) : Client(origin), module(m), legacy(m.version == "v2.0.0") {}

    // No borrowed state, headers, proxy credentials or easy handles survive a request.
    void initialize(Params &) override {}
    Result get(Get &r) override { return perform(r); }
    Result put(Request &r) override { return perform(r); }
    Result head(Request &r) override { return perform(r); }
    Result remove(Request &r) override { return perform(r); }
    Result post(Post &r) override { return perform(r); }
    Result options(Request &r) override { return perform(r); }

    Result perform(Request &r) {
        r.measured = false;
        r.time_to_first_byte = 0;
        r.bytes = 0;
        if (r.type == Method::Post) static_cast<Post &>(r).output.clear();
        Value allowed;
        if (lookup_setting(module, "enable_external_access", allowed) == 3 || !allowed.data.lo)
            throw std::runtime_error("HTTP external access is disabled");
        auto &params = *r.params;
        auto &settings = params.settings(legacy);
        auto &flags = params.flags(legacy);
        // The checked package wrapper also checks file access. Never relax TLS
        // verification, even if a caller requested a less strict client.
        const auto &curl = runtime();
        String url = r.origin + r.path;
        if (url.find('\0') != String::npos || url.find("://") == String::npos)
            throw std::runtime_error("invalid HTTP URL");
        auto response = std::make_unique<Response>();
        for (unsigned redirects = 0; ; ++redirects) {
            if (redirects > 10) throw std::runtime_error("too many HTTP redirects");
            *response = Response{};
            response->url = r.url;
            Transfer transfer{*response, r.type == Method::Get ? &static_cast<Get &>(r) : nullptr, flags.follow, false, {}};
            Easy easy(curl);
            easy.set(CURLOPT_URL, url.c_str());
            easy.set(CURLOPT_PROTOCOLS_STR, "http,https");
            easy.set(CURLOPT_DISALLOW_USERNAME_IN_URL, 1L);
            easy.set(CURLOPT_NOSIGNAL, 1L);
            easy.set(CURLOPT_SSL_VERIFYPEER, 1L);
            easy.set(CURLOPT_SSL_VERIFYHOST, 2L);
            easy.set(CURLOPT_TIMEOUT_MS, timeout_ms(params));
            easy.set(CURLOPT_TCP_KEEPALIVE, long(flags.keep_alive));
            easy.set(CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
            easy.set(CURLOPT_PATH_AS_IS, 1L);
            easy.set(CURLOPT_PROXY, settings.proxy.c_str());
            if (!settings.proxy.empty()) {
                if (settings.proxy_port > 65535) throw std::runtime_error("invalid HTTP proxy port");
                easy.set(CURLOPT_PROXYPORT, static_cast<long>(settings.proxy_port));
                easy.set(CURLOPT_PROXYUSERNAME, settings.proxy_user.c_str());
                easy.set(CURLOPT_PROXYPASSWORD, settings.proxy_password.c_str());
            }
            easy.set(CURLOPT_HEADERFUNCTION, &Transfer::receive<true>);
            easy.set(CURLOPT_HEADERDATA, &transfer);
            easy.set(CURLOPT_WRITEFUNCTION, &Transfer::receive<false>);
            easy.set(CURLOPT_WRITEDATA, &transfer);
            for (const auto &[name, value] : r.headers.first) {
                auto it = r.headers.repeated.find(name);
                if (it == r.headers.repeated.end()) easy.header(name, value);
                else for (auto &line : it->second) easy.header(name, line);
            }
            switch (r.type) {
            case Method::Get: break;
            case Method::Put:
                if (legacy) easy.put(static_cast<LegacyPut &>(r));
                else easy.put(static_cast<CurrentPut &>(r));
                break;
            case Method::Head: easy.set(CURLOPT_NOBODY, 1L); break;
            case Method::Delete: easy.set(CURLOPT_CUSTOMREQUEST, "DELETE"); break;
            case Method::Options: easy.set(CURLOPT_CUSTOMREQUEST, "OPTIONS"); break;
            case Method::Post: {
                auto &post = static_cast<Post &>(r);
                easy.upload(post.input, post.size);
                if (post.as_get) easy.set(CURLOPT_CUSTOMREQUEST, "GET");
                break;
            }
            default: throw std::runtime_error("unknown HTTP method");
            }
            easy.set(CURLOPT_HTTPHEADER, easy.headers.get());
            auto code = curl.perform(easy.handle.get());
            if (transfer.exception) std::rethrow_exception(transfer.exception);
            if (code != CURLE_OK || !response->error.empty()) {
                if (response->error.empty()) response->error = curl.error(code);
                response->success = false;
                return response;
            }
            if (!transfer.redirect) {
                curl_off_t bytes = 0;
                easy.info(CURLINFO_SIZE_DOWNLOAD_T, bytes);
                r.bytes = bytes;
                easy.info(CURLINFO_STARTTRANSFER_TIME, r.time_to_first_byte);
                r.measured = true;
                if (r.type == Method::Post) static_cast<Post &>(r).output = response->body;
                return response;
            }
            // A package may send credentials in any request field. Only
            // replay a safe method to the original origin.
            char *next = nullptr;
            easy.info(CURLINFO_REDIRECT_URL, next);
            if (!next || (r.type != Method::Get && r.type != Method::Head) ||
                std::string_view(next).substr(0, r.origin.size() + 1) != r.origin + "/")
                throw std::runtime_error("HTTP redirect would change origin or replay a write");
            url = next;
        }
    }
};

Result dispatch(Client &client, Request &request) {
    switch (request.type) {
    case Method::Get: return client.get(static_cast<Get &>(request));
    case Method::Put: return client.put(request);
    case Method::Head: return client.head(request);
    case Method::Delete: return client.remove(request);
    case Method::Post: return client.post(static_cast<Post &>(request));
    case Method::Options: return client.options(request);
    default: throw std::runtime_error("unknown HTTP method");
    }
}

// HTTPRetryQuota is shared with a package's nonvirtual GetRetryQuota.
// A successful operation refunds the last retry and, in 2.0.1, earlier
// throttled retries. After a minute without use the host starts fresh.
struct Quota {
    static int64_t now() {
        using namespace std::chrono;
        return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    }
    std::mutex lock;
    int64_t tokens = 500, used = now();

    int64_t last_used() {
        std::lock_guard<std::mutex> guard(lock);
        return used;
    }
    // Positive amounts charge for an attempt, negative amounts refund.
    // Return -1 when the quota refused a retry.
    int64_t charge(int64_t amount, bool allow_partial = false) {
        std::lock_guard<std::mutex> guard(lock);
        auto tick = now();
        if (tick - used >= 60000) tokens = 500;
        used = tick;
        if (amount > tokens && !allow_partial) return -1;
        amount = std::min(amount, tokens);
        tokens = std::min<int64_t>(500, tokens - amount);
        return amount;
    }
};
static_assert(sizeof(Quota) == 64 && offsetof(Quota, tokens) == 48);

constexpr int64_t max_wait = 20000;

int64_t retry_after_ms(const Headers &headers) {
    auto it = headers.first.find("Retry-After");
    if (it == headers.first.end()) return 0;
    const auto &value = it->second;
    uint64_t seconds = 0;
    auto end = value.data() + value.size();
    auto parsed = std::from_chars(value.data(), end, seconds);
    if (parsed.ptr == end && parsed.ec == std::errc{})
        return std::min<uint64_t>(seconds, max_wait / 1000) * 1000;
    auto target = runtime().date(value.c_str(), nullptr);
    if (target == -1) return 0;
    using namespace std::chrono;
    auto now = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    return std::clamp<double>(double(target) * 1000 - now, 0, max_wait);
}

struct Provider {
    std::mutex lock;
    std::unordered_map<String, std::shared_ptr<Quota>> quotas;
    Module &module;
    using Parameters = std::unique_ptr<Params>;
    using Connection = std::unique_ptr<Client>;

    explicit Provider(Module &m) : module(m) {}
    virtual ~Provider() = default;
    virtual String name() const { return "Built-In"; }
    virtual uint8_t policy() const { return 1; } // EPHEMERAL

    virtual Parameters database_params(void *db, const String &) {
        if (db != module.db) throw std::runtime_error("HTTP parameters belong to a different database");
        return parameters(nullptr);
    }
    virtual Parameters client_params(void *client, const String &) { return parameters(client); }
    virtual Parameters opener_params(void *opener, void *) {
        if (!opener) return parameters(nullptr);
        using Get = void *(*)(void *);
        auto slots = at<Get *>(opener);
        auto *db = slots[5](opener);
        if (db && db != module.db) throw std::runtime_error("HTTP opener belongs to a different database");
        return parameters(slots[4](opener));
    }

    virtual Connection client(Params &, const String &origin) {
        return std::make_unique<BuiltinClient>(module, origin);
    }
    virtual Connection extended(Params &params, const String &origin, const void *) { return client(params, origin); }
    virtual void close(Connection &&connection) { connection.reset(); }

    std::shared_ptr<Quota> quota_for(const String &origin) {
        std::lock_guard<std::mutex> guard(lock);
        auto found = quotas.find(origin);
        if (found != quotas.end()) return found->second;
        if (quotas.size() >= 1024) {
            auto oldest = quotas.begin();
            for (auto it = quotas.begin(); it != quotas.end(); ++it)
                if (it->second->last_used() < oldest->second->last_used()) oldest = it;
            quotas.erase(oldest);
        }
        auto quota = std::make_shared<Quota>();
        quotas.emplace(origin, quota);
        return quota;
    }

    virtual Result send(Request &r, Connection &connection) {
        if (!r.params) throw std::runtime_error("missing HTTP parameters");
        auto &params = *r.params;
        bool legacy = module.version == "v2.0.0";
        if (params.settings(legacy).provider != this) throw std::runtime_error("HTTP provider mismatch");
        // Never replay a POST, a stream delivered to package callbacks, or
        // consume a retry owned by another operation's coordinator.
        auto *get = r.type == Method::Get ? &static_cast<Get &>(r) : nullptr;
        bool replay = r.type != Method::Post && !r.budget && !(get && (get->content || get->response));
        uint64_t retries = replay ? params.retries : 0;
        auto *current = legacy ? nullptr : static_cast<CurrentParams *>(&params);
        auto quota = quota_for(r.origin);
        int64_t refund = 1, throttled_refund = 0;
        for (uint64_t attempt = 0; ; ++attempt) {
            if (!connection) connection = client(params, r.origin);
            prepare(r, attempt + 1, retries ? retries + 6 : 1);
            auto result = dispatch(*connection, r);
            if (!result) throw std::runtime_error("HTTP client returned no response");
            log(r, result.get());
            result->success = result->error.empty() && succeeded(result->status);
            if (!retry(r, *result)) {
                if (result->success && !r.budget) quota->charge(-refund);
                return result;
            }
            result->success = false;
            bool throttled = result->error.empty() && (result->status == 429 || result->status == 503);
            // Five extra attempts on throttling, unless retries were disabled.
            bool exhausted = attempt >= retries && (!retries || !throttled || attempt - retries >= 5);
            bool optional = throttled && current && !current->quota_throttled;
            auto charged = exhausted ? 0 : quota->charge(result->error.empty() ? 5 : 10, optional);
            if (exhausted || charged < 0) {
                if (charged < 0)
                    (result->error.empty() ? result->reason : result->error) += " (HTTP retry quota exhausted)";
                if (r.try_request) return result;
                if (charged < 0) throw std::runtime_error("HTTP retry quota exhausted");
                throw std::runtime_error(result->error.empty() ? "HTTP status " + std::to_string(result->status)
                                                               : "HTTP request failed: " + result->error);
            }
            refund = charged + throttled_refund;
            if (throttled && current) throttled_refund += charged;
            connection.reset();
            auto base = params.wait_ms;
            if (throttled && current) base = std::max(base, current->throttled_wait_ms);
            auto factor = std::isfinite(params.backoff) ? std::max(params.backoff, 0.f) : 1;
            auto delay = base ? std::min<double>(max_wait, base * std::pow(factor, attempt)) : 0;
            auto floor = throttled ? retry_after_ms(result->headers) : 0;
            std::this_thread::sleep_for(std::chrono::milliseconds(std::max<int64_t>(delay, floor)));
        }
    }
    virtual void log(Request &, Response *) {}
    virtual bool retry(const Request &, const Response &result) { return retryable(result); }
    virtual void prepare(Request &, uint64_t, uint64_t) {}

    Parameters parameters(void *client) {
        bool legacy = module.version == "v2.0.0";
        Parameters result;
        if (legacy) result = std::make_unique<LegacyParams>();
        else {
            auto current = std::make_unique<CurrentParams>();
            Value setting;
            if (lookup_setting(module, "http_retry_quota_throttled", setting, client) != 3)
                current->quota_throttled = setting.data.lo;
            if (lookup_setting(module, "http_retry_throttled_wait_ms", setting, client) != 3)
                current->throttled_wait_ms = setting.data.lo;
            result = std::move(current);
        }
        auto &settings = result->settings(legacy);
        settings.provider = this;
        populate_http_params(module, client, settings);
        return result;
    }
};
static_assert(sizeof(Provider) == 112 + sizeof(void *));
}

std::shared_ptr<void> make_provider(Module &m) {
    return std::make_shared<Provider>(m);
}
}
