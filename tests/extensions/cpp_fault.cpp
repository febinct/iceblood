// Load this ELF under two names to fault at registration or after a successful load.
#include "cpp_fixture.cpp"
#include <csignal>
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>

namespace {
struct PackageError final : std::exception {
    const char *what() const noexcept override;
    ~PackageError() override;
};
const char *PackageError::what() const noexcept { return "package registration failed"; }
PackageError::~PackageError() { std::fputs("package exception destroyed\n", stderr); }
}

extern "C" __attribute__((visibility("default"))) void throws_duckdb_cpp_init(void *) {
    throw PackageError{};
}

static void crash(const char *phase) {
    const rlimit no_core{};
    setrlimit(RLIMIT_CORE, &no_core);
    std::fprintf(stderr, "fixture crash in %s\n", phase);
    std::fflush(stderr);
    std::raise(SIGSEGV);
    _exit(99);
}

extern "C" __attribute__((visibility("default"))) void badinit_duckdb_cpp_init(void *) {
    crash("init");
}

extern "C" __attribute__((visibility("default"))) void fault_duckdb_cpp_init(void *loader) {
    Schema schema(loader);
    auto fn = std::make_shared<Scalar>();
    fn->execute = [](Chunk &input, ExpressionState &, Vector &out) {
        for (Index i = 0; i < input.count; ++i) {
            auto fd = input.columns.at(0).get<Number>(i);
            if (fd == -1) crash("callback");
            if (fd == -2) throw std::runtime_error("fault fixture declined request");
            if (fd > 0 && fcntl(fd, F_GETFD) != -1) throw std::runtime_error("inherited host fd");
            out.get<Number>(i) = getpid();
        }
    };
    schema.add(26, "cpp_worker_pid", std::move(fn));

    struct FaultyBind : State {
        FaultyBind() : State(1) {}
        ~FaultyBind() override { crash("release"); }
    };
    auto rows = std::make_shared<Table>();
    rows->signature.result = &table;
    rows->bind = [](void *, BindInput &, std::vector<Type> &types, Names &names) -> Owner {
        types = {&bigint};
        names = {"id"};
        return std::make_unique<FaultyBind>();
    };
    rows->scan = [](void *, ScanInput &, Chunk &) {};
    schema.add(25, "cpp_fault_release", std::move(rows));
}

// A dependency can lend its output schema to the worker until release.
// Fail encoding *after* init, when the cursor already owns that schema.
#include "../../include/iceblood_extension.h"
extern "C" __attribute__((visibility("default"))) const ib_extension *
iceblood_extension_init_v1(uint64_t, const char *, char *) {
    static ib_dynamic_table options{};
    static ib_function fn{};
    fn.name = "fault_open";
    fn.kind = IB_TABLE;
    fn.flags = IB_DYNAMIC_SCHEMA;
    fn.user = &options;
    fn.state_size = 8;
    fn.scalar = fn.init = [](ib_call *c) -> int32_t {
        static std::string oversized(4096, 'z');
        static ib_field name[] = {{"id", IB_BIGINT}, {oversized.c_str(), IB_BIGINT}};
        *reinterpret_cast<ib_table_schema *>(c->out) = {1, &name[c->state != nullptr], 0, nullptr};
        if (c->state) {
            c->owner = c->state;
            c->release = [](void *p) { *static_cast<uint64_t *>(p) = 42; };
        }
        return 1;
    };
    fn.update = [](ib_call *) -> int32_t { return 0; };
    fn.destroy = [](ib_call *c) -> int32_t {
        if (*static_cast<uint64_t *>(c->state) != 42) crash("destroy before release");
        std::fputs("released before destroy\n", stderr);
        return 1;
    };
    static const ib_extension ext{IB_ABI_V1, sizeof(ib_extension), "borrowed", "1", 1, &fn, nullptr, nullptr};
    return &ext;
}
