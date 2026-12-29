// Spatial's finalize callback scans a DuckDB storage collection through a
// WindowCursor. The host owns its sorted partitions, so bind with the
// registered package and cluster them here using its GEOMETRY kernels.
#include "aliases.hpp"
#include "scalar.hpp"
#include <cmath>
#include <limits>
#include <numeric>

namespace ibcpp {
namespace {
using Owned = std::unique_ptr<void, Destroy>;
struct BindInput;
struct WindowBase {
    uint8_t properties[16];
    Owned (*bind)(BindInput &);
    void *bounds, *sharing, *global, *local, *sink, *finalize, *evaluate;
    void *other[5];
    std::shared_ptr<void> info;
};
struct BoundWindow {
    WindowBase base;
    BoundSimple simple;
    uint8_t op;
    std::shared_ptr<const void> definition;
    std::vector<LogicalType> types;
    LogicalType result;
};
struct BindInput {
    void *client;
    BoundSimple *simple;
    std::vector<void *> *children;
    const std::vector<std::string> *names;
    BoundWindow *function;
    void *orders = nullptr, *argument_orders = nullptr;
};
static_assert(sizeof(WindowBase) == 136 && sizeof(BoundWindow) == 344 && sizeof(BindInput) == 56);

constexpr uint8_t window_op = 111;
constexpr size_t batch = 2048;
constexpr size_t missing = SIZE_MAX;

void bind_window(ib_call &call) {
    auto &source = *static_cast<Function *>(call.user);
    Arguments args(source, call);
    auto &fn = args.mapped ? *args.mapped : source;
    const auto &input = args.binding(call);
    auto &m = *fn.module;
    Expression expression(m, fn, input, Context::Role::bind);
    auto &callbacks = at<WindowBase>(fn.definition.get(), layout::properties);
    BoundSignature signature(fn, input);
    BoundWindow bound{callbacks, signature.simple, window_op, fn.definition,
                      signature.logical_args, signature.logical_result};
    BindInput binding{expression.client(), &bound.simple, &expression.children(), &args.names, &bound};
    // Avoid presenting a physical reference as an evaluable constant to a
    // package that links its own BindFunctionInput implementation.
    for (size_t i = 1; i < fn.args.size(); ++i)
        if (!constant_value(expression.children().at(i)))
            throw std::runtime_error(fn.name + " requires constant clustering parameters");
    auto data = callbacks.bind(binding);
    if (!data || !expression.arguments_unchanged() || bound.simple.args != signature.logical_args ||
        !(bound.simple.result == signature.logical_result) || bound.base.evaluate != callbacks.evaluate)
        throw std::runtime_error("unsupported C++ window bind rewrite");
    describe_result(call, bound.simple.result);
}

// All cells passed to a geometry kernel here are non-NULL. The callback's
// output can borrow storage until its release hook, including on failure.
struct Kernel {
    Function *fn = nullptr;
    ib_call_with_types frame{};
    uint64_t constants = 0;
    char error[IB_ERROR_SIZE]{};

