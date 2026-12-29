#include "transactions.hpp"
#include "storage.hpp"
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

// The host controls transaction boundaries. A callback can declare a
// catalog creation only after its host session has granted write access.
[[noreturn]] void read_only() {
    throw std::runtime_error("C++ catalog transaction is read-only for this operation");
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
    bool read_only_flag = true, allow_create = false, creating = false;

    Transaction(Manager *manager, const Shared &client, uint64_t query)
        : manager(manager), client(client), query(query) {}
    virtual ~Transaction() = default;
    virtual void set_read_write() {
        if (!allow_create) read_only();
        read_only_flag = false;
    }
    virtual void set_modifications(uint64_t modifications) {
        constexpr uint64_t create_catalog_entry = 1u << 4;
        creating = false;
        if (read_only_flag || !allow_create || modifications != create_catalog_entry) read_only();
        creating = true;
    }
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

// The catalog owns its TransactionManager. One read-only snapshot covers
// all catalog access, describes and cursors of a statement on this database.
namespace {
// Prefix of DatabaseManager, shared with catalog.cpp. Some connectors
// enumerate the manager's databases instead of consulting the client map.
struct Databases {
    void *db;
    Shared system;
    std::mutex lock;
    Names<Shared> attachments;
};
static_assert(offsetof(Databases, lock) == 24 && offsetof(Databases, attachments) == 72);

struct Read {
    Shared db;
    MetaTransaction &meta;
    void *manager;
    Transaction *tx = nullptr;
    std::string name;
    Names<void *>::node_type previous;
    References<Shared>::node_type owner;
    Databases &databases;
    Shared shadow;

    Read(const Shared &db, MetaTransaction &meta, Databases &databases)
        : db(db), meta(meta), manager(at<void *>(db.get(), 400)), name(at<std::string>(db.get(), 32)),
          databases(databases) {}
    void expose() {
        // DatabaseManager::GetDatabase(client, name) checks the transaction
        // first. Resolve both borrowed and owning lookups to the provider,
        // retaining the generic host catalog until its client is restored.
        std::scoped_lock guard(meta.reference_lock, databases.lock);
        previous = meta.used.extract(name);
        if (previous) owner = meta.referenced.extract(previous.mapped());
        meta.referenced.emplace(db.get(), db);
        meta.used.emplace(name, db.get());
        auto inserted = databases.attachments.emplace(name, db);
        if (!inserted.second) shadow = std::exchange(inserted.first->second, db);
    }
    void finish() {
        if (!tx) return;
        auto *current = std::exchange(tx, nullptr);
        meta.transactions.erase(db.get());
        if (!meta.opened.empty() && meta.opened.back() == db.get()) meta.opened.pop_back();
        try {
            at<void (*)(void *, Transaction *)>(at<void *>(manager), 32)(manager, current);
        } catch (...) {
            at<Validity>(db.get(), 280).invalid.store(true);
            throw;
        }
    }
    ~Read() {
        // Preserve the original exception if rollback itself fails on unwind.
        try { finish(); } catch (...) {}
        std::scoped_lock guard(meta.reference_lock, databases.lock);
        // A later client may already have replaced the catalog snapshot.
        // Restore only our own binding, including if StartTransaction threw.
        auto current = databases.attachments.find(name);
        if (current != databases.attachments.end() && current->second == db) {
            if (shadow) current->second = std::move(shadow);
            else databases.attachments.erase(current);
        }
        meta.used.erase(name);
        meta.referenced.erase(db.get());
        if (owner) meta.referenced.insert(std::move(owner));
        if (previous) meta.used.insert(std::move(previous));
    }
};
}

void finish_storage_transaction(const Shared &read) {
    if (read) at<Read>(read.get()).finish();
}

std::shared_ptr<void> storage_transaction(Module &m, void *client, const Shared &db) {
    auto *meta = at<MetaTransaction *>(client, m.version == "v2.0.0" ? 576 : 600);
    if (!meta || meta->transactions.count(db.get()) || at<Validity>(db.get(), 280).invalid)
        throw std::runtime_error("invalid C++ storage transaction");
    auto *databases = at<Databases *>(m.db, m.version == "v2.0.0" ? 1656 : 1712);
    auto read = std::make_shared<Read>(db, *meta, *databases);
    read->expose();
    using Start = Transaction *(*)(void *, void *);
    read->tx = at<Start>(at<void *>(read->manager), 16)(read->manager, client);
    if (!read->tx || !read->tx->read_only_flag)
        throw std::runtime_error("storage extension requires a read-only transaction");
    read->tx->query = meta->query.load();
    meta->transactions.emplace(db.get(), Reference{0, read->tx});
    meta->opened.push_back(db.get());
    return read;
}

bool valid_catalog_transaction(const void *transaction) {
    return transaction && !at<MetaTransaction>(transaction).validity.invalid.load(std::memory_order_acquire);
}

bool allow_catalog_creation(Module &m, void *client, void *attachment) {
    auto *meta = at<MetaTransaction *>(client, m.version == "v2.0.0" ? 576 : 600);
    if (!meta) return false;
    std::lock_guard<std::mutex> guard(meta->lock);
    auto found = meta->transactions.find(attachment);
    if (found == meta->transactions.end()) return false;
    auto *tx = found->second.transaction;
    if (tx->manager->system != attachment || tx->client.lock().get() != client) return false;
    tx->allow_create = true;
    meta->read_only_flag = false;
    return true;
}

bool creating_catalog_entry(void *transaction, void *attachment) {
    if (!transaction) return false;
    auto &tx = at<Transaction>(transaction);
    return tx.manager->system == attachment && tx.creating;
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
