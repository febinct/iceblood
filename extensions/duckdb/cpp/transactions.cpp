#include "transactions.hpp"
#include "catalog.hpp"
#include "client_services.hpp"
#include <atomic>
#include <chrono>
#include <mutex>
#include <unordered_map>

namespace ibcpp {
namespace {
using Shared = std::shared_ptr<void>;
using Counter = std::atomic<uint64_t>;

// A callback can read the package's registered entries. It cannot control
// the lifetime of the snapshot, start a nested transaction or write to it.
[[noreturn]] void read_only() {
    throw std::runtime_error("only read-only C++ catalog transactions are supported");
}

struct Manager {
    void *system;
    explicit Manager(void *system) : system(system) {}
    virtual ~Manager() = default;
    virtual void *start(void *) { read_only(); }
    virtual void commit(void *, void *) { read_only(); }
    virtual void rollback(void *) { read_only(); }
    virtual void checkpoint(void *, bool) { read_only(); }
    virtual bool is_duck_manager() { return false; }
};

struct Snapshot {
    uint64_t id, bound;
};

struct Transaction {
    Manager *manager;
    std::weak_ptr<void> client;
    Counter query;
    bool read_only_flag = true;

    Transaction(Manager *manager, const Shared &client, uint64_t query)
        : manager(manager), client(client), query(query) {}
    virtual ~Transaction() = default;
    virtual void set_read_write() { read_only(); }
    virtual void set_modifications(uint64_t) { read_only(); }
    virtual bool is_duck_transaction() const { return false; }
    virtual Snapshot snapshot() const {
        // The published catalog contains only immutable entries at timestamp
        // zero. No later timestamp or private write is visible to a callback.
        return {0, 1};
    }
};
static_assert(sizeof(Manager) == 16 && sizeof(Transaction) == 48);

struct Validity {
    std::mutex lock;
    std::atomic<bool> invalid{false};
    std::string message;
    void *db = nullptr;
};

// Reference maps in the package use the address as hash and cache that
// hash after each node's payload. Keep the functor potentially throwing
// so libstdc++ makes the same choice for our nodes.
struct AddressHash {
    size_t operator()(void *p) const { return std::hash<void *>{}(p); }
};
template<class T> using References = std::unordered_map<void *, T, AddressHash>;
struct Reference {
    int state;
    Transaction *transaction;
};

struct MetaTransaction {
    void *client;
    int64_t start;
    uint64_t id;
    Validity validity;
    Counter query;
    std::mutex lock;
    References<Reference> transactions;
    std::vector<void *> opened;
    void *modified = nullptr;
    bool read_only_flag = true;
    std::mutex reference_lock;
    References<Shared> referenced;
    Names<void *> used;
    std::unique_ptr<void, Destroy> secrets;
};
static_assert(sizeof(MetaTransaction) == 440 && offsetof(MetaTransaction, transactions) == 176);
static_assert(offsetof(MetaTransaction, read_only_flag) == 264 && offsetof(MetaTransaction, secrets) == 432);

struct Session {
    std::vector<std::unique_ptr<Transaction>> transactions;
    MetaTransaction meta;

    Session(const Shared &client, uint64_t query, uint64_t id) {
        using namespace std::chrono;
        meta.client = client.get();
        meta.start = duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
        meta.id = id;
        meta.validity.db = at<Shared>(client.get(), 16).get();
        meta.query = query;
    }

    void add(const Shared &attachment, const Shared &client) {
        auto *manager = at<Manager *>(attachment.get(), 400);
        if (!manager || manager->system != attachment.get()) throw std::runtime_error("missing catalog transaction manager");
        auto tx = std::make_unique<Transaction>(manager, client, meta.query);
        meta.transactions.emplace(attachment.get(), Reference{0, tx.get()});
        transactions.push_back(std::move(tx));
        meta.opened.push_back(attachment.get());
        meta.referenced.emplace(attachment.get(), attachment);
        meta.used.emplace(at<std::string>(attachment.get(), 32), attachment.get());
    }
};
}

std::shared_ptr<void> make_transaction_manager(void *system) {
    return std::make_shared<Manager>(system);
}

std::shared_ptr<void> make_transaction(Module &module, const Shared &client, const Shared &temporary) {
    auto *databases = at<void *>(module.db, module.version == "v2.0.0" ? 1656 : 1712);
    const auto &system = at<Shared>(databases, 8);
    auto query = at<Counter>(databases, 168).fetch_add(1, std::memory_order_relaxed);
    auto id = at<Counter>(databases, 176).fetch_add(1, std::memory_order_relaxed);
    auto session = std::make_shared<Session>(client, query, id);
    session->add(system, client);
    session->add(temporary, client);
    for (auto &attachment : attached_catalogs(module)) session->add(attachment, client);
    return Shared(session, &session->meta);
}
}

namespace duckdb {
using ibcpp::at;

MetaTransaction &MetaTransaction::Get(ClientContext &client) {
    auto &m = ibcpp::connection_module(&DatabaseInstance::GetDatabase(client));
    auto *active = at<MetaTransaction *>(&client, m.version == "v2.0.0" ? 576 : 600);
    if (!active) throw std::runtime_error("no active C++ catalog transaction");
    return *active;
}
uint64_t MetaTransaction::GetActiveQuery() {
    return at<ibcpp::MetaTransaction>(this).query.load();
}
bool MetaTransaction::IsReadOnly() const {
    return at<ibcpp::MetaTransaction>(this).read_only_flag;
}

Transaction *MetaTransaction::TryGetTransaction(AttachedDatabase &db) {
    auto &meta = at<ibcpp::MetaTransaction>(this);
    std::lock_guard<std::mutex> guard(meta.lock);
    auto it = meta.transactions.find(&db);
    if (it == meta.transactions.end()) return nullptr;
    return reinterpret_cast<Transaction *>(it->second.transaction);
}

Transaction &MetaTransaction::GetTransaction(AttachedDatabase &db) {
    // Only the attachments captured by this statement belong to its snapshot.
    auto *tx = TryGetTransaction(db);
    if (!tx) throw std::runtime_error("database outside the C++ catalog transaction");
    return *tx;
}

Transaction *Transaction::TryGet(ClientContext &client, AttachedDatabase &db) {
    return MetaTransaction::Get(client).TryGetTransaction(db);
}
Transaction &Transaction::Get(ClientContext &client, AttachedDatabase &db) {
    return MetaTransaction::Get(client).GetTransaction(db);
}
Transaction &Transaction::Get(ClientContext &client, Catalog &catalog) {
    return Get(client, *at<AttachedDatabase *>(&catalog, 8));
}
bool Transaction::IsReadOnly() {
    return at<ibcpp::Transaction>(this).read_only_flag;
}
}
