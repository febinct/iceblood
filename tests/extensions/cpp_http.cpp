// Exercise the HTTPUtil vtable in both package ABIs against cpp_http.py.
#include "config_services.hpp"
#include "http.hpp"
#include <cassert>
#include <chrono>

using namespace ibcpp;
using namespace ibcpp::http;

namespace {
using Connection = std::unique_ptr<Client>;
template<class T> T method(void *object, size_t slot) {
    return at<T>(at<void *>(object), slot * sizeof(void *));
}

template<class F> void fails(F &&run, const char *part) {
    try {
        run();
        assert(false);
    } catch (const std::runtime_error &e) {
        assert(std::strstr(e.what(), part));
    }
}

template<bool legacy> void check(const String &base, const String &tls) {
    Module m;
    m.version = legacy ? "v2.0.0" : "v2.0.1";
    load_catalog(m, [](void *) {});
    auto *util = http_provider(m);
    using Init = std::unique_ptr<Params> (*)(void *, void *, const String &);
    fails([&] { method<Init>(util, 4)(util, &m, base); }, "different database");
    auto params = method<Init>(util, 4)(util, m.db, base);
    assert(params->settings(legacy).provider == util && params->settings(legacy).db == m.db);
    assert(params->flags(legacy).verify && params->flags(legacy).follow);
    params->retries = 0;

    using Send = Result (*)(void *, Request &, Connection &);
    Connection client;
    auto send = [&](Request &r, Method type, const String &path) {
        r.type = type;
        r.url = base + path;
        r.origin = base;
        r.path = path;
        r.params = params.get();
        return method<Send>(util, 10)(util, r, client);
    };

    Get get;
    get.headers.append("X-Sent", "test");
    auto response = send(get, Method::Get, "/get");
    assert(response->success && response->status == 200 && response->body == "hello");
    assert(response->url == base + "/get" && response->reason == "OK");
    assert(response->headers.first.at("x-sample") == "first");
    assert((response->headers.repeated.at("X-SAMPLE") == std::vector<String>{"first", "second"}));
    assert(get.measured && get.bytes == 5);
    assert(client && client->origin == base && !client->reusable(*params));
    client->initialize(*params);

    params->flags(legacy).follow = false;
    response = send(get, Method::Get, "/redirect");
    assert(!response->success && response->status == 302 && response->headers.first.at("location") == "/get");
    params->flags(legacy).follow = true;
    fails([&] { send(get, Method::Get, "/redirect-other"); }, "change origin");
    int called = 0;
    String streamed;
    get.response = [&](const Response &r) {
        ++called;
        return r.status == 200 && r.headers.first.at("x-sample") == "first";
    };
    get.content = [&](const uint8_t *data, uint64_t length) {
        assert(called == 1);
        streamed.append(reinterpret_cast<const char *>(data), length);
        return true;
    };
    response = send(get, Method::Get, "/redirect");
    assert(response->success && called == 1 && streamed == "hello" && response->body.empty());
    assert(!response->headers.first.count("location"));

    get.response = [](const Response &) { return false; };
    get.try_request = true;
    response = send(get, Method::Get, "/get");
    assert(!response->success && response->error.find("cancelled") != String::npos);
    get.response = [](const Response &) -> bool { throw std::runtime_error("fixture callback"); };
    fails([&] { send(get, Method::Get, "/get"); }, "fixture callback");
    get.response = {};
    // libcurl may omit the write callback entirely for a zero-byte body.
    bool cancelled = false;
    get.content = [&](const uint8_t *, uint64_t n) {
        assert(n == 0);
        cancelled = true;
        return false;
    };
    response = send(get, Method::Get, "/empty");
    assert(response->success == !cancelled && response->error.empty() == !cancelled);
    get.content = {};
    get.try_request = false;
    response = send(get, Method::Get, "/error");
    assert(!response->success && response->status == 404 && response->body == "missing" && response->error.empty());

    Request req;
    response = send(req, Method::Head, "/head");
    assert(response->success && response->body.empty() && response->headers.first.at("x-sample") == "first");
    assert(send(req, Method::Delete, "/delete")->status == 204);
    assert(send(req, Method::Options, "/options")->success);
    String body("abc\0xyz", 7), type("application/octet-stream");
    auto *input = reinterpret_cast<const uint8_t *>(body.data());
    Post post{{}, input, body.size(), {}, false};
    response = send(post, Method::Post, "/echo");
    assert(response->success && response->body == body && post.output == body);
    std::conditional_t<legacy, LegacyPut, CurrentPut> put{{}, input, body.size(), type};
    response = send(put, Method::Put, "/echo");
    assert(response->success && response->body == body);

    params->retries = 1;
    params->wait_ms = 1;
    response = send(get, Method::Get, "/retry");
    assert(response->success && response->body == "hello");
    // Share the host quota through the package ABI. Refusing a retry
    // preserves the status and does not discard the server's reason.
    using Quotas = std::unordered_map<String, std::shared_ptr<void>>;
    auto &available = at<int64_t>(at<Quotas>(util, 56).at(base).get(), 48);
    assert(available == 500);
    available = 0;
    get.try_request = true;
    response = send(get, Method::Get, "/limited");
    assert(!response->success && response->status == 503 && response->reason.find("quota") != String::npos);
    if constexpr (legacy) available = 5;
    else static_cast<CurrentParams &>(*params).quota_throttled = false;
    auto start = std::chrono::steady_clock::now();
    response = send(get, Method::Get, "/throttle");
    assert(response->success && response->body == "hello");
    assert(std::chrono::steady_clock::now() - start >= std::chrono::seconds(1));
    assert(available == (legacy ? 5 : 0));

    params->retries = 0;
    params->timeout = 0;
    params->usec = 30000;
    get.try_request = true;
    response = send(get, Method::Get, "/slow");
    assert(!response->success && !response->error.empty());
    assert(!get.measured && get.bytes == 0 && get.time_to_first_byte == 0);
    post.try_request = true;
    response = send(post, Method::Post, "/slow");
    assert(!response->success && !response->error.empty() && post.output.empty());
    assert(!post.measured && post.bytes == 0 && post.time_to_first_byte == 0);
    params->timeout = 1;
    params->usec = 0;
    get.try_request = false;
    get.headers.append("X-Test", "invalid\r\nfield");
    fails([&] { send(get, Method::Get, "/get"); }, "invalid HTTP header");
    get.headers = {};
    get.origin = "file://";
    get.path = "/invalid";
    get.try_request = true;
    response = method<Send>(util, 10)(util, get, client);
    assert(!response->success && !response->error.empty());

    // This loopback server has a matching IP address and an untrusted
    // certificate. A successful connection here would silently bypass TLS.
    params->flags(legacy).override_verify = true;
    params->flags(legacy).verify = false;
    req.origin = tls;
    req.url = tls + "/head";
    req.path = "/head";
    req.type = Method::Head;
    req.try_request = true;
    client.reset();
    response = method<Send>(util, 10)(util, req, client);
    assert(!response->success && response->error.find("certificate") != String::npos);

    auto &settings = at<ibcpp::Settings>(m.db, legacy ? 1232 : 1288);
    auto slot = legacy ? 62 : 64;
    settings.settings.resize(slot + 1);
    settings.settings[slot] = settings.settings[16]; // explicit false
    fails([&] { send(get, Method::Get, "/get"); }, "external access is disabled");

    using Close = void (*)(void *, Connection &&);
    method<Close>(util, 9)(util, std::move(client));
    assert(!client);
}
}

int main(int argc, char **argv) {
    assert(argc == 3);
    check<true>(argv[1], argv[2]);
    check<false>(argv[1], argv[2]);
}