    Kernel(Function &window, const std::string &name, size_t arity, uint64_t result) {
        const std::vector<uint64_t> types(arity, window.args[0]);
        for (auto &item : window.module->functions) {
            auto &f = *item;
            if (f.desc.kind != IB_SCALAR || !f.desc.scalar || !f.definition || type_key(f.name) != name ||
                f.args != types || f.desc.flags & (IB_WINDOW | IB_EXPRESSION_NAMES | IB_WIDE_ARGS) ||
                !(result_type(*f.module, f) == make_type(*f.module, result))) continue;
            if (fn) throw std::runtime_error("ambiguous spatial kernel " + name);
            fn = &f;
        }
        if (!fn) throw std::runtime_error("missing spatial kernel " + name);
        frame.base.argc = arity;
        frame.base.user = fn;
        frame.base.error = error;
        frame.base.other = &constants;
        if (fn->desc.flags & IB_PARAMETERS) frame.present = (1ULL << arity) - 1;
    }
    void clear() {
        auto &call = frame.base;
        if (call.release) call.release(call.owner);
        call.release = nullptr;
        call.owner = nullptr;
    }
    ~Kernel() { clear(); }
    void run(size_t n, const ib_vector *input, ib_vector &out) {
        clear();
        auto &call = frame.base;
        call.count = n;
        call.args = input;
        call.out = &out;
        if (!fn->desc.scalar(&call)) throw std::runtime_error(error);
    }
};

struct Point {
    double x = 0, y = 0, weight = 0;
    double squared(const Point &q) const {
        const double dx = x - q.x, dy = y - q.y;
        return dx * dx + dy * dy;
    }
};

struct Geometry {
    ib_string bytes{};
    Point point;
    double left = INFINITY, right = -INFINITY, bottom = INFINITY, top = -INFINITY;
    bool simple = false;
    bool valid() const { return std::isfinite(left) && std::isfinite(right) && std::isfinite(bottom) && std::isfinite(top); }
};

// Read ISO WKB bounds to prune pairs before invoking ST_Distance. Inspect
// point weights before ST_Centroid would discard them.
class Bounds {
    Geometry &g;
    const char *p;
    size_t remaining;

    template<class T> T read(bool big = false) {
        if (remaining < sizeof(T)) throw std::runtime_error("truncated spatial window geometry");
        T value;
        std::memcpy(&value, p, sizeof(T));
        p += sizeof(T);
        remaining -= sizeof(T);
        auto bytes = reinterpret_cast<unsigned char *>(&value);
        if (big) std::reverse(bytes, bytes + sizeof(T));
        return value;
    }

    void part(unsigned depth) {
        if (depth > 128) throw std::runtime_error("spatial window geometry is too deep");
        auto order = read<uint8_t>();
        auto type = read<uint32_t>(!order);
        auto kind = type % 1000, dimensions = type / 1000;
        if (order > 1 || dimensions > 3 || !kind || kind > 7)
            throw std::runtime_error("invalid spatial window geometry");
        if (kind >= 4) {
            auto count = read<uint32_t>(!order);
            for (uint32_t i = 0; i < count; ++i) part(depth + 1);
            return;
        }
        const auto rings = kind == 3 ? read<uint32_t>(!order) : 1;
        for (uint32_t i = 0; i < rings; ++i) {
            const auto vertices = kind == 1 ? 1 : read<uint32_t>(!order);
            for (uint32_t j = 0; j < vertices; ++j) {
                auto x = read<double>(!order), y = read<double>(!order);
                if (dimensions & 1) read<double>(!order);
                auto m = dimensions & 2 ? read<double>(!order) : 1.0;
                if (kind == 1 && depth == 0) {
                    g.simple = true;
                    g.point = {x, y, m};
                }
                g.left = std::min(g.left, x);
                g.right = std::max(g.right, x);
                g.bottom = std::min(g.bottom, y);
                g.top = std::max(g.top, y);
            }
        }
    }
public:
    explicit Bounds(Geometry &g) : g(g), p(g.bytes.data), remaining(g.bytes.size) {
        part(0);
        if (remaining) throw std::runtime_error("trailing spatial window geometry bytes");
    }
};

using Rows = std::vector<Geometry>;
using Index = std::vector<size_t>;

template<class F> void neighbors(Function &fn, const Rows &rows, const Index &order, double eps, F visit) {
    std::unique_ptr<Kernel> distance;
    std::vector<std::pair<size_t, size_t>> pairs;
    std::vector<ib_string> a(batch), b(batch);
    std::vector<uint8_t> valid(batch, 1), returned(batch);
    std::vector<double> values(batch);
    auto flush = [&] {
        if (pairs.empty()) return;
        if (!distance) distance = std::make_unique<Kernel>(fn, "st_distance", 2, IB_DOUBLE);
        ib_vector args[] = {{fn.args[0], a.data(), valid.data()}, {fn.args[0], b.data(), valid.data()}};
        ib_vector result{IB_DOUBLE, values.data(), returned.data()};
        distance->run(pairs.size(), args, result);
        for (size_t k = 0; k < pairs.size(); ++k)
            if (returned[k] && values[k] <= eps) visit(pairs[k].first, pairs[k].second);
        pairs.clear();
    };
    for (size_t pos = 0; pos < order.size(); ++pos) {
        auto i = order[pos];
        auto &x = rows[i];
        for (size_t next = pos + 1; next < order.size(); ++next) {
            auto j = order[next];
            auto &y = rows[j];
            if (y.left - x.right > eps) break;
            if (y.bottom - x.top > eps || x.bottom - y.top > eps) continue;
            if (x.simple && y.simple) {
                if (std::sqrt(x.point.squared(y.point)) <= eps) visit(i, j);
            } else {
                a[pairs.size()] = x.bytes;
                b[pairs.size()] = y.bytes;
                pairs.emplace_back(i, j);
                if (pairs.size() == batch) flush();
            }
        }
    }
    flush();
}

size_t root(Index &parent, size_t i) {
    while (parent[i] != i) {
        parent[i] = parent[parent[i]];
        i = parent[i];
    }
    return i;
}

// Two sweeps keep memory linear even when every point is a neighbor.
// Resolve a border shared by two clusters by its first core neighbor in
// window order. The cluster numbers themselves follow the first core row.
Index dbscan(Function &fn, const Rows &rows, double eps, size_t minimum) {
    const auto n = rows.size();
    Index order, counts(n, 1), parent(n), border(n, missing), labels(n, missing);
    for (size_t i = 0; i < n; ++i) if (rows[i].valid()) order.push_back(i);
    if (minimum > order.size()) return labels;
    std::sort(order.begin(), order.end(), [&](size_t i, size_t j) { return rows[i].left < rows[j].left; });
    if (minimum > 1)
        neighbors(fn, rows, order, eps, [&](size_t i, size_t j) { ++counts[i]; ++counts[j]; });
    std::iota(parent.begin(), parent.end(), 0);
    neighbors(fn, rows, order, eps, [&](size_t i, size_t j) {
        if (counts[i] >= minimum && counts[j] >= minimum) {
            auto a = root(parent, i), b = root(parent, j);
            parent[std::max(a, b)] = std::min(a, b);
        } else if (counts[i] >= minimum) border[j] = std::min(border[j], i);
        else if (counts[j] >= minimum) border[i] = std::min(border[i], j);
    });
    size_t next = 0;
    for (size_t i = 0; i < n; ++i) {
        if (!rows[i].valid() || counts[i] < minimum) continue;
        auto r = root(parent, i);
        labels[i] = r == i ? next++ : labels[r];
    }
    for (size_t i = 0; i < n; ++i) if (border[i] != missing) labels[i] = labels[border[i]];
    return labels;
}

// The package draws the high word first from a PCG32 stream seeded with 42.
class Random {
    static constexpr uint64_t step = 1442695040888963407ULL, factor = 6364136223846793005ULL;
    uint64_t state = (42 + step) * factor + step;
    uint32_t word() {
        const uint64_t old = state;
        state = old * factor + step;
        const uint32_t x = ((old >> 18) ^ old) >> 27;
        const unsigned shift = old >> 59;
        return (x >> shift) | (x << ((32 - shift) & 31));
    }
public:
    double draw() {
        const uint64_t high = word();
        return std::ldexp(static_cast<double>((high << 32) | word()), -64);
    }
};

std::vector<Point> points(Function &fn, const Rows &rows) {
    std::vector<Point> out(rows.size());
    Index other;
    for (size_t i = 0; i < rows.size(); ++i) {
        auto &g = rows[i];
        if (!g.valid()) continue;
        if (!g.simple) { other.push_back(i); continue; }
        if (!(g.point.weight > 0))
            throw std::runtime_error("ST_ClusterKMeans: the M value of a point is its weight, and must be larger than 0");
        if (std::isfinite(g.point.weight)) out[i] = g.point;
    }
    if (other.empty()) return out;
    Kernel centroid(fn, "st_centroid", 1, fn.args[0]);
    std::vector<ib_string> input(batch), output(batch);
    std::vector<uint8_t> valid(batch, 1), returned(batch);
    ib_vector arg{fn.args[0], input.data(), valid.data()}, result{fn.args[0], output.data(), returned.data()};
    for (size_t base = 0; base < other.size(); base += batch) {
        auto n = std::min(batch, other.size() - base);
        for (size_t k = 0; k < n; ++k) input[k] = rows[other[base + k]].bytes;
        centroid.run(n, &arg, result);
        for (size_t k = 0; k < n; ++k) {
            if (!returned[k]) continue;
            Geometry center;
            center.bytes = output[k];
            Bounds scan(center);
            if (!center.simple) throw std::runtime_error("ST_Centroid did not return a point");
            if (center.valid()) out[other[base + k]] = {center.point.x, center.point.y, 1};
        }
    }
    return out;
}

// Use the same reduction boundaries as the spatial extension. Changing the
// addition order can change the next sampled center (or a nearest-center tie).
std::vector<Point> seed(const std::vector<Point> &p, size_t k) {
    std::vector<Point> centers;
    std::vector<double> mass(p.size()), totals((p.size() + batch - 1) / batch);
    std::vector<double> distance(p.size(), INFINITY);
    Random rng;
    while (centers.size() < k) {
        std::fill(totals.begin(), totals.end(), 0);
        for (size_t i = 0; i < p.size(); ++i) {
            if (!p[i].weight) continue;
            if (!centers.empty()) distance[i] = std::min(distance[i], p[i].squared(centers.back()));
            mass[i] = p[i].weight * (centers.empty() ? 1 : distance[i]);
            totals[i / batch] += mass[i];
        }
        const double total = std::accumulate(totals.begin(), totals.end(), 0.0);
        if (!(total > 0)) break;
        const double target = rng.draw() * total;
        double sum = 0, before = 0;
        size_t block = 0;
        for (size_t j = 0; j < totals.size(); ++j) {
            if (!totals[j]) continue;
            block = j;
            before = sum;
            sum += totals[j];
            if (sum > target) break;
        }
        size_t pick = missing;
        for (size_t i = block * batch; i < std::min(p.size(), (block + 1) * batch); ++i) {
            if (!mass[i]) continue;
            pick = i;
            before += mass[i];
            if (before > target) break;
        }
        if (pick == missing) throw std::runtime_error("invalid spatial cluster mass");
        centers.push_back(p[pick]);
    }
    return centers;
}

Index kmeans(const std::vector<Point> &p, size_t k) {
    Index labels(p.size(), missing);
    auto centers = seed(p, std::min(k, p.size()));
    if (centers.empty()) return labels;
    const auto width = std::max(batch, centers.size() * 64);
    std::vector<Point> sums(centers.size()), local(centers.size());
    for (size_t iteration = 0; iteration < 1000; ++iteration) {
        bool changed = false;
        std::fill(sums.begin(), sums.end(), Point{});
        for (size_t begin = 0; begin < p.size(); begin += width) {
            std::fill(local.begin(), local.end(), Point{});
            for (size_t i = begin; i < std::min(begin + width, p.size()); ++i) {
                if (!p[i].weight) continue;
                size_t best = 0;
                double distance = p[i].squared(centers[0]);
                for (size_t j = 1; j < centers.size(); ++j) {
                    auto d = p[i].squared(centers[j]);
                    if (d < distance) { best = j; distance = d; }
                }
                if (labels[i] != best) changed = true;
                labels[i] = best;
                local[best].x += p[i].weight * p[i].x;
                local[best].y += p[i].weight * p[i].y;
                local[best].weight += p[i].weight;
            }
            for (size_t j = 0; j < centers.size(); ++j) {
                sums[j].x += local[j].x;
                sums[j].y += local[j].y;
                sums[j].weight += local[j].weight;
            }
        }
        if (!changed) break;
        for (size_t j = 0; j < centers.size(); ++j)
            if (sums[j].weight > 0)
                centers[j] = {sums[j].x / sums[j].weight, sums[j].y / sums[j].weight, 1};
    }
    Index numbers(centers.size(), missing);
    size_t next = 0;
    for (auto &label : labels) {
        if (label == missing) continue;
        if (numbers[label] == missing) numbers[label] = next++;
        label = numbers[label];
    }
    return labels;
}

void cluster(ib_call &call) {
    auto &fn = *static_cast<Function *>(call.user);
    if (call.argc != fn.args.size() || call.out->type != IB_BIGINT || !call.count || !call.other)
        throw std::runtime_error("invalid spatial window partition");
    for (size_t i = 1; i < call.argc; ++i)
        if (!((at<uint64_t>(call.other) >> i) & 1) || !call.args[i].valid[0])
            throw std::runtime_error("spatial window parameters must be non-NULL constants");
    const auto k = at<int64_t>(call.args[call.argc - 1].data);
    const bool density = call.argc == 3;
    const double eps = density ? at<double>(call.args[1].data) : 0;
    if (k < (density ? 0 : 1) || !(eps >= 0)) throw std::runtime_error("invalid spatial window parameters");
    Rows rows(call.count);
    for (size_t i = 0; i < call.count; ++i) {
        if (!call.args[0].valid[i]) continue;
        rows[i].bytes = static_cast<const ib_string *>(call.args[0].data)[i];
        Bounds scan(rows[i]);
    }
    auto labels = density ? dbscan(fn, rows, eps, k) : kmeans(points(fn, rows), k);
    for (size_t i = 0; i < call.count; ++i) {
        call.out->valid[i] = labels[i] != missing;
        if (call.out->valid[i]) static_cast<int64_t *>(call.out->data)[i] = labels[i];
    }
}
}

void register_window(Module &m, Function &fn, const void *raw) {
    // A different window with a similar signature can have completely
    // different sharing, bounds or state semantics. Keep it unavailable.
    const auto name = type_key(fn.name);
    const bool density = name == "st_clusterdbscan";
    const auto &base = at<WindowBase>(raw, layout::properties);
    if (m.owner() != "spatial" || (!density && name != "st_clusterkmeans") ||
        !base.bind || !base.sharing || !base.global || !base.local || !base.finalize || !base.evaluate ||
        base.sink || base.bounds || at<uint8_t>(raw, 312) != window_op ||
        fn.args.size() != (density ? 3u : 2u) || logical_id(fn.declared.front()) != 60 ||
        fn.args.back() != IB_INTEGER || (density && fn.args[1] != IB_DOUBLE) ||
        fn.desc.flags & ~(IB_WINDOW | IB_PARAMETERS) || fn.has_optional() ||
        !(result_type(m, fn) == make_type(m, IB_BIGINT)))
        throw std::runtime_error("unsupported C++ window callbacks or signature");
    fn.desc.flags |= IB_RESOLVE_SCALAR | IB_CONSTANT_ARGUMENTS | IB_CALLED_ON_NULL;
    fn.desc.result = IB_BIGINT;
    fn.desc.init = [](ib_call *call) { return guarded(call, [&] { bind_window(*call); }); };
    fn.desc.scalar = [](ib_call *call) { return guarded(call, [&] { cluster(*call); }); };
}
}
